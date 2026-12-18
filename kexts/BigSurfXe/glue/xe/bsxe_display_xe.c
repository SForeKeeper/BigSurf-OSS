// SPDX-License-Identifier: MIT
/*
 * #47 xe internal I3: Linux's display state for the
 * BigSurfXe display report and the dark timer, and the module parameter the pre-checks set. Build profile disp
 * only. Reads only: the CRTC and connector states under their locks, four transcoder registers under their power
 * domain when it is on, the PPS and PWM registers under the PPS lock, the DPCD Linux cached, and on request the live
 * link status over AUX (drm_dp_dpcd_read, as Linux's own link check does) while the CRTC is active. #107: the same
 * for an external slot (bsxe_display_ext_sample; its reads at struct bsxe_display_ext).
 */
#include <linux/errno.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

#include <drm/display/drm_dp_helper.h>
#include <drm/drm_color_mgmt.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_property.h>

#include "i915_reg.h"
#include "intel_backlight_regs.h"
#include "intel_color.h"
#include "intel_color_regs.h"
#include "intel_crtc.h"
#include "intel_cursor_regs.h"
#include "intel_de.h"
#include "intel_display.h"
#include "intel_display_power.h"
#include "intel_display_power_well.h"
#include "intel_display_types.h"
#include "intel_dmc.h"
#include "intel_dmc_regs.h"
#include "intel_dmc_wl.h"
#include "intel_drrs.h"
#include "intel_encoder.h"
#include "intel_panel.h"
#include "intel_pps.h"
#include "intel_pps_regs.h"
#include "intel_psr.h"
#include "intel_tc.h"
#include "intel_vrr_regs.h"
#include "intel_vdsc_regs.h"
#include "skl_universal_plane_regs.h"
#include "skl_watermark_regs.h"
#include "xe_device.h"
#include "xe_module.h"

#include "BigSurfPowerStandbyABI.h"
#include "bsxe_display.h"
#include "bsxe_hooks.h"
#include "bsxe_vblank_capture.h"
#include "bsxe_kms.h"
#include "bsxe_kms_internal.h"

void bsxe_display_set_probe(int on)
{
	xe_modparam.probe_display = on != 0;
}

/* #127 X4: per port, the FEC status waits after the transcoder enable (E-DISP-FECRETRY, intel_ddi.c): written by
 * the commit that enables the port, read by the report. */
static struct {
	int32_t ret;
	uint32_t waits;
} bsxe_display_fec_waits[I915_MAX_PORTS];

void bsxe_display_fec_waited(enum port port, int ret);
void bsxe_display_fec_waited(enum port port, int ret)
{
	if (port < 0 || port >= I915_MAX_PORTS)
		return;
	WRITE_ONCE(bsxe_display_fec_waits[port].ret, ret);
	WRITE_ONCE(bsxe_display_fec_waits[port].waits, bsxe_display_fec_waits[port].waits + 1);
}

/* #617: E-DISP-LUTLOADED calls this after Linux's load_luts (intel_color_load_luts: a modeset's
 * intel_color_modeset, the preload of a fastset, the vblank work of a colour commit), so the record is the LUT the
 * palette holds, read from Linux's own post_csc_lut and no register. */
/* #617 record (pasted into tests/kms/gamma/GammaLut.c) */
static DEFINE_SPINLOCK(bsxe_display_lut_lock);
static struct bsxe_display_lut bsxe_display_luts[BSXE_DISPLAY_LUT_PIPES];

void bsxe_display_lut_loaded(const struct intel_crtc_state *crtc_state);
void bsxe_display_lut_loaded(const struct intel_crtc_state *crtc_state)
{
	const struct drm_property_blob *blob = crtc_state->post_csc_lut;
	const struct drm_color_lut *l = blob ? blob->data : NULL;
	enum pipe pipe = to_intel_crtc(crtc_state->uapi.crtc)->pipe;
	struct bsxe_display_lut r = { 0 };
	uint32_t i, c, k, hash = 2166136261u;

	if (pipe < 0 || pipe >= BSXE_DISPLAY_LUT_PIPES)
		return;
	r.entries = l ? (uint32_t)(blob->length / sizeof(*l)) : 0;
	for (c = 0; c < 3 && r.entries; c++) {
		const uint32_t at[3] = { 0, (r.entries - 1) / 2, r.entries - 1 };

		for (i = 0; i < r.entries; i++) {
			const uint16_t v = c == 0 ? l[i].red : c == 1 ? l[i].green : l[i].blue;

			hash = (hash ^ (v & 0xffu)) * 16777619u;
			hash = (hash ^ (uint32_t)(v >> 8)) * 16777619u;
		}
		for (k = 0; k < 3; k++)
			r.pick[c][k] = c == 0 ? l[at[k]].red : c == 1 ? l[at[k]].green : l[at[k]].blue;
	}
	r.hash = r.entries ? hash : 0;
	spin_lock(&bsxe_display_lut_lock);
	r.loads = bsxe_display_luts[pipe].loads + 1;
	bsxe_display_luts[pipe] = r;
	spin_unlock(&bsxe_display_lut_lock);
	bsxe_display_lut_changed();
}

void bsxe_display_lut_records(struct bsxe_display_lut out[BSXE_DISPLAY_LUT_PIPES])
{
	spin_lock(&bsxe_display_lut_lock);
	memcpy(out, bsxe_display_luts, sizeof(bsxe_display_luts));
	spin_unlock(&bsxe_display_lut_lock);
}
/* end of the #617 record */

/* Written once by the stage-4 worker inside intel_display_driver_probe, read by the report afterwards. */
static uint32_t bsxe_display_commit_kind = BSXE_DISPLAY_COMMIT_NONE;
static int32_t bsxe_display_commit_ret;

void bsxe_display_initial_commit(struct drm_atomic_state *_state, int ret)
{
	struct intel_atomic_state *state = to_intel_atomic_state(_state);
	struct intel_crtc_state *crtc_state;
	struct intel_crtc *crtc;
	uint32_t kind = BSXE_DISPLAY_COMMIT_PLANES;
	int i;

	if (ret == -EDEADLK)
		return;
	/* the CRTCs intel_initial_commit added; only an active one is committed with its pipe (intel_display.c) */
	for_each_new_intel_crtc_in_state(state, crtc, crtc_state, i) {
		if (!crtc_state->hw.active)
			continue;
		if (intel_crtc_needs_modeset(crtc_state))
			kind = BSXE_DISPLAY_COMMIT_MODESET;
		else if (intel_crtc_needs_fastset(crtc_state) && kind != BSXE_DISPLAY_COMMIT_MODESET)
			kind = BSXE_DISPLAY_COMMIT_FASTSET;
	}
	__atomic_store_n(&bsxe_display_commit_ret, ret, __ATOMIC_RELAXED);
	__atomic_store_n(&bsxe_display_commit_kind, kind, __ATOMIC_RELEASE);
}

uint32_t bsxe_display_initial_commit_kind(int32_t *ret)
{
	uint32_t kind = __atomic_load_n(&bsxe_display_commit_kind, __ATOMIC_ACQUIRE);

	*ret = __atomic_load_n(&bsxe_display_commit_ret, __ATOMIC_RELAXED);
	return kind;
}

