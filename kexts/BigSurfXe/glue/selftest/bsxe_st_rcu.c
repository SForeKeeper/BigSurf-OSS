/* SPDX-License-Identifier: MIT */
/*
 * RCU class (NullMoth-Xe 0039/0040 in the vendored override/src/linux_rcu.c, 0041 as BigSurf E-NMX-41).
 *
 * The defect: FreeBSD's linux_rcu_read_unlock() ends the read section on the epoch record of the CPU it runs
 * on. XNU cannot pin a thread (the port's sched_pin is a count, fork edit E-NMX-PIN, and a thread resumes
 * wherever XNU runs it), so a sleepable (SRCU) reader that blocked and resumed on another CPU
 * ended its section on the wrong record: the first record stays active forever and every later
 * synchronize_srcu() waits forever. The port remembers the record in td_rcu_cpu and ends the section there.
 *
 * Cases: a grace period with no readers completes (rcu-sync-idle); a grace period waits for a classic reader
 * and completes after it leaves (rcu-gp-waits); call_rcu() runs its callback (rcu-call); a sleepable reader
 * that migrates inside its section does not leave synchronize_srcu() stuck (rcu-srcu-migrate).
 *
 * Grace periods run on helper threads with deadlines so a stuck grace period fails the case instead of
 * hanging stage 1; a stuck helper is leaked (it keeps polling), and later grace periods of that type would
 * hang too, which is why rcu-srcu-migrate runs last.
 *
 * Interrupts on XNU: rcu_read_lock() and srcu_read_lock() turn interrupts off only while they touch their epoch
 * record (critical_enter in linux_rcu_read_lock/unlock); the read section itself runs with interrupts on and can
 * be preempted, and synchronize_rcu() waits for it through the record.
 * rcu-gp-waits therefore keeps its classic section short and self-contained: the grace-period helper is already
 * running (spinning with interrupts on, ready) before the reader thread starts, the reader itself releases it
 * from inside the section, waits at most READER_HOLD_MAX_MS for it to start, holds READER_HOLD_SPIN_MS more and
 * leaves; no
 * thread creation, allocation, sleep or log line happens while the reader has interrupts off, and the reader
 * never waits for the case thread. A helper that did not start in time (descheduled) is retried with fresh
 * threads, up to GP_WAITS_TRIES times. rcu-srcu-migrate sleeps inside its sleepable section, as an SRCU reader
 * in xe does (drm_dev_enter); the unlock must end the section on the record the lock used, wherever it resumed.
 *
 * Failure codes: -1 grace period did not wait for an active reader, -2 grace period did not complete in time,
 * -3 reader did not reach its section, -4 reader did not finish, -5 thread start failed, -6 allocation,
 * -7 call_rcu callback did not run in time, -8 (rcu-gp-waits) the grace period never started while the reader
 * held its section, in GP_WAITS_TRIES tries.
 */
#include <linux/rcupdate.h>
#include <linux/srcu.h>
#include <linux/kernel.h>

#include "bsxe_st_case.h"

/* The host harness raises this (kenv_st_rcu.c): a loaded build machine can starve a sanitizer-built thread for
 * longer than the Surface ever should. */
#ifndef GP_DEADLINE_MS
#define GP_DEADLINE_MS 1000
#endif
#ifndef READER_HOLD_MAX_MS
#define READER_HOLD_MAX_MS 5           /* classic reader: longest wait, interrupts off on XNU, for the helper to start */
#endif
#define READER_HOLD_SPIN_MS 2          /* classic reader: hold after the helper started (interrupts off on XNU) */
#define GP_WAITS_TRIES 3               /* rcu-gp-waits: fresh tries when the helper did not start in time */
#define GP_WAITS_RETRY 2               /* gp_waits_once: neither BSXE_ST_PASS (1) nor BSXE_ST_SKIP (0) */

struct gp_state {
	struct srcu_struct srcu;
	int use_srcu;
	int wait_go;                   /* the helper waits (spinning, interrupts on) for go before it synchronizes */
	volatile int ready;            /* wait_go: the helper is running and waits for go */
	volatile int go;
	volatile int started;          /* the helper is about to call synchronize */
	volatile int done;
};

static void gp_helper(void *arg)
{
	struct gp_state *g = arg;

	if (g->wait_go) {
		bsxe_st_store(&g->ready, 1);
		/* no go in time (the reader never started): synchronize anyway, it then has no reader to wait for */
		(void)bsxe_st_spin_until(&g->go, 1, GP_DEADLINE_MS);
	}
	bsxe_st_store(&g->started, 1);
	if (g->use_srcu)
		synchronize_srcu(&g->srcu);
	else
		synchronize_rcu();
	bsxe_st_store(&g->done, 1);
}

