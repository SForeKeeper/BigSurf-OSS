/*
 * #677 (runW, kit 60): a work queued again while it runs must not starve the works queued behind it. xe's TDR is
 * drm_sched's work_tdr on gt->ordered_wq (xe_guc_submit.c guc_exec_queue_init); on a queue whose schedule disable
 * never answers it queues the GT reset worker on the same ordered queue (xe_gt_reset_async) and re-arms itself
 * with delay 0 (xe_sched_tdr_queue_imm -> mod_delayed_work(timeout_wq, &work_tdr, 0), then goto rearm). On Linux
 * the reset runs next and clears the TDR's reason to re-arm. The runner pastes, fork edits applied:
 *   ACTUAL_WQ_HEADER  LinuxKPI workqueue.h from WORK_CPU_UNBOUND to its end (types, macros, prototypes)
 *   ACTUAL_WQ_SOURCE  LinuxKPI linux_work.c from the work states to linux_current_work (every queue, cancel, flush
 *                     and executor function)
 * and links them with the selftest host harness's real NullMoth nmx_task.c (taskqueues on threads). Each work
 * function has an operation budget (BudgetTests.hpp pattern): a run past it stops re-arming and is reported.
 *
 * Cases (one line each, "name k=v ..."):
 *   tdr-reset    the TDR model above on an ordered queue; the reset worker clears read_stopped.
 *   cross        a work queued from another thread while it runs runs exactly once more.
 *   cancel       a self-requeueing work, cancel_delayed_work_sync from another thread: it returns and the work
 *                does not run afterwards. (LinuxKPI has no WORK_OFFQ_CANCELING: a requeue during the cancel can
 *                keep it waiting until the work stops re-arming itself, with or without the edit.)
 *   unordered    a self-requeueing work on a 4-thread queue never runs concurrently with itself.
 */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#include "hostkpi.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#undef printf
int printf(const char *fmt, ...);
int usleep(unsigned int);
int vsnprintf(char *str, size_t size, const char *format, va_list ap);