static struct intel_connector *bsxe_display_edp(struct drm_device *dev)
{
	struct drm_connector_list_iter iter;
	struct drm_connector *c, *found = NULL;

	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(c, &iter) {
		if (c->connector_type == DRM_MODE_CONNECTOR_eDP) {
			found = c;
			break;
		}
	}
	drm_connector_list_iter_end(&iter);
	return found ? to_intel_connector(found) : NULL;	/* connectors live as long as the device */
}

/* #128 X5b-1: the registers of struct bsxe_display_color, each under the power domain Linux's readout takes for it
 * (the plane and pipe colour registers in the pipe's well, hsw_get_pipe_config / intel_plane_get_hw_state; the
 * transcoder's in its own). Reads only; tran INVALID_TRANSCODER reads no transcoder register. */
static void bsxe_display_color_read(struct drm_device *dev, enum pipe pipe, enum transcoder tran,
				    struct bsxe_display_color *out)
{
	struct intel_display *display = to_intel_display(dev);
	intel_wakeref_t wf;

	with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_PIPE(pipe), wf) {
		out->pipe_read = 1;
		out->plane_ctl = intel_de_read(display, PLANE_CTL(pipe, PLANE_1));
		out->plane_color_ctl = intel_de_read(display, PLANE_COLOR_CTL(pipe, PLANE_1));
		out->plane_stride = intel_de_read(display, PLANE_STRIDE(pipe, PLANE_1));
		out->pipe_misc = intel_de_read(display, PIPE_MISC(pipe));
		out->gamma_mode = intel_de_read(display, GAMMA_MODE(pipe));
		out->csc_mode = intel_de_read(display, PIPE_CSC_MODE(pipe));
	}
	if (tran == INVALID_TRANSCODER)
		return;
	with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_TRANSCODER(tran), wf) {
		out->tran_read = 1;
		out->ddi_func_ctl = intel_de_read(display, TRANS_DDI_FUNC_CTL(display, tran));
		out->msa_misc = intel_de_read(display, TRANS_MSA_MISC(display, tran));
	}
}

/* #604: declared in bsxe_kms_internal.h. The scratch state is the one Linux's own state readout fills
 * (intel_crtc_state_alloc, then intel_color_get_config as intel_modeset_readout_hw_state's get_pipe_config does);
 * its LUT blobs are dropped as intel_crtc_put_color_blobs drops them. */
int bsxe_display_gamma_read(struct drm_crtc *crtc, uint32_t *mode, uint32_t *lut_read, uint16_t lut[3][3])
{
	static const int pick[3] = { 0, 511, 1023 };
	struct intel_crtc *intel = to_intel_crtc(crtc);
	struct intel_crtc_state *tmp;
	intel_wakeref_t wf;
	int read = 0, i;

	*mode = 0;
	*lut_read = 0;
	tmp = intel_crtc_state_alloc(intel);
	if (!tmp)
		return -ENOMEM;
	with_intel_display_power_if_enabled(to_xe_device(crtc->dev), POWER_DOMAIN_PIPE(intel->pipe), wf) {
		intel_color_get_config(tmp);
		read = 1;
	}
	if (read) {
		*mode = tmp->gamma_mode;
		if (tmp->post_csc_lut && drm_color_lut_size(tmp->post_csc_lut) == BSXE_KMS_GAMMA_ENTRIES) {
			const struct drm_color_lut *l = tmp->post_csc_lut->data;

			for (i = 0; i < 3; i++) {
				lut[0][i] = l[pick[i]].red;
				lut[1][i] = l[pick[i]].green;
				lut[2][i] = l[pick[i]].blue;
			}
			*lut_read = 1;
		}
	}
	drm_property_blob_put(tmp->pre_csc_lut);
	drm_property_blob_put(tmp->post_csc_lut);
	kfree(tmp);
	return read;
}

/* Under the CRTC's lock: the DRM FourCC of its committed primary plane's framebuffer, 0 without one. */
static uint32_t bsxe_display_plane_format(const struct intel_crtc *crtc)
{
	const struct drm_plane_state *ps = crtc->base.primary->state;

	return ps && ps->fb && ps->fb->format ? ps->fb->format->format : 0;
}

/* #738: caller holds the existing connection mutex. Linux's cache is 15 effective receiver-cap
 * bytes, possibly from 0x2200, not necessarily the base block. Keep that passive readout separate.
 * The requested actual 0x000-0x00f needs one 16-byte AUX read, only in the same live/active
 * diagnostic window as the link-status read. Never mix effective and base capability bytes. */
/* #839 VRR7: the report's VRR readout (bigsurf-vrr, bigsurf-xe-display-vrr) and Linux's pushes per transcoder */
static uint32_t bsxe_display_vrr_readout;
static uint32_t bsxe_display_vrr_pushes[I915_MAX_TRANSCODERS];

void bsxe_display_set_vrr_readout(uint32_t on)
{
	WRITE_ONCE(bsxe_display_vrr_readout, on);
}

static DEFINE_SPINLOCK(bsxe_display_vrr_capture_lock);
static struct bsxe_vrr_push_capture *bsxe_display_vrr_phase;
static uint32_t bsxe_display_vrr_epoch;	/* odd while armed */

void bsxe_display_vrr_capture(struct bsxe_vrr_push_capture *capture)
{
	unsigned long flags;

	spin_lock_irqsave(&bsxe_display_vrr_capture_lock, flags);
	bsxe_display_vrr_phase = capture;
	WRITE_ONCE(bsxe_display_vrr_epoch, ((bsxe_display_vrr_epoch + 2) & ~1U) | !!capture);
	spin_unlock_irqrestore(&bsxe_display_vrr_capture_lock, flags);
}

extern uint64_t mach_absolute_time(void);

void bsxe_display_vrr_pushed(int transcoder, bool cursor)
{
	const uint32_t epoch = READ_ONCE(bsxe_display_vrr_epoch);
	unsigned long flags;
	uint64_t write_tick;

	if ((unsigned int)transcoder < ARRAY_SIZE(bsxe_display_vrr_pushes))
		__atomic_add_fetch(&bsxe_display_vrr_pushes[transcoder], 1, __ATOMIC_RELAXED);
	if (!(epoch & 1))
		return;
	write_tick = mach_absolute_time();
	spin_lock_irqsave(&bsxe_display_vrr_capture_lock, flags);
	if (epoch == bsxe_display_vrr_epoch) {
		struct bsxe_vrr_push_capture *capture = bsxe_display_vrr_phase;

		bsxe_vrr_push_capture_record(capture, (struct bsxe_vrr_push_sample){ write_tick, (uint32_t)transcoder, cursor });
		if (capture->recorded > capture->capacity)
			WRITE_ONCE(bsxe_display_vrr_epoch, epoch & ~1U);
	}
	spin_unlock_irqrestore(&bsxe_display_vrr_capture_lock, flags);
}

/* #868: Linux's DRRS switches per pipe (E-DISP-DRRS-COUNT in intel_drrs_set_state, under crtc->drrs.mutex): to
 * the low rate, back to the high rate, and the ktime_get_ns of the last one */
static uint32_t bsxe_display_drrs_downs[I915_MAX_PIPES], bsxe_display_drrs_ups[I915_MAX_PIPES];
static uint64_t bsxe_display_drrs_last_ns[I915_MAX_PIPES];