/* Starts a grace period on a helper thread; 0 or -5. */
static int gp_start(struct gp_state *g, struct bsxe_port_thread **t)
{
	if (bsxe_port_thread_start(t, gp_helper, g, "bsxe-st-gp") != 0)
		return -5;
	return bsxe_st_spin_until(&g->started, 1, GP_DEADLINE_MS) == 0 ? 0 : -5;
}

int bsxe_st_rcu_sync_idle(struct bsxe_st_ctx *ctx)
{
	struct gp_state *g = bsxe_port_zalloc(sizeof(*g));
	struct bsxe_port_thread *t;
	unsigned long long t0;

	if (g == NULL)
		return -6;
	t0 = bsxe_port_now_ns();
	if (gp_start(g, &t) != 0) {
		bsxe_port_free(g);
		return -5;
	}
	if (bsxe_port_thread_join(t, GP_DEADLINE_MS) != 0) {
		bsxe_st_note_str(ctx, "stuck", "synchronize_rcu");
		return -2;             /* g stays with the stuck helper */
	}
	bsxe_st_note_int(ctx, "gp-ms", bsxe_st_ms_between(t0, bsxe_port_now_ns()));
	bsxe_port_free(g);
	return BSXE_ST_PASS;
}

struct gp_reader {
	struct gp_state *g;
	int saw_gp;                    /* the helper started while the reader was inside */
	int early;                     /* the grace period ended while the reader was inside */
};

/*
 * Interrupts are off on XNU from rcu_read_lock() to rcu_read_unlock(): only flag stores, loads, the clock and
 * pause in between, for at most READER_HOLD_MAX_MS + READER_HOLD_SPIN_MS.
 */
static void gp_reader_fn(void *arg)
{
	struct gp_reader *r = arg;
	struct gp_state *g = r->g;

	rcu_read_lock();
	/* the grace period begins after this reader is inside, so it must wait for the unlock */
	bsxe_st_store(&g->go, 1);
	if (bsxe_st_spin_until(&g->started, 1, READER_HOLD_MAX_MS) == 0) {
		unsigned long long end = bsxe_port_now_ns() + READER_HOLD_SPIN_MS * 1000000ULL;

		while (bsxe_port_now_ns() < end && !bsxe_st_load(&g->done))
			bsxe_port_relax();
		r->early = bsxe_st_load(&g->done);
		r->saw_gp = 1;
	}
	rcu_read_unlock();
}

/* One try: BSXE_ST_PASS, a failure code, or GP_WAITS_RETRY when the helper did not start while the reader was inside. */
static int gp_waits_once(struct bsxe_st_ctx *ctx)
{
	struct gp_state *g = bsxe_port_zalloc(sizeof(*g));
	struct gp_reader *r = bsxe_port_zalloc(sizeof(*r));
	struct bsxe_port_thread *tr, *tg;
	int rc;

	if (g == NULL || r == NULL) {
		bsxe_port_free(g);
		bsxe_port_free(r);
		return -6;
	}
	g->wait_go = 1;
	r->g = g;
	if (bsxe_port_thread_start(&tg, gp_helper, g, "bsxe-st-gp") != 0) {
		bsxe_port_free(g);
		bsxe_port_free(r);
		return -5;
	}
	/* the helper is on a CPU and spinning before the reader turns interrupts off */
	if (bsxe_st_poll_until(&g->ready, 1, GP_DEADLINE_MS) != 0 ||
	    bsxe_port_thread_start(&tr, gp_reader_fn, r, "bsxe-st-rd") != 0) {
		bsxe_st_store(&g->go, 1);
		if (bsxe_port_thread_join(tg, 2 * GP_DEADLINE_MS) == 0)
			bsxe_port_free(g);
		bsxe_port_free(r);
		return -5;
	}
	if (bsxe_port_thread_join(tr, GP_DEADLINE_MS + READER_HOLD_MAX_MS) != 0)
		return -4;             /* g and r stay with the threads */
	if (bsxe_port_thread_join(tg, GP_DEADLINE_MS) != 0) {
		bsxe_st_note_str(ctx, "stuck", "synchronize_rcu");
		bsxe_port_free(r);
		return -2;             /* g stays with the stuck helper */
	}
	if (!r->saw_gp)
		rc = GP_WAITS_RETRY;
	else {
		bsxe_st_note_int(ctx, "ended-early", r->early);
		rc = r->early ? -1 : BSXE_ST_PASS;
	}
	bsxe_port_free(g);
	bsxe_port_free(r);
	return rc;
}

int bsxe_st_rcu_gp_waits(struct bsxe_st_ctx *ctx)
{
	int rc = GP_WAITS_RETRY, tries = 0;

	while (rc == GP_WAITS_RETRY && tries < GP_WAITS_TRIES) {
		tries++;
		rc = gp_waits_once(ctx);
	}
	bsxe_st_note_int(ctx, "tries", tries);
	if (rc == GP_WAITS_RETRY) {
		bsxe_st_note_str(ctx, "why", "gp-not-started");
		return -8;
	}
	return rc;
}

