/* SPDX-License-Identifier: MIT */
/*
 * G2H fence class (#109): the shape of xe's one waiting H2G,
 * guc_ct_send_recv (L xe_guc_ct.c:982-1065), on the shim. The waiter sleeps in wait_event_timeout(wq, READ_ONCE(done),
 * timeout) on a condition on its own stack data while holding an unrelated sleepable mutex (xe holds pc->freq_lock);
 * the reply comes from a work item on a one-thread queue (g2h_worker_func on "xe-g2h-wq"), which sets done, issues
 * smp_mb() and wake_up_all() as parse_g2h_response does (:1144-1210). After a timeout the waiter flushes the work
 * (LNL_FLUSH_WORK = flush_work) and looks at done again.
 *
 * g2h-fence-wait (host and device), in order:
 *   before   the reply ran before the wait: wait_event_timeout returns at once with time left;
 *   mid      the reply comes 30 ms into the wait (mutex held): a prompt return with time left;
 *   never    no reply (mutex held): returns 0 after the timeout; flush of the idle work returns at once, done stays 0;
 *   queued   the reply work is queued behind a blocker: the wait times out, then flush returns only after the reply
 *            ran, and done is 1 (xe's "G2H fence %u, action %04x, done" case).
 * The device runs LinuxKPI's alloc_ordered_workqueue/queue_work/flush_work and mutex (sx); the host runs the
 * taskqueue(9) calls linux_flush_work reduces to (taskqueue_poll_is_busy, taskqueue_drain) and an mtx.
 *
 * Failure codes: -1 allocation or queue start, -2 before: no prompt return with time left, -3 mid: no prompt
 * return with time left, -4 never: did not time out (or returned early), -5 never: flush of the idle work waited or
 * done changed, -6 queued: the wait did not time out, -7 queued: flush returned before the reply ran,
 * -8 a work item did not finish.
 */
#include <linux/kernel.h>
#include <linux/jiffies.h>
#include <linux/sched.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#ifdef BSXE_ST_HOST
#include <sys/param.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mutex.h>
#include <sys/priority.h>
#include <sys/taskqueue.h>
#else
#include <asm/barrier.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#endif

#include "bsxe_st_case.h"

/* The fence's done flag: xe's READ_ONCE/WRITE_ONCE in the kernel; C11 atomics on the host, where ThreadSanitizer
 * checks the case (a volatile access is a data race to it). */
#ifdef BSXE_ST_HOST
#define G2H_FENCE_DONE(s) bsxe_st_load(&(s)->done)
#define G2H_SET_DONE(s, v) bsxe_st_store(&(s)->done, (v))
#else
#define G2H_FENCE_DONE(s) READ_ONCE((s)->done)
#define G2H_SET_DONE(s, v) WRITE_ONCE((s)->done, (v))
#endif

#define G2H_TIMEOUT_MS 200	/* xe waits HZ (1 s); shorter here, the same code path */
#define G2H_PROMPT_MS 100	/* a return before this counts as woken */
#define G2H_MID_MS 30		/* mid: the reply's delay inside the work */
#define G2H_BLOCK_MS 50		/* queued: the blocker holds the queue's thread this long after the timeout */
#define G2H_DONE_MS 3000	/* every work item ends by itself after this */

struct g2h_state {
	wait_queue_head_t wq;		/* ct->g2h_fence_wq */
	volatile int done;		/* the stack fence's done */
	volatile int reply_delay_ms;
	volatile int replies;		/* reply work runs completed */
	volatile int block_release;
	volatile int block_started;
	volatile int block_done;
#ifdef BSXE_ST_HOST
	struct taskqueue *tq;
	struct task reply, block;
	struct mtx held;
#else
	struct workqueue_struct *wq_g2h;
	struct work_struct reply, block;
	struct mutex held;
#endif
};

static void g2h_reply_body(struct g2h_state *s)
{
	if (s->reply_delay_ms)
		bsxe_port_sleep_ms((unsigned)s->reply_delay_ms);
	G2H_SET_DONE(s, 1);
	smp_mb();		/* parse_g2h_response: done before the wake-up */
	wake_up_all(&s->wq);
	bsxe_st_inc(&s->replies);
}

