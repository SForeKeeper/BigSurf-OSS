/*
 * #109 O6 waitboost: glue/xe/bsxe_boost.c, compiled as is, against a
 * manual clock, a delayed-work double and a setter double (stubs/boost_env.h), driven with S1's GPU times per frame
 * (level 1 = 800 MHz floor, RPe 800, RP0 1850). Run by tools/tests/test_xe_boost.py.
 */
#include "../../glue/xe/bsxe_boost.c"

#define MS(x) ((u64)((x) * 1000000.0 + 0.5))
#define PERIOD MS(16.6667)
#define RP0 1850u
#define RPE 800u

/* glue hooks (bsxe_hooks.h, bsxe_boost.h) */
static int level, fallback, boost_ms, boost_ms_calls, log_lines;
static int animation_only;
int bsxe_gpu_power_level(void) { return level; }
int bsxe_guc_pc_fallback(unsigned int gt) { assert(gt == 0); return fallback; }
int bsxe_gpu_boost_ms(void) { ++boost_ms_calls; return boost_ms; }
int bsxe_gpu_animation_boost(void) { return animation_only; }
void bsxe_log_v1(const char *ev, int rc, const char *pairs) { (void)ev; (void)rc; (void)pairs; ++log_lines; }
/* bsxe_boost.h: set where nmx_port_start ran its SYSINITs, which also initialised bsxe_boost_lock */
static int port_ready;
int bsxe_port_ready(void) { return port_ready; }
static void port_start(void) { bsxe_boost_lock.inited = 1; port_ready = 1; }

/* setter double: every call recorded; results scripted */
#define NCALLS 32
static struct { u64 t; u32 freq; int ret; } calls[NCALLS];
static int ncalls, script[NCALLS], nscript;
static struct xe_device xe;
static u64 reaches_rp0;
u32 xe_guc_pc_get_act_freq(struct xe_guc_pc *pc)
{
	assert(pm_refs == 1 && !bsxe_boost_lock.held);
	return clock_ns >= reaches_rp0 ? pc->rp0 : pc->rpe;
}

int bsxe_guc_min_once_locked(struct xe_guc_ct *ct, u32 freq)
{
	assert(ct == &xe.gt0.uc.guc.ct && ct->lock.held && xe.gt0.uc.guc.pc.freq_lock.held);
	assert(pm_refs == 1 && bsxe_boost_lock.held);
	assert(ncalls < NCALLS);
	int ret = ncalls < nscript ? script[ncalls] : 0;
	calls[ncalls].t = clock_ns;
	calls[ncalls].freq = freq;
	calls[ncalls].ret = ret;
	++ncalls;
	return ret;
}

/* Runs the work at each deadline up to t, then sets the clock to t. */
static void run_until(u64 t)
{
	struct delayed_work *dw = &bsxe_boost.dw;

	while (dw->queued && dw->due <= t) {
		if (dw->due > clock_ns)
			clock_ns = dw->due;
		dw->queued = false;
		dw->running = true;
		dw->fn(&dw->work);
		dw->running = false;
	}
	if (t > clock_ns)
		clock_ns = t;
}

static void setup(int lvl, int ms, int fb, int skip)
{
	memset(&bsxe_boost, 0, sizeof(bsxe_boost));
	memset(&bsxe_boost_lock, 0, sizeof(bsxe_boost_lock));
	port_start();
	memset(&xe, 0, sizeof(xe));
	memset(calls, 0, sizeof(calls));
	ncalls = nscript = 0;
	reaches_rp0 = 0;
	pm_wakeup = NULL;
	level = lvl;
	boost_ms = ms;
	fallback = fb;
	boost_ms_calls = log_lines = 0;
	pm_refs = pm_gets = getter_calls = 0;
	wq_allocs = wq_destroys = 0;
	the_wq.live = 0;
	clock_ns = MS(1000);
	xe.info.skip_guc_pc = (u8)skip;
	xe.gt0.uc.guc.pc.freq_ready = true;
	xe.gt0.uc.guc.pc.rp0 = RP0;
	xe.gt0.uc.guc.pc.rpe = RPE;
	bsxe_boost_start(&xe);
}

/* n frames from t0, one per period; a frame takes slow at the floor and fast when it starts boosted. Returns the end
 * of the last frame. */
static u64 frames(u64 t0, int n, u64 slow, u64 fast)
{
	u64 end = t0;

	for (int k = 0; k < n; k++) {
		u64 arm = t0 + (u64)k * PERIOD;
		run_until(arm);
		u64 dur = bsxe_boost.boosted ? fast : slow;
		u64 tok = bsxe_boost_wait_begin();
		run_until(arm + dur);
		bsxe_boost_wait_done(tok, 1);
		end = arm + dur;
	}
	return end;
}