void bsxe_display_drrs_switched(int pipe, int low)
{
	if ((unsigned int)pipe >= ARRAY_SIZE(bsxe_display_drrs_downs))
		return;
	__atomic_add_fetch(low ? &bsxe_display_drrs_downs[pipe] : &bsxe_display_drrs_ups[pipe], 1, __ATOMIC_RELAXED);
	__atomic_store_n(&bsxe_display_drrs_last_ns[pipe], (uint64_t)ktime_get_ns(), __ATOMIC_RELAXED);
}

/* #839: the panel's Adaptive-Sync (0x2214), PSR (0x070), Panel Replay (0x0b0-0x0b2) and ALPM (0x02e) capabilities,
 * and DP_DOWNSPREAD_CTRL (0x107), whose bit 7 MSA_TIMING_PAR_IGNORE_EN Linux writes only at link training
 * (intel_dp_link_training_set_mode with vrr.flipline set): a panel taken over without a modeset keeps the firmware's
 * value. One AUX read each, in the live window of the base read. */
static void bsxe_display_vrr_dpcd(struct intel_dp *dp, struct bsxe_display_sample *out)
{
	static const struct { uint32_t addr, n; } reads[] = { { 0x2214, 1 }, { 0x070, 1 }, { 0x0b0, 3 }, { 0x02e, 1 },
							       { 0x107, 1 } };
	uint32_t i, at = 0;

	out->vrr_dpcd_rc = 0;
	for (i = 0; i < ARRAY_SIZE(reads); at += reads[i].n, i++) {
		ssize_t n = drm_dp_dpcd_read(&dp->aux, reads[i].addr, out->vrr_dpcd + at, reads[i].n);

		if (n != (ssize_t)reads[i].n && !out->vrr_dpcd_rc)
			out->vrr_dpcd_rc = n < 0 ? (int32_t)n : -EIO;
	}
}

static void bsxe_display_receiver_caps(struct intel_dp *dp, struct bsxe_display_sample *out, int live)
{
	ssize_t n;

	out->dpcd_rc = -ENODATA;
	if (!dp || !dp->dpcd[DP_DPCD_REV])
		return;
	BUILD_BUG_ON(sizeof(dp->dpcd) != sizeof(out->dpcd_cached));
	memcpy(out->dpcd_cached, dp->dpcd, sizeof(out->dpcd_cached));
	out->dpcd_cached_valid = 1;
	if (!live || !out->crtc_active)
		return;
	n = drm_dp_dpcd_read(&dp->aux, DP_DPCD_REV, out->dpcd, sizeof(out->dpcd));
	out->dpcd_rc = n == (ssize_t)sizeof(out->dpcd) ? 0 : (n < 0 ? (int32_t)n : -EIO);
	if (READ_ONCE(bsxe_display_vrr_readout))
		bsxe_display_vrr_dpcd(dp, out);
}

int bsxe_display_sample(struct bsxe_display_sample *out, int live)
{
	struct drm_device *dev = bsxe_kms_drm();
	struct intel_display *display;
	struct intel_connector *conn;
	struct intel_crtc *crtc;
	struct drm_modeset_acquire_ctx ctx;
	struct BsxeKmsBacklight bl;
	intel_wakeref_t wf;
	int ret;

	memset(out, 0, sizeof(*out));
	out->live_rc = -ENODATA;
	out->dpcd_rc = -ENODATA;
	out->vrr_dpcd_rc = -ENODATA;
	if (!dev)
		return -ENODEV;
	display = to_intel_display(dev);
	crtc = intel_crtc_for_pipe(display, PIPE_A);
	if (!crtc)
		return -ENODEV;
	out->valid = 1;
	/* #45 G5: as Linux's readout (hsw_get_pipe_config): only while the transcoder's power domain is on; with the
	 * CRTC off the well can be off, or the DMC in DC5/DC6 */
	with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_TRANSCODER(TRANSCODER_A), wf) {
		out->pipe_powered = 1;
		out->transconf = intel_de_read(display, TRANSCONF(display, TRANSCODER_A));
		out->frame = intel_de_read(display, PIPE_FRMCOUNT_G4X(display, PIPE_A));
		out->trans_htotal = intel_de_read(display, TRANS_HTOTAL(display, TRANSCODER_A));
		out->trans_vtotal = intel_de_read(display, TRANS_VTOTAL(display, TRANSCODER_A));
		if (READ_ONCE(bsxe_display_vrr_readout)) {
			out->vrr_read = 1;
			out->vrr_ctl = intel_de_read(display, TRANS_VRR_CTL(display, TRANSCODER_A));
			out->vrr_vmin = intel_de_read(display, TRANS_VRR_VMIN(display, TRANSCODER_A));
			out->vrr_vmax = intel_de_read(display, TRANS_VRR_VMAX(display, TRANSCODER_A));
			out->vrr_flipline = intel_de_read(display, TRANS_VRR_FLIPLINE(display, TRANSCODER_A));
			out->vrr_status = intel_de_read(display, TRANS_VRR_STATUS(display, TRANSCODER_A));
			out->vrr_push = intel_de_read(display, TRANS_PUSH(display, TRANSCODER_A));
		}
	}
	out->vrr_pushes = __atomic_load_n(&bsxe_display_vrr_pushes[TRANSCODER_A], __ATOMIC_RELAXED);
	out->drrs_downs = __atomic_load_n(&bsxe_display_drrs_downs[PIPE_A], __ATOMIC_RELAXED);
	out->drrs_ups = __atomic_load_n(&bsxe_display_drrs_ups[PIPE_A], __ATOMIC_RELAXED);
	out->drrs_last_ms = (uint32_t)(__atomic_load_n(&bsxe_display_drrs_last_ns[PIPE_A], __ATOMIC_RELAXED) / 1000000);
	out->drrs_now_ms = (uint32_t)((uint64_t)ktime_get_ns() / 1000000);
	/* #684: the pipe interrupt registers are in the pipe's power well (as bsxe_display_ext_sample reads them) */
	with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_PIPE(PIPE_A), wf) {
		out->underrun_isr = !!(intel_de_read(display, GEN8_DE_PIPE_ISR(PIPE_A)) & GEN8_PIPE_FIFO_UNDERRUN);
		/* #763: the cursor registers are in the same well (i9xx_cursor_get_hw_state) */
		out->cur_read = 1;
		out->cur_ctl = intel_de_read(display, CURCNTR(display, PIPE_A));
		out->cur_base = intel_de_read(display, CURBASE(display, PIPE_A));
		out->cur_pos = intel_de_read(display, CURPOS(display, PIPE_A));
	}
	conn = bsxe_display_edp(dev);

	drm_modeset_acquire_init(&ctx, 0);