static void g2h_block_body(struct g2h_state *s)
{
	bsxe_st_store(&s->block_started, 1);
	(void)bsxe_st_poll_until(&s->block_release, 1, G2H_DONE_MS);
	bsxe_st_store(&s->block_done, 1);
}

#ifdef BSXE_ST_HOST
static void g2h_reply_task(void *ctx, int pending) { (void)pending; g2h_reply_body(ctx); }
static void g2h_block_task(void *ctx, int pending) { (void)pending; g2h_block_body(ctx); }
static int g2h_start(struct g2h_state *s)
{
	mtx_init(&s->held, "bsxe-st-g2h-held", NULL, MTX_DEF);
	TASK_INIT(&s->reply, 0, g2h_reply_task, s);
	TASK_INIT(&s->block, 0, g2h_block_task, s);
	s->tq = taskqueue_create("bsxe-st-g2h", M_WAITOK, taskqueue_thread_enqueue, &s->tq);
	if (s->tq == NULL)
		return -1;
	return taskqueue_start_threads(&s->tq, 1, PWAIT, "bsxe-st-g2h") ? -1 : 0;
}
static void g2h_queue_reply(struct g2h_state *s) { (void)taskqueue_enqueue(s->tq, &s->reply); }
static void g2h_queue_block(struct g2h_state *s) { (void)taskqueue_enqueue(s->tq, &s->block); }
/* linux_flush_work (K linux_work.c:586-603) without the work state: poll_is_busy, then drain. */
static int g2h_flush(struct g2h_state *s)
{
	int busy = taskqueue_poll_is_busy(s->tq, &s->reply);

	taskqueue_drain(s->tq, &s->reply);
	return busy;
}
static void g2h_lock(struct g2h_state *s) { mtx_lock(&s->held); }
static void g2h_unlock(struct g2h_state *s) { mtx_unlock(&s->held); }
static void g2h_stop(struct g2h_state *s)
{
	if (s->tq != NULL)
		taskqueue_free(s->tq);
	mtx_destroy(&s->held);
}
#else
static void g2h_reply_work(struct work_struct *w) { g2h_reply_body(container_of(w, struct g2h_state, reply)); }
static void g2h_block_work(struct work_struct *w) { g2h_block_body(container_of(w, struct g2h_state, block)); }
static int g2h_start(struct g2h_state *s)
{
	mutex_init(&s->held);
	INIT_WORK(&s->reply, g2h_reply_work);
	INIT_WORK(&s->block, g2h_block_work);
	s->wq_g2h = alloc_ordered_workqueue("bsxe-st-g2h", 0);	/* xe_guc_ct_init: "xe-g2h-wq" */
	return s->wq_g2h != NULL ? 0 : -1;
}
static void g2h_queue_reply(struct g2h_state *s) { (void)queue_work(s->wq_g2h, &s->reply); }
static void g2h_queue_block(struct g2h_state *s) { (void)queue_work(s->wq_g2h, &s->block); }
static int g2h_flush(struct g2h_state *s) { return flush_work(&s->reply); }
static void g2h_lock(struct g2h_state *s) { mutex_lock(&s->held); }
static void g2h_unlock(struct g2h_state *s) { mutex_unlock(&s->held); }
static void g2h_stop(struct g2h_state *s)
{
	if (s->wq_g2h != NULL)
		destroy_workqueue(s->wq_g2h);
	mutex_destroy(&s->held);
}
#endif

/* One wait as guc_ct_send_recv makes it; returns wait_event_timeout's value, *ms the time it took. */
static long g2h_wait(struct g2h_state *s, unsigned *ms)
{
	unsigned long long t0 = bsxe_port_now_ns();
	long ret = wait_event_timeout(s->wq, G2H_FENCE_DONE(s), msecs_to_jiffies(G2H_TIMEOUT_MS));

	*ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
	return ret;
}

/* queued: lets the blocker go G2H_BLOCK_MS after the waiter's timeout, while the waiter is in the flush. */
static void g2h_release(void *arg)
{
	struct g2h_state *s = arg;

	bsxe_port_sleep_ms(G2H_BLOCK_MS);
	bsxe_st_store(&s->block_release, 1);
}

