/* SPDX-License-Identifier: MIT */
/*
 * #47 xe internal I3: between the xe-side
 * display glue (glue/xe/bsxe_display_xe.c, i915/xe types) and the XNU side (glue/xnu/display/bsxe_display_xnu.cpp).
 * Build profile disp only. Plain C with <stdint.h> types.
 */
#ifndef BSXE_DISPLAY_H
#define BSXE_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

/* xe_display.c's steps (fork edit E-DISP-STEP calls bsxe_display_step with these) */
#define BSXE_DISPLAY_STEP_NOIRQ   1	/* xe_display_init_noirq begins: OpRegion, VBT, DMC, power wells, CDCLK */
#define BSXE_DISPLAY_STEP_NOACCEL 2	/* xe_display_init_noaccel begins: outputs, readout, sanitize, initial plane */
#define BSXE_DISPLAY_STEP_INIT    3	/* xe_display_init begins: gate GD, then the initial commit */
#define BSXE_DISPLAY_STEP_DONE    4	/* intel_display_driver_probe returned rc */
#define BSXE_DISPLAY_STEP_FINI    5	/* xe_display_fini: Linux tears the display down */
#define BSXE_DISPLAY_STEP_REGISTERED 6	/* sub-stage U: xe_display_register returned; every thread has display access */

/* The initial commit of intel_display_driver_probe (stage 4; fork edit E-DISP-COMMIT): what the check decided for
 * the active CRTC (intel_crtc_needs_modeset, intel_crtc_needs_fastset), or none before it ran. */
#define BSXE_DISPLAY_COMMIT_NONE    0
#define BSXE_DISPLAY_COMMIT_PLANES  1	/* planes only: neither a modeset nor a fastset */
#define BSXE_DISPLAY_COMMIT_FASTSET 2
#define BSXE_DISPLAY_COMMIT_MODESET 3

/* #128 X5b-1 (PLAN-x5b.md stage X5b-1 item 7): what decides the scanout and wire depth of one pipe. pipe_read 1: the
 * pipe's power domain was on and PLANE_CTL, PLANE_COLOR_CTL, PLANE_STRIDE of its primary plane (plane 1), PIPE_MISC,
 * GAMMA_MODE and CSC_MODE were read; tran_read 1: the transcoder's domain was on and TRANS_DDI_FUNC_CTL (bpc in bits
 * 22:20) and TRANS_MSA_MISC (MISC0 bpc in bits 7:5) were read. plane_format: the DRM FourCC of the framebuffer of the
 * committed primary plane state (0 none), read under the CRTC lock. */
struct bsxe_display_color {
	uint32_t pipe_read, plane_ctl, plane_color_ctl, plane_stride, pipe_misc, gamma_mode, csc_mode;
	uint32_t tran_read, ddi_func_ctl, msa_misc;
	uint32_t plane_format;
};

