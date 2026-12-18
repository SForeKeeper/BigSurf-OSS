/* SPDX-License-Identifier: MIT */
/*
 * Asynchronous primitives (device only: LinuxKPI linux_work.c, linux_compat.c and drm-kmod dma-fence.c run on
 * NullMoth's taskqueue/callout/thread_call layer, which needs XNU).
 *
 * clock-jiffies: jiffies and ktime advance together across a 20 ms msleep (-1 ktime, -2 jiffies).
 * workqueue: queue_work runs once, flush_work waits, a re-queue after it ran runs again, system_wq works
 *   (-1 alloc_workqueue, -2 queue_work refused, -3/-4/-5 run counts after flush).
 * delayed-work: a 30 ms delayed work runs not before ~25 ms and within 1 s; cancel_delayed_work_sync on a
 *   pending work returns true and the work never runs (-1 refused, -2 did not run, -3 ran early, -4 cancel
 *   returned false, -5 ran after cancel).
 * taskq-cancel-busy: on system_wq (a multi-thread queue), work A sleeps 50 ms and work B, queued after A started,
 *   finishes while A sleeps; cancel_work_sync(A) and, in a second round, flush_work(A) must not return before A
 *   ended (E-NMX-TQBUSY; the taskqueue form is taskq-drain-busy in bsxe_st_taskq.c). Skipped (why=b-after-a)
 *   when B did not finish while A ran, since the case then tests nothing. -1 A did not start, -2 B did not run,
 *   -3 cancel_work_sync returned while A ran, -4 flush_work returned while A ran, -5 allocation, -6 A did not
 *   end (its state is leaked).
 * completion: complete() from another thread ends wait_for_completion_timeout early; an uncompleted wait times
 *   out with 0 after about the timeout; complete_all() satisfies try_wait/completion_done/waits
 *   (-1 not woken, -2 timeout returned nonzero, -3 timed out early, -4/-5/-6 complete_all semantics,
 *   -7 thread start).
 * timer: mod_timer fires once not before ~15 ms; timer_delete_sync on a pending timer returns 1 and it never
 *   fires (-1 did not fire, -2 fired early, -3 delete returned 0, -4 fired after delete).
 * dma-fence: callback and wait on signal from another thread, double signal is -EINVAL, a late callback is
 *   -ENOENT, an unsignaled wait times out with 0 (-1 signaled at init, -2 add_callback, -3 wait, -4 callback
 *   did not run, -5 double signal, -6 late callback, -7 timeout returned nonzero, -8 timed out early,
 *   -9 allocation, -10 thread start).
 * printk-pe (informational): LinuxKPI's printf has no %pe/%pV (NullMoth-Xe 0030); xe messages then show the
 *   pointer value. -1 %pe not expanded, -2 %pV not expanded.
 */
#include <linux/kernel.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/completion.h>
#include <linux/timer.h>
#include <linux/dma-fence.h>
#include <linux/spinlock.h>

#include "bsxe_st_case.h"

int bsxe_st_clock(struct bsxe_st_ctx *ctx)
{
	unsigned long j0 = jiffies;
	u64 t0 = (u64)ktime_get_ns();
	unsigned long dj;
	u64 dt;

	msleep(20);
	dj = jiffies - j0;
	dt = ((u64)ktime_get_ns() - t0) / 1000000ULL;
	bsxe_st_note_int(ctx, "ktime-ms", (long long)dt);
	bsxe_st_note_int(ctx, "jiffies-ms", (long long)jiffies_to_msecs(dj));
	bsxe_st_note_int(ctx, "hz", HZ);
	if (dt < 19 || dt > 1000)
		return -1;
	if (jiffies_to_msecs(dj) < 15 || jiffies_to_msecs(dj) > dt + 10)
		return -2;
	return BSXE_ST_PASS;
}

struct wq_state {
	struct work_struct w;
	volatile int ran;
};

static void wq_fn(struct work_struct *w)
{
	struct wq_state *s = container_of(w, struct wq_state, w);

	bsxe_st_inc(&s->ran);
}

