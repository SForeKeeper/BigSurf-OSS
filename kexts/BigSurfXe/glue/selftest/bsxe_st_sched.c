/* SPDX-License-Identifier: MIT */
/*
 * Lost-wakeup class (BigSurf fork edit E-LKPI-1 on FreeBSD linux_schedule.c).
 *
 * The defect: a waiter that registers with woken_wake_function, sets TASK_UNINTERRUPTIBLE, finds its
 * condition false and then calls schedule_timeout() sleeps through a wake_up() that lands between the
 * condition check and the sleep. Unfixed woken_wake_function only sets WQ_FLAG_WOKEN and signals a sleep
 * queue nobody sleeps on yet; schedule_timeout() skips the sleep only on TASK_WAKING, so the waiter sleeps
 * until its timeout. E-LKPI-1 sets TASK_WAKING as wake_up_task() does.
 *
 * Every "window" case forces that interleaving: the waiter publishes phase 1 after its condition check and
 * spins (no LinuxKPI sleep, task->state untouched) until the waker has set the condition and called
 * wake_up() (phase 2); only then does it sleep. A prompt return passes; sleeping out the timeout is the lost
 * wakeup. The autoremove and wait_woken windows are the paths that were always right (controls); the woken
 * window is the one E-LKPI-1 fixes.
 *
 * Failure codes: -1 slept until the timeout (wakeup lost), -2 waiter's window wait timed out,
 * -3 waiter never reached its window, -4 waiter did not finish, -5 thread start failed, -6 allocation,
 * -7 schedule_timeout returned early without a wakeup / wrong remainder.
 */
#include <linux/sched.h>
#include <linux/wait.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>

#include "bsxe_st_case.h"

#define LW_TIMEOUT_MS 300              /* the waiter's schedule_timeout */
#define LW_PROMPT_MS 150               /* a return before this counts as woken */
#define LW_ASLEEP_DELAY_MS 30          /* sched-wake-asleep: the waker lets the waiter fall asleep first */

enum lw_variant { LW_WOKEN, LW_AUTOREMOVE, LW_WAIT_WOKEN, LW_ASLEEP };

struct lw_state {
	wait_queue_head_t wqh;
	volatile int cond;
	volatile int phase;            /* 0 start, 1 past the condition check, 2 wake_up done, 3 waiter finished */
	int variant;
	int err;
	long ret;
	unsigned long long slept_ns;
};

static void lw_sleep(struct lw_state *s, wait_queue_t *wait, long timeout)
{
	unsigned long long t0;

	bsxe_st_store(&s->phase, 1);
	if (s->variant != LW_ASLEEP && bsxe_st_spin_until(&s->phase, 2, 1000) != 0)
		s->err = -2;
	t0 = bsxe_port_now_ns();
	if (s->variant == LW_WAIT_WOKEN)
		s->ret = wait_woken(wait, TASK_UNINTERRUPTIBLE, timeout);
	else
		s->ret = schedule_timeout(timeout);
	s->slept_ns = bsxe_port_now_ns() - t0;
}

static void lw_waiter(void *arg)
{
	struct lw_state *s = arg;
	long timeout = (long)msecs_to_jiffies(LW_TIMEOUT_MS);

	if (s->variant == LW_AUTOREMOVE) {
		DEFINE_WAIT(wait);

		prepare_to_wait(&s->wqh, &wait, TASK_UNINTERRUPTIBLE);
		if (!bsxe_st_load(&s->cond))
			lw_sleep(s, &wait, timeout);
		finish_wait(&s->wqh, &wait);
	} else {
		DEFINE_WAIT_FUNC(wait, woken_wake_function);

		add_wait_queue(&s->wqh, &wait);
		/* wait_woken() sets the task state itself; the schedule_timeout() users set it before the check */
		if (s->variant != LW_WAIT_WOKEN)
			set_current_state(TASK_UNINTERRUPTIBLE);
		if (!bsxe_st_load(&s->cond))
			lw_sleep(s, &wait, timeout);
		__set_current_state(TASK_RUNNING);
		remove_wait_queue(&s->wqh, &wait);
	}
	bsxe_st_store(&s->phase, 3);
}