static struct bsxe_boost_stats stats(void)
{
	struct bsxe_boost_stats s;

	bsxe_boost_read(&s);
	return s;
}

static void common_after(void)
{
	assert(pm_refs == 0);
	assert(!bsxe_boost_lock.held);
	assert(bsxe_boost.pending == 0);
}

/* One animation that must boost once: boost at +5 ms of the first frame, drop 200 ms after the last frame. */
static void animation(const char *name, int n, double slow, double fast)
{
	setup(1, 5, 0, 0);
	assert(bsxe_boost.on && bsxe_boost.t_keep == MS(5) * RPE / RP0);
	const u64 t0 = MS(2000);
	const u64 last = frames(t0, n, MS(slow), MS(fast));
	run_until(last + MS(1000));
	struct bsxe_boost_stats s = stats();
	if (ncalls != 2)
		fprintf(stderr, "%s: %d setter calls\n", name, ncalls);
	assert(ncalls == 2);					/* budget: two setter calls per animation */
	assert(calls[0].freq == RP0 && calls[0].t == t0 + MS(5));
	assert(calls[1].freq == RPE);
	assert(calls[1].t >= last + BSXE_BOOST_HOLD_NS && calls[1].t < last + BSXE_BOOST_HOLD_NS + MS(1));
	assert(s.boosts == 1 && s.boosted == 0 && s.fails == 0 && s.t_on_ms == 5);
	assert(s.boost_ms == (calls[1].t - calls[0].t) / NSEC_PER_MSEC);
	assert(!bsxe_boost.dw.queued);				/* idle after the drop */
	common_after();
}

/* Frames that must never boost. */
static void no_boost(int n, double slow)
{
	setup(1, 5, 0, 0);
	frames(MS(2000), n, MS(slow), MS(slow));
	run_until(MS(5000));
	assert(ncalls == 0 && stats().boosts == 0);
	common_after();
}

/* Boosted drag frames (1.13 ms) after a space switch do not hold the boost. */
static void drag_after_animation(void)
{
	setup(1, 5, 0, 0);
	const u64 last = frames(MS(2000), 40, MS(6.65), MS(4.39));
	const u64 t1 = MS(2000) + 40 * PERIOD;
	frames(t1, 60, MS(2.38), MS(1.13));
	run_until(MS(6000));
	assert(ncalls == 2 && calls[1].freq == RPE);
	assert(calls[1].t >= last + BSXE_BOOST_HOLD_NS && calls[1].t < last + BSXE_BOOST_HOLD_NS + MS(1));
	common_after();
}

/* A wait that never signals: boost, then drop once it is 500 ms old; it stops counting. */
static void stuck(void)
{
	setup(1, 5, 0, 0);
	const u64 t0 = MS(2000);
	run_until(t0);
	u64 tok = bsxe_boost_wait_begin();
	run_until(t0 + MS(3000));
	assert(ncalls == 2 && calls[0].t == t0 + MS(5) && calls[1].freq == RPE);
	assert(calls[1].t >= t0 + BSXE_BOOST_STUCK_NS && calls[1].t < t0 + BSXE_BOOST_STUCK_NS + MS(1));
	bsxe_boost_wait_done(tok, 1);
	run_until(t0 + MS(4000));
	assert(ncalls == 2 && !bsxe_boost.dw.queued);
	common_after();
}

/* -EBUSY on the boost (GT reset): counted, no retry before 100 ms. */
static void busy_boost(void)
{
	setup(1, 5, 0, 0);
	script[0] = -EBUSY;
	nscript = 1;
	const u64 last = frames(MS(2000), 40, MS(9.04), MS(5.41));
	run_until(last + MS(1000));
	assert(ncalls == 3 && calls[0].ret == -EBUSY && calls[1].freq == RP0 && calls[1].ret == 0);
	assert(calls[1].t >= calls[0].t + BSXE_BOOST_RETRY_NS);
	assert(calls[2].freq == RPE && stats().fails == 1 && stats().boosts == 1);
	common_after();
}

/* CT credits become available on the last of four restore attempts, 100 ms apart. */
static void busy_drop(void)
{
	setup(1, 5, 0, 0);
	script[0] = 0;
	script[1] = script[2] = script[3] = -EBUSY;
	nscript = 4;
	frames(MS(2000), 40, MS(6.65), MS(4.39));
	run_until(MS(5000));
	assert(ncalls == 5);
	for (int i = 1; i < 5; i++)
		assert(calls[i].freq == RPE);
	for (int i = 2; i < 5; i++)
		assert(calls[i].t >= calls[i - 1].t + BSXE_BOOST_RETRY_NS && calls[i].t < calls[i - 1].t + BSXE_BOOST_RETRY_NS + MS(1));
	struct bsxe_boost_stats s = stats();
	assert(s.fails == 3 && s.boosted == 0 && !bsxe_boost.dw.queued);
	common_after();
}