int bsxe_st_workqueue(struct bsxe_st_ctx *ctx)
{
	struct wq_state *s = bsxe_port_zalloc(sizeof(*s));
	struct workqueue_struct *wq;
	int rc = BSXE_ST_PASS;

	if (s == NULL)
		return -1;
	wq = alloc_workqueue("bsxe-st", 0, 1);
	if (wq == NULL) {
		bsxe_port_free(s);
		return -1;
	}
	INIT_WORK(&s->w, wq_fn);
	if (!queue_work(wq, &s->w)) {
		rc = -2;
		goto out;
	}
	flush_work(&s->w);
	if (bsxe_st_load(&s->ran) != 1) {
		rc = -3;
		goto out;
	}
	(void)queue_work(wq, &s->w);
	flush_workqueue(wq);
	if (bsxe_st_load(&s->ran) != 2) {
		rc = -4;
		goto out;
	}
	(void)schedule_work(&s->w);
	flush_work(&s->w);
	if (bsxe_st_load(&s->ran) != 3)
		rc = -5;
out:
	bsxe_st_note_int(ctx, "ran", bsxe_st_load(&s->ran));
	destroy_workqueue(wq);
	bsxe_port_free(s);
	return rc;
}

struct dw_state {
	struct delayed_work dw;
	volatile int ran;
	u64 t_run;
};

static void dw_fn(struct work_struct *w)
{
	struct dw_state *s = container_of(to_delayed_work(w), struct dw_state, dw);

	s->t_run = (u64)ktime_get_ns();
	bsxe_st_store(&s->ran, 1);
}

int bsxe_st_delayed_work(struct bsxe_st_ctx *ctx)
{
	struct dw_state *a = bsxe_port_zalloc(sizeof(*a)), *b = bsxe_port_zalloc(sizeof(*b));
	u64 t0;
	int rc = BSXE_ST_PASS;

	if (a == NULL || b == NULL) {
		bsxe_port_free(a);
		bsxe_port_free(b);
		return -1;
	}
	INIT_DELAYED_WORK(&a->dw, dw_fn);
	INIT_DELAYED_WORK(&b->dw, dw_fn);
	t0 = (u64)ktime_get_ns();
	if (!queue_delayed_work(system_wq, &a->dw, msecs_to_jiffies(30))) {
		rc = -1;
		goto out;
	}
	if (bsxe_st_poll_until(&a->ran, 1, 1000) != 0) {
		(void)cancel_delayed_work_sync(&a->dw);
		rc = -2;
		goto out;
	}
	bsxe_st_note_int(ctx, "ran-ms", (long long)((a->t_run - t0) / 1000000ULL));
	if (a->t_run - t0 < 25000000ULL) {
		rc = -3;
		goto out;
	}
	(void)queue_delayed_work(system_wq, &b->dw, msecs_to_jiffies(200));
	if (!cancel_delayed_work_sync(&b->dw)) {
		rc = -4;
		goto out;
	}
	msleep(250);
	if (bsxe_st_load(&b->ran) != 0)
		rc = -5;
out:
	(void)cancel_delayed_work_sync(&a->dw);
	(void)cancel_delayed_work_sync(&b->dw);
	bsxe_port_free(a);
	bsxe_port_free(b);
	return rc;
}

struct cb_state {
	struct work_struct a, b;
	volatile int a_started;
	volatile int a_done;
	volatile int b_done;
};

static void cb_a_fn(struct work_struct *w)
{
	struct cb_state *s = container_of(w, struct cb_state, a);

	bsxe_st_store(&s->a_started, 1);
	msleep(50);
	bsxe_st_store(&s->a_done, 1);
}

static void cb_b_fn(struct work_struct *w)
{
	struct cb_state *s = container_of(w, struct cb_state, b);

	bsxe_st_store(&s->b_done, 1);
}

/* Queues A, then B once A runs; 0 when B finished while A still ran, BSXE_ST_SKIP when A ended first, or -1/-2. */
static int cb_overlap(struct cb_state *s)
{
	bsxe_st_store(&s->a_started, 0);
	bsxe_st_store(&s->a_done, 0);
	bsxe_st_store(&s->b_done, 0);
	(void)queue_work(system_wq, &s->a);
	if (bsxe_st_poll_until(&s->a_started, 1, 1000) != 0)
		return -1;
	(void)queue_work(system_wq, &s->b);
	if (bsxe_st_poll_until(&s->b_done, 1, 1000) != 0)
		return -2;
	return bsxe_st_load(&s->a_done) ? BSXE_ST_SKIP : 0;
}

