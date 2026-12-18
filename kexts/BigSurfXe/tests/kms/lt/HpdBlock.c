// #127 X4: a short HPD pulse that arrives while a modeset's link training runs. predict_hpd.py pastes Linux's own
// intel_hpd_irq_handler, i915_digport_work_func, intel_hpd_trigger_irq, the block helpers (E-DISP-HPDBLOCK) and
// intel_dp_start_link_train / intel_dp_stop_link_train (E-DISP-HPDBLOCK-LT). On the port the interrupt reaches
// intel_hpd_irq_handler from xe's handler and the pulse runs on hotplug.dp_wq's thread with no modeset lock, so the
// test runs that work queue at the points its thread can run: right after the interrupt (during training) and after
// the commit. The sink's pulse handler is intel_dp_hpd_pulse's short path, whose intel_dp_get_dpcd ->
// intel_dp_init_lttpr_and_dprx_caps rewrites DP_PHY_REPEATER_MODE while link_trained is false.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
static uint64_t ktime_get_ns(void) { return 0; }	/* #650 E-DISP-HPDSTAMP's stamp */

#define BIT(n) (1u << (n))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))

struct work_struct { bool pending; void (*func)(struct work_struct *work); };
struct delayed_work { struct work_struct work; };
struct workqueue_struct { int unused; };
typedef struct { bool held; } spinlock_t;

// ACTUAL_TYPES

enum port { PORT_A, PORT_B, PORT_C, PORT_D, PORT_E, PORT_TC1 };
typedef enum irqreturn { IRQ_NONE, IRQ_HANDLED } irqreturn_t;
struct drm_device { int unused; };
struct drm_encoder { struct drm_device *dev; int id; const char *name; struct { int id; } base; };
struct intel_display { struct intel_hotplug hotplug; };
struct drm_i915_private { struct drm_device drm; spinlock_t irq_lock; struct intel_display display; };
struct intel_encoder { struct drm_encoder base; enum port port; enum hpd_pin hpd_pin; };
struct intel_crtc_state { int port_clock, lane_count; };
struct intel_atomic_state { int unused; };
struct intel_dp {
	bool link_trained;
	struct { int force_train_failure, seq_train_failures; bool retrain_disabled; } link;
};
struct intel_digital_port {
	struct intel_encoder base;
	struct intel_dp dp;
	irqreturn_t (*hpd_pulse)(struct intel_digital_port *dig_port, bool long_hpd);
};

static struct drm_i915_private g_i915;
static struct workqueue_struct g_dp_wq;
static struct intel_digital_port g_port;	// the XDR's Type-C port in TBT mode, HPD_PORT_TC1

#define to_i915(dev) container_of(dev, struct drm_i915_private, drm)
#define to_intel_display(x) (&g_i915.display)
#define enc_to_dig_port(p) container_of(p, struct intel_digital_port, base)
#define dp_to_dig_port(p) container_of(p, struct intel_digital_port, dp)
#define intel_encoder_is_dig_port(e) true
#define for_each_intel_encoder(dev, intel_encoder) \
	for (intel_encoder = &g_port.base; intel_encoder; intel_encoder = NULL)
#define spin_lock(l) ((l)->held = true)
#define spin_unlock(l) ((l)->held = false)
#define spin_lock_irq(l) spin_lock(l)
#define spin_unlock_irq(l) spin_unlock(l)
#define lockdep_assert_held(l) check((l)->held, "lock held")
#define drm_dbg(...) do { } while (0)
#define drm_dbg_kms(...) do { } while (0)
#define lt_dbg(...) do { } while (0)
#define lt_err(...) do { } while (0)
#define drm_WARN_ON(drm, c) ({ bool __c = (c); check(!__c, "drm_WARN_ON " #c); __c; })
#define drm_WARN_ONCE(drm, c, ...) ((void)(c))
#define MISSING_CASE(x) check(false, "MISSING_CASE " #x)
#define HAS_GMCH(i915) false
#define wait_for(COND, MS) ({ (COND) ? 0 : -110; })

static int g_failures;

static void check(bool ok, const char *what)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		g_failures++;
	}
}

// ---- doubles: one ordered log
enum ev_kind { EV_LTTPR_MODE, EV_TRAIN_BEGIN, EV_TRAIN_END, EV_PULSE, EV_HP_WORK };
static struct { enum ev_kind kind; bool training; } g_log[64];
static int g_n;
static bool g_training;		// inside intel_dp_link_train_all_phys
static bool g_pulse_in_training;	// the sink raises a short pulse while training runs

static void log_ev(enum ev_kind k)
{
	if (g_n < (int)(sizeof(g_log) / sizeof(g_log[0])))
		g_log[g_n++] = (typeof(g_log[0])){ k, g_training };
}

static bool queue_work(struct workqueue_struct *wq, struct work_struct *work)
{
	bool was = work->pending;

	work->pending = true;
	return !was;
}

static bool flush_work(struct work_struct *work)
{
	if (!work->pending)
		return false;
	work->pending = false;
	work->func(work);
	return true;
}

static void run_dp_wq(void) { (void)flush_work(&g_i915.display.hotplug.dig_port_work); }

static bool queue_delayed_detection_work(struct drm_i915_private *i915, struct delayed_work *work, int delay)
{
	log_ev(EV_HP_WORK);
	return true;
}

static bool intel_hpd_irq_storm_detect(struct drm_i915_private *i915, enum hpd_pin pin, bool long_hpd)
{
	return false;
}

static void intel_hpd_irq_setup(struct drm_i915_private *i915) { }