/* Off, level 0, a GT in fallback, skip_guc_pc: no setter call, no getter, no PM reference, no workqueue, and the
 * hooks never take the lock. */
static void inert(int lvl, int ms, int fb, int skip)
{
	setup(lvl, ms, fb, skip);
	assert(!bsxe_boost.on);
	frames(MS(2000), 40, MS(9.04), MS(9.04));
	run_until(MS(5000));
	assert(ncalls == 0 && getter_calls == 0 && pm_gets == 0 && wq_allocs == 0);
	assert(bsxe_boost_lock.taken == 0);
	if (lvl == 0)
		assert(boost_ms_calls == 0 && log_lines == 0);
	bsxe_boost_stop();
	assert(wq_destroys == 0 && bsxe_boost_lock.taken == 0 && stats().t_on_ms == 0);
}

/* A GT that falls back after start: the work makes no setter call and the boost turns itself off. */
static void fallback_later(void)
{
	setup(1, 5, 0, 0);
	fallback = -ETIME;
	frames(MS(2000), 40, MS(9.04), MS(9.04));
	run_until(MS(5000));
	assert(ncalls == 0 && !bsxe_boost.on && bsxe_boost_wait_begin() == 0);
	common_after();
}

/* Stop while boosted: one drop, the work cancelled, the workqueue destroyed; waits armed before still end. */
static void stop_boosted(void)
{
	setup(1, 5, 0, 0);
	frames(MS(2000), 5, MS(6.65), MS(4.39));
	run_until(MS(2000) + 5 * PERIOD);
	u64 tok = bsxe_boost_wait_begin();
	assert(bsxe_boost.boosted && bsxe_boost.dw.queued && ncalls == 1);
	bsxe_boost_stop();
	assert(ncalls == 2 && calls[1].freq == RPE && !bsxe_boost.dw.queued && wq_destroys == 1 && !the_wq.live);
	assert(!bsxe_boost.boosted && bsxe_boost_wait_begin() == 0 && stats().t_on_ms == 0);
	bsxe_boost_wait_done(tok, 1);
	bsxe_boost_stop();					/* idempotent */
	assert(ncalls == 2 && wq_destroys == 1);
	common_after();
}

/* uAPI gate close while boosted: the hooks stop counting and the next run drops; open counts again. */
static void gate(void)
{
	setup(1, 5, 0, 0);
	frames(MS(2000), 5, MS(6.65), MS(4.39));
	assert(bsxe_boost.boosted);
	bsxe_boost_gate(0);
	assert(bsxe_boost_wait_begin() == 0);
	run_until(MS(4000));
	assert(ncalls == 2 && calls[1].freq == RPE && !bsxe_boost.boosted && !bsxe_boost.dw.queued);
	bsxe_boost_gate(1);
	frames(MS(5000), 40, MS(6.65), MS(4.39));
	run_until(MS(7000));
	assert(ncalls == 4 && calls[2].freq == RP0 && calls[3].freq == RPE);
	common_after();
}

/* The threshold: 0 is off, and a larger T_on lets the Mission Control open frames pass at 6 ms too. */
static void threshold(void)
{
	inert(1, 0, 0, 0);
	setup(1, 6, 0, 0);
	frames(MS(2000), 40, MS(3.59), MS(1.61));
	frames(MS(3000), 40, MS(6.65), MS(4.39));
	run_until(MS(5000));
	assert(ncalls == 2 && calls[0].t == MS(3000) + MS(6));
	common_after();
}

/* debug.bigsurfxe_gpu_power is registered at start(); bigsurf-field read it before stage 1 started the port and
 * xe-948-001 panicked on the uninitialised lock. Before: zeros, no lock taken. After the port start: the lock. */
static void read_before_port_start(void)
{
	memset(&bsxe_boost, 0, sizeof(bsxe_boost));
	memset(&bsxe_boost_lock, 0, sizeof(bsxe_boost_lock));
	port_ready = 0;
	struct bsxe_boost_stats s;
	memset(&s, 0xa5, sizeof(s));
	bsxe_boost_read(&s);
	assert(s.t_on_ms == 0 && s.boosted == 0 && s.boosts == 0 && s.boost_ms == 0 && s.fails == 0);
	assert(bsxe_boost_lock.taken == 0);
	port_start();
	bsxe_boost.boosts = 3;
	bsxe_boost_read(&s);
	assert(s.boosts == 3 && bsxe_boost_lock.taken == 1 && !bsxe_boost_lock.held);
	printf("boost read-before-port-start PASS\n");
}