/* What the report and the dark timer read from Linux's state (one pipe A / eDP-1 sample). */
struct bsxe_display_sample {
	uint32_t valid;				/* 1: xe probed display and pipe A exists */
	uint32_t crtc_active, transconf, link_good, frame;
	uint32_t hdisplay, vdisplay, clock_khz;
	uint32_t port_clock_khz, lanes, pipe_bpp, cdclk_khz;
	uint32_t plane_fb;			/* the primary plane has a framebuffer */
	uint32_t connector, connected;		/* eDP-1 exists; its status */
	uint32_t bl_present, bl_enabled, bl_level, bl_max, bl_kind;
	/* VBT as Linux parsed it (connector->panel.vbt) */
	int32_t vbt_panel_type;
	uint32_t vbt_bl_type, vbt_bl_pwm_hz, vbt_bl_min, vbt_bl_controller, vbt_drrs, vbt_vrr, vbt_psr;
	uint32_t vbt_edp_rate, vbt_edp_lanes, vbt_edp_bpp;
	/* PPS delays Linux resolved (intel_dp->pps.pps_delays, 100 us units): T1+T3, T8, T9, T10, T11+T12 */
	uint32_t pps[5];
	/* #738: Linux's effective receiver caps at eDP init (possibly the 0x2200 copy), separately
	 * from actual base 0x000-0x00f read only in a live, active-panel diagnostic (dpcd_rc 0).
	 * cached_valid: Linux's cache has a nonzero DPCD revision. eDP cache: 0x700-0x703. */
	uint8_t dpcd_cached[15], dpcd[16], edp_dpcd[4];
	uint32_t dpcd_cached_valid;
	int32_t dpcd_rc;
	/* live link status 0x202-0x207 (read only on request; live_rc 0 when read) */
	int32_t live_rc;
	uint8_t live[6];
	/* #47 R3: TRANS_HTOTAL and TRANS_VTOTAL of transcoder A as read (active - 1 in bits 15:0, total - 1 in 31:16) */
	uint32_t trans_htotal, trans_vtotal;
	/* #45 G5: transcoder A's power domain was on, so transconf, frame and the two totals were read (else 0) */
	uint32_t pipe_powered;
	/* #45 G7: the dark timer's "should be lit": pipe A's CRTC has a mode and no DPMS off is requested */
	uint32_t crtc_wanted;
	/* #45 G2: PP_STATUS, PP_CONTROL of the panel's PPS (pps_idx) and, for the PCH PWM backlight, BXT_BLC_PWM_CTL,
	 * _FREQ, _DUTY of its controller, read under the PPS lock (POWER_DOMAIN_DISPLAY_CORE); *_read 0: not read */
	uint32_t pps_read, pp_status, pp_control;
	uint32_t pwm_read, pwm_ctl, pwm_freq, pwm_duty;
	struct bsxe_display_color color;	/* #128 X5b-1: pipe A, transcoder A */
	/* #684: pipe A's FIFO underrun state, as bsxe_display_ext's for the other heads: GEN8_DE_PIPE_ISR's underrun
	 * bit (read only while pipe A's power domain is on), and intel_crtc->cpu_fifo_underrun_disabled while the CRTC
	 * is enabled (Linux sets it when it reports "CPU pipe A FIFO underrun" and clears it when it enables the pipe,
	 * so 0 says no underrun since the last pipe enable, e.g. the resume's recommit) */
	uint32_t underrun_isr, underrun_reported;
	/* #839 VRR7, only with bsxe_display_set_vrr_readout on (bigsurf-vrr or bigsurf-xe-display-vrr): transcoder A's
	 * TRANS_VRR_CTL, _VMIN, _VMAX, _FLIPLINE, _STATUS and TRANS_PUSH as read under its power domain (vrr_read 1), the
	 * pushes Linux sent on it (E-DISP-VRR-PUSH), and in the live window the panel's DPCD 0x2214, 0x070, 0x0b0-0x0b2,
	 * 0x02e and 0x107 in that order (vrr_dpcd_rc 0: all read, else the first failure; -ENODATA not read) */
	uint32_t vrr_read, vrr_ctl, vrr_vmin, vrr_vmax, vrr_flipline, vrr_status, vrr_push, vrr_pushes;
	int32_t vrr_dpcd_rc;
	uint8_t vrr_dpcd[7];	/* 7 bytes in the 8 the next uint32_t aligns to: the layout after it is unchanged */
	/* #868: pipe A's DRRS. vbt_drrs above is the VBT type (0 none, 1 static, 2 seamless). drrs_has: the committed
	 * crtc state's has_drrs; drrs_active: intel_drrs_is_active (Linux armed DRRS at the last enable); drrs_low: it
	 * runs the low rate now; drrs_downclock_khz: intel_panel_downclock_mode's clock for the active mode (0 none:
	 * DRRS cannot engage on it); switches to low and back (E-DISP-DRRS-COUNT), the last one's time and the sample's,
	 * both in ms of ktime_get_ns (0: never) */
	uint32_t drrs_has, drrs_active, drrs_low, drrs_downclock_khz;
	uint32_t drrs_downs, drrs_ups, drrs_last_ms, drrs_now_ms;
	/* #763: pipe A's cursor plane as the hardware holds it: CURCNTR, CURBASE and CURPOS read under the pipe's power
	 * domain, as i9xx_cursor_get_hw_state reads CURCNTR (cur_read 1; else 0 and not read) */
	uint32_t cur_read, cur_ctl, cur_base, cur_pos;
};

