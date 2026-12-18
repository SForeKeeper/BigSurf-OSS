// SPDX-License-Identifier: MIT
/* Display waits run under the fence lock and schedule an ordered worker. Action senders
 * instead wait in the admitted sysctl thread for GT0 to reach RP0 before dispatch.
 * The I/O mutex serializes both with the timed drop. The spinlock also admits gate
 * changes and fence completions, and covers the final demand check and CT doorbell. */
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "xe_device.h"
#include "xe_guc_pc.h"
#include "xe_pm.h"

#include "bsxe_boost.h"
#include "bsxe_hooks.h"


#define BSXE_BOOST_LOG_EVERY 64	/* the first failure and every 64th are logged */

struct xe_guc_ct;
int bsxe_guc_min_once_locked(struct xe_guc_ct *ct, u32 mhz);

static DEFINE_MUTEX(bsxe_boost_io);
static DEFINE_SPINLOCK(bsxe_boost_lock);

static struct {
	/* under bsxe_boost_lock; on is also read without it by the hooks */
	int on, started, gate_closed, dead;
	u64 t_on, t_keep;
	u32 pending;
	u64 pend_start;
	int boosted;
	u64 boost_start, last_heavy, retry_at;
	int animation_only;
	u32 drop_attempts, gate_epoch;
	u64 hints, last_hint_ns, last_rp0_ns, hint_until;
	u64 boosts, boost_ns, fails;
	u32 t_on_ms;
	/* the worker's (start, stop) and the work's */
	struct workqueue_struct *wq;
	struct delayed_work dw;
	struct xe_device *xe;
	struct xe_guc_pc *pc;
} bsxe_boost;

/* LinuxKPI ktime_get_ns is s64 (monotonic, never negative). */
static u64 bsxe_boost_now(void)
{
	return (u64)ktime_get_ns();
}

static void bsxe_boost_log(int rc, const char *fmt, ...) __printf(2, 3);

static void bsxe_boost_log(int rc, const char *fmt, ...)
{
	char pairs[160];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(pairs, sizeof(pairs), fmt, ap);
	va_end(ap);
	bsxe_log_v1("step", rc, pairs);
}

/* Under the lock. */
static void bsxe_boost_update_on(void)
{
	WRITE_ONCE(bsxe_boost.on, bsxe_boost.started && !bsxe_boost.gate_closed && !bsxe_boost.dead);
}

/* Under the lock: queue the work at deadline (ns, ktime_get_ns clock); an earlier queued run stays. */
static void bsxe_boost_queue(u64 now, u64 deadline)
{
	unsigned long delay = deadline > now ? nsecs_to_jiffies(deadline - now) : 0;

	(void)queue_delayed_work(bsxe_boost.wq, &bsxe_boost.dw, delay ? delay : 1);
}

static enum bsxe_boost_act bsxe_boost_decide_locked(u64 now, u64 *next)
{
	const struct bsxe_boost_in in = {
		.now = now,
		.t_on = bsxe_boost.t_on,
		.t_keep = bsxe_boost.t_keep,
		.pending = bsxe_boost.pending,
		.pend_start = bsxe_boost.pend_start,
		.on = bsxe_boost.on,
		.boosted = bsxe_boost.boosted,
		.animation_only = bsxe_boost.animation_only,
		.hint_until = bsxe_boost.hint_until,
		.last_heavy = bsxe_boost.last_heavy,
		.retry_at = bsxe_boost.retry_at,
	};

	return bsxe_boost_decide(&in, next);
}

/* With runtime PM and bsxe_boost_io held. i915 slpc_force_min_freq leaves the
 * user's minimum intact for reset. A busy CT or resetting GT refuses this attempt. */
static int bsxe_boost_set(int up, u64 deadline, u32 epoch)
{
	struct xe_guc_pc *pc = bsxe_boost.pc;
	struct xe_guc_ct *ct = &xe_device_get_gt(bsxe_boost.xe, 0)->uc.guc.ct;
	int err = -EBUSY;
	u32 mhz;

	if (!mutex_trylock(&pc->freq_lock))
		return err;
	if (!pc->freq_ready || !mutex_trylock(&ct->lock))
		goto out_freq;
	mhz = up ? xe_guc_pc_get_rp0_freq(pc) : pc->user_requested_min;
	if (!mhz)
		mhz = xe_guc_pc_get_rpe_freq(pc);
	spin_lock(&bsxe_boost_lock);
	if (up && (!bsxe_boost.on || (deadline && epoch != bsxe_boost.gate_epoch)))
		err = -EBUSY;
	else if (deadline && bsxe_boost_now() >= deadline)
		err = -ETIMEDOUT;
	else
		err = bsxe_guc_min_once_locked(ct, mhz);
	spin_unlock(&bsxe_boost_lock);
	mutex_unlock(&ct->lock);
out_freq:
	mutex_unlock(&pc->freq_lock);
	return err;
}

