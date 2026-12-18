/* SPDX-License-Identifier: MIT */
/*
 * taskqueue(9) class (BigSurf E-NMX-TQBUSY in the vendored bsdcompat/src/nmx_task.c).
 *
 * The defect: NullMoth's taskqueue kept one tq_running pointer for all threads of a queue. On a queue with two or
 * more threads the second task to start overwrote it and the first to finish cleared it, so taskqueue_cancel()
 * reported a running task as idle and taskqueue_drain() returned while the task still ran. LinuxKPI's
 * cancel_work_sync() and flush_work() (linux_work.c: taskqueue_cancel, then taskqueue_drain when busy; and
 * taskqueue_poll_is_busy, then taskqueue_drain) returned early with them, on system_wq (mp_ncpus + 1 threads)
 * and every other multi-thread workqueue. The fork edit tracks every running task, one node per thread.
 *
 * taskq-drain-busy (host and device): on a private two-thread queue, task A runs until it is released and task B
 * starts after A and finishes while A still runs. Then taskqueue_poll_is_busy(A) must be 1, taskqueue_cancel(A)
 * must be EBUSY, and taskqueue_drain(A) must return only after A ended (a helper releases A after 50 ms).
 * The LinuxKPI form of the same contract on system_wq is the device-only case taskq-cancel-busy
 * (bsxe_st_async.c).
 *
 * Failure codes: -1 allocation or queue start, -2 A did not start, -3 B did not finish while A ran (no second
 * thread took it), -4 taskqueue_poll_is_busy(A) returned 0, -5 taskqueue_cancel(A) was not EBUSY,
 * -6 taskqueue_drain(A) returned before A ended, -7 A did not end after its release.
 */
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/malloc.h>
#include <sys/priority.h>
#include <sys/taskqueue.h>

#include "bsxe_st_case.h"

#define TQ_START_MS 1000               /* A starting, B finishing: both are immediate on an idle queue */
#define TQ_RELEASE_MS 50               /* the helper releases A this long after the drain began */
#define TQ_A_MAX_MS 3000               /* A ends by itself after this, released or not, so the queue can be freed */

struct tq_state {
	struct taskqueue *q;
	struct task a, b;
	volatile int a_started;
	volatile int a_release;
	volatile int a_done;
	volatile int b_done;
};

static void tq_a_fn(void *ctx, int pending)
{
	struct tq_state *s = ctx;

	(void)pending;
	bsxe_st_store(&s->a_started, 1);
	(void)bsxe_st_poll_until(&s->a_release, 1, TQ_A_MAX_MS);
	bsxe_st_store(&s->a_done, 1);
}

static void tq_b_fn(void *ctx, int pending)
{
	struct tq_state *s = ctx;

	(void)pending;
	bsxe_st_store(&s->b_done, 1);
}

static void tq_releaser(void *arg)
{
	struct tq_state *s = arg;

	bsxe_port_sleep_ms(TQ_RELEASE_MS);
	bsxe_st_store(&s->a_release, 1);
}

int bsxe_st_taskq_drain_busy(struct bsxe_st_ctx *ctx)
{
	struct tq_state *s = bsxe_port_zalloc(sizeof(*s));
	struct bsxe_port_thread *rel = NULL;
	unsigned long long t0;
	int busy, cancel, done_at_drain, rc;

	if (s == NULL)
		return -1;
	s->q = taskqueue_create("bsxe-st-tq", M_WAITOK, taskqueue_thread_enqueue, &s->q);
	if (s->q == NULL) {
		bsxe_port_free(s);
		return -1;
	}
	if (taskqueue_start_threads(&s->q, 2, PWAIT, "bsxe-st-tq") != 0) {
		rc = -1;
		goto out;
	}
	TASK_INIT(&s->a, 0, tq_a_fn, s);
	TASK_INIT(&s->b, 0, tq_b_fn, s);
	(void)taskqueue_enqueue(s->q, &s->a);
	if (bsxe_st_poll_until(&s->a_started, 1, TQ_START_MS) != 0) {
		rc = -2;
		goto out;
	}
	(void)taskqueue_enqueue(s->q, &s->b);
	if (bsxe_st_poll_until(&s->b_done, 1, TQ_START_MS) != 0) {
		rc = -3;
		goto out;
	}
	/* A runs on one thread until released; B started after it on the other one and has finished */
	busy = taskqueue_poll_is_busy(s->q, &s->a);
	cancel = taskqueue_cancel(s->q, &s->a, NULL);
	bsxe_st_note_int(ctx, "busy", busy);
	bsxe_st_note_int(ctx, "cancel", cancel);
	if (bsxe_port_thread_start(&rel, tq_releaser, s, "bsxe-st-tqrel") != 0)
		rel = NULL;            /* no helper: A ends by itself after TQ_A_MAX_MS, the drain still has to wait */
	t0 = bsxe_port_now_ns();
	taskqueue_drain(s->q, &s->a);
	done_at_drain = bsxe_st_load(&s->a_done);
	bsxe_st_note_int(ctx, "drain-ms", bsxe_st_ms_between(t0, bsxe_port_now_ns()));
	bsxe_st_note_int(ctx, "a-done-at-drain", done_at_drain);
	if (busy != 1)
		rc = -4;
	else if (cancel != EBUSY)
		rc = -5;
	else if (!done_at_drain)
		rc = -6;
	else
		rc = BSXE_ST_PASS;
out:
	bsxe_st_store(&s->a_release, 1);
	if (bsxe_st_load(&s->a_started) && bsxe_st_poll_until(&s->a_done, 1, TQ_A_MAX_MS) != 0 && rc == BSXE_ST_PASS)
		rc = -7;
	if (rel != NULL && bsxe_port_thread_join(rel, 1000) != 0)
		return rc;             /* s stays with the helper */
	taskqueue_free(s->q);      /* runs nothing more: A and B have finished */
	bsxe_port_free(s);
	return rc;
}
