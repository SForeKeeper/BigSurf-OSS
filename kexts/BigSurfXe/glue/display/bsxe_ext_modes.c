// SPDX-License-Identifier: MIT
/*
 * #627: the Studio Display XDR's 5120x2880 at 69 Hz, 8 bpc on one pipe without DSC. Stage profile disp only; called
 * from intel_dp_get_modes after the EDID's modes (fork edit E-KMS-EXTRA-MODES), so the mode goes through the same
 * validation as every EDID mode (drm_mode_validate_driver, intel_dp_mode_valid) and the bridge's
 * bigsurf-ext-max-khz cap.
 *
 * The XDR's EDID lists 5K at 47.95-60 Hz and 120 Hz and nothing between (#627 findings). 69 Hz is the highest rate
 * whose 24 bpp stream fits HBR3 x4 with 8b/10b (3 240 000 kB/s; 69 Hz needs 3 202 290, 70 Hz 3 249 792) and its
 * clock is under one pipe's maximum dot clock (1 305 600 kHz on display 20). It needs CDCLK 556 800 (clock / 2
 * pixels per clock, xe2lpd_cdclk_table), under the 652 800 maximum.
 *
 * The mode is offered only to a sink whose EDID is Apple's (manufacturer APP), whose range descriptor allows 69 Hz
 * (drm_get_monitor_range; the XDR says 47-120 Hz, the Studio Display 60 Hz) and that lists its own 5120x2880 60 Hz
 * timing. That timing's horizontal timing, vsync width and back porch are kept; the vertical front porch and the
 * clock follow VESA CVT 2.0 reduced blanking v2 at 69 Hz (vblank at least 460 us): vtotal 2975, 1 067 430 kHz.
 *
 * #595: the same sink is also offered 5120x2880 at 118.89 Hz: the sink's own 5K 120 Hz timing (the highest-clock one,
 * 120.042 Hz: htotal 5200, vtotal 3049, so the same porches, joiner and DSC plan) with the clock lowered to
 * 5200 * 3049 * 118.89 Hz = 1 884 977 kHz, inside the range descriptor's 47-120 Hz. CoreDisplay 25G241 gives every mode
 * 3840 or more wide or tall whose 16.16 refresh is at or above 0x770001 (above 119.0 Hz) the lowest score when it picks
 * the default mode (IOFBRebuild 0x7ff80535e4a5-0x7ff80535e4ce), so the 120 Hz timings are never the default; 118.89 Hz
 * (0x76e3d7) is. Its clock is above one pipe's maximum, so the bridge lists it only while the joined pipes are free
 * (#127 X4, #650 X8b), as it does the 120 Hz modes.
 */
#include <linux/list.h>
#include <linux/kernel.h>

#include <drm/drm_connector.h>
#include <drm/drm_modes.h>
#include <drm/drm_property.h>

#define BSXE_EXT_MODES_HZ		69
#define BSXE_EXT_MODES_MIN_VBLANK_NS	460000	/* CVT RB2's minimum vertical blanking */
#define BSXE_EXT_MODES_FAST_MHZ		118890	/* #595: under CoreDisplay's 119.0 Hz default-mode limit */
#define BSXE_EXT_MODES_FAST_TEMPLATE_HZ	120	/* drm_mode_vrefresh of the sink's timings it is derived from */

int bsxe_kms_dp_extra_modes(struct drm_connector *connector);

/* EDID bytes 8-9: the PNP id "APP" (0x0610). */
static bool bsxe_ext_modes_apple(const struct drm_connector *connector)
{
	const struct drm_property_blob *blob = connector->edid_blob_ptr;
	const u8 *edid = blob ? blob->data : NULL;

	return edid && blob->length >= 128 && edid[8] == 0x06 && edid[9] == 0x10;
}

/* Lines of a CVT RB2 frame at `rate` Hz with `vactive` active lines: vactive plus the blanking lines that cover
 * 460 us (CVT 2.0 section 5.4, RB2: V_BLANK = floor(460 / h_period_est) + 1). */