static int bsxe_boost_worker_set(int up, int *fallback)
{
	int err;

	*fallback = bsxe_guc_pc_fallback(0) != 0;
	if (*fallback)
		return -ENODEV;
	xe_pm_runtime_get(bsxe_boost.xe);
	err = bsxe_boost_set(up, 0, 0);
	xe_pm_runtime_put(bsxe_boost.xe);
	return err;
}

/* Under the lock: the outcome of a setter call made at now. */
static void bsxe_boost_apply(int up, int err, int fallback, u64 now)
{
	if (fallback) {
		bsxe_boost.dead = 1;
		if (bsxe_boost.boosted)
			bsxe_boost.boost_ns += now - bsxe_boost.boost_start;
		bsxe_boost.boosted = 0;
		bsxe_boost_update_on();
		return;
	}
	if (err) {
		bsxe_boost.retry_at = now + BSXE_BOOST_RETRY_NS;
		bsxe_boost.fails++;
		if (!up && ++bsxe_boost.drop_attempts >= BSXE_BOOST_DROP_ATTEMPTS) {
			/* Keep the outstanding minimum visible. Stop makes the final restore attempt. */
			bsxe_boost.dead = 1;
			bsxe_boost_update_on();
		}
		return;
	}
	bsxe_boost.drop_attempts = 0;
	bsxe_boost.retry_at = 0;
	if (up) {
		bsxe_boost.boosted = 1;
		bsxe_boost.boosts++;
		bsxe_boost.boost_start = now;
		/* Only wait mode associates a raise with a heavy display wait. */
		bsxe_boost.last_heavy = bsxe_boost.animation_only ? 0 : now;
	} else {
		bsxe_boost.boosted = 0;
		bsxe_boost.boost_ns += now - bsxe_boost.boost_start;
	}
}

static void bsxe_boost_report(int up, int err, int fallback, u64 fails)
{
	if (fallback)
		bsxe_boost_log(0, "what=gpu-boost on=0 reason=fallback gt=0");
	else if (err && (fails - 1) % BSXE_BOOST_LOG_EVERY == 0)
		bsxe_boost_log(err, "what=gpu-boost-fail op=%s err=%d fails=%llu", up ? "boost" : "drop", err,
			       (unsigned long long)fails);
}

static void bsxe_boost_service(void)
{
	for (;;) {
		enum bsxe_boost_act act;
		int up, err, fallback;
		u64 next, now, fails;

		spin_lock(&bsxe_boost_lock);
		if (!bsxe_boost.started || bsxe_boost.dead) {
			spin_unlock(&bsxe_boost_lock);
			return;
		}
		now = bsxe_boost_now();
		act = bsxe_boost_decide_locked(now, &next);
		if (act == BSXE_BOOST_WAIT)
			bsxe_boost_queue(now, next);
		spin_unlock(&bsxe_boost_lock);
		if (act != BSXE_BOOST_UP && act != BSXE_BOOST_DOWN)
			return;

		up = act == BSXE_BOOST_UP;
		err = bsxe_boost_worker_set(up, &fallback);
		spin_lock(&bsxe_boost_lock);
		bsxe_boost_apply(up, err, fallback, bsxe_boost_now());
		fails = bsxe_boost.fails;
		spin_unlock(&bsxe_boost_lock);
		bsxe_boost_report(up, err, fallback, fails);
	}
}

static void bsxe_boost_work(struct work_struct *work)
{
	(void)work;
	mutex_lock(&bsxe_boost_io);
	bsxe_boost_service();
	mutex_unlock(&bsxe_boost_io);
}