retry:
	ret = drm_modeset_lock(&crtc->base.mutex, &ctx);
	if (!ret)
		ret = drm_modeset_lock(&dev->mode_config.connection_mutex, &ctx);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret) {
		const struct intel_crtc_state *cs = to_intel_crtc_state(crtc->base.state);

		out->crtc_active = cs->hw.active;
		out->underrun_reported = cs->hw.enable && crtc->cpu_fifo_underrun_disabled;	/* #684 */
		out->crtc_wanted = crtc->base.state->enable && !bsxe_kms_dpms_off(&crtc->base);
		out->hdisplay = (uint32_t)cs->hw.adjusted_mode.crtc_hdisplay;
		out->vdisplay = (uint32_t)cs->hw.adjusted_mode.crtc_vdisplay;
		out->clock_khz = (uint32_t)cs->hw.adjusted_mode.crtc_clock;
		out->port_clock_khz = (uint32_t)cs->port_clock;
		out->lanes = cs->lane_count;
		out->pipe_bpp = (uint32_t)cs->pipe_bpp;
		out->cdclk_khz = (uint32_t)display->cdclk.hw.cdclk;
		out->plane_fb = crtc->base.primary->state && crtc->base.primary->state->fb;
		out->color.plane_format = bsxe_display_plane_format(crtc);
		/* #868: what intel_dp_drrs_compute_config decided for the committed state, and the rate DRRS runs now */
		out->drrs_has = cs->has_drrs;
		mutex_lock(&crtc->drrs.mutex);
		out->drrs_active = intel_drrs_is_active(crtc);
		out->drrs_low = out->drrs_active && crtc->drrs.refresh_rate == DRRS_REFRESH_RATE_LOW;
		mutex_unlock(&crtc->drrs.mutex);
		if (conn && cs->hw.active) {
			const struct drm_display_mode *down = intel_panel_downclock_mode(conn, &cs->hw.adjusted_mode);

			out->drrs_downclock_khz = down ? (uint32_t)down->clock : 0;
		}
		if (conn) {
			const struct intel_panel *panel = &conn->panel;

			out->connector = 1;
			out->connected = conn->base.status == connector_status_connected;
			out->link_good = conn->base.state->link_status == DRM_LINK_STATUS_GOOD;
			out->vbt_panel_type = panel->vbt.panel_type;
			out->vbt_bl_type = panel->vbt.backlight.type;
			out->vbt_bl_pwm_hz = panel->vbt.backlight.pwm_freq_hz;
			out->vbt_bl_min = panel->vbt.backlight.min_brightness;
			out->vbt_bl_controller = (uint32_t)(int32_t)panel->vbt.backlight.controller;
			out->vbt_drrs = panel->vbt.drrs_type;
			out->vbt_vrr = panel->vbt.vrr;
			out->vbt_psr = panel->vbt.psr.enable;
			out->vbt_edp_rate = (uint32_t)panel->vbt.edp.rate;
			out->vbt_edp_lanes = (uint32_t)panel->vbt.edp.lanes;
			out->vbt_edp_bpp = (uint32_t)panel->vbt.edp.bpp;
			bsxe_display_receiver_caps(intel_attached_dp(conn), out, live);
		}
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret)
		return ret;
	bsxe_display_color_read(dev, PIPE_A, TRANSCODER_A, &out->color);	/* #128 X5b-1 */
	if (conn) {
		struct intel_dp *dp = intel_attached_dp(conn);

		if (bsxe_kms_backlight_info(&conn->base, &bl) == 0) {
			out->bl_present = 1;
			out->bl_enabled = bl.enabled;
			out->bl_level = bl.level;
			out->bl_max = bl.max;
			out->bl_kind = bl.kind;
		}
		if (dp) {
			/* #45 G2: as intel_pps.c reads them, under pps_lock (display core power and the PPS mutex); the
			 * PWM words as bxt_get_backlight, for the PCH PWM backlight only */
			with_intel_pps_lock(dp, wf) {
				out->pps_read = 1;
				out->pp_status = intel_de_read(display, PP_STATUS(display, dp->pps.pps_idx));
				out->pp_control = intel_de_read(display, PP_CONTROL(display, dp->pps.pps_idx));
				if (out->bl_present && bl.kind == BSXE_KMS_BACKLIGHT_PWM) {
					u8 c = conn->panel.backlight.controller;

					out->pwm_read = 1;
					out->pwm_ctl = intel_de_read(display, BXT_BLC_PWM_CTL(c));
					out->pwm_freq = intel_de_read(display, BXT_BLC_PWM_FREQ(c));
					out->pwm_duty = intel_de_read(display, BXT_BLC_PWM_DUTY(c));
				}
			}
			out->pps[0] = dp->pps.pps_delays.power_up;
			out->pps[1] = dp->pps.pps_delays.backlight_on;
			out->pps[2] = dp->pps.pps_delays.backlight_off;
			out->pps[3] = dp->pps.pps_delays.power_down;
			out->pps[4] = dp->pps.pps_delays.power_cycle;
			memcpy(out->edp_dpcd, dp->edp_dpcd, sizeof(out->edp_dpcd));
			if (live && out->crtc_active) {
				ssize_t n = drm_dp_dpcd_read(&dp->aux, DP_LANE0_1_STATUS, out->live, sizeof(out->live));

				out->live_rc = n == (ssize_t)sizeof(out->live) ? 0 : (n < 0 ? (int32_t)n : -EIO);
			}
		}
	}
	return 0;
}

/* Linux 7.3 intel_dmc_update_dc6_allowed_count (intel_dmc.c), which the vendored display code predates. Display
 * version 14 and later have no DC6 entry counter, so Linux counts the DC5 entries the DMC firmware makes while DC6
 * is enabled: gen9_set_dc_state calls this with start_tracking before it enables DC6 and without it after it
 * disables DC6 (fork edit E-DISP-DC6-ALLOWED). DC6 is enabled only with the display core initialised, so the DMC
 * program is loaded at every call. Serialised as Linux's dmc->dc6_allowed is: the callers hold
 * power_domains->lock, apart from gen9_set_dc_state's single-threaded init and suspend callers. */
static struct {
	u32 dc5_start, count;
} bsxe_dc6_allowed;

void bsxe_dc6_allowed_update(struct intel_display *display, bool start_tracking);
void bsxe_dc6_allowed_update(struct intel_display *display, bool start_tracking)
{
	u32 dc5;

	if (DISPLAY_VER(display) < 14)
		return;
	dc5 = intel_de_read(display, DG1_DMC_DEBUG_DC5_COUNT);
	if (!start_tracking)
		bsxe_dc6_allowed.count += dc5 - bsxe_dc6_allowed.dc5_start;
	bsxe_dc6_allowed.dc5_start = dc5;
}

/* The live GPU-power sysctl holds the Xe service gate in Open state. Try each
 * display lock once: a modeset or a power transition can make one group busy.
 * Use the eDP capability cache and committed pipe A watermarks, so reading a
 * lit panel needs neither an AUX transfer nor a display-well reference. */