/* LinuxKPI atomic.h, slab.h, timer.h, spinlock.h and FreeBSD callout(9) names this file uses, on the harness. */
static inline int atomic_cmpxchg(atomic_t *v, int old, int new_)
{
	__atomic_compare_exchange_n(&v->counter, &old, new_, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
	return old;
}
#define atomic_inc(v) ((void)__atomic_add_fetch(&(v)->counter, 1, __ATOMIC_SEQ_CST))
#define atomic_dec(v) ((void)__atomic_sub_fetch(&(v)->counter, 1, __ATOMIC_SEQ_CST))
#define kmalloc(n, flags) hos_calloc(n)
#define spin_lock_name(n) (n)
#define callout_init_mtx(c, m, f) _callout_init_lock((c), &(m)->lock_object, (f))
#define callout_reset(c, t, fn, arg) callout_reset_sbt_on((c), (sbintime_t)(t) * SBT_1MS, 0, (fn), (arg), -1, 0)
#define callout_reset_on(c, t, fn, arg, cpu) callout_reset_sbt_on((c), (sbintime_t)(t) * SBT_1MS, 0, (fn), (arg), (cpu), 0)
#define callout_drain(c) _callout_stop_safe((c), CS_DRAIN)
#ifndef callout_stop
#define callout_stop(c) _callout_stop_safe((c), 0)
#endif
#define RCU_TYPE_REGULAR 0
static void linux_call_rcu(int type, struct rcu_head *h, void (*fn)(struct rcu_head *)) { (void)type; fn(h); }
static void linux_rcu_barrier(int type) { (void)type; }

/* LinuxKPI's task_struct carries the executing work (current->work); the harness's has no such field. */
struct hk_wtask {
	struct work_struct *work;
};
static __thread struct hk_wtask hk_wt;
#undef current
#define current (&hk_wt)
#define task_struct hk_wtask

// ACTUAL_WQ_HEADER

// ACTUAL_WQ_SOURCE

#define BUDGET 1000		/* runs of one work before its function stops re-arming */

static struct workqueue_struct *wq;

static int wait_for(atomic_int *v, int value, int ms)
{
	for (int i = 0; i < ms; i++) {
		if (atomic_load(v) >= value)
			return 0;
		usleep(1000);
	}
	return -1;
}

/* ---- tdr-reset ------------------------------------------------------------------------------------------- */
static struct delayed_work tdr;
static struct work_struct reset;
static atomic_int read_stopped, tdr_runs, reset_runs, resets_queued, tdr_done, over_budget, runs_before_reset;

static void reset_fn(struct work_struct *w)
{
	(void)w;
	atomic_store(&runs_before_reset, atomic_load(&tdr_runs));
	atomic_fetch_add(&reset_runs, 1);
	atomic_store(&read_stopped, 0);	/* xe_guc_submit_start: the reset is over */
}

static void tdr_fn(struct work_struct *w)
{
	int run = atomic_fetch_add(&tdr_runs, 1) + 1;

	(void)w;
	if (run > BUDGET) {
		atomic_store(&over_budget, 1);
		atomic_store(&tdr_done, 1);
		return;
	}
	if (atomic_load(&reset_runs) > 0) {	/* after the reset: the ban path, no re-arm */
		atomic_store(&tdr_done, 1);
		return;
	}
	/* trigger_reset: xe_gt_reset_async queues only when it sets read_stopped (xe_guc_submit_reset_prepare) */
	int expect = 0;
	if (atomic_compare_exchange_strong(&read_stopped, &expect, 1)) {
		atomic_fetch_add(&resets_queued, 1);
		queue_work(wq, &reset);
	}
	/* xe_sched_tdr_queue_imm, goto rearm */
	mod_delayed_work(wq, &tdr, 0);
}

static int case_tdr_reset(void)
{
	wq = alloc_ordered_workqueue("gt-ordered-wq", 0);
	INIT_WORK(&reset, reset_fn);
	INIT_DELAYED_WORK(&tdr, tdr_fn);
	queue_delayed_work(wq, &tdr, 0);
	int rc = wait_for(&tdr_done, 1, 20000);
	flush_workqueue(wq);
	printf("tdr-reset rc=%d tdr-runs=%d reset-runs=%d resets-queued=%d tdr-runs-before-reset=%d over-budget=%d "
	       "tdr-pending=%d\n", rc, atomic_load(&tdr_runs), atomic_load(&reset_runs), atomic_load(&resets_queued),
	       atomic_load(&runs_before_reset), atomic_load(&over_budget), (int)work_pending(&tdr.work));
	return 0;
}

/* ---- cross ----------------------------------------------------------------------------------------------- */
static struct work_struct cross;
static atomic_int cross_runs, cross_in, cross_go;

static void cross_fn(struct work_struct *w)
{
	(void)w;
	if (atomic_fetch_add(&cross_runs, 1) == 0) {
		atomic_store(&cross_in, 1);
		while (!atomic_load(&cross_go))
			usleep(100);
	}
}

static int case_cross(void)
{
	struct workqueue_struct *q = alloc_ordered_workqueue("cross", 0);

	INIT_WORK(&cross, cross_fn);
	queue_work(q, &cross);
	wait_for(&cross_in, 1, 5000);
	bool queued = queue_work(q, &cross);	/* while it runs */
	atomic_store(&cross_go, 1);
	flush_workqueue(q);
	usleep(20000);
	flush_workqueue(q);
	printf("cross queued=%d runs=%d\n", (int)queued, atomic_load(&cross_runs));
	return 0;
}

/* ---- cancel ---------------------------------------------------------------------------------------------- */
static struct delayed_work spin;
static atomic_int spin_runs, spin_after_cancel, spin_cancelled;

static void spin_fn(struct work_struct *w)
{
	(void)w;
	if (atomic_load(&spin_cancelled))
		atomic_fetch_add(&spin_after_cancel, 1);
	usleep(200);	/* so the cancel lands while the work keeps re-arming */
	if (atomic_fetch_add(&spin_runs, 1) + 1 < 20 * BUDGET)
		mod_delayed_work(wq, &spin, 0);
}

static int case_cancel(void)
{
	wq = alloc_ordered_workqueue("cancel", 0);
	INIT_DELAYED_WORK(&spin, spin_fn);
	queue_delayed_work(wq, &spin, 0);
	wait_for(&spin_runs, 10, 5000);
	cancel_delayed_work_sync(&spin);
	atomic_store(&spin_cancelled, 1);
	int at_cancel = atomic_load(&spin_runs);
	usleep(50000);
	flush_workqueue(wq);
	printf("cancel runs-at-cancel=%d runs-after=%d ran-after-cancel=%d pending=%d\n", at_cancel,
	       atomic_load(&spin_runs) - at_cancel, atomic_load(&spin_after_cancel), (int)work_pending(&spin.work));
	return 0;
}

/* ---- unordered ------------------------------------------------------------------------------------------- */
static struct workqueue_struct *uq;
static struct work_struct uw;
static atomic_int u_in, u_max, u_runs;

static void u_fn(struct work_struct *w)
{
	(void)w;
	int in = atomic_fetch_add(&u_in, 1) + 1;
	int m = atomic_load(&u_max);
	while (in > m && !atomic_compare_exchange_weak(&u_max, &m, in))
		;
	usleep(50);
	atomic_fetch_sub(&u_in, 1);
	if (atomic_fetch_add(&u_runs, 1) + 1 < 300)
		queue_work(uq, &uw);
}

static int case_unordered(void)
{
	uq = alloc_workqueue("unordered", 0, 4);
	INIT_WORK(&uw, u_fn);
	queue_work(uq, &uw);
	wait_for(&u_runs, 300, 20000);
	flush_workqueue(uq);
	printf("unordered runs=%d max-concurrent=%d\n", atomic_load(&u_runs), atomic_load(&u_max));
	return 0;
}

int main(void)
{
	hostkpi_start();
	case_tdr_reset();
	case_cross();
	case_cancel();
	case_unordered();
	fflush(stdout);
	return 0;
}