int bsxe_boost_animation_hint(void)
{
	u64 action, deadline, sampled_ns = 0;
	u32 epoch, rp0;
	int err, raised = 0;

	if (!READ_ONCE(bsxe_boost.on) || !READ_ONCE(bsxe_boost.animation_only))
		return -EOPNOTSUPP;
	action = bsxe_boost_now();
	deadline = action + BSXE_BOOST_RAMP_NS;
	if (!mutex_trylock(&bsxe_boost_io))
		return -EBUSY;
	spin_lock(&bsxe_boost_lock);
	if (!bsxe_boost.on || !bsxe_boost.animation_only) {
		spin_unlock(&bsxe_boost_lock);
		err = -EBUSY;
		goto out;
	}
	epoch = bsxe_boost.gate_epoch;
	spin_unlock(&bsxe_boost_lock);
	if (bsxe_guc_pc_fallback(0)) {
		err = -ENODEV;
		goto out;
	}
	if (!xe_pm_runtime_get_if_active(bsxe_boost.xe)) {
		err = -EBUSY;
		goto out;
	}
	rp0 = xe_guc_pc_get_rp0_freq(bsxe_boost.pc);
	/* A reset between actions can discard an earlier transient minimum. Reissue it
	 * even on renewal and confirm the actual clock before reporting success. */
	err = bsxe_boost_set(1, deadline, epoch);
	spin_lock(&bsxe_boost_lock);
	if (!err && !bsxe_boost.boosted) {
		bsxe_boost_apply(1, 0, 0, bsxe_boost_now());
		raised = 1;
	}
	spin_unlock(&bsxe_boost_lock);
	if (!err) {
		for (;;) {
			/* Like xe wait_for_act_freq_max_limit, poll only the actual-clock register. */
			u32 actual = xe_guc_pc_get_act_freq(bsxe_boost.pc);
			sampled_ns = bsxe_boost_now();
			if (sampled_ns >= deadline) {
				err = -ETIMEDOUT;
				break;
			}
			if (actual >= rp0)
				break;
			usleep_range(20, 40);
		}
	}
	spin_lock(&bsxe_boost_lock);
	if (!err && (!bsxe_boost.on || epoch != bsxe_boost.gate_epoch))
		err = -EBUSY;
	if (!err) {
		bsxe_boost.hints++;
		bsxe_boost.last_rp0_ns = sampled_ns;
		bsxe_boost.drop_attempts = 0;
		bsxe_boost.retry_at = 0;
		bsxe_boost.last_hint_ns = action;
		bsxe_boost.hint_until = action + BSXE_BOOST_HOLD_NS;
	} else {
		bsxe_boost.fails++;
	}
	if (bsxe_boost.boosted && bsxe_boost.started)
		bsxe_boost_queue(bsxe_boost_now(), bsxe_boost.hint_until);
	spin_unlock(&bsxe_boost_lock);
	xe_pm_runtime_put(bsxe_boost.xe);
	/* A timed-out first raise still needs to retire the request that reached CT. */
	if (err && raised)
		bsxe_boost_service();
out:
	mutex_unlock(&bsxe_boost_io);
	return err;
}

u64 bsxe_boost_wait_begin(void)
{
	u64 now;

	if (!READ_ONCE(bsxe_boost.on) || READ_ONCE(bsxe_boost.animation_only))
		return 0;
	now = bsxe_boost_now();
	spin_lock(&bsxe_boost_lock);
	if (!bsxe_boost.on || bsxe_boost.animation_only) {
		spin_unlock(&bsxe_boost_lock);
		return 0;
	}
	if (bsxe_boost.pending++ == 0) {
		bsxe_boost.pend_start = now;
		if (!bsxe_boost.boosted)	/* boosted: the work is queued until the drop */
			bsxe_boost_queue(now, now + bsxe_boost.t_on);
	}
	spin_unlock(&bsxe_boost_lock);
	return now ? now : 1;	/* 0 means "not counted" */
}

void bsxe_boost_wait_done(u64 begin, int signaled)
{
	u64 now;

	if (begin == 0)
		return;
	now = bsxe_boost_now();
	spin_lock(&bsxe_boost_lock);
	if (bsxe_boost.pending > 0)
		bsxe_boost.pending--;
	if (signaled && bsxe_boost.boosted && bsxe_boost_heavy(now - begin, bsxe_boost.t_keep) &&
	    now > bsxe_boost.last_heavy)
		bsxe_boost.last_heavy = now;
	spin_unlock(&bsxe_boost_lock);
}