void bsxe_display_idle_text(char *buf, size_t size)
{
	struct drm_device *dev = bsxe_kms_drm();
	struct intel_display *display;
	struct intel_crtc *crtc;
	struct i915_power_domains *domains;
	size_t n = 0;

	if (!dev) {
		scnprintf(buf, size, "display=unavailable");
		return;
	}
	display = to_intel_display(dev);
	crtc = intel_crtc_for_pipe(display, PIPE_A);
	if (crtc && ww_mutex_trylock(&crtc->base.mutex.mutex, NULL)) {
		const struct intel_crtc_state *cs = to_intel_crtc_state(crtc->base.state);
		enum plane_id id;
		u32 planes = 0, reject = 0;

		/* tgl_crtc_can_enable_sagv checks WM0 of each enabled plane. */
		for_each_plane_id_on_crtc(crtc, id) {
			const struct skl_plane_wm *wm = &cs->wm.skl.optimal.planes[id];

			if (wm->wm[0].enable) {
				planes |= BIT(id);
				if (!wm->sagv.wm0.enable)
					reject |= BIT(id);
			}
		}
		n = (size_t)scnprintf(buf, size, "pipe_active=%u vrr=%u psr=%u replay=%u wm_planes=%#x sagv_reject=%#x",
			      cs->hw.active, cs->vrr.enable, cs->has_psr, cs->has_panel_replay, planes, reject);
		ww_mutex_unlock(&crtc->base.mutex.mutex);
	} else {
		n = (size_t)scnprintf(buf, size, "pipe=unavailable");
	}
	if (ww_mutex_trylock(&dev->mode_config.connection_mutex.mutex, NULL)) {
		struct intel_connector *conn = bsxe_display_edp(dev);
		struct intel_dp *dp = conn ? intel_attached_dp(conn) : NULL;

		if (dp)
			n += (size_t)scnprintf(buf + n, size - n, " replay_source=%u replay_sink=%u pr_dpcd=%#x alpm_dpcd=%#x",
				       dp->psr.source_panel_replay_support, dp->psr.sink_panel_replay_support,
				       dp->pr_dpcd, dp->alpm_dpcd);
		else
			n += (size_t)scnprintf(buf + n, size - n, " replay_caps=unavailable");
		ww_mutex_unlock(&dev->mode_config.connection_mutex.mutex);
	} else {
		n += (size_t)scnprintf(buf + n, size - n, " replay_caps=busy");
	}
	n += (size_t)scnprintf(buf + n, size - n, " sagv_param=%d sagv_status=%d sagv_block_us=%u",
		       display->params.enable_sagv, READ_ONCE(display->sagv.status), display->sagv.block_time_us);

	/* intel_display_power_debug uses this same well's domain map and use counts.
	 * The DMC counter at 0x134154 lies outside intel_dmc_wl_check_range. */
	domains = &display->power.domains;
	if (mutex_trylock(&domains->lock)) {
		struct i915_power_well *well = lookup_power_well(display, SKL_DISP_DC_OFF);
		enum intel_display_power_domain domain;

		n += (size_t)scnprintf(buf + n, size - n, " dc_sw=%#x dc_target=%#x dc_off_refs=%d dc_holders=",
			       domains->dc_state, domains->target_dc_state, intel_power_well_refcount(well));
		for_each_power_domain(domain, intel_power_well_domains(well))
			if (domains->domain_use_count[domain])
				n += (size_t)scnprintf(buf + n, size - n, "%u:%d,", domain, domains->domain_use_count[domain]);
		if (intel_dmc_has_payload(display) && !domains->display_core_suspended &&
		    !(domains->dc_state & DC_STATE_EN_DC9))
			scnprintf(buf + n, size - n, " dc5=%u", intel_de_read(display, DG1_DMC_DEBUG_DC5_COUNT));
		mutex_unlock(&domains->lock);
	} else {
		scnprintf(buf + n, size - n, " dc=busy");
	}
}

/* The DC readings of one standby snapshot: DC_STATE_EN, Linux's own record of it, and what Linux 7.3's
 * intel_dmc_debugfs_status_show prints as "DC3 -> DC5 count" and "DC5 -> DC6 allowed count"
 * (intel_dmc_get_dc6_allowed_count). Two MMIO reads at most.
 *
 * Linux reads the DMC counter under a runtime-PM reference, which keeps the device out of DC9. The shim has no
 * runtime PM, so the state is checked here under the same lock that changes it: after a system suspend
 * (intel_power_domains_suspend, then bxt_enable_dc9) the DMC program is unloaded and the counter is not read.
 * DC_STATE_EN is read in every state, as bxt_disable_dc9 reads it. */
static void bsxe_display_standby_dc(struct intel_display *display, struct bsxe_standby_snapshot *out)
{
	struct i915_power_domains *power_domains = &display->power.domains;

	mutex_lock(&power_domains->lock);
	out->dc_state_en = intel_de_read(display, DC_STATE_EN);
	out->dc_state_sw = power_domains->dc_state;
	out->read_ops++;
	out->valid |= BSXE_STANDBY_DC_STATE;
	if (DISPLAY_VER(display) >= 14 && intel_dmc_has_payload(display)) {
		if (!power_domains->display_core_suspended && !(power_domains->dc_state & DC_STATE_EN_DC9)) {
			if (power_domains->dc_state & DC_STATE_EN_UPTO_DC6) {
				bsxe_dc6_allowed_update(display, false);
				out->dmc_dc5_count = bsxe_dc6_allowed.dc5_start;	/* the value it just read */
			} else {
				out->dmc_dc5_count = intel_de_read(display, DG1_DMC_DEBUG_DC5_COUNT);
			}
			out->read_ops++;
			out->valid |= BSXE_STANDBY_DMC_COUNTER;
		}
		out->dmc_dc6_allowed = bsxe_dc6_allowed.count;
		out->valid |= BSXE_STANDBY_DC6_ALLOWED;
	}
	mutex_unlock(&power_domains->lock);
}

/* BigSurfPowerStandbyABI.h: the display half of one standby snapshot. Called by bsxe_standby_snapshot from the
 * service's standby platform function, in thread context; it blocks on the modeset locks for at most one commit and
 * on one AUX transfer. The service has checked that no system suspend is in progress, so the device is in D0.
 *
 * The committed state (active pipes, VRR, PSR, the backlight Linux keeps, link_trained) is read under the modeset
 * locks. The sink's link status is read as intel_dp_needs_link_retrain reads it (intel_dp.c): only on a trained
 * link with PSR off, so a snapshot of the dark panel makes no AUX transfer and does not wake the AUX power well.
 * The bridge's counters are read before the modeset locks, because the bridge takes its head mutex first. */