struct rcu_cb_state {
	struct rcu_head head;
	volatile int ran;
};

static void rcu_cb_fn(struct rcu_head *head)
{
	struct rcu_cb_state *s = container_of(head, struct rcu_cb_state, head);

	bsxe_st_store(&s->ran, 1);
}

int bsxe_st_rcu_call(struct bsxe_st_ctx *ctx)
{
	struct rcu_cb_state *s = bsxe_port_zalloc(sizeof(*s));
	unsigned long long t0;

	if (s == NULL)
		return -6;
	t0 = bsxe_port_now_ns();
	call_rcu(&s->head, rcu_cb_fn);
	if (bsxe_st_poll_until(&s->ran, 1, GP_DEADLINE_MS) != 0) {
		bsxe_st_note_str(ctx, "stuck", "call_rcu");
		return -7;             /* s is still queued */
	}
	bsxe_st_note_int(ctx, "cb-ms", bsxe_st_ms_between(t0, bsxe_port_now_ns()));
	bsxe_port_free(s);
	return BSXE_ST_PASS;
}

struct mig_reader {
	struct gp_state *g;
	volatile int phase;            /* 1 migrated (or gave up) inside the section, 2 may leave, 3 left */
	int cpu_lock, cpu_unlock;
};

static void mig_reader_fn(void *arg)
{
	struct mig_reader *m = arg;
	int idx;

	/*
	 * Sleeps (msleep: assert_wait + thread_block) inside the section; since E-NMX-SRCU-NOPIN the section is not
	 * an interrupts-off one on XNU. A migrated unlock prints a NullMoth report after its unpin (E-NMX-RCUPR).
	 */
	idx = srcu_read_lock(&m->g->srcu);
	m->cpu_lock = bsxe_port_cpu();
	/* sleeps inside the sleepable section, as an SRCU reader may, until XNU resumes it on another CPU */
	(void)bsxe_port_migrate(m->cpu_lock, 50);
	bsxe_st_store(&m->phase, 1);
	(void)bsxe_st_poll_until(&m->phase, 2, GP_DEADLINE_MS);
	m->cpu_unlock = bsxe_port_cpu();
	srcu_read_unlock(&m->g->srcu, idx);
	bsxe_st_store(&m->phase, 3);
}

int bsxe_st_rcu_srcu_migrate(struct bsxe_st_ctx *ctx)
{
	struct gp_state *g = bsxe_port_zalloc(sizeof(*g));
	struct mig_reader *m = bsxe_port_zalloc(sizeof(*m));
	struct bsxe_port_thread *tr, *tg = NULL;
	int early = 0;

	if (g == NULL || m == NULL) {
		bsxe_port_free(g);
		bsxe_port_free(m);
		return -6;
	}
	g->use_srcu = 1;
	(void)init_srcu_struct(&g->srcu);
	m->g = g;
	if (bsxe_port_thread_start(&tr, mig_reader_fn, m, "bsxe-st-mig") != 0) {
		bsxe_port_free(g);
		bsxe_port_free(m);
		return -5;
	}
	if (bsxe_st_poll_until(&m->phase, 1, 2 * GP_DEADLINE_MS) != 0) {
		bsxe_st_store(&m->phase, 2);
		(void)bsxe_port_thread_join(tr, GP_DEADLINE_MS);
		return -3;
	}
	/* Start the grace period while the migrated reader is inside: it must wait, then end after the unlock. */
	if (gp_start(g, &tg) == 0) {
		bsxe_port_sleep_ms(10);
		early = bsxe_st_load(&g->done);
	}
	bsxe_st_store(&m->phase, 2);
	if (bsxe_port_thread_join(tr, GP_DEADLINE_MS) != 0)
		return -4;
	bsxe_st_note_int(ctx, "cpu-lock", m->cpu_lock);
	bsxe_st_note_int(ctx, "cpu-unlock", m->cpu_unlock);
	if (tg == NULL)
		return -5;
	if (bsxe_port_thread_join(tg, GP_DEADLINE_MS) != 0) {
		bsxe_st_note_str(ctx, "stuck", "synchronize_srcu");
		bsxe_st_note_str(ctx, "verdict", "migrated-unlock-lost");
		return -2;
	}
	bsxe_st_note_int(ctx, "ended-early", early);
	if (early) {
		bsxe_port_free(g);
		bsxe_port_free(m);
		return -1;
	}
	if (m->cpu_lock == m->cpu_unlock) {
		/* no migration happened: the case proved only the unmigrated path */
		bsxe_st_note_str(ctx, "why", "no-migration");
		cleanup_srcu_struct(&g->srcu);
		bsxe_port_free(g);
		bsxe_port_free(m);
		return BSXE_ST_SKIP;
	}
	cleanup_srcu_struct(&g->srcu);
	bsxe_port_free(g);
	bsxe_port_free(m);
	return BSXE_ST_PASS;
}