void bsxe_boost_start(struct xe_device *xe)
{
	struct workqueue_struct *wq;
	struct xe_guc_pc *pc;
	struct xe_gt *gt;
	u32 rp0, rpe;
	int ms, animation_only;

	if (bsxe_gpu_power_level() < 1)	/* level 0: strict no-op (freq_lock not initialised) */
		return;
	if (bsxe_boost.wq != NULL)
		return;
	ms = bsxe_gpu_boost_ms();
	if (ms <= 0) {
		bsxe_boost_log(0, "what=gpu-boost on=0 reason=off");
		return;
	}
	if (xe->info.skip_guc_pc || bsxe_guc_pc_fallback(0) != 0) {
		bsxe_boost_log(0, "what=gpu-boost on=0 reason=fallback gt=0");
		return;
	}
	gt = xe_device_get_gt(xe, 0);
	pc = &gt->uc.guc.pc;
	xe_pm_runtime_get(xe);
	rp0 = xe_guc_pc_get_rp0_freq(pc);
	rpe = xe_guc_pc_get_rpe_freq(pc);
	xe_pm_runtime_put(xe);
	if (rp0 == 0 || rpe == 0 || rpe >= rp0) {
		bsxe_boost_log(-EINVAL, "what=gpu-boost on=0 reason=freq rp0=%u rpe=%u", rp0, rpe);
		return;
	}
	wq = alloc_ordered_workqueue("bsxe-boost", 0);
	if (wq == NULL) {
		bsxe_boost_log(-ENOMEM, "what=gpu-boost on=0 reason=wq");
		return;
	}
	INIT_DELAYED_WORK(&bsxe_boost.dw, bsxe_boost_work);
	animation_only = bsxe_gpu_animation_boost();
	bsxe_boost.xe = xe;
	bsxe_boost.pc = pc;

	spin_lock(&bsxe_boost_lock);
	bsxe_boost.wq = wq;
	bsxe_boost.t_on_ms = (u32)ms;
	bsxe_boost.t_on = (u64)ms * NSEC_PER_MSEC;
	bsxe_boost.t_keep = bsxe_boost.t_on * rpe / rp0;
	bsxe_boost.animation_only = animation_only;
	bsxe_boost.hint_until = 0;
	bsxe_boost.drop_attempts = 0;
	bsxe_boost.retry_at = 0;
	bsxe_boost.dead = 0;
	bsxe_boost.started = 1;
	bsxe_boost_update_on();
	if (bsxe_boost.boosted)
		bsxe_boost_queue(bsxe_boost_now(), 0);
	spin_unlock(&bsxe_boost_lock);
	bsxe_boost_log(0, "what=gpu-boost on=1 t-on-ms=%d t-keep-us=%llu rp0=%u rpe=%u", ms,
		       (unsigned long long)(bsxe_boost.t_keep / NSEC_PER_USEC), rp0, rpe);
}

void bsxe_boost_stop(void)
{
	struct workqueue_struct *wq = bsxe_boost.wq;
	int boosted, err, fallback;
	u64 fails;

	if (wq == NULL)
		return;
	spin_lock(&bsxe_boost_lock);
	bsxe_boost.started = 0;
	bsxe_boost_update_on();
	spin_unlock(&bsxe_boost_lock);
	cancel_delayed_work_sync(&bsxe_boost.dw);
	/* A sysctl already in its clock poll can finish before the final restore. */
	mutex_lock(&bsxe_boost_io);

	spin_lock(&bsxe_boost_lock);
	boosted = bsxe_boost.boosted;
	spin_unlock(&bsxe_boost_lock);
	if (boosted) {
		err = bsxe_boost_worker_set(0, &fallback);
		spin_lock(&bsxe_boost_lock);
		bsxe_boost_apply(0, err, fallback, bsxe_boost_now());
		fails = bsxe_boost.fails;
		spin_unlock(&bsxe_boost_lock);
		bsxe_boost_report(0, err, fallback, fails);
	}
	destroy_workqueue(wq);
	spin_lock(&bsxe_boost_lock);
	bsxe_boost.wq = NULL;
	bsxe_boost.t_on_ms = 0;
	spin_unlock(&bsxe_boost_lock);
	mutex_unlock(&bsxe_boost_io);
}

int bsxe_boost_running(void)
{
	int running;

	spin_lock(&bsxe_boost_lock);
	running = bsxe_boost.wq != NULL;
	spin_unlock(&bsxe_boost_lock);
	return running;
}

void bsxe_boost_gate(int open)
{
	spin_lock(&bsxe_boost_lock);
	bsxe_boost.gate_closed = !open;
	if (!open) {
		bsxe_boost.gate_epoch++;
		bsxe_boost.hint_until = 0;
	}
	bsxe_boost_update_on();
	spin_unlock(&bsxe_boost_lock);
}

void bsxe_boost_read(struct bsxe_boost_stats *out)
{
	u64 ns;

	if (!bsxe_port_ready()) {	/* before stage 1 nothing has started: all zero (panicked xe-948-001 at boot) */
		memset(out, 0, sizeof(*out));
		return;
	}
	spin_lock(&bsxe_boost_lock);
	ns = bsxe_boost.boost_ns;
	if (bsxe_boost.boosted)
		ns += bsxe_boost_now() - bsxe_boost.boost_start;
	out->t_on_ms = bsxe_boost.started && !bsxe_boost.dead ? bsxe_boost.t_on_ms : 0;
	out->boosted = (u32)bsxe_boost.boosted;
	out->boosts = bsxe_boost.boosts;
	out->boost_ms = ns / NSEC_PER_MSEC;
	out->fails = bsxe_boost.fails;
	out->animation_only = bsxe_boost.on && bsxe_boost.animation_only;
	out->hints = bsxe_boost.hints;
	out->last_hint_ns = bsxe_boost.last_hint_ns;
	out->last_rp0_ns = bsxe_boost.last_rp0_ns;
	spin_unlock(&bsxe_boost_lock);
}