int bsxe_display_standby_snapshot(struct bsxe_standby_snapshot *out)
{
	struct drm_device *dev = bsxe_kms_drm();
	struct bsxe_kms_standby_record standby;
	struct bsxe_kms_sleep_record sleep;
	struct intel_display *display;
	struct intel_connector *conn;
	struct intel_crtc *crtc, *pipe_a;
	struct drm_modeset_acquire_ctx ctx;
	intel_wakeref_t wf;
	int ret;

	if (!out || !dev)
		return -ENODEV;
	display = to_intel_display(dev);
	pipe_a = intel_crtc_for_pipe(display, PIPE_A);
	if (!pipe_a)
		return -ENODEV;
	conn = bsxe_display_edp(dev);
	if (!conn)
		return -ENODEV;

	bsxe_kms_flip_counts(0, &out->flip_count, &out->flip_failed);
	bsxe_kms_standby_result(&standby);
	out->standby_exits = standby.exits;
	out->standby_held = standby.held;
	out->first_flip = standby.first_flip;
	out->first_flip_rc = standby.first_flip_rc;
	out->first_flip_us = standby.first_flip_us;
	out->valid |= BSXE_STANDBY_FLIPS;
	bsxe_kms_sleep_result(&sleep);
	out->fb_asleep = sleep.asleep;
	out->fb_sleeps = sleep.sleeps;
	out->fb_wakes = sleep.wakes;
	out->fb_wake_rc = sleep.wake_rc;
	out->valid |= BSXE_STANDBY_FB_SLEEP;

	drm_modeset_acquire_init(&ctx, 0);
retry_standby:
	ret = drm_modeset_lock(&dev->mode_config.connection_mutex, &ctx);
	for_each_intel_crtc(dev, crtc) {
		if (ret)
			break;
		ret = drm_modeset_lock(&crtc->base.mutex, &ctx);
	}
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry_standby;
	}
	if (!ret) {
		const struct intel_crtc_state *cs = to_intel_crtc_state(pipe_a->base.state);
		const struct intel_panel *panel = &conn->panel;
		struct intel_dp *dp = intel_attached_dp(conn);

		if (!dp) {
			ret = -ENODEV;
			goto unlock_standby;
		}
		out->active_pipes = 0;
		for_each_intel_crtc(dev, crtc)
			if (to_intel_crtc_state(crtc->base.state)->hw.active)
				out->active_pipes |= BIT(crtc->pipe);
		out->crtc_active = cs->hw.active;
		out->vrr_committed = cs->vrr.enable;
		mutex_lock(&dp->psr.lock);
		out->psr_enabled = dp->psr.enabled;
		out->psr_active = dp->psr.active;
		mutex_unlock(&dp->psr.lock);
		out->link_trained = dp->link_trained;
		out->valid |= BSXE_STANDBY_DISPLAY_STATE;
		if (panel->backlight.present) {
			out->backlight_enabled = panel->backlight.enabled;
			out->backlight_level = panel->backlight.level;
			out->backlight_max = panel->backlight.max;
			out->valid |= BSXE_STANDBY_BACKLIGHT;
		}
		out->link_status_rc = 1;
		if (dp->link_trained && !out->psr_enabled) {
			u8 link_status[DP_LINK_STATUS_SIZE];

			out->link_status_rc = drm_dp_dpcd_read_phy_link_status(&dp->aux, DP_PHY_DPRX, link_status);
			out->read_ops++;
			if (!out->link_status_rc) {
				memcpy(out->link_status, link_status, sizeof(out->link_status));
				out->link_ok = dp->link_rate >= 1000000 ?
					       drm_dp_128b132b_lane_channel_eq_done(link_status, dp->lane_count) :
					       drm_dp_channel_eq_ok(link_status, dp->lane_count);
				out->valid |= BSXE_STANDBY_LINK_STATUS;
			}
		}
	}
unlock_standby:
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret)
		return ret;

	with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_TRANSCODER(TRANSCODER_A), wf) {
		out->vrr_hw_enabled = !!(intel_de_read(display, TRANS_VRR_CTL(display, TRANSCODER_A)) &
					 VRR_CTL_VRR_ENABLE);
		out->valid |= BSXE_STANDBY_VRR_REGISTER;
		out->read_ops++;
	}
	bsxe_display_standby_dc(display, out);
	return 0;
}

/* After the standby's DPMS off, before its snapshot: completes what Linux has done by the time its suspend
 * finishes. Run both halves of intel_ddi_tc_encoder_suspend_complete (intel_ddi.c:5015-5016; mainline 5103-5104)
 * through encoder->suspend_complete, which only Type-C DDI encoders set — intel_encoder_link_check_flush_work first so a pending link_check_work cannot run after
 * PHY disconnect and queue a fresh 1 s disconnect, then intel_tc_port_suspend (cancelling link_reset_work and
 * flushing disconnect_phy_work) so XELPDP_TCSS_POWER_REQUEST and its tc_cold_unblock async power-well put release
 * before intel_display_power_flush_work drains the power-well queue and lets gen9_dc_off_power_well_disable enable
 * DC6 (#1052). Unlike system suspend (xe_display_pm_suspend), hotplug IRQs and detection work stay enabled across
 * runtime standby (bsxe_xe_hooks.c:615-620) so a live external-display plug during display sleep is still detected;
 * a physical plug racing entry legitimately re-acquires the PHY. Then intel_dmc_wl_flush_release_work, the one call
 * of the vendored xe_display_pm_runtime_suspend_late without d3cold. Thread context; may sleep for the queued work. */
void bsxe_display_standby_idle(void)
{
	struct drm_device *dev = bsxe_kms_drm();
	struct intel_encoder *encoder;

	if (!dev)
		return;
	/* As intel_encoder_suspend_all (intel_encoder.c): only encoders that set suspend_complete, the Type-C DDI
	 * encoders (intel_ddi.c, intel_ddi_tc_encoder_suspend_complete). intel_encoder_is_tc also matched DP-MST stream
	 * encoders, whose link_check_work is never initialised; flushing it panicked ("mutex used before mtx_init"). */
	for_each_intel_encoder(dev, encoder)
		if (encoder->suspend_complete)
			encoder->suspend_complete(encoder);
	intel_display_power_flush_work(to_xe_device(dev));
	intel_dmc_wl_flush_release_work(to_intel_display(dev));
}

/* #107: what the first lighting of an external sink needs on record. */
static ssize_t bsxe_display_dpcd(struct intel_dp *dp, unsigned int offset, u8 *buf, size_t n)
{
	ssize_t r = drm_dp_dpcd_read(&dp->aux, offset, buf, n);

	return r == (ssize_t)n ? 0 : (r < 0 ? r : -EIO);
}