/* #107: an external slot (1..3) as Linux holds it, for the display report. Reads only: the connector and CRTC states
 * under their locks, the DP state Linux cached at detect, TCSS_DDI_STATUS and PICAINTERRUPT_ISR under the display
 * core power domain (as lnl_tc_port_get_max_lane_count and xelpdp_tc_phy_hpd_live_status read them), MBUS_CTL and
 * DBUF_CTL_S, the pipe's TRANSCONF and frame counter under its transcoder's power domain when it is on, and on
 * request the sink's DPCD over AUX while the connector is connected. */
#define BSXE_DISPLAY_TC_NONE 0		/* not a Type-C port */
#define BSXE_DISPLAY_TC_DP_ALT 1
#define BSXE_DISPLAY_TC_TBT_ALT 2
#define BSXE_DISPLAY_TC_LEGACY 3
#define BSXE_DISPLAY_TC_DISCONNECTED 4
struct bsxe_display_ext {
	uint32_t valid;				/* 1: the slot has a DP connector */
	uint32_t connected;			/* connector status */
	int32_t port, tc_port;			/* enum port; enum tc_port (-1: not Type-C) */
	uint32_t tc_mode;			/* BSXE_DISPLAY_TC_*: the mode Linux's TC code holds */
	uint32_t tcss_ddi_status, pica_isr;	/* raw: READY bit 2, HPD ALT 0 / TBT 1, pin assignment 28:25 */
	uint32_t mbus_ctl, dbuf_ctl[4], dbuf_slices;	/* dbuf_slices: DISPLAY_INFO's slice mask */
	uint32_t cdclk_khz, cdclk_vco_khz, cdclk_joined_mbus;
	int32_t pipe;				/* the connector's CRTC's pipe, -1 none */
	uint32_t crtc_active, pipe_powered, transconf, frame;
	uint32_t clock_khz, hdisplay, vdisplay, port_clock_khz, lanes, pipe_bpp;
	uint32_t dsc, joiner_pipes, output_format, has_audio;
	/* Linux's DP topology identity. mst_detect is enum drm_dp_mst_mode; mst_stream marks a dynamic connector created by
	 * intel_dp_mst.c:mst_topology_add_connector. Linux builds its DRM PATH in a 255-byte buffer
	 * (drm_dp_mst_topology.c:mst_add_connector), so this field carries every possible path plus its NUL. */
	uint32_t connector_id, mst_stream, mst_detect, mst_active;
	char mst_path[256];
	/* intel_dp: the trained link, the limits Linux uses for mode validation, the sink's and source's rates */
	uint32_t link_rate, link_lanes, link_trained, sink_count;
	uint32_t max_link_rate, max_link_lanes, max_sink_lanes;
	uint32_t num_sink_rates, num_source_rates, max_source_rate;
	int32_t sink_rates[8];
	uint8_t dpcd[15];			/* 0x000-0x00e as cached (the 0x2200 copy when the sink has one) */
	uint8_t dsc_dpcd[16];			/* 0x060-0x06f */
	uint8_t fec_capability;			/* 0x090 */
	uint8_t lttpr_common_caps[8];		/* 0xf0000-0xf0007 */
	/* live, on request (live_rc 0 when all were read): 0x100-0x101, 0x200-0x207, 0x600, 0x2200-0x220f,
	 * 0x2210-0x2217 (0x2215: 128b/132b link rates) */
	int32_t live_rc;
	uint8_t live_link_set[2], live_status[8], live_power, live_ext_caps[16], live_ext_2210[8];
	/* #126 X3: the display's fuses as intel_display_device_info_runtime_init reads them (SKL_DFSM, XE2LPD_DE_CAP)
	 * and what it kept (pipe mask, has_dsc); intel_dp's DSC debug fields (debugfs i915_dsc_fec_support/_bpc) */
	uint32_t dfsm, de_cap, pipe_mask, has_dsc, force_dsc_en, force_dsc_bpc;
	/* the CRTC state's DSC and FEC choice: compressed bpp in 1/16, slices, VDSC engines per pipe, input bpc */
	uint32_t dsc_bpp_x16, dsc_slices, dsc_streams, dsc_bpc, fec;
	/* what Linux programs for that pipe (intel_vdsc.c, intel_ddi.c, intel_hdmi.c), read when its power domains are
	 * on: DSS_CTL1/2 and the PPS words 0-10, 16-18 of VDSC engines 0 and 1 (POWER_DOMAIN_PIPE, intel_dsc_power_domain
	 * on display 12+), DP_TP_CTL/STATUS and VIDEO_DIP_CTL (POWER_DOMAIN_TRANSCODER) */
	uint32_t dsc_powered, dss_ctl1, dss_ctl2, dsc_pps[2][14];
	uint32_t dp_tp_ctl, dp_tp_status, dip_ctl;
	/* live, on request: DPCD 0x120 (FEC_CONFIGURATION), 0x160 (DSC_ENABLE), 0x280-0x282 (FEC_STATUS, error count) */
	int32_t live_dsc_rc;
	uint8_t live_fec_config, live_dsc_enable, live_fec_status[3];
	/* #127 X4: live, on request, read only, when the cached LTTPR caps count a repeater (-ENODEV otherwise): LTTPR
	 * 1's FEC status 0xf0290-0xf0292 (DP_FEC_STATUS's bits, error count) and FEC capability 0xf0294 */
	int32_t live_lttpr_rc;
	uint8_t live_lttpr_fec_status[3], live_lttpr_fec_cap;
	/* #127 X4: the CRTC state's joined pipe mask (intel_crtc_joined_pipe_mask, pipe bits) and its first joiner
	 * secondary (-1 none) with that pipe's DSS_CTL1/2 and PPS words as for the primary (its own power domain) */
	uint32_t joined_pipes;
	int32_t sec_pipe;
	uint32_t sec_dsc_powered, sec_dss_ctl1, sec_dss_ctl2, sec_dsc_pps[2][14];
	/* every pipe of joined_pipes (pipe bits): powered at the read; GEN8_DE_PIPE_ISR's FIFO underrun bit (the live
	 * condition; IIR is cleared by Linux's handler); intel_crtc->cpu_fifo_underrun_disabled, which Linux sets when it
	 * reports "CPU pipe X FIFO underrun" (intel_fifo_underrun.c:397) and clears when the pipe is enabled again */
	uint32_t underrun_powered, underrun_isr, underrun_reported;
	/* live, on request, read only: DPCD 0x202-0x205 (lane status, align, sink status), 0x20f (DSC status: RC buffer
	 * underrun bit 0, overflow bit 1, chunk length error bit 2), 0x210-0x217 (symbol error count per lane, 15 bits and
	 * valid bit 15; the sink clears a count when it is read), 0x2002-0x2003 (sink count and IRQ vector, ESI) */
	int32_t live_health_rc;
	uint8_t live_lane_status[4], live_dsc_status, live_symbol_errors[8], live_esi[2];
	/* #128 X6e: the GMP data-island slot's nine data words (HSW_TVIDEO_DIP_GMP_DATA, as hsw_read_infoframe reads
	 * them), read with dip_ctl when its GMP enable is set or the bridge holds an SDP for the slot; gmp_read 1 then */
	uint32_t gmp_read, gmp[9];
	/* The VSC data-island slot's nine data words (HSW_TVIDEO_DIP_VSC_DATA, the registers hsw_read_infoframe reads
	 * for DP_SDP_VSC), read when dip_ctl has the VSC enable; vsc_read 1 then. Byte order as on the wire: the four
	 * header bytes, then data bytes 0-31; with colorimetry (HDR10) the header is 00 07 05 13, data byte 16 the
	 * pixel format and colorimetry, byte 17 the dynamic range (bit 7) and bits per colour. */
	uint32_t vsc_read, vsc[9];
	/* #128 X5b-1: the head's pipe and transcoder, and the joiner secondary's pipe (no transcoder of its own) */
	struct bsxe_display_color color, sec_color;
	/* #127 X4: the port's FEC status waits after the transcoder enable (E-DISP-FECRETRY): how many enables with
	 * FEC waited, and the last one's result (0 = FEC live and the sink reported FEC_DECODE_EN_DETECTED;
	 * -ETIMEDOUT otherwise) */
	uint32_t fec_waits;
	int32_t fec_wait_first;
	/* #843 VRR11, only with bsxe_display_set_vrr_readout on: the head transcoder's TRANS_VRR_CTL, _VMIN, _VMAX,
	 * _FLIPLINE, _STATUS and TRANS_PUSH as read under its power domain (vrr_read 1), and the pushes Linux sent on it
	 * (E-DISP-VRR-PUSH) */
	uint32_t vrr_read, vrr_ctl, vrr_vmin, vrr_vmax, vrr_flipline, vrr_status, vrr_push, vrr_pushes;
};