int bsxe_st_taskq_cancel_busy(struct bsxe_st_ctx *ctx)
{
	struct cb_state *s = bsxe_port_zalloc(sizeof(*s));
	int rc;

	if (s == NULL)
		return -5;
	INIT_WORK(&s->a, cb_a_fn);
	INIT_WORK(&s->b, cb_b_fn);
	rc = cb_overlap(s);
	if (rc == 0) {
		(void)cancel_work_sync(&s->a);
		bsxe_st_note_int(ctx, "a-done-at-cancel", bsxe_st_load(&s->a_done));
		rc = bsxe_st_load(&s->a_done) ? 0 : -3;
	}
	if (rc == 0)
		rc = cb_overlap(s);    /* A has ended (checked above): the second round starts from idle */
	if (rc == 0) {
		flush_work(&s->a);
		bsxe_st_note_int(ctx, "a-done-at-flush", bsxe_st_load(&s->a_done));
		rc = bsxe_st_load(&s->a_done) ? BSXE_ST_PASS : -4;
	}
	if (rc == BSXE_ST_SKIP)
		bsxe_st_note_str(ctx, "why", "b-after-a");
	/* an early return above leaves A running: it must end before its state is freed */
	if (bsxe_st_load(&s->a_started) && bsxe_st_poll_until(&s->a_done, 1, 1000) != 0)
		return rc < 0 ? rc : -6;
	(void)cancel_work_sync(&s->a);
	(void)cancel_work_sync(&s->b);
	bsxe_port_free(s);
	return rc;
}

struct cp_state {
	struct completion c;
};

static void cp_completer(void *arg)
{
	struct cp_state *s = arg;

	bsxe_port_sleep_ms(20);
	complete(&s->c);
}

int bsxe_st_completion(struct bsxe_st_ctx *ctx)
{
	struct cp_state *s = bsxe_port_zalloc(sizeof(*s));
	struct bsxe_port_thread *t;
	unsigned long long t0;
	unsigned long r;
	unsigned ms;

	if (s == NULL)
		return -7;
	init_completion(&s->c);
	if (bsxe_port_thread_start(&t, cp_completer, s, "bsxe-st-cp") != 0) {
		bsxe_port_free(s);
		return -7;
	}
	t0 = bsxe_port_now_ns();
	r = wait_for_completion_timeout(&s->c, msecs_to_jiffies(1000));
	ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
	bsxe_st_note_int(ctx, "woken-ms", ms);
	if (bsxe_port_thread_join(t, 1000) != 0)
		return -1;             /* s stays with the thread */
	if (r == 0) {
		bsxe_port_free(s);
		return -1;
	}
	reinit_completion(&s->c);
	t0 = bsxe_port_now_ns();
	r = wait_for_completion_timeout(&s->c, msecs_to_jiffies(30));
	ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
	bsxe_st_note_int(ctx, "timeout-ms", ms);
	if (r != 0) {
		bsxe_port_free(s);
		return -2;
	}
	if (ms < 25) {
		bsxe_port_free(s);
		return -3;
	}
	complete_all(&s->c);
	if (!try_wait_for_completion(&s->c)) {
		bsxe_port_free(s);
		return -4;
	}
	if (!completion_done(&s->c)) {
		bsxe_port_free(s);
		return -5;
	}
	if (wait_for_completion_timeout(&s->c, msecs_to_jiffies(100)) == 0) {
		bsxe_port_free(s);
		return -6;
	}
	bsxe_port_free(s);
	return BSXE_ST_PASS;
}

struct tm_state {
	struct timer_list t;
	volatile int fired;
	u64 t_fire;
};

static void tm_fn(struct timer_list *t)
{
	struct tm_state *s = from_timer(s, t, t);

	s->t_fire = (u64)ktime_get_ns();
	bsxe_st_inc(&s->fired);
}

int bsxe_st_timer(struct bsxe_st_ctx *ctx)
{
	struct tm_state *s = bsxe_port_zalloc(sizeof(*s));
	u64 t0;
	int rc = BSXE_ST_PASS;

	if (s == NULL)
		return -1;
	timer_setup(&s->t, tm_fn, 0);
	t0 = (u64)ktime_get_ns();
	mod_timer(&s->t, jiffies + msecs_to_jiffies(20));
	if (bsxe_st_poll_until(&s->fired, 1, 1000) != 0) {
		rc = -1;
		goto out;
	}
	bsxe_st_note_int(ctx, "fired-ms", (long long)((s->t_fire - t0) / 1000000ULL));
	if (s->t_fire - t0 < 15000000ULL) {
		rc = -2;
		goto out;
	}
	(void)timer_delete_sync(&s->t);
	bsxe_st_store(&s->fired, 0);
	mod_timer(&s->t, jiffies + msecs_to_jiffies(100));
	if (timer_delete_sync(&s->t) != 1) {
		rc = -3;
		goto out;
	}
	msleep(150);
	if (bsxe_st_load(&s->fired) != 0)
		rc = -4;
out:
	(void)timer_delete_sync(&s->t);
	bsxe_port_free(s);
	return rc;
}

static const char *df_name(struct dma_fence *f)
{
	(void)f;
	return "bsxe-st";
}

