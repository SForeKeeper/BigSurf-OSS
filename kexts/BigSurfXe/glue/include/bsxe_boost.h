/* SPDX-License-Identifier: MIT */
/*
 * GT0 runs at RP0 while the display waits on late GPU work. With bigsurf-gpu-animation-boost=1,
 * only an advance animation hint can start the boost. Only another action can extend its hold.
 *
 * A write-fence wait armed for BigSurfAccel (bsxe_surface_wait_arm) that is still pending T_on after it was armed
 * boosts in wait mode: a temporary GuC minimum of RP0 from one delayed work on its own ordered workqueue. A wait that
 * lasted T_keep = T_on x RPe / RP0 or more (the same frame would take T_on at the floor) holds the boost; it drops
 * BSXE_BOOST_HOLD_NS after the last such wait, restoring the configured minimum or live RPe. A wait pending for
 * BSXE_BOOST_STUCK_NS or more no longer counts. T_on: boot-arg bigsurf-gpu-boost=<ms> or env xe.boost, 0 = off.
 *
 * Plain C with <stdint.h> types, so the C++ service can include it. The decision is a pure function of the numbers.
 */
#ifndef BSXE_BOOST_H
#define BSXE_BOOST_H

#include <stdint.h>

#define BSXE_BOOST_DEFAULT_MS 5
#define BSXE_BOOST_MAX_MS 16
#define BSXE_BOOST_HOLD_NS 200000000ull		/* H: 12 frames at 60 Hz */
#define BSXE_BOOST_RAMP_NS 4000000ull       /* input-to-RP0 budget, under a quarter of one 60 Hz frame */
#define BSXE_BOOST_DROP_ATTEMPTS 4
#define BSXE_BOOST_STUCK_NS 500000000ull	/* a hang or a stalled client, not an animation */
#define BSXE_BOOST_RETRY_NS 100000000ull	/* a failed setter call is not retried sooner */

struct bsxe_boost_in {
	uint64_t now;
	uint64_t t_on, t_keep;
	uint32_t pending;	/* armed waits not yet signalled or ended */
	uint64_t pend_start;	/* when pending last rose from 0 */
	int on;			/* enabled and the uAPI gate open */
	int boosted;
	int animation_only;
	uint64_t hint_until;	/* monotonic ns; hold ends relative to the original input */
	uint64_t last_heavy;	/* while boosted: the boost, or the end of the last wait of T_keep or more */
	uint64_t retry_at;	/* no setter call before this */
};

enum bsxe_boost_act {
	BSXE_BOOST_IDLE,	/* nothing to do until a wait is armed */
	BSXE_BOOST_WAIT,	/* look again at *next */
	BSXE_BOOST_UP,		/* set the minimum to RP0 */
	BSXE_BOOST_DOWN,	/* set the minimum to RPe */
};

static inline enum bsxe_boost_act bsxe_boost_decide(const struct bsxe_boost_in *in, uint64_t *next)
{
	const uint64_t age = in->pending ? in->now - in->pend_start : 0;
	const int live = in->pending && age < BSXE_BOOST_STUCK_NS;
	uint64_t until;

	*next = 0;
	if (!in->boosted) {
		if (!in->on)
			return BSXE_BOOST_IDLE;
		if (in->animation_only || !live)
			return BSXE_BOOST_IDLE;
		until = in->pend_start + in->t_on;
		if (until < in->retry_at)
			until = in->retry_at;
		if (in->now < until) {
			*next = until;
			return BSXE_BOOST_WAIT;
		}
		return BSXE_BOOST_UP;
	}
	until = in->animation_only ? in->hint_until : in->last_heavy + BSXE_BOOST_HOLD_NS;
	if (!in->on)
		until = 0;
	if (in->on && !in->animation_only && live && age >= in->t_keep) {
		/* a heavy wait still pending holds the boost; it stops counting when it is stuck */
		uint64_t held = in->now + BSXE_BOOST_HOLD_NS;

		if (held > in->pend_start + BSXE_BOOST_STUCK_NS)
			held = in->pend_start + BSXE_BOOST_STUCK_NS;
		if (until < held)
			until = held;
	}
	if (until < in->retry_at)
		until = in->retry_at;
	if (in->now < until) {
		*next = until;
		return BSXE_BOOST_WAIT;
	}
	return BSXE_BOOST_DOWN;
}

/* A signalled wait that lasted dur holds a boost in force. */
static inline int bsxe_boost_heavy(uint64_t dur, uint64_t t_keep)
{
	return dur >= t_keep && dur < BSXE_BOOST_STUCK_NS;
}

struct bsxe_boost_stats {
	uint32_t t_on_ms;	/* T_on of the running boost; 0: off, level 0, a GT in fallback, or not started */
	uint32_t boosted;
	uint64_t boosts;	/* successful boosts this boot */
	uint64_t boost_ms;	/* time spent boosted this boot, the current boost included */
	uint64_t fails;		/* failed setter calls this boot */
	uint32_t animation_only;
	uint64_t hints, last_hint_ns, last_rp0_ns;	/* uptime ns; rp0 is the confirming actual-clock sample */
};

#ifdef __cplusplus
extern "C" {
#endif
/* glue/xnu/service (ServiceEnv.cpp): T_on in ms, env xe.boost > boot-arg bigsurf-gpu-boost > BSXE_BOOST_DEFAULT_MS;
 * 0 or negative is off, above BSXE_BOOST_MAX_MS counts as BSXE_BOOST_MAX_MS. Any thread. */
int bsxe_gpu_boost_ms(void);
int bsxe_gpu_animation_boost(void);

/* The sysctl thread holds uAPI admission through the actual-clock read. Returns 0 at RP0
 * and negative errno when the action is disabled, busy, or the clock misses its deadline. */
int bsxe_boost_animation_hint(void);

/* glue/xe/bsxe_boost.c. The wait hooks never sleep and send nothing (the fence callback runs under the fence lock):
 * begin when a wait is about to be armed (before dma_fence_add_callback), returns 0 when the boost is off (the wait is
 * then not counted); done exactly once per non-zero begin, signaled 1 from the fence callback, 0 when the wait ended
 * or found the fence signalled at arm. */
uint64_t bsxe_boost_wait_begin(void);
void bsxe_boost_wait_done(uint64_t begin, int signaled);
/* Worker (uAPI register / unregister, quiesce); they sleep. Start is a strict no-op at level 0, with a GT in
 * fallback and with T_on 0. Stop cancels the work and sends the drop if boosted; it is idempotent. */
struct xe_device;
void bsxe_boost_start(struct xe_device *xe);
void bsxe_boost_stop(void);
/* #683: 1 between a start that armed the work and the next stop (the S4 suspend restarts it at the resume). */
int bsxe_boost_running(void);
/* uAPI gate (BigSurfXeDrmNub.cpp, under the command gate): closed clears the enable flag, open restores it while
 * started. Never sleeps. */
void bsxe_boost_gate(int open);
/* Callable from boot (debug.bigsurfxe_gpu_power is registered at start()): all zero until bsxe_port_ready(). */
void bsxe_boost_read(struct bsxe_boost_stats *out);
/* glue/xnu/service/BigSurfXe.cpp: 1 from the end of a successful nmx_port_start (stage 1) to the start of
 * nmx_port_stop. DEFINE_SPINLOCK and the other static shim locks are SYSINITs (LinuxKPI's MTX_SYSINIT) that the port
 * start runs, so a readout a daemon can reach before stage 1 checks this before it takes one. */
int bsxe_port_ready(void);
#ifdef __cplusplus
}
#endif

#endif