int bsxe_display_ext_sample(uint32_t slot, struct bsxe_display_ext *out, int live)
{
	struct drm_device *dev = bsxe_kms_drm();
	struct drm_connector *c = dev && slot ? bsxe_kms_slot_connector_get(slot) : NULL;
	enum transcoder cpu_transcoder = INVALID_TRANSCODER;
	struct intel_digital_port *dig_port;
	struct drm_modeset_acquire_ctx ctx;
	struct intel_encoder *encoder;
	struct intel_display *display;
	struct intel_crtc *crtc = NULL;
	struct intel_dp *dp;
	intel_wakeref_t wf;
	int ret = -ENODEV, i;

	memset(out, 0, sizeof(*out));
	out->port = out->tc_port = out->pipe = out->sec_pipe = -1;
	out->live_rc = out->live_health_rc = out->live_lttpr_rc = -ENODATA;
	if (!c)
		return -ENODEV;
	if (c->connector_type != DRM_MODE_CONNECTOR_DisplayPort)
		goto out_put;
	dp = intel_attached_dp(to_intel_connector(c));
	if (!dp)
		goto out_put;
	display = to_intel_display(dev);
	dig_port = dp_to_dig_port(dp);
	encoder = &dig_port->base;
	out->valid = 1;
	out->connector_id = c->base.id;
	out->mst_stream = bsxe_kms_connector_mst(c);
	out->mst_detect = (uint32_t)dp->mst_detect;
	out->mst_active = dp->is_mst;
	if (c->path_blob_ptr && c->path_blob_ptr->data) {
		size_t n = min_t(size_t, c->path_blob_ptr->length, sizeof(out->mst_path) - 1);

		memcpy(out->mst_path, c->path_blob_ptr->data, n);
		out->mst_path[n] = '\0';
	}
	out->port = encoder->port;
	if (intel_encoder_is_tc(encoder)) {
		out->tc_port = intel_encoder_to_tc(encoder);
		out->tc_mode = intel_tc_port_in_dp_alt_mode(dig_port) ? BSXE_DISPLAY_TC_DP_ALT :
			       intel_tc_port_in_tbt_alt_mode(dig_port) ? BSXE_DISPLAY_TC_TBT_ALT :
			       intel_tc_port_in_legacy_mode(dig_port) ? BSXE_DISPLAY_TC_LEGACY :
			       BSXE_DISPLAY_TC_DISCONNECTED;
	}
	out->dbuf_slices = DISPLAY_INFO(display)->dbuf.slice_mask;
	out->pipe_mask = DISPLAY_RUNTIME_INFO(display)->pipe_mask;
	out->has_dsc = DISPLAY_RUNTIME_INFO(display)->has_dsc;
	/* written by the switch before the bridge's first commit, as the debugfs files write them */
	out->force_dsc_en = dp->force_dsc_en;
	out->force_dsc_bpc = (uint32_t)dp->force_dsc_bpc;
	if (encoder->port >= 0 && encoder->port < I915_MAX_PORTS) {
		out->fec_waits = READ_ONCE(bsxe_display_fec_waits[encoder->port].waits);
		out->fec_wait_first = READ_ONCE(bsxe_display_fec_waits[encoder->port].ret);
	}
	with_intel_display_power(to_xe_device(dev), POWER_DOMAIN_DISPLAY_CORE, wf) {
		/* the fuse registers intel_display_device_info_runtime_init reads (display version 9+ and 20+) */
		out->dfsm = intel_de_read(display, SKL_DFSM);
		out->de_cap = intel_de_read(display, XE2LPD_DE_CAP);
		if (out->tc_port >= 0) {
			out->tcss_ddi_status = intel_de_read(display, TCSS_DDI_STATUS(out->tc_port));
			out->pica_isr = intel_de_read(display, PICAINTERRUPT_ISR);
		}
		out->mbus_ctl = intel_de_read(display, MBUS_CTL);
		for (i = 0; i < 4; i++)
			if (out->dbuf_slices & BIT(i))
				out->dbuf_ctl[i] = intel_de_read(display, DBUF_CTL_S(i));
	}

	drm_modeset_acquire_init(&ctx, 0);
retry:
	crtc = NULL;
	ret = drm_modeset_lock(&dev->mode_config.connection_mutex, &ctx);
	if (!ret && c->state->crtc) {
		crtc = to_intel_crtc(c->state->crtc);
		ret = drm_modeset_lock(&crtc->base.mutex, &ctx);
	}
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret) {
		out->connected = c->status == connector_status_connected;
		out->cdclk_khz = display->cdclk.hw.cdclk;
		out->cdclk_vco_khz = display->cdclk.hw.vco;
		out->cdclk_joined_mbus = display->cdclk.hw.joined_mbus;
		if (crtc) {
			const struct intel_crtc_state *cs = to_intel_crtc_state(crtc->base.state);

			out->pipe = crtc->pipe;
			out->crtc_active = cs->hw.active;
			out->clock_khz = (uint32_t)cs->hw.adjusted_mode.crtc_clock;
			out->hdisplay = (uint32_t)cs->hw.adjusted_mode.crtc_hdisplay;
			out->vdisplay = (uint32_t)cs->hw.adjusted_mode.crtc_vdisplay;
			out->port_clock_khz = (uint32_t)cs->port_clock;
			out->lanes = cs->lane_count;
			out->pipe_bpp = (uint32_t)cs->pipe_bpp;
			out->dsc = cs->dsc.compression_enable;
			out->dsc_bpp_x16 = (uint32_t)cs->dsc.compressed_bpp_x16;
			out->dsc_slices = cs->dsc.slice_count;
			out->dsc_streams = (uint32_t)cs->dsc.num_streams;
			out->dsc_bpc = cs->dsc.config.bits_per_component;
			out->fec = cs->fec_enable;
			out->joiner_pipes = cs->joiner_pipes;
			out->color.plane_format = bsxe_display_plane_format(crtc);
			/* #127 X4: the pipes this head runs on; a joiner secondary's state and crtc fields change only in a
			 * modeset of its primary, which holds this CRTC's lock (intel_joiner_add_affected_crtcs) */
			if (cs->hw.enable) {
				struct intel_crtc *pc;

				out->joined_pipes = intel_crtc_joined_pipe_mask(cs);
				for_each_intel_crtc_in_pipe_mask(dev, pc, out->joined_pipes) {
					if (pc->pipe != crtc->pipe && out->sec_pipe < 0)
						out->sec_pipe = pc->pipe;
					if (pc->cpu_fifo_underrun_disabled)
						out->underrun_reported |= 1u << pc->pipe;
				}
			}
			out->output_format = cs->output_format;
			out->has_audio = cs->has_audio;
			if (cs->hw.active)
				cpu_transcoder = cs->cpu_transcoder;
		}
		/* written by Linux's detect and link training under connection_mutex */
		out->link_rate = (uint32_t)dp->link_rate;
		out->link_lanes = dp->lane_count;
		out->link_trained = dp->link_trained;
		out->sink_count = dp->sink_count;
		out->max_link_rate = (uint32_t)dp->link.max_rate;
		out->max_link_lanes = (uint32_t)dp->link.max_lane_count;
		out->max_sink_lanes = (uint32_t)dp->max_sink_lane_count;
		out->num_sink_rates = (uint32_t)min(dp->num_sink_rates, 8);
		for (i = 0; i < (int)out->num_sink_rates; i++)
			out->sink_rates[i] = dp->sink_rates[i];
		out->num_source_rates = (uint32_t)dp->num_source_rates;
		if (dp->num_source_rates > 0 && dp->source_rates)
			out->max_source_rate = (uint32_t)dp->source_rates[dp->num_source_rates - 1];
		memcpy(out->dpcd, dp->dpcd, sizeof(out->dpcd));
		memcpy(out->dsc_dpcd, to_intel_connector(c)->dp.dsc_dpcd, sizeof(out->dsc_dpcd));
		out->fec_capability = to_intel_connector(c)->dp.fec_capability;
		memcpy(out->lttpr_common_caps, dp->lttpr_common_caps, sizeof(out->lttpr_common_caps));
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	if (ret)
		goto out_put;
	if (crtc && cpu_transcoder != INVALID_TRANSCODER) {
		struct bsxe_kms_sdp_record sdp;

		bsxe_kms_sdp_result(slot, &sdp);
		with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_TRANSCODER(cpu_transcoder), wf) {
			out->pipe_powered = 1;
			out->transconf = intel_de_read(display, TRANSCONF(display, cpu_transcoder));
			out->frame = intel_de_read(display, PIPE_FRMCOUNT_G4X(display, crtc->pipe));
			/* dp_tp_ctl_reg/dp_tp_status_reg on display 12+; the DIP control hsw_write_infoframe sets for the PPS */
			out->dp_tp_ctl = intel_de_read(display, TGL_DP_TP_CTL(display, cpu_transcoder));
			out->dp_tp_status = intel_de_read(display, TGL_DP_TP_STATUS(display, cpu_transcoder));
			out->dip_ctl = intel_de_read(display, HSW_TVIDEO_DIP_CTL(display, cpu_transcoder));
			if ((out->dip_ctl & VIDEO_DIP_ENABLE_GMP_HSW) || sdp.valid) {
				out->gmp_read = 1;
				for (i = 0; i < 9; i++)
					out->gmp[i] = intel_de_read(display, HSW_TVIDEO_DIP_GMP_DATA(display, cpu_transcoder, i));
			}
			if (out->dip_ctl & VIDEO_DIP_ENABLE_VSC_HSW) {
				out->vsc_read = 1;
				for (i = 0; i < 9; i++)
					out->vsc[i] = intel_de_read(display, HSW_TVIDEO_DIP_VSC_DATA(display, cpu_transcoder, i));
			}
			if (READ_ONCE(bsxe_display_vrr_readout)) {	/* #843: as slot 0's (bsxe_display_sample) */
				out->vrr_read = 1;
				out->vrr_ctl = intel_de_read(display, TRANS_VRR_CTL(display, cpu_transcoder));
				out->vrr_vmin = intel_de_read(display, TRANS_VRR_VMIN(display, cpu_transcoder));
				out->vrr_vmax = intel_de_read(display, TRANS_VRR_VMAX(display, cpu_transcoder));
				out->vrr_flipline = intel_de_read(display, TRANS_VRR_FLIPLINE(display, cpu_transcoder));
				out->vrr_status = intel_de_read(display, TRANS_VRR_STATUS(display, cpu_transcoder));
				out->vrr_push = intel_de_read(display, TRANS_PUSH(display, cpu_transcoder));
			}
		}
		if ((unsigned int)cpu_transcoder < ARRAY_SIZE(bsxe_display_vrr_pushes))
			out->vrr_pushes = __atomic_load_n(&bsxe_display_vrr_pushes[cpu_transcoder], __ATOMIC_RELAXED);
		/* #126 X3: the registers intel_dsc_enable and intel_dsc_pps_configure write, under the domain
		 * intel_dsc_get_config takes (intel_dsc_power_domain: the pipe's own on display 12+) */
		with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_PIPE(crtc->pipe), wf) {
			static const u8 pps[14] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 16, 17, 18 };

			out->dsc_powered = 1;
			out->dss_ctl1 = intel_de_read(display, ICL_PIPE_DSS_CTL1(crtc->pipe));
			out->dss_ctl2 = intel_de_read(display, ICL_PIPE_DSS_CTL2(crtc->pipe));
			for (i = 0; i < 14; i++) {
				out->dsc_pps[0][i] = intel_de_read(display, ICL_DSC0_PPS(crtc->pipe, pps[i]));
				out->dsc_pps[1][i] = intel_de_read(display, ICL_DSC1_PPS(crtc->pipe, pps[i]));
			}
		}
		/* #128 X5b-1: the head's depth registers; the joiner secondary's pipe below (the transcoder is the primary's) */
		bsxe_display_color_read(dev, crtc->pipe, cpu_transcoder, &out->color);
		if (out->sec_pipe >= 0)
			bsxe_display_color_read(dev, (enum pipe)out->sec_pipe, INVALID_TRANSCODER, &out->sec_color);
		/* #127 X4: the joiner secondary's DSC registers, which intel_dsc_enable writes for each joined pipe */
		if (out->sec_pipe >= 0) {
			enum pipe sec = (enum pipe)out->sec_pipe;

			with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_PIPE(sec), wf) {
				static const u8 pps[14] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 16, 17, 18 };

				out->sec_dsc_powered = 1;
				out->sec_dss_ctl1 = intel_de_read(display, ICL_PIPE_DSS_CTL1(sec));
				out->sec_dss_ctl2 = intel_de_read(display, ICL_PIPE_DSS_CTL2(sec));
				for (i = 0; i < 14; i++) {
					out->sec_dsc_pps[0][i] = intel_de_read(display, ICL_DSC0_PPS(sec, pps[i]));
					out->sec_dsc_pps[1][i] = intel_de_read(display, ICL_DSC1_PPS(sec, pps[i]));
				}
			}
		}
		/* #127 X4: each joined pipe's live FIFO underrun bit; the pipe interrupt registers are in the pipe's
		 * power well (gen8_irq_power_well_post_enable resets them), so only a powered pipe is read */
		for (i = 0; i < I915_MAX_PIPES; i++) {
			if (!(out->joined_pipes & (1u << i)))
				continue;
			with_intel_display_power_if_enabled(to_xe_device(dev), POWER_DOMAIN_PIPE((enum pipe)i), wf) {
				out->underrun_powered |= 1u << i;
				if (intel_de_read(display, GEN8_DE_PIPE_ISR((enum pipe)i)) & GEN8_PIPE_FIFO_UNDERRUN)
					out->underrun_isr |= 1u << i;
			}
		}
	}
	/* an external sink answers AUX without a lit CRTC (Linux's detect reads it so); intel_dp_aux_xfer takes the
	 * port's lock and AUX power itself */
	if (live && out->connected) {
		ssize_t r = bsxe_display_dpcd(dp, DP_LINK_BW_SET, out->live_link_set, sizeof(out->live_link_set));

		if (!r)
			r = bsxe_display_dpcd(dp, DP_SINK_COUNT, out->live_status, sizeof(out->live_status));
		if (!r)
			r = bsxe_display_dpcd(dp, DP_SET_POWER, &out->live_power, 1);
		if (!r)
			r = bsxe_display_dpcd(dp, DP_DP13_DPCD_REV, out->live_ext_caps, sizeof(out->live_ext_caps));
		if (!r)
			r = bsxe_display_dpcd(dp, DP_DP13_DPCD_REV + 0x10, out->live_ext_2210, sizeof(out->live_ext_2210));
		out->live_rc = (int32_t)r;
		/* #126 X3: what intel_dp_sink_set_fec_ready and intel_dp_sink_enable_decompression wrote, and the FEC
		 * status wait_for_fec_detected polls */
		r = bsxe_display_dpcd(dp, DP_FEC_CONFIGURATION, &out->live_fec_config, 1);
		if (!r)
			r = bsxe_display_dpcd(dp, DP_DSC_ENABLE, &out->live_dsc_enable, 1);
		if (!r)
			r = bsxe_display_dpcd(dp, DP_FEC_STATUS, out->live_fec_status, sizeof(out->live_fec_status));
		out->live_dsc_rc = (int32_t)r;
		/* #127 X4: the same FEC status as the LTTPR in front of the sink keeps it (the XDR's link has one in
		 * non-transparent mode, dpcd-f0000), read as the DPRX's: whether the repeater saw the decode-enable and
		 * decode-disable sequences the sink did or did not report */
		if (drm_dp_lttpr_count(dp->lttpr_common_caps) > 0) {
			r = bsxe_display_dpcd(dp, DP_FEC_STATUS_PHY_REPEATER1, out->live_lttpr_fec_status,
					      sizeof(out->live_lttpr_fec_status));
			if (!r)
				r = bsxe_display_dpcd(dp, DP_FEC_CAPABILITY_PHY_REPEATER1, &out->live_lttpr_fec_cap, 1);
			out->live_lttpr_rc = (int32_t)r;
		} else {
			out->live_lttpr_rc = -ENODEV;
		}
		/* #127 X4: the sink's health, read only (no Linux helper reads these as a block; drm_dp_dpcd_read is
		 * what intel_dp_get_link_status and the debugfs files use) */
		r = bsxe_display_dpcd(dp, DP_LANE0_1_STATUS, out->live_lane_status, sizeof(out->live_lane_status));
		if (!r)
			r = bsxe_display_dpcd(dp, 0x20f, &out->live_dsc_status, 1);	/* DSC_STATUS, not named in drm_dp.h */
		if (!r)
			r = bsxe_display_dpcd(dp, 0x210, out->live_symbol_errors, sizeof(out->live_symbol_errors));
		if (!r)
			r = bsxe_display_dpcd(dp, DP_SINK_COUNT_ESI, out->live_esi, sizeof(out->live_esi));
		out->live_health_rc = (int32_t)r;
	}
	ret = 0;
out_put:
	bsxe_kms_slot_connector_put(c);
	return ret;
}