static u32 bsxe_ext_modes_vtotal(u32 vactive, u32 rate)
{
	const u64 frame_ns = 1000000000ull / rate;
	const u64 line_ps = (frame_ns - BSXE_EXT_MODES_MIN_VBLANK_NS) * 1000 / vactive;

	return vactive + (u32)(BSXE_EXT_MODES_MIN_VBLANK_NS * 1000ull / line_ps) + 1;
}

/* #595: 5K at 118.89 Hz on the sink's highest-clock 5K 120 Hz timing, clock lowered; 0 or 1 modes added. */
static int bsxe_ext_modes_fast(struct drm_connector *connector)
{
	const u32 rate_hz = (BSXE_EXT_MODES_FAST_MHZ + 999) / 1000;
	struct drm_display_mode *m, *template = NULL, *mode;

	if (connector->display_info.monitor_range.max_vfreq < rate_hz)
		return 0;
	list_for_each_entry(m, &connector->probed_modes, head) {
		if (m->hdisplay != 5120 || m->vdisplay != 2880 || (m->flags & DRM_MODE_FLAG_INTERLACE))
			continue;
		if (drm_mode_vrefresh(m) == (int)rate_hz)
			return 0;	/* the sink lists a 5K mode at that rate itself */
		if (drm_mode_vrefresh(m) == BSXE_EXT_MODES_FAST_TEMPLATE_HZ && (!template || m->clock > template->clock))
			template = m;
	}
	if (!template)
		return 0;
	mode = drm_mode_duplicate(connector->dev, template);
	if (!mode)
		return 0;
	mode->clock = (int)((u64)template->htotal * template->vtotal * BSXE_EXT_MODES_FAST_MHZ / 1000000);
	mode->type = DRM_MODE_TYPE_DRIVER;	/* not preferred: the sink's preferred timing keeps that role */
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 1;
}

/* #627: 5K at 69 Hz on one pipe; 0 or 1 modes added. */
static int bsxe_ext_modes_one_pipe(struct drm_connector *connector)
{
	struct drm_display_mode *m, *template = NULL, *mode;
	u32 vtotal, vsync, vbp;

	if (connector->display_info.monitor_range.max_vfreq < BSXE_EXT_MODES_HZ)
		return 0;
	list_for_each_entry(m, &connector->probed_modes, head) {
		if (m->hdisplay != 5120 || m->vdisplay != 2880 || (m->flags & DRM_MODE_FLAG_INTERLACE))
			continue;
		if (drm_mode_vrefresh(m) == BSXE_EXT_MODES_HZ)
			return 0;	/* the sink lists it itself */
		if (!template && drm_mode_vrefresh(m) == 60)
			template = m;
	}
	if (!template)
		return 0;
	mode = drm_mode_duplicate(connector->dev, template);
	if (!mode)
		return 0;
	vsync = (u32)(template->vsync_end - template->vsync_start);
	vbp = (u32)(template->vtotal - template->vsync_end);
	vtotal = bsxe_ext_modes_vtotal(template->vdisplay, BSXE_EXT_MODES_HZ);
	mode->vtotal = (u16)vtotal;
	mode->vsync_end = (u16)(vtotal - vbp);
	mode->vsync_start = (u16)(vtotal - vbp - vsync);
	mode->clock = (int)((u64)template->htotal * vtotal * BSXE_EXT_MODES_HZ / 1000);
	mode->type = DRM_MODE_TYPE_DRIVER;	/* not preferred: the sink's 60 Hz stays the default */
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 1;
}

/* Called with mode_config.mutex held from intel_dp_get_modes; returns the number of modes added (0 to 2). */
int bsxe_kms_dp_extra_modes(struct drm_connector *connector)
{
	if (connector->connector_type != DRM_MODE_CONNECTOR_DisplayPort || !bsxe_ext_modes_apple(connector))
		return 0;
	return bsxe_ext_modes_one_pipe(connector) + bsxe_ext_modes_fast(connector);
}