// intel_dp_init_lttpr_and_dprx_caps: with link_trained false it writes DP_PHY_REPEATER_MODE (transparent, then
// non-transparent); intel_dp_get_dpcd, run by the short pulse, calls it first.
static int intel_dp_init_lttpr_and_dprx_caps(struct intel_dp *intel_dp)
{
	if (!intel_dp->link_trained)
		log_ev(EV_LTTPR_MODE);
	return 1;
}

static irqreturn_t sink_pulse(struct intel_digital_port *dig_port, bool long_hpd)
{
	log_ev(EV_PULSE);
	(void)intel_dp_init_lttpr_and_dprx_caps(&dig_port->dp);
	return IRQ_HANDLED;
}

static void intel_dp_prepare_link_train(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state) { }
static bool intel_dp_is_uhbr(const struct intel_crtc_state *crtc_state) { return false; }
static bool intel_dp_128b132b_link_train(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state,
					 int lttpr_count)
{
	return false;
}

void intel_hpd_irq_handler(struct drm_i915_private *dev_priv, u32 pin_mask, u32 long_mask);

static bool intel_dp_link_train_all_phys(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state,
					 int lttpr_count)
{
	g_training = true;
	log_ev(EV_TRAIN_BEGIN);
	if (g_pulse_in_training) {
		// the sink's IRQ_HPD: xelpdp_pica_irq_handler -> intel_hpd_irq_handler, then dp_wq's thread may run
		intel_hpd_irq_handler(&g_i915, BIT(HPD_PORT_TC1), 0);
		run_dp_wq();
	}
	log_ev(EV_TRAIN_END);
	g_training = false;
	return true;
}

static void intel_encoder_link_check_queue_work(struct intel_encoder *encoder, int delay) { }
static bool intel_dp_schedule_fallback_link_training(struct intel_atomic_state *state, struct intel_dp *intel_dp,
						     const struct intel_crtc_state *crtc_state)
{
	return false;
}
static void intel_dp_program_link_training_pattern(struct intel_dp *intel_dp,
						   const struct intel_crtc_state *crtc_state, int dp_phy, u8 pat) { }
static int intel_dp_128b132b_intra_hop(struct intel_dp *intel_dp, const struct intel_crtc_state *crtc_state)
{
	return 0;
}
#define DP_PHY_DPRX 0
#define DP_TRAINING_PATTERN_DISABLE 0
static bool intel_dp_disable_dpcd_training_pattern(struct intel_dp *intel_dp, int dp_phy) { return true; }	// 6.14 stop (--vendored)

// ACTUAL_CODE

static void i915_digport_work_func(struct work_struct *work);

static void setup(bool pulse_in_training)
{
	memset(&g_i915, 0, sizeof(g_i915));
	memset(&g_port, 0, sizeof(g_port));
	g_i915.display.hotplug.dp_wq = &g_dp_wq;
	g_i915.display.hotplug.dig_port_work.func = i915_digport_work_func;
	g_i915.display.hotplug.detection_work_enabled = true;
	g_port.base.base.dev = &g_i915.drm;
	g_port.base.port = PORT_TC1;
	g_port.base.hpd_pin = HPD_PORT_TC1;
	g_port.hpd_pulse = sink_pulse;
	g_n = 0;
	g_training = false;
	g_pulse_in_training = pulse_in_training;
}

static int count(enum ev_kind k, int training)
{
	int n = 0;

	for (int i = 0; i < g_n; i++)
		n += g_log[i].kind == k && (training < 0 || g_log[i].training == training);
	return n;
}

static void commit(void)
{
	struct intel_atomic_state state = { 0 };
	struct intel_crtc_state cs = { .port_clock = 810000, .lane_count = 4 };

	g_port.dp.link_trained = false;	// intel_ddi_disable_dp cleared it
	intel_dp_start_link_train(&state, &g_port.dp, &cs);
	intel_dp_stop_link_train(&g_port.dp, &cs);
}

int main(void)
{
	// A short pulse during training: deferred, handled once after stop_link_train, no LTTPR mode write mid-training.
	setup(true);
	commit();
	check(count(EV_PULSE, 1) == 0, "pulse during training: the pulse handler does not run while training");
	check(count(EV_LTTPR_MODE, 1) == 0, "pulse during training: no LTTPR mode write while training");
	check(count(EV_LTTPR_MODE, 0) == 1, "pulse during training: the training's own LTTPR init only");
	run_dp_wq();	// dp_wq's thread after the commit
	check(count(EV_PULSE, -1) == 1, "pulse during training: handled exactly once after the unblock");
	check(count(EV_LTTPR_MODE, -1) == 1, "pulse during training: LTTPR mode written once, by the training");
	check(count(EV_HP_WORK, -1) == 0, "pulse during training: no hotplug detection work");

	// After the training a pulse is handled at once (the pin is not left blocked).
	g_n = 0;
	intel_hpd_irq_handler(&g_i915, BIT(HPD_PORT_TC1), 0);
	run_dp_wq();
	check(count(EV_PULSE, -1) == 1, "pulse after training: handled");

	// No pulse: block and unblock leave no work queued.
	setup(false);
	commit();
	check(!g_i915.display.hotplug.dig_port_work.pending, "no pulse: no dig port work queued");
	check(count(EV_PULSE, -1) == 0, "no pulse: the pulse handler never runs");

	if (g_failures) {
		printf("hpd block FAIL (%d)\n", g_failures);
		return 1;
	}
	printf("hpd block PASS (3 cases)\n");
	return 0;
}