static const struct dma_fence_ops df_ops = {
	.get_driver_name = df_name,
	.get_timeline_name = df_name,
};

struct df_state {
	spinlock_t lock;
	struct dma_fence *f;
	struct dma_fence_cb cb, late;
	volatile int cb_ran;
};

static void df_cb(struct dma_fence *f, struct dma_fence_cb *cb)
{
	struct df_state *s = container_of(cb, struct df_state, cb);

	(void)f;
	bsxe_st_store(&s->cb_ran, 1);
}

static void df_late_cb(struct dma_fence *f, struct dma_fence_cb *cb)
{
	(void)f;
	(void)cb;
}

static void df_signaller(void *arg)
{
	struct df_state *s = arg;

	bsxe_port_sleep_ms(20);
	(void)dma_fence_signal(s->f);
}

int bsxe_st_dma_fence(struct bsxe_st_ctx *ctx)
{
	struct df_state *s = bsxe_port_zalloc(sizeof(*s));
	struct dma_fence *f, *f2;
	struct bsxe_port_thread *t;
	unsigned long long t0;
	u64 context;
	long r;
	int rc = BSXE_ST_PASS;

	if (s == NULL)
		return -9;
	/* fences are kmalloc'ed: the default release frees them with kfree_rcu */
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	f2 = kzalloc(sizeof(*f2), GFP_KERNEL);
	if (f == NULL || f2 == NULL) {
		kfree(f);
		kfree(f2);
		bsxe_port_free(s);
		return -9;
	}
	spin_lock_init(&s->lock);
	context = dma_fence_context_alloc(1);
	dma_fence_init(f, &df_ops, &s->lock, context, 1);
	dma_fence_init(f2, &df_ops, &s->lock, context, 2);
	s->f = f;
	if (dma_fence_is_signaled(f)) {
		rc = -1;
		goto out;
	}
	if (dma_fence_add_callback(f, &s->cb, df_cb) != 0) {
		rc = -2;
		goto out;
	}
	if (bsxe_port_thread_start(&t, df_signaller, s, "bsxe-st-df") != 0) {
		(void)dma_fence_signal(f);
		rc = -10;
		goto out;
	}
	r = dma_fence_wait_timeout(f, false, (long)msecs_to_jiffies(1000));
	if (bsxe_port_thread_join(t, 1000) != 0)
		return -3;             /* everything stays with the thread */
	bsxe_st_note_int(ctx, "wait-ret", r);
	if (r <= 0) {
		rc = -3;
		goto out;
	}
	if (!bsxe_st_load(&s->cb_ran)) {
		rc = -4;
		goto out;
	}
	if (dma_fence_signal(f) != -EINVAL) {
		rc = -5;
		goto out;
	}
	if (dma_fence_add_callback(f, &s->late, df_late_cb) != -ENOENT) {
		rc = -6;
		goto out;
	}
	t0 = bsxe_port_now_ns();
	r = dma_fence_wait_timeout(f2, false, (long)msecs_to_jiffies(30));
	bsxe_st_note_int(ctx, "timeout-ms", bsxe_st_ms_between(t0, bsxe_port_now_ns()));
	if (r != 0)
		rc = -7;
	else if (bsxe_st_ms_between(t0, bsxe_port_now_ns()) < 25)
		rc = -8;
out:
	if (!dma_fence_is_signaled(f))
		(void)dma_fence_signal(f);
	if (!dma_fence_is_signaled(f2))
		(void)dma_fence_signal(f2);
	dma_fence_put(f);
	dma_fence_put(f2);
	bsxe_port_free(s);
	return rc;
}

static int pv_format(char *buf, size_t n, const char *fmt, ...)
{
	struct va_format vaf;
	va_list ap;
	int r;

	va_start(ap, fmt);
	vaf.fmt = fmt;
	vaf.va = &ap;
	r = snprintf(buf, n, "<%pV>", &vaf);
	va_end(ap);
	return r;
}

int bsxe_st_printk_pe(struct bsxe_st_ctx *ctx)
{
	char buf[64];

	(void)snprintf(buf, sizeof(buf), "%pe", ERR_PTR(-ETIMEDOUT));
	bsxe_st_note_str(ctx, "pe", buf);
	if (strcmp(buf, "-ETIMEDOUT") != 0)
		return -1;
	(void)pv_format(buf, sizeof(buf), "x=%d", 7);
	bsxe_st_note_str(ctx, "pv", buf);
	if (strcmp(buf, "<x=7>") != 0)
		return -2;
	return BSXE_ST_PASS;
}