static int lw_run(struct bsxe_st_ctx *ctx, int variant)
{
	struct lw_state *s = bsxe_port_zalloc(sizeof(*s));
	struct bsxe_port_thread *t;
	unsigned slept_ms;
	int rc;

	if (s == NULL)
		return -6;
	init_waitqueue_head(&s->wqh);
	s->variant = variant;
	if (bsxe_port_thread_start(&t, lw_waiter, s, "bsxe-st-lw") != 0) {
		spin_lock_destroy(&s->wqh.lock);
		bsxe_port_free(s);
		return -5;
	}
	if (bsxe_st_spin_until(&s->phase, 1, 1000) != 0) {
		bsxe_st_note_str(ctx, "stuck", "before-window");
		/* the waiter may still run: it owns s from here on (leaked) */
		(void)bsxe_port_thread_join(t, LW_TIMEOUT_MS + 1000);
		return -3;
	}
	if (variant == LW_ASLEEP)
		bsxe_port_sleep_ms(LW_ASLEEP_DELAY_MS);
	bsxe_st_store(&s->cond, 1);
	wake_up(&s->wqh);
	bsxe_st_store(&s->phase, 2);
	if (bsxe_port_thread_join(t, LW_TIMEOUT_MS + 1000) != 0) {
		bsxe_st_note_str(ctx, "stuck", "in-sleep");
		return -4;
	}
	slept_ms = bsxe_st_ms_between(0, s->slept_ns);
	bsxe_st_note_int(ctx, "slept-ms", slept_ms);
	bsxe_st_note_int(ctx, "timeout-ms", LW_TIMEOUT_MS);
	bsxe_st_note_int(ctx, "ret", s->ret);
	if (s->err != 0)
		rc = s->err;
	else if (slept_ms >= LW_PROMPT_MS)
		rc = -1;
	else
		rc = BSXE_ST_PASS;
	if (rc == -1)
		bsxe_st_note_str(ctx, "verdict", "wakeup-lost");
	spin_lock_destroy(&s->wqh.lock);
	bsxe_port_free(s);
	return rc;
}

/* schedule_timeout() with nobody waking: sleeps about the timeout and returns 0 remaining. */
int bsxe_st_sched_timeout(struct bsxe_st_ctx *ctx)
{
	unsigned long long t0;
	unsigned ms;
	long ret;

	set_current_state(TASK_UNINTERRUPTIBLE);
	t0 = bsxe_port_now_ns();
	ret = schedule_timeout((long)msecs_to_jiffies(50));
	ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
	bsxe_st_note_int(ctx, "slept-ms", ms);
	bsxe_st_note_int(ctx, "ret", ret);
	if (ret != 0 || ms < 40 || ms > 1000)
		return -7;
	return BSXE_ST_PASS;
}

/* woken_wake_function waking a waiter that is already asleep in schedule_timeout(). */
int bsxe_st_sched_wake_asleep(struct bsxe_st_ctx *ctx)
{
	return lw_run(ctx, LW_ASLEEP);
}

/* DEFINE_WAIT/prepare_to_wait: wake_up() in the window goes through wake_up_task(), which sets TASK_WAKING. */
int bsxe_st_sched_window_autoremove(struct bsxe_st_ctx *ctx)
{
	return lw_run(ctx, LW_AUTOREMOVE);
}

/* woken_wake_function + wait_woken(): the wakeup is kept in WQ_FLAG_WOKEN. */
int bsxe_st_sched_window_wait_woken(struct bsxe_st_ctx *ctx)
{
	return lw_run(ctx, LW_WAIT_WOKEN);
}

/* woken_wake_function + schedule_timeout(): lost without E-LKPI-1. */
int bsxe_st_sched_window_woken(struct bsxe_st_ctx *ctx)
{
	return lw_run(ctx, LW_WOKEN);
}
