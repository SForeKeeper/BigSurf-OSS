// SPDX-License-Identifier: MIT
/*
 * #479 host test: the panel backlight set of glue/xe/bsxe_kms_fb.c (bsxe_kms_backlight_apply, cut in by
 * tools/tests/test_xe_kms.py with Linux's scale, clamp_user_to_hw, scale_hw_to_user, intel_backlight_set_acpi and
 * __intel_backlight_enable from the vendored intel_backlight.c) on a panel double whose PWM duty register is one
 * value. The lid sequence with an external online: dsyp Off while lit writes duty 0; #572's offline disable clears
 * the connector's CRTC and the PWM; dsyp On arrives before WindowServer's relight modeset; the relight enables the
 * PWM at backlight.level, which must be the kept level, not 0.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define clamp(v, lo, hi) ((v) < (lo) ? (lo) : (v) > (hi) ? (hi) : (v))
#define WARN_ON(c) (!!(c))
#define drm_WARN_ON(d, c) ((void)(d), !!(c))
#define drm_dbg_kms(d, ...) ((void)(d))
#define mul_u32_u32(a, b) ((u64)(a) * (u64)(b))
#define DIV_ROUND_CLOSEST_ULL(x, d) (((x) + (d) / 2) / (d))

struct mutex { int held, taken; };
static void mutex_lock(struct mutex *m) { m->held++; m->taken++; }
static void mutex_unlock(struct mutex *m) { m->held--; }

struct drm_device { int unused; };
struct drm_mode_object { int id; };
struct drm_connector { struct drm_mode_object base; const char *name; struct drm_device *dev; };
struct drm_crtc { int index; };
struct drm_connector_state { struct drm_connector *connector; struct drm_crtc *crtc; };
struct intel_crtc_state { int unused; };
struct backlight_device { struct { int brightness, max_brightness, power; } props; };
struct intel_panel_bl_funcs {
	void (*set)(const struct drm_connector_state *conn_state, u32 level);
	void (*enable)(const struct intel_crtc_state *crtc_state, const struct drm_connector_state *conn_state, u32 level);
};
struct intel_panel {
	struct {
		bool present, enabled;
		u32 level, min, max;
		struct backlight_device *device;
		const struct intel_panel_bl_funcs *funcs;
	} backlight;
};
struct intel_connector { struct drm_connector base; struct intel_panel panel; };
struct intel_display { struct { struct mutex lock; } backlight; };
struct drm_i915_private { struct drm_device drm; struct intel_display display; };
#define to_intel_connector(c) container_of((c), struct intel_connector, base)
#define to_i915(dev) container_of((dev), struct drm_i915_private, drm)
#define to_intel_display(dev) (&to_i915(dev)->display)

/* the PWM double: BXT_BLC_PWM_DUTY and the enable bit */
static u32 duty, writes;
static bool pwm_on;
static void pwm_set(const struct drm_connector_state *cs, u32 level) { (void)cs; duty = level; writes++; }
static void pwm_enable(const struct intel_crtc_state *crtc_state, const struct drm_connector_state *cs, u32 level)
{
	(void)crtc_state; (void)cs;
	duty = level; pwm_on = true; writes++;
}
static const struct intel_panel_bl_funcs pwm_funcs = { pwm_set, pwm_enable };

// ACTUAL_LINUX_BACKLIGHT

// ACTUAL_APPLY

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

static struct drm_i915_private i915;
static struct drm_crtc pipe_a;
static struct intel_connector panel = { .base = { .name = "eDP-1", .dev = &i915.drm } };
static struct drm_connector_state state = { .connector = &panel.base };
static struct intel_crtc_state crtc_state;

static void lit(u32 level)
{
	panel.panel.backlight = (typeof(panel.panel.backlight)){ .present = true, .enabled = true, .level = level,
								 .min = 0, .max = 192000, .funcs = &pwm_funcs };
	state.crtc = &pipe_a;
	duty = level; pwm_on = true; writes = 0;
}

/* #572's offline: BSXE_KMS_DISABLE clears the connector's CRTC; the disable leaves backlight.level as it is */
static void offline(void) { state.crtc = NULL; panel.panel.backlight.enabled = false; duty = 0; pwm_on = false; }
static void relight(void) { state.crtc = &pipe_a; __intel_backlight_enable(&crtc_state, &state); }

static void lid_with_external(void)
{
	lit(57762);
	bsxe_kms_backlight_apply(&state, 0, 192000);		/* dsyp Off, lit */
	CHECK(duty == 0 && writes == 1 && panel.panel.backlight.level == 0);
	offline();
	bsxe_kms_backlight_apply(&state, 57762, 192000);	/* dsyp On, offline */
	CHECK(writes == 1 && !pwm_on);				/* nothing reaches the PWM while offline */
	CHECK(panel.panel.backlight.level == 57762);
	relight();
	CHECK(pwm_on && duty == 57762 && writes == 2);
	CHECK(i915.display.backlight.lock.held == 0);
}

/* the relight modeset first, dsyp On after it: Linux's own path sets the duty */
static void relight_before_on(void)
{
	lit(57762);
	bsxe_kms_backlight_apply(&state, 0, 192000);
	offline();
	relight();
	CHECK(pwm_on && duty == 0);
	bsxe_kms_backlight_apply(&state, 57762, 192000);
	CHECK(duty == 57762 && writes == 3);
}

/* a set while offline takes clamp_user_to_hw's level: another scale, the top, and the panel minimum */
static void offline_scale(void)
{
	lit(57762);
	offline();
	bsxe_kms_backlight_apply(&state, 50, 100);
	CHECK(panel.panel.backlight.level == 96000);
	bsxe_kms_backlight_apply(&state, 300, 100);
	CHECK(panel.panel.backlight.level == 192000);
	panel.panel.backlight.min = 600;
	bsxe_kms_backlight_apply(&state, 0, 192000);
	CHECK(panel.panel.backlight.level == 600);
	CHECK(writes == 0);
}

/* the idle display-off path (#485): the connector keeps its CRTC, inactive; Linux's set stores the level itself */
static void inactive_crtc(void)
{
	lit(57762);
	panel.panel.backlight.enabled = false;
	bsxe_kms_backlight_apply(&state, 42000, 192000);
	CHECK(panel.panel.backlight.level == 42000 && writes == 0);
}

int main(void)
{
	lid_with_external();
	relight_before_on();
	offline_scale();
	inactive_crtc();
	if (failures) return 1;
	printf("backlight apply PASS\n");
	return 0;
}