/* Input dispatch is the next instruction after the production hint returns. The GT
 * takes 600 us to reach RP0. Unrelated 3 ms display waits continue beyond expiry. */
static void action_before_frame(void)
{
	animation_only = 1;
	setup(1, 5, 0, 0);
	const u64 action = clock_ns;
	reaches_rp0 = action + MS(0.6);
	assert(bsxe_boost_animation_hint() == 0);
	assert(stats().last_rp0_ns == reaches_rp0 && clock_ns == reaches_rp0 && ncalls == 1 && calls[0].freq == RP0);
	frames(clock_ns, 60, MS(3), MS(3));
	assert(ncalls == 2 && calls[1].freq == RPE && calls[1].t >= action + BSXE_BOOST_HOLD_NS &&
	       calls[1].t < action + BSXE_BOOST_HOLD_NS + MS(1));
	assert(stats().boost_ms == 200 && stats().hints == 1 && !stats().boosted);
	common_after();
}

static void slow_wake(void) { clock_ns += MS(210); }
static void suspend_wake(void) { bsxe_boost_gate(0); bsxe_boost_gate(1); }

/* A delayed runtime wake, gate cycle or held CT lock cannot post a stale request.
 * A throttled GT that misses the ramp deadline returns a failure and retires the raise. */
static void hint_lifetime(void)
{
	setup(1, 5, 0, 0);
	pm_wakeup = slow_wake;
	assert(bsxe_boost_animation_hint() == -ETIMEDOUT && ncalls == 0);
	pm_wakeup = suspend_wake;
	assert(bsxe_boost_animation_hint() == -EBUSY && ncalls == 0);
	pm_wakeup = NULL;
	xe.gt0.uc.guc.ct.lock.held = true;
	assert(bsxe_boost_animation_hint() == -EBUSY && ncalls == 0);
	xe.gt0.uc.guc.ct.lock.held = false;
	reaches_rp0 = clock_ns + MS(30);
	assert(bsxe_boost_animation_hint() == -ETIMEDOUT && !stats().boosted && stats().hints == 0);
	assert(ncalls == 2 && calls[1].freq == RPE);
	reaches_rp0 = 0;
	run_until(clock_ns + MS(15));
	assert(bsxe_boost_animation_hint() == 0);
	run_until(clock_ns + MS(100));
	assert(bsxe_boost_animation_hint() == 0);
	const u64 deadline = clock_ns + BSXE_BOOST_HOLD_NS;
	run_until(deadline + MS(10));
	assert(ncalls == 5 && calls[4].t == deadline && stats().hints == 2);
}

/* CT credit exhaustion can outlast the drop budget and stop. The configured
 * minimum survives for xe reset and the next start retries the outstanding drop. */
static void failed_restore(void)
{
	setup(1, 5, 0, 0);
	xe.gt0.uc.guc.pc.user_requested_min = 900;
	assert(bsxe_boost_animation_hint() == 0);
	for (int i = 1; i <= BSXE_BOOST_DROP_ATTEMPTS + 1; ++i)
		script[i] = -EBUSY;
	nscript = BSXE_BOOST_DROP_ATTEMPTS + 2;
	run_until(clock_ns + MS(3000));
	assert(ncalls == BSXE_BOOST_DROP_ATTEMPTS + 1 && !bsxe_boost.dw.queued && stats().boosted);
	bsxe_boost_stop();
	assert(stats().boosted && xe.gt0.uc.guc.pc.user_requested_min == 900);
	bsxe_boost_start(&xe);
	run_until(clock_ns + MS(10));
	assert(!stats().boosted && calls[ncalls - 1].freq == 900);
	animation_only = 0;
	setup(1, 5, 0, 0);
	assert(bsxe_boost_animation_hint() == -EOPNOTSUPP && ncalls == 0);
}

int main(void)
{
	read_before_port_start();
	no_boost(60, 2.38);			/* drag at the floor */
	no_boost(40, 3.59);			/* Mission Control open */
	animation("space away", 40, 6.65, 4.39);
	animation("space back", 40, 6.69, 3.61);
	animation("Mission Control close", 40, 9.04, 5.41);
	drag_after_animation();
	stuck();
	busy_boost();
	busy_drop();
	inert(0, 5, 0, 0);			/* level 0 */
	inert(1, 5, -ETIME, 0);			/* GT0 fell back at start */
	inert(1, 5, 0, 1);			/* skip_guc_pc */
	fallback_later();
	stop_boosted();
	gate();
	threshold();
	action_before_frame();
	hint_lifetime();
	failed_restore();
	printf("boost all PASS\n");
	return 0;
}