static int g2h_steps(struct bsxe_st_ctx *ctx, struct g2h_state *s)
{
	struct bsxe_port_thread *rel = NULL;
	unsigned ms, flush_ms;
	unsigned long long t0;
	long ret;
	int busy, replies;

	/* before: the reply ran first */
	G2H_SET_DONE(s, 0);
	g2h_queue_reply(s);
	if (bsxe_st_poll_until(&s->replies, 1, G2H_DONE_MS) != 0)
		return -8;
	ret = g2h_wait(s, &ms);
	bsxe_st_note_int(ctx, "before-ms", ms);
	if (ret <= 0 || ms >= G2H_PROMPT_MS)
		return -2;

	/* mid: the reply 30 ms into the wait, the waiter holding an unrelated mutex */
	G2H_SET_DONE(s, 0);
	s->reply_delay_ms = G2H_MID_MS;
	g2h_lock(s);
	g2h_queue_reply(s);
	ret = g2h_wait(s, &ms);
	g2h_unlock(s);
	s->reply_delay_ms = 0;
	bsxe_st_note_int(ctx, "mid-ms", ms);
	bsxe_st_note_int(ctx, "mid-ret", ret);
	if (bsxe_st_poll_until(&s->replies, 2, G2H_DONE_MS) != 0)
		return -8;
	if (ret <= 0 || ms >= G2H_PROMPT_MS)
		return -3;

	/* never: no reply; then the flush of the idle work */
	G2H_SET_DONE(s, 0);
	g2h_lock(s);
	ret = g2h_wait(s, &ms);
	g2h_unlock(s);
	bsxe_st_note_int(ctx, "never-ms", ms);
	if (ret != 0 || ms + 20 < G2H_TIMEOUT_MS)
		return -4;
	t0 = bsxe_port_now_ns();
	busy = g2h_flush(s);
	flush_ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
	bsxe_st_note_int(ctx, "idle-flush-ms", flush_ms);
	bsxe_st_note_int(ctx, "idle-flush-busy", busy);
	if (busy || flush_ms >= G2H_PROMPT_MS || G2H_FENCE_DONE(s))
		return -5;

	/* queued: the reply waits behind a blocker; the waiter times out, then flushes and finds the reply */
	G2H_SET_DONE(s, 0);
	bsxe_st_store(&s->block_release, 0);
	g2h_queue_block(s);
	if (bsxe_st_poll_until(&s->block_started, 1, G2H_DONE_MS) != 0)
		return -8;
	g2h_queue_reply(s);
	ret = g2h_wait(s, &ms);
	bsxe_st_note_int(ctx, "queued-ms", ms);
	if (ret != 0) {
		bsxe_st_store(&s->block_release, 1);
		return -6;
	}
	replies = bsxe_st_load(&s->replies);
	/* without the helper the blocker ends by its own deadline (G2H_DONE_MS); the flush still has to wait */
	if (bsxe_port_thread_start(&rel, g2h_release, s, "bsxe-st-g2hrel") != 0)
		rel = NULL;
	t0 = bsxe_port_now_ns();
	busy = g2h_flush(s);
	flush_ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
	if (rel != NULL)
		(void)bsxe_port_thread_join(rel, G2H_DONE_MS);
	bsxe_st_note_int(ctx, "queued-flush-ms", flush_ms);
	bsxe_st_note_int(ctx, "queued-flush-busy", busy);
	bsxe_st_note_int(ctx, "queued-done-after-flush", G2H_FENCE_DONE(s));
	if (!G2H_FENCE_DONE(s) || bsxe_st_load(&s->replies) != replies + 1)
		return -7;
	return BSXE_ST_PASS;
}

int bsxe_st_g2h_fence_wait(struct bsxe_st_ctx *ctx)
{
	struct g2h_state *s = bsxe_port_zalloc(sizeof(*s));
	int rc;

	if (s == NULL)
		return -1;
	init_waitqueue_head(&s->wq);
	rc = g2h_start(s) ? -1 : g2h_steps(ctx, s);
	bsxe_st_store(&s->block_release, 1);
	if (bsxe_st_load(&s->block_started) && bsxe_st_poll_until(&s->block_done, 1, G2H_DONE_MS) != 0)
		return rc ? rc : -8;	/* a work item still runs: s stays allocated */
	g2h_stop(s);
	spin_lock_destroy(&s->wq.lock);
	bsxe_port_free(s);
	return rc;
}