/* #617: the post-CSC LUT Linux last loaded into a pipe's palette (E-DISP-LUTLOADED, intel_color_load_luts). loads:
 * every load of the pipe since boot (modeset, fastset, colour commit; a load without a post-CSC LUT counts too);
 * entries: the LUT's entries per channel (0: none loaded, linear); hash: 32-bit FNV-1a over the LUT as the head's
 * table is laid out (3 x entries little-endian 16-bit values, red, then green, then blue; 0 without a LUT); pick:
 * entries 0, (entries - 1) / 2 and entries - 1 of red, green and blue (511 the middle of 1024, as gamma-want). */
#define BSXE_DISPLAY_LUT_PIPES 4
struct bsxe_display_lut {
	uint32_t loads, entries, hash;
	uint16_t pick[3][3];
};

#ifdef __cplusplus
extern "C" {
#endif
/* glue/xe/bsxe_display_xe.c */
void bsxe_display_set_probe(int on);			/* xe_modparam.probe_display */
/* #617: the records of pipes A..D, copied under the record's lock. Any context. */
void bsxe_display_lut_records(struct bsxe_display_lut out[BSXE_DISPLAY_LUT_PIPES]);
/* intel_initial_commit after its drm_atomic_commit (E-DISP-COMMIT); -EDEADLK (the retry) records nothing. */
struct drm_atomic_state;
void bsxe_display_initial_commit(struct drm_atomic_state *state, int ret);
/* The recorded initial commit: BSXE_DISPLAY_COMMIT_* and its result. */
uint32_t bsxe_display_initial_commit_kind(int32_t *ret);
/* Fills *out from xe's display state under the CRTC and connection locks; live != 0 also reads DPCD link status
 * over AUX while the CRTC is active (an AUX transfer to an eDP panel that is off turns its VDD on). Thread context
 * that may block. -ENODEV without display. */
int bsxe_display_sample(struct bsxe_display_sample *out, int live);
/* #839: the sample's VRR readout on or off (before the first sample); E-DISP-VRR-PUSH's counter. */
void bsxe_display_set_vrr_readout(uint32_t on);
struct bsxe_vrr_push_capture;
void bsxe_display_vrr_pushed(int transcoder, bool cursor);
void bsxe_display_vrr_capture(struct bsxe_vrr_push_capture *capture);
/* #868: E-DISP-DRRS-COUNT's call from intel_drrs_set_state after Linux switched pipe's rate (low 1: to the low rate) */
void bsxe_display_drrs_switched(int pipe, int low);
/* #107: slot 1..3 as struct bsxe_display_ext; -ENODEV before the bridge starts or for a slot without a DP
 * connector. live: also the DPCD reads over AUX when the sink is connected. Thread context that may block. */
int bsxe_display_ext_sample(uint32_t slot, struct bsxe_display_ext *out, int live);
/* glue/xnu/display/bsxe_display_xnu.cpp: xe_display.c's steps (E-DISP-STEP); returns rc (the step's result). At
 * BSXE_DISPLAY_STEP_INIT the worker holds at gate GD when the operator armed it. */
struct xe_device;
int bsxe_display_step(struct xe_device *xe, int step, int rc);
/* #617: a pipe's LUT record changed; queues the publication of BigSurfXeGammaLoaded (a thread call; it returns
 * at once and takes no lock). Called from Linux's LUT load, never on a flip without a colour change. */
void bsxe_display_lut_changed(void);
/* ACPI target read by xe_display.c's suspend_to_idle. S0ix stays in ACPI S0. */
#define BSXE_DISPLAY_SLEEP_S0 0
#define BSXE_DISPLAY_SLEEP_S4 4
void bsxe_display_set_sleep_target(uint32_t state);
/* #683 (glue/xnu/display/bsxe_display_xnu.cpp): 1 pauses the 10 s dark sampler and waits out a running sample;
 * 0 re-arms it while the display is owned. bsxe_sx_suspend pauses it around xe_pm_suspend. */
void bsxe_display_sampler_pause(int on);
#ifdef __cplusplus
}
#endif

#endif
