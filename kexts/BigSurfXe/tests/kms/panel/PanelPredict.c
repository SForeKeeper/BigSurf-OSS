// SPDX-License-Identifier: MIT
// #47/#45 xe internal I1 (PLAN-xe-internal.md section 7.1): runs Linux's own display code on the internal panel's
// inputs and prints what Linux would do with them: fixed modes and connector list from the EDID (drm_edid.c,
// drm_displayid.c, drm_modes.c, intel_panel.c), the link per mode (intel_dp.c rate/lane/bpp selection), link M/N
// and the read-back dot clock (intel_display.c), the CDCLK (intel_cdclk.c), the backlight path
// (intel_backlight.c, intel_dp_aux_backlight.c), the initial-commit kind (T9: intel_dp_initial_fastset_check,
// intel_psr.c) and the claim-commit M/N compare (T10). With --vbt it parses the VBT with intel_bios.c (T5); with
// --regs it reads out and sanitizes the CDCLK from raw words (T4). predict_panel.py pastes the vendored code at the
// ACTUAL_ markers. Inputs are files; anything not given runs as the scenarios printed in the output.
#include "panel_double.h"
#include "bsxe_kms_internal.h"	// bsxe_kms_vrr_f2_floor_hz, F2's floor for a mode

// ACTUAL_HEADERS

// ---- DRM core doubles ---------------------------------------------------------------------------------------
struct drm_device { struct { int mutex; } mode_config; };
struct drm_mode_object { u32 id; };
struct drm_monitor_range_info { u16 min_vfreq, max_vfreq; };
struct drm_luminance_range_info { u32 min_luminance, max_luminance; };
struct hdr_static_metadata { u8 eotf; u8 metadata_type; u16 max_cll, max_fall, min_cll; };
struct hdr_sink_metadata { u32 metadata_type; union { struct hdr_static_metadata hdmi_type1; }; };
struct drm_display_info {
	unsigned int width_mm, height_mm;
	unsigned int bpc;
	u32 color_formats;
	u32 quirks;
	bool non_desktop;
	int max_dsc_bpp;
	u8 mso_stream_count, mso_pixel_overlap;
	struct drm_monitor_range_info monitor_range;
	struct drm_luminance_range_info luminance_range;
	bool is_hdmi, has_audio;
	u32 max_tmds_clock;
	// fields drm_reset_display_info clears
	u8 cea_rev, rgb_quant_range_selectable;
	bool dvi_dual, has_hdmi_infoframe;
	struct { int unused; } hdmi;
	u8 edid_hdmi_rgb444_dc_modes, edid_hdmi_ycbcr444_dc_modes;
	u8 *vics;
	int vics_len;
	u16 source_physical_address;
};
#define CEC_PHYS_ADDR_INVALID 0xffff
struct drm_encoder { struct drm_mode_object base; const char *name; };
struct drm_connector {
	struct drm_device *dev;
	struct drm_mode_object base;
	const char *name;
	int connector_type;
	struct drm_display_info display_info;
	struct list_head modes, probed_modes;
	struct hdr_sink_metadata hdr_sink_metadata;
	struct drm_encoder *encoder;
	u8 eld[128];
};
#define DRM_COLOR_FORMAT_RGB444 (1 << 0)
#define DRM_COLOR_FORMAT_YCBCR444 (1 << 1)
#define DRM_COLOR_FORMAT_YCBCR422 (1 << 2)
#define DRM_COLOR_FORMAT_YCBCR420 (1 << 3)
#define HDMI_STATIC_METADATA_TYPE1 0
#define KHZ2PICOS(a) (1000000000UL / (a))
static inline bool mutex_is_locked(void *m) { (void)m; return true; }

// drm_dp_helper doubles: the DPCD is an array the scenario or the --dpcd file fills.
static u8 g_dpcd[0x2300];	// #843: through 0x2214 (DP_DPRX_FEATURE_ENUMERATION_LIST_CONT_1)
static ssize_t drm_dp_dpcd_read(struct drm_dp_aux *aux, unsigned int off, void *buf, size_t size)
{
	(void)aux;
	if (off + size > sizeof(g_dpcd))
		return -EIO;
	memcpy(buf, g_dpcd + off, size);
	return size;
}
static ssize_t drm_dp_dpcd_readb(struct drm_dp_aux *aux, unsigned int off, u8 *v) { return drm_dp_dpcd_read(aux, off, v, 1); }

// ---- i915 display doubles: Xe2_LPD (display 20), PCH from intel_detect_pch, one eDP on port A -----------------
enum intel_output_format { INTEL_OUTPUT_FORMAT_RGB, INTEL_OUTPUT_FORMAT_YCBCR420, INTEL_OUTPUT_FORMAT_YCBCR444 };
enum intel_output_type { INTEL_OUTPUT_DP = 7, INTEL_OUTPUT_EDP = 8, INTEL_OUTPUT_DP_MST = 11 };
struct intel_display;
struct intel_connector;
struct intel_panel_bl_funcs { const char *name; };
// ACTUAL_TYPES

struct intel_display {
	struct drm_device *drm;
	int ver;
	struct { int enable_dpcd_backlight; int edp_vswing; int panel_use_ssc; int vbt_sdvo_panel_type; int panel_type; } params;
	struct {
		unsigned haswell : 1, haswell_ulx : 1, broadwell : 1, geminilake : 1, broxton : 1, dg2 : 1, ironlake : 1,
			sandybridge : 1, ivybridge : 1, valleyview : 1, cherryview : 1, battlemage : 1, meteorlake : 1,
			alderlake_p : 1, jasperlake : 1, elkhartlake : 1, g4x : 1, i830 : 1, i845g : 1, i85x : 1, i865g : 1,
			pineview : 1, lunarlake : 1, alderlake_s : 1, dg1 : 1, rocketlake : 1, icelake : 1, icelake_port_f : 1;
	} platform;
	struct { const struct intel_cdclk_vals *table; struct intel_cdclk_config hw; int max_cdclk_freq; } cdclk;
	enum intel_pch pch_type;
	struct intel_vbt_data vbt;
};
#define drm_i915_private intel_display
static struct intel_display g_display;
static struct drm_device g_drm;
#define to_intel_display(x) (&g_display)
#define to_i915(x) (&g_display)
#define DISPLAY_VER(d) ((d)->ver)
#define DISPLAY_VERx100(d) ((d)->ver * 100)
#define INTEL_PCH_TYPE(d) ((d)->pch_type)
#define HAS_PCH_LPT(d) ((d)->pch_type == PCH_LPT)
#define HAS_PCH_SPLIT(d) ((d)->pch_type != PCH_NONE)
#define HAS_PCH_IBX(d) ((d)->pch_type == PCH_IBX)
#define HAS_PCH_CPT(d) ((d)->pch_type == PCH_CPT)
#define IS_GEMINILAKE(d) ((d)->platform.geminilake)
#define IS_BROXTON(d) ((d)->platform.broxton)
#define IS_VALLEYVIEW(d) ((d)->platform.valleyview)
#define IS_CHERRYVIEW(d) ((d)->platform.cherryview)
#define IS_DG2(d) ((d)->platform.dg2)
#define IS_BROADWELL(d) ((d)->platform.broadwell)
#define IS_HASWELL(d) ((d)->platform.haswell)
#define IS_BATTLEMAGE(d) ((d)->platform.battlemage)
#define IS_METEORLAKE(d) ((d)->platform.meteorlake)
#define HAS_DOUBLE_BUFFERED_M_N(d) (DISPLAY_VER(d) >= 9 || (d)->platform.broadwell)
#define HAS_CDCLK_SQUASH(d) (DISPLAY_VER(d) >= 14 || (d)->platform.dg2)
#define HAS_DP20(d) (DISPLAY_VER(d) >= 14 || (d)->platform.dg2)
#define HAS_PSR(d) (DISPLAY_VER(d) >= 9)
#define HAS_UNCOMPRESSED_JOINER(d) (DISPLAY_VER(d) >= 13)

struct intel_encoder { struct drm_encoder base; enum port port; enum intel_output_type type; void *devdata; };
struct intel_dp {
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	u8 edp_dpcd[EDP_DISPLAY_CTL_CAP_SIZE];
	u8 psr_dpcd[EDP_PSR_RECEIVER_CAP_SIZE];
	u8 pr_dpcd;
	u8 alpm_dpcd;
	u8 lttpr_common_caps[DP_LTTPR_COMMON_CAP_SIZE];
	struct drm_dp_desc desc;
	struct drm_dp_aux aux;
	const int *source_rates;
	int num_source_rates;
	int sink_rates[DP_MAX_SUPPORTED_RATES];
	int num_sink_rates;
	int common_rates[DP_MAX_SUPPORTED_RATES];
	int num_common_rates;
	bool use_rate_select;
	int max_sink_lane_count;
	struct { int max_rate, max_lane_count, force_lane_count, force_rate; } link;
	bool use_max_params;
	int mso_link_count;
	struct { int max_bpc, min_tmds_clock, max_tmds_clock; } dfp;
	struct {
		bool sink_panel_replay_support, sink_panel_replay_su_support, source_panel_replay_support,
			source_support, sink_psr2_support;
	} psr;
	void *tunnel;
	struct intel_connector *attached_connector;
	bool as_sdp_supported;	// intel_vrr_compute_config: no Adaptive-Sync SDP on the eDP panel (#843: --dp reads it)
};
struct intel_digital_port { struct intel_encoder base; struct intel_dp dp; int max_lanes; };
struct intel_panel {
	const struct drm_edid *fixed_edid;
	struct list_head fixed_modes;
	struct intel_vbt_panel_data vbt;
	struct {
		const struct intel_panel_bl_funcs *funcs, *pwm_funcs;
		void (*power)(struct intel_connector *, bool);
		struct { struct { bool sdr_uses_aux, supports_2084_decode, supports_2020_gamut, supports_segmented_backlight,
			supports_sdp_colorimetry, supports_tone_mapping; } intel_cap; } edp;
	} backlight;
};
struct intel_connector { struct drm_connector base; struct intel_encoder *encoder; struct intel_panel panel; };
static struct intel_digital_port g_dig;
static struct intel_connector g_conn;
#define to_intel_connector(c) container_of(c, struct intel_connector, base)
#define enc_to_intel_dp(e) (&g_dig.dp)
#define dp_to_dig_port(d) (&g_dig)
#define intel_attached_dp(c) (&g_dig.dp)
static bool intel_dp_tunnel_bw_alloc_is_enabled(struct intel_dp *dp) { (void)dp; return false; }
static int drm_dp_tunnel_available_bw(void *t) { (void)t; return 0; }
static int drm_dp_tunnel_max_dprx_rate(void *t) { (void)t; return 0; }
static int drm_dp_tunnel_max_dprx_lane_count(void *t) { (void)t; return 0; }
static bool intel_encoder_is_combo(struct intel_encoder *e) { (void)e; return false; }   // LNL: C10/C20 PHYs
static bool intel_encoder_is_c10phy(struct intel_encoder *e) { return e->port == PORT_A || e->port == PORT_B; }
static int intel_tc_port_max_lane_count(struct intel_digital_port *d) { (void)d; return 4; }   // port A is not Type-C
// #843 --dp: an external DP sink on the same port (its type is the encoder's)
static bool g_dp_sink;
static bool intel_crtc_has_type(const void *s, enum intel_output_type t) { (void)s; return t == (g_dp_sink ? INTEL_OUTPUT_DP : INTEL_OUTPUT_EDP); }

struct drm_crtc { struct drm_device *dev; struct drm_mode_object base; const char *name; };
struct intel_crtc { struct drm_crtc base; int pipe; };
static struct intel_crtc g_crtc = { { &g_drm, { 1 }, "pipe A" }, PIPE_A };
#define to_intel_crtc(c) container_of(c, struct intel_crtc, base)
struct intel_crtc_state {
	struct { struct drm_display_mode adjusted_mode, mode; bool enable; } hw;
	struct { bool mode_changed, connectors_changed, vrr_enabled; struct drm_crtc *crtc; } uapi;
	enum intel_output_format output_format, sink_format;
	int pipe_bpp, port_clock, lane_count, pixel_rate, max_link_bpp_x16;
	bool double_wide, fec_enable, update_m_n, has_drrs;
	u8 joiner_pipes;	// #968 VRR12: BIT(pipe) of each joined pipe (intel_display_types.h)
	struct { bool compression_enable; int compressed_bpp_x16; } dsc;
	struct intel_link_m_n dp_m_n;
	int min_cdclk[8];
	// #121 B1: what intel_vrr_compute_config and _late fill (intel_display_types.h names)
	bool update_lrr;
	u32 mode_flags;
	int framestart_delay;
	struct { bool enable, in_range; int vmin, vmax, flipline, guardband, pipeline_full, vsync_start, vsync_end; } vrr;
	struct { bool enable; u64 cmrr_n, cmrr_m; } cmrr;
	// #868: what can_enable_drrs reads besides vrr.enable (eDP on transcoder A, no PCH encoder, PSR compiled off)
	bool has_psr, has_pch_encoder;
	enum transcoder cpu_transcoder;
};
#define I915_MODE_FLAG_VRR (1 << 6)
#define HAS_LRR(d) (DISPLAY_VER(d) >= 12)
#define HAS_CMRR(d) (DISPLAY_VER(d) >= 20)
#define do_div(n, base) ({ u32 __rem = (u32)((n) % (base)); (n) = (n) / (base); __rem; })
struct link_config_limits {
	int min_rate, max_rate;
	int min_lane_count, max_lane_count;
	struct { int min_bpp, max_bpp; } pipe;
	struct { int min_bpp_x16, max_bpp_x16; } link;
};
struct drm_connector_state { struct drm_connector *connector; struct drm_crtc *crtc; int max_bpc, max_requested_bpc; };
// compute_baseline_pipe_bpp's atomic-state walk over one CRTC with one connector
struct intel_atomic_state { struct { struct drm_device *dev; } base; };
static struct intel_crtc_state *g_cs;
static struct drm_connector_state g_conn_state;
#define intel_atomic_get_new_crtc_state(state, crtc) g_cs
#define for_each_new_connector_in_state(st, conn, cstate, i) \
	for ((i) = 0, (conn) = g_conn_state.connector, (cstate) = &g_conn_state; (i) < 1; (i)++)
#define IS_G4X(d) ((d)->platform.g4x)
// intel_dp.c intel_dp_link_config_init builds the link-training fallback table; the first compute does not read it
static void intel_dp_link_config_init(struct intel_dp *d) { (void)d; }
static inline bool is_power_of_2(unsigned long n) { return n && !(n & (n - 1)); }
static void intel_dp_test_compute_config(struct intel_dp *d, struct intel_crtc_state *s, struct link_config_limits *l)
{ (void)d; (void)s; (void)l; }   // DP compliance test requests only
static int dsc_src_min_compressed_bpp(void) { abort(); }
static int dsc_src_max_compressed_bpp(struct intel_dp *d) { (void)d; abort(); }
static int intel_dp_dsc_sink_min_compressed_bpp(const struct intel_crtc_state *s) { (void)s; abort(); }
static int intel_dp_dsc_sink_max_compressed_bpp(const struct intel_connector *c, const struct intel_crtc_state *s, int b)
{ (void)c; (void)s; (void)b; abort(); }
static int intel_dp_hdmi_compute_bpc(struct intel_dp *d, const struct intel_crtc_state *s, int bpc, bool r)
{ (void)d; (void)s; (void)bpc; (void)r; abort(); }   // eDP has no DFP

// EDID parts this panel does not reach: no CTA extension (so no CEA/HDMI/ELD data), no VESA MSO block.
struct drm_edid;
static void fixup_detailed_cea_mode_clock(struct drm_connector *c, struct drm_display_mode *m) { (void)c; (void)m; }
static void clear_eld(struct drm_connector *c) { (void)c; }
static void drm_parse_cea_ext(struct drm_connector *c, const struct drm_edid *e) { (void)c; (void)e; }
static void drm_update_mso(struct drm_connector *c, const struct drm_edid *e) { (void)c; (void)e; }
static void drm_edid_to_eld(struct drm_connector *c, const struct drm_edid *e) { (void)c; (void)e; }
// CVT modes only come from quirks and range descriptors this harness does not add (inferred modes)
static struct drm_display_mode *drm_cvt_mode(struct drm_device *d, int h, int v, int r, bool rb, bool il, bool m)
{ (void)d; printf("drm_cvt_mode %dx%d@%d reached\n", h, v, r); (void)rb; (void)il; (void)m; abort(); }
static void drm_parse_vesa_mso_data(struct drm_connector *c, const void *b) { (void)c; (void)b; }

// i915 register access: one value table (T4 words); REG_* as i915_reg_defs.h defines them.
typedef struct { u32 reg; } i915_reg_t;
#define _MMIO(r) ((const i915_reg_t){ .reg = (r) })
#define i915_mmio_reg_offset(r) ((r).reg)
#define REG_BIT(n) ((u32)BIT(n))
#define REG_GENMASK(h, l) ((u32)GENMASK(h, l))
#define REG_FIELD_PREP(mask, v) ((u32)((((u32)(v)) << __builtin_ctz(mask)) & (mask)))
#define REG_FIELD_GET(mask, v) ((u32)(((v) & (mask)) >> __builtin_ctz(mask)))
#define _PICK_EVEN(i, a, b) ((a) + (i) * ((b) - (a)))
#define _PIPE(p, a, b) _PICK_EVEN(p, a, b)
#define _PICK(i, ...) (((const u32[]){ __VA_ARGS__ })[i])
static u32 panel_reg_read(u32 offset);
#define intel_de_read(d, r) panel_reg_read(i915_mmio_reg_offset(r))
#define port_name(p) ((p) + 'A')
#define pipe_name(p) ((p) + 'A')

// CDCLK: readout dispatch and the per-pipe minimums of features this panel does not use.
static void bxt_get_cdclk(struct intel_display *display, struct intel_cdclk_config *cfg);
static void intel_update_cdclk(struct intel_display *display);
static void intel_cdclk_dump_config(struct intel_display *d, const struct intel_cdclk_config *c, const char *ctx)
{ (void)d; printf("  linux dbg: %s %u kHz, VCO %u kHz, ref %u kHz, bypass %u kHz\n", ctx, c->cdclk, c->vco, c->ref, c->bypass); }
static u8 intel_cdclk_calc_voltage_level(struct intel_display *d, int cdclk) { (void)d; (void)cdclk; return 0; }
static int hsw_ips_min_cdclk(const struct intel_crtc_state *s) { (void)s; return 0; }
static int intel_audio_min_cdclk(const struct intel_crtc_state *s) { (void)s; return 0; }   // eDP: no audio
static int vlv_dsi_min_cdclk(const struct intel_crtc_state *s) { (void)s; return 0; }
static int intel_vdsc_min_cdclk(const struct intel_crtc_state *s) { (void)s; return 0; }  // DSC off
struct drm_format_info { u8 cpp[4]; };
struct drm_framebuffer { const struct drm_format_info *format; };
struct intel_plane_state { struct { struct drm_framebuffer *fb; } hw; };
struct intel_plane { int id; };
static struct intel_plane g_primary;
#define for_each_intel_plane_on_crtc(dev, crtc, plane) for (plane = &g_primary; plane; plane = NULL)
// unscaled primary plane: plane pixel rate = pipe pixel rate (intel_plane_pixel_rate without a downscale)
static unsigned int intel_plane_pixel_rate(const struct intel_crtc_state *cs, const struct intel_plane_state *ps)
{ (void)ps; return cs->pixel_rate; }

// backlight: the funcs tables by identity; DSI and PPS hooks are not reached for eDP selection
static const struct intel_panel_bl_funcs intel_dp_hdr_bl_funcs = { "Intel HDR AUX" };
static const struct intel_panel_bl_funcs intel_dp_vesa_bl_funcs = { "VESA eDP AUX" };
static const struct intel_panel_bl_funcs pwm_bl_funcs = { "pwm" };
static const struct intel_panel_bl_funcs bxt_pwm_funcs = { "bxt PWM" }, cnp_pwm_funcs = { "PCH PWM (cnp_pwm_funcs)" },
	lpt_pwm_funcs = { "lpt PWM" }, spt_pwm_funcs = { "spt PWM" }, pch_pwm_funcs = { "pch PWM" },
	ext_pwm_funcs = { "ext PWM" }, vlv_pwm_funcs = { "vlv PWM" }, i965_pwm_funcs = { "i965 PWM" },
	i9xx_pwm_funcs = { "i9xx PWM" };
static int intel_dsi_dcs_init_backlight_funcs(struct intel_connector *c) { (void)c; return -ENODEV; }
#define intel_has_quirk(d, q) false
#define QUIRK_NO_PPS_BACKLIGHT_POWER_HOOK 0
static void intel_pps_backlight_power(struct intel_connector *c, bool e) { (void)c; (void)e; }
static void intel_dp_wait_source_oui(struct intel_dp *d) { (void)d; }
#define FDO_BUG_URL "https://drm.pages.freedesktop.org/intel-docs/how-to-file-i915-bugs.html"
// PSR (not Panel Replay) sink caps and SU granularity do not enter T9
static void _psr_init_dpcd(struct intel_dp *d) { (void)d; }
static void intel_dp_get_su_granularity(struct intel_dp *d) { (void)d; }
struct pci_dev;
#define HAS_VRR(d) (DISPLAY_VER(d) >= 11)
#define HAS_AS_SDP(d) (DISPLAY_VER(d) >= 13)	/* intel_display_device.h (#843 --dp) */

// VBT source: intel_bios_get_vbt tries the firmware file, the OpRegion and the option ROM and keeps the first
// VBT intel_bios_is_valid_vbt accepts; here the one source is the --vbt bytes (R0's raw OpRegion VBT).
static const u8 *g_vbt;
static size_t g_vbt_len;
static const struct vbt_header *intel_bios_get_vbt(struct intel_display *display, size_t *sizep)
{
	if (!g_vbt || !intel_bios_is_valid_vbt(display, g_vbt, g_vbt_len))
		return NULL;
	if (sizep)
		*sizep = g_vbt_len;
	return kmemdup(g_vbt, g_vbt_len, GFP_KERNEL);
}
#define HAS_DISPLAY(d) true
#define HAS_DDI(d) (DISPLAY_VER(d) >= 9)
#define IS_DISPLAY_VER(d, a, b) (DISPLAY_VER(d) >= (a) && DISPLAY_VER(d) <= (b))
#define HAS_PCH_TGP(d) ((d)->pch_type == PCH_TGP)
#define HAS_PCH_CNP(d) ((d)->pch_type == PCH_CNP)
#define HAS_LSPCON(d) false
// intel_gmbus.c get_gmbus_pin: only HDMI/DVI DDC pins pass through here; port A is eDP over AUX
static bool intel_gmbus_is_valid_pin(struct intel_display *d, unsigned int pin) { (void)d; return pin != 0; }
static enum phy intel_port_to_phy(struct intel_display *d, enum port p) { (void)d; return (enum phy)p; }
static bool intel_phy_is_tc(struct intel_display *d, enum phy p) { (void)d; return p >= (enum phy)PORT_TC1; }
struct drm_printer { const char *prefix; };
#define DRM_UT_KMS 4
static struct drm_printer drm_dbg_printer(struct drm_device *d, int c, const char *prefix)
{ (void)d; (void)c; return (struct drm_printer){ prefix }; }
#define drm_printf(p, ...) panel_log((p)->prefix, __VA_ARGS__)
struct drm_edid_product_id;
// drm_edid.c: debug print of the PNPID when the panel type is matched; the match result is printed by intel_bios.c
void drm_edid_print_product_id(struct drm_printer *p, const struct drm_edid_product_id *id, bool raw)
{ (void)p; (void)id; (void)raw; }
// display 20 port mask (intel_display_device.c xe2_lpd: ports A, B and TC1-TC4)
static struct { u32 port_mask; } g_runtime = { BIT(PORT_A) | BIT(PORT_B) | BIT(PORT_TC1) | BIT(PORT_TC2) |
	BIT(PORT_TC3) | BIT(PORT_TC4) };
#define DISPLAY_RUNTIME_INFO(d) (&g_runtime)
#define for_each_port_masked(p, mask) for ((p) = PORT_A; (p) < I915_MAX_PORTS; (p)++) if ((mask) & BIT(p))
static int intel_opregion_get_panel_type(struct intel_display *d) { (void)d; return -ENODEV; }
struct intel_panel;
static void parse_mipi_config(struct intel_display *d, struct intel_panel *p) { (void)d; (void)p; }    // DSI only
static void parse_mipi_sequence(struct intel_display *d, struct intel_panel *p) { (void)d; (void)p; }  // DSI only

// #968 VRR12: intel_vrr.c's register access for the joined transcoder stage. Transcoder offsets as display 20 has them
// (intel_display_device.c TGL_TRANSCODER_OFFSETS), DISPLAY_MMIO_BASE 0; writes and reads are logged with the call they
// belong to, reads return the last value written (vrr_mmio_* below).
#define ffs(x) __builtin_ffs(x)
static const u32 g_trans_offsets[] = { 0x60000, 0x61000, 0x62000, 0x63000 };	// TRANSCODER_A-D
#define _MMIO_TRANS2(d, tran, reg) _MMIO(g_trans_offsets[(tran)] - g_trans_offsets[TRANSCODER_A] + (reg))
#define _MMIO_TRANS(tran, a, b) _MMIO(_PICK_EVEN(tran, a, b))	// intel_display_reg_defs.h (_TRANS)
#define upper_32_bits(n) ((u32)((n) >> 32))
#define lower_32_bits(n) ((u32)(n))
struct vrr_mmio_op { char op; u32 reg, val; const char *commit, *role, *fn; };	// op 'w' write, 'r' read, 'p' poll
static struct vrr_mmio_op g_vrr_ops[64];
static int g_vrr_nops;
static bool g_vrr_mmio_on;		// the stage runs: intel_de_read goes to vrr_mmio_read
static const char *g_vrr_commit, *g_vrr_role, *g_vrr_fn;	// the replayed call the next access belongs to
static u32 g_vrr_mmio_reg[32], g_vrr_mmio_val[32];
static int g_vrr_mmio_n;
static u32 *vrr_mmio_slot(u32 reg)
{
	for (int i = 0; i < g_vrr_mmio_n; i++)
		if (g_vrr_mmio_reg[i] == reg)
			return &g_vrr_mmio_val[i];
	if (g_vrr_mmio_n == 32)
		abort();
	g_vrr_mmio_reg[g_vrr_mmio_n] = reg;
	g_vrr_mmio_val[g_vrr_mmio_n] = 0;
	return &g_vrr_mmio_val[g_vrr_mmio_n++];
}
static void vrr_mmio_log(char op, u32 reg, u32 val)
{
	if (g_vrr_nops == 64)
		abort();
	g_vrr_ops[g_vrr_nops++] = (struct vrr_mmio_op){ op, reg, val, g_vrr_commit, g_vrr_role, g_vrr_fn };
}
static void vrr_mmio_write(u32 reg, u32 val)
{
	*vrr_mmio_slot(reg) = val;
	vrr_mmio_log('w', reg, val);
}
static u32 vrr_mmio_read(u32 reg)
{
	u32 val = *vrr_mmio_slot(reg);

	vrr_mmio_log('r', reg, val);
	return val;
}
static u32 vrr_mmio_rmw(u32 reg, u32 clear, u32 set)
{
	u32 old = vrr_mmio_read(reg);

	vrr_mmio_write(reg, (old & ~clear) | set);
	return old;
}
// TRANS_VRR_STATUS: the transcoder has left VRR by the first poll (VRR_EN_LIVE reads 0)
static int vrr_mmio_wait_for_clear(u32 reg, u32 mask, unsigned int ms)
{
	(void)ms;
	vrr_mmio_log('p', reg, mask);
	return 0;
}
#define intel_de_write(d, r, v) vrr_mmio_write(i915_mmio_reg_offset(r), (v))
#define intel_de_rmw(d, r, c, s) vrr_mmio_rmw(i915_mmio_reg_offset(r), (c), (s))
#define intel_de_wait_for_clear(d, r, m, ms) vrr_mmio_wait_for_clear(i915_mmio_reg_offset(r), (m), (ms))
// E-DISP-VRR-PUSH's report counter (glue/xe/bsxe_display_xe.c)
static int g_vrr_pushed[4];
void bsxe_display_vrr_pushed(int transcoder, bool cursor) { (void)cursor; g_vrr_pushed[transcoder]++; }
// E-DISP-VRR-PUSH's question to the bridge (glue/xe/bsxe_kms_bridge.c bsxe_kms_push_held): true while a flip's
// push is left to the bridge's timer, which the "held" commit below replays.
static bool g_vrr_held;
bool bsxe_kms_push_held(struct drm_crtc *crtc) { (void)crtc; return g_vrr_held; }

// ACTUAL_CODE

// intel_cdclk.c's intel_update_cdclk calls display->funcs.cdclk->get_cdclk, bxt_get_cdclk on display 20
static void intel_update_cdclk(struct intel_display *display) { bxt_get_cdclk(display, &display->cdclk.hw); }

// the primary plane's minimum CDCLK (plane->min_cdclk = glk_plane_min_cdclk on display >= 10), XRGB8888
static int glk_plane_min_cdclk_rate(const struct intel_crtc_state *cs)
{
	static const struct drm_format_info xrgb8888 = { { 4 } };
	struct drm_framebuffer fb = { &xrgb8888 };
	struct intel_plane_state ps = { { &fb } };
	return glk_plane_min_cdclk(cs, &ps);
}

// ACTUAL_VBT

static void print_mode(const char *tag, const struct drm_display_mode *m)
{
	printf("  %-10s %ux%u@%d clock %d kHz  h %d %d %d %d  v %d %d %d %d  flags 0x%x type 0x%x\n", tag,
	       m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), m->clock, m->hdisplay, m->hsync_start, m->hsync_end,
	       m->htotal, m->vdisplay, m->vsync_start, m->vsync_end, m->vtotal, m->flags, m->type);
}

static struct drm_edid g_edid;
static const struct intel_bios_encoder_data *g_devdata;

static void vbt_defaults_stage(void)
{
	g_conn.panel.vbt.panel_type = -1;
	init_vbt_panel_defaults(&g_conn.panel);
}

// xe_display_init_noirq -> intel_bios_init; intel_edp_init_connector -> intel_bios_init_panel_early (before the
// EDID is read) and intel_bios_init_panel_late (with it, for the PNPID panel type)
static void vbt_stage(const u8 *vbt, size_t len)
{
	printf("== VBT (%zu bytes) through intel_bios.c\n", len);
	g_vbt = vbt;
	g_vbt_len = len;
	intel_bios_init(&g_display);
	g_devdata = intel_bios_encoder_data_lookup(&g_display, PORT_A);
	g_dig.base.devdata = (void *)g_devdata;
	g_conn.panel.vbt.panel_type = -1;
	intel_bios_init_panel_early(&g_display, &g_conn.panel, g_devdata);
}

static void vbt_late_stage(void)
{
	const struct intel_vbt_panel_data *v = &g_conn.panel.vbt;
	if (!g_vbt)
		return;
	intel_bios_init_panel_late(&g_display, &g_conn.panel, g_devdata, &g_edid);
	printf("== VBT result: version %u, panel_type %d\n", g_display.vbt.version, v->panel_type);
	if (g_devdata)
		printf("  port A child: device_type 0x%04x, DP max link rate %d, max lanes %d, eDP %s\n",
		       g_devdata->child.device_type, intel_bios_dp_max_link_rate(g_devdata),
		       intel_bios_dp_max_lane_count(g_devdata), str_yes_no(intel_bios_encoder_supports_edp(g_devdata)));
	else
		printf("  no child device for port A\n");
	printf("  backlight: present %d type %d controller %d pwm %u Hz min %u active_low %d\n", v->backlight.present,
	       v->backlight.type, v->backlight.controller, v->backlight.pwm_freq_hz, v->backlight.min_brightness,
	       v->backlight.active_low_pwm);
	printf("  drrs_type %d (0 none, 1 static, 2 seamless), seamless min refresh %u, vrr %d\n", v->drrs_type,
	       v->seamless_drrs_min_refresh_rate, v->vrr);
	printf("  eDP: max_link_rate %d rate %d lanes %d bpp %d dsc_disable %d; PPS t1_t3 %u t8 %u t9 %u t10 %u t11_t12 %u\n",
	       v->edp.max_link_rate, v->edp.rate, v->edp.lanes, v->edp.bpp, v->edp.dsc_disable, v->edp.pps.power_up,
	       v->edp.pps.backlight_on, v->edp.pps.backlight_off, v->edp.pps.power_down, v->edp.pps.power_cycle);
	printf("  PSR: enable %d full_link %d idle_frames %d\n", v->psr.enable, v->psr.full_link, v->psr.idle_frames);
	if (v->lfp_vbt_mode)
		print_mode("vbt mode", v->lfp_vbt_mode);
}

static void usage(void) __attribute__((noreturn));
// ---- inputs ------------------------------------------------------------------------------------------------------
static u8 *read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	u8 *buf;
	long n;
	if (!f) { perror(path); exit(2); }
	fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
	buf = malloc(n ? n : 1);
	if (fread(buf, 1, n, f) != (size_t)n) { perror(path); exit(2); }
	fclose(f);
	*len = n;
	return buf;
}


// ---- EDID -> probed modes -> intel_panel fixed modes -> connector list ------------------------------------------

static void edid_stage(const u8 *edid, size_t len)
{
	struct drm_display_mode *m;
	g_edid.size = len;
	g_edid.edid = (const struct edid *)edid;
	g_conn.base.dev = &g_drm;
	g_conn.base.name = g_dp_sink ? "DP-1" : "eDP-1";
	g_conn.base.connector_type = g_dp_sink ? DRM_MODE_CONNECTOR_DisplayPort : DRM_MODE_CONNECTOR_eDP;
	INIT_LIST_HEAD(&g_conn.base.modes);
	INIT_LIST_HEAD(&g_conn.base.probed_modes);
	INIT_LIST_HEAD(&g_conn.panel.fixed_modes);

	printf("== EDID (%zu bytes)\n", len);
	update_display_info(&g_conn.base, &g_edid);
	printf("  quirks 0x%x  bpc %u  range %u-%u Hz  hdr static metadata %s\n", g_conn.base.display_info.quirks,
	       g_conn.base.display_info.bpc, g_conn.base.display_info.monitor_range.min_vfreq,
	       g_conn.base.display_info.monitor_range.max_vfreq,
	       (g_conn.base.hdr_sink_metadata.hdmi_type1.metadata_type & BIT(HDMI_STATIC_METADATA_TYPE1)) ? "yes" : "no");
	printf("  modes from add_detailed_modes + add_displayid_detailed_modes:\n");
	add_detailed_modes(&g_conn.base, &g_edid);
	add_displayid_detailed_modes(&g_conn.base, &g_edid);
	list_for_each_entry(m, &g_conn.base.probed_modes, head)
		print_mode("probed", m);

	if (g_dp_sink) {	// #843: a DP connector has no fixed modes; its list is the EDID's
		drm_connector_list_update(&g_conn.base);
		drm_mode_sort(&g_conn.base.modes);
		return;
	}
	// intel_dp.c intel_edp_init_connector: intel_panel_add_edid_fixed_modes(connector, use_alt_fixed_modes = true)
	intel_panel_add_edid_fixed_modes(&g_conn, true);
	printf("  intel_panel fixed modes (first = preferred):\n");
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head)
		print_mode("fixed", m);

	// drm_helper_probe_single_connector_modes: get_modes -> list_update -> prune -> sort
	intel_panel_get_modes(&g_conn);
	drm_connector_list_update(&g_conn.base);
	drm_mode_sort(&g_conn.base.modes);
	printf("  connector list after drm_connector_list_update + drm_mode_sort:\n");
	list_for_each_entry(m, &g_conn.base.modes, head)
		print_mode("connector", m);
}

// ---- sink: DPCD (file or scenario) -----------------------------------------------------------------------------
struct dpcd_scenario { const char *name; u8 rev, max_rate, lanes, edp_rev; u16 rates[8]; };
static const struct dpcd_scenario dpcd_scenarios[] = {
	{ "eDP 1.4, MAX_LINK_RATE 5.4 GHz, no rate table", 0x14, 0x14, 0x84, 0x03, {0} },
	{ "eDP 1.4, rate table 1.62-5.4 GHz", 0x14, 0x14, 0x84, 0x03, {8100, 10800, 12150, 13500, 16200, 21600, 27000, 0} },
	{ "eDP 1.4, MAX_LINK_RATE 8.1 GHz", 0x14, 0x1e, 0x84, 0x03, {0} },
	{ "eDP 1.4, MAX_LINK_RATE 2.7 GHz (5.4 missing)", 0x14, 0x0a, 0x84, 0x03, {0} },
};

static void dpcd_from_scenario(const struct dpcd_scenario *s)
{
	int i;
	memset(g_dpcd, 0, sizeof(g_dpcd));
	g_dpcd[DP_DPCD_REV] = s->rev;
	g_dpcd[DP_MAX_LINK_RATE] = s->max_rate;
	g_dpcd[DP_MAX_LANE_COUNT] = s->lanes;
	g_dpcd[DP_EDP_DPCD_REV] = s->edp_rev;
	for (i = 0; i < 8 && s->rates[i]; i++) {
		g_dpcd[DP_SUPPORTED_LINK_RATES + 2 * i] = s->rates[i] & 0xff;
		g_dpcd[DP_SUPPORTED_LINK_RATES + 2 * i + 1] = s->rates[i] >> 8;
	}
}

// intel_edp_init_dpcd's reads, in its order, then intel_dp_reset_link_params' maxima
static void sink_stage(void)
{
	struct intel_dp *dp = &g_dig.dp;
	memset(dp->sink_rates, 0, sizeof(dp->sink_rates));
	dp->num_sink_rates = 0;
	dp->use_rate_select = false;
	drm_dp_dpcd_read(&dp->aux, DP_DPCD_REV, dp->dpcd, sizeof(dp->dpcd));
	if (g_dp_sink) {	// #843: intel_dp_detect_dpcd's sink rates; intel_dp_detect_sdp_caps (intel_dp.c:5671)
		intel_dp_set_sink_rates(dp);
		dp->as_sdp_supported = HAS_AS_SDP(&g_display) && drm_dp_as_sdp_supported(&dp->aux, dp->dpcd);
	} else {
	drm_dp_dpcd_read(&dp->aux, DP_EDP_DPCD_REV, dp->edp_dpcd, sizeof(dp->edp_dpcd));
	dp->use_max_params = dp->edp_dpcd[0] < DP_EDP_14;
	intel_alpm_init_dpcd(dp);
	intel_psr_init_dpcd(dp);
	intel_edp_set_sink_rates(dp);
	}
	intel_dp_set_max_sink_lane_count(dp);
	dp->source_rates = NULL;   // intel_dp_set_source_rates runs once per encoder in Linux; once per scenario here
	dp->num_source_rates = 0;
	intel_dp_set_source_rates(dp);
	intel_dp_set_common_rates(dp);
	dp->link.max_rate = intel_dp_max_common_rate(dp);
	dp->link.max_lane_count = intel_dp_max_common_lane_count(dp);
}

static void print_rates(const char *tag, const int *r, int n)
{
	printf("  %s:", tag);
	for (int i = 0; i < n; i++)
		printf(" %d", r[i]);
	printf("\n");
}

// ---- per mode: panel fixed mode, link, M/N, CDCLK ----------------------------------------------------------------
struct prediction {
	int ok, port_clock, lanes, bpp, crtc_clock, cdclk, min_cdclk, pixel_rate;
	struct intel_link_m_n mn;
	bool update_m_n, update_lrr, vrr_in_range, vrr_enable;
	int vmin, vmax, flipline, guardband, vsync_start, vsync_end;
	int downclock_khz;	// #868: intel_panel_downclock_mode's clock for the adjusted mode, 0 none
	bool has_drrs;		// #868: intel_dp_drrs_compute_config's can_enable_drrs
	struct drm_display_mode adjusted;	// hw.adjusted_mode after intel_panel_compute_config (crtc_* filled)
};

// #839 VRR7: the commit's uapi vrr_enabled and joiner_pipes (#968: the CRTC's pipe and the next), and
// E-DISP-VRR-FLOOR's call (the bridge's floor in Hz)
static bool g_vrr_enabled, g_vrr_joined;
static struct intel_crtc_state g_last_cs;	// #968: the state predict_mode computed last
static int g_vrr_floor;
int bsxe_kms_vrr_floor_hz(const struct drm_connector *connector)
{
	(void)connector;
	return g_vrr_floor;
}

static struct prediction predict_mode(const struct drm_display_mode *req, bool quiet)
{
	struct intel_crtc_state cs;
	struct link_config_limits limits;
	struct drm_connector_state conn_state = { &g_conn.base };
	struct intel_atomic_state state = { { &g_drm } };
	struct prediction p = {0};
	int ret;

	panel_quiet = quiet;
	memset(&cs, 0, sizeof(cs));
	cs.uapi.crtc = &g_crtc.base;
	cs.uapi.vrr_enabled = g_vrr_enabled;
	cs.joiner_pipes = g_vrr_joined ? BIT(g_crtc.pipe) | BIT(g_crtc.pipe + 1) : 0;
	g_cs = &cs;
	// drm_atomic_connector_check: max_bpc = EDID bpc (8 if unset), capped by the max bpc property, whose
	// requested value starts at the property maximum (intel_attach_dp_properties: 12 on display >= 12)
	g_conn_state = (struct drm_connector_state){ &g_conn.base, &g_crtc.base, 0, 12 };
	g_conn_state.max_bpc = g_conn.base.display_info.bpc ? g_conn.base.display_info.bpc : 8;
	g_conn_state.max_bpc = min(g_conn_state.max_bpc, g_conn_state.max_requested_bpc);
	drm_mode_copy(&cs.hw.mode, req);
	drm_mode_copy(&cs.hw.adjusted_mode, req);
	drm_mode_set_crtcinfo(&cs.hw.adjusted_mode, 0);
	cs.hw.enable = true;
	cs.output_format = cs.sink_format = INTEL_OUTPUT_FORMAT_RGB;
	cs.max_link_bpp_x16 = INT_MAX;   // intel_link_bw_init_limits: no link BW limit on a single SST pipe
	// intel_modeset_pipe_config: baseline bpp, then the sink's bpc (compute_sink_pipe_bpp)
	ret = compute_baseline_pipe_bpp(&state, &g_crtc);
	if (!ret)
		ret = intel_panel_compute_config(&g_conn, &cs.hw.adjusted_mode);
	if (ret) {
		panel_quiet = 0;
		printf("    compute failed: %d\n", ret);
		return p;
	}
	if (intel_dp_compute_config_limits(&g_dig.dp, &cs, true, false, &limits) &&
	    !intel_dp_compute_link_config_wide(&g_dig.dp, &cs, &conn_state, &limits)) {
		p.ok = 1;
		intel_link_compute_m_n(fxp_q4_from_int(intel_dp_output_bpp(cs.output_format, cs.pipe_bpp)), cs.lane_count,
				       cs.hw.adjusted_mode.crtc_clock, cs.port_clock,
				       intel_dp_bw_fec_overhead(cs.fec_enable), &cs.dp_m_n);
		// intel_dp_drrs_compute_config's first step: seamless M/N updates
		cs.update_m_n = has_seamless_m_n(&g_conn);
		cs.pixel_rate = cs.hw.adjusted_mode.crtc_clock;   // no panel fitter: source size == mode size
		cs.min_cdclk[0] = glk_plane_min_cdclk_rate(&cs);
		p.min_cdclk = intel_crtc_compute_min_cdclk(&cs);
		p.cdclk = bxt_calc_cdclk(&g_display, p.min_cdclk);
	}
	// intel_dp_compute_config's VRR step after its link config, then intel_modeset_pipe_config_late's
	// (framestart_delay 1: intel_crtc_compute_config's default). #968: a joined mode's link is DSC on two pipes,
	// which this harness does not compute, so its VRR step runs without the uncompressed link.
	if (p.ok || cs.joiner_pipes) {
		cs.framestart_delay = 1;
		intel_vrr_compute_config(&cs, &conn_state);
		intel_vrr_compute_config_late(&cs);
	}
	if (p.ok) {
		// #868: intel_dp_compute_config's DRRS step (after VRR and PSR), as intel_dp_drrs_compute_config decides it
		const struct drm_display_mode *down = intel_panel_downclock_mode(&g_conn, &cs.hw.adjusted_mode);
		p.downclock_khz = down ? down->clock : 0;
		p.has_drrs = can_enable_drrs(&g_conn, &cs, down);
	}
	panel_quiet = 0;
	p.port_clock = cs.port_clock;
	p.lanes = cs.lane_count;
	p.bpp = cs.pipe_bpp;
	p.crtc_clock = cs.hw.adjusted_mode.crtc_clock;
	p.mn = cs.dp_m_n;
	p.update_m_n = cs.update_m_n;
	p.pixel_rate = cs.pixel_rate;
	p.update_lrr = cs.update_lrr;
	p.vrr_in_range = cs.vrr.in_range;
	p.vrr_enable = cs.vrr.enable;
	p.vmin = cs.vrr.vmin;
	p.vmax = cs.vrr.vmax;
	p.flipline = cs.vrr.flipline;
	p.guardband = cs.vrr.guardband;
	p.vsync_start = cs.vrr.vsync_start;
	p.vsync_end = cs.vrr.vsync_end;
	drm_mode_copy(&p.adjusted, &cs.hw.adjusted_mode);
	g_last_cs = cs;
	if (!quiet)
		print_mode("adjusted", &cs.hw.adjusted_mode);
	return p;
}

static void print_prediction(const struct prediction *p)
{
	if (!p->ok) {
		printf("    no uncompressed link fits: DSC needed\n");
		return;
	}
	printf("    mode clock %d kHz; link %d kHz x%d, pipe_bpp %d; data M/N %u/%u link M/N %u/%u TU %u; read-back dot clock %d kHz\n",
	       p->crtc_clock, p->port_clock, p->lanes, p->bpp, p->mn.data_m, p->mn.data_n, p->mn.link_m, p->mn.link_n, p->mn.tu,
	       intel_dotclock_calculate(p->port_clock, &p->mn));
	printf("    min cdclk %d -> CDCLK %d kHz%s\n", p->min_cdclk, p->cdclk, p->update_m_n ? "; update_m_n (seamless DRRS)" : "");
}

// ---- T10: the claim commit against the firmware's M/N ------------------------------------------------------------
static struct intel_link_m_n g_fw_mn;
static bool g_fw_mn_given;

static void claim_stage(const struct prediction *p60)
{
	struct intel_link_m_n fw;
	const struct drm_display_mode *m, *fw_mode = NULL, *pref = intel_panel_preferred_fixed_mode(&g_conn);
	const char *src;
	bool link_same, mn_same;
	printf("== T10 claim commit (first commit by a client at 60 Hz)\n");
	if (!p60->ok) {
		printf("  no 60 Hz prediction\n");
		return;
	}
	// the firmware runs the 355,501 kHz timing (IOFBCurrentPixelClock); timings are compared exactly
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head)
		if (m->clock == 355501)
			fw_mode = m;
	if (fw_mode && pref)
		printf("  firmware timing (355,501 kHz fixed mode) vs Linux's 60 Hz mode: timings+flags %s\n",
		       drm_mode_match(fw_mode, pref, DRM_MODE_MATCH_TIMINGS | DRM_MODE_MATCH_FLAGS) ? "equal" : "differ");
	link_same = p60->port_clock == 270000 && p60->lanes == 4 && p60->bpp == 24;
	printf("  Linux 60 Hz link %d x%d %d bpp vs firmware 270000 x4 24 bpp: %s (port_clock, lane_count and pipe_bpp "
	       "are compared in every fastset check)\n", p60->port_clock, p60->lanes, p60->bpp, link_same ? "same" : "differ");
	if (g_fw_mn_given) {
		fw = g_fw_mn;
		src = "firmware words (--fw-mn)";
	} else {
		// IOFBCurrentPixelClock 355501000 = DisplayEarly's ceil(270000 * link_m / link_n), Linux's read-back
		// formula; a GOP using Linux's constants for the 355,501 kHz DisplayID timing programs these:
		intel_link_compute_m_n(fxp_q4_from_int(24), 4, 355501, 270000, intel_dp_bw_fec_overhead(false), &fw);
		src = "Linux's M/N for 355,501 kHz (stand-in until R0 publishes the words)";
	}
	mn_same = intel_compare_link_m_n(&p60->mn, &fw);
	printf("  firmware M/N from %s: data %u/%u link %u/%u TU %u, read-back %d kHz\n", src, fw.data_m, fw.data_n,
	       fw.link_m, fw.link_n, fw.tu, intel_dotclock_calculate(270000, &fw));
	printf("  intel_compare_link_m_n(Linux 60 Hz, firmware) = %s; fuzzy clock %d vs %d = %s; update_m_n %d\n",
	       mn_same ? "equal" : "differ", p60->crtc_clock, intel_dotclock_calculate(270000, &fw),
	       intel_fuzzy_clock_check(p60->crtc_clock, intel_dotclock_calculate(270000, &fw)) ? "match" : "mismatch",
	       p60->update_m_n);
	if (!link_same)
		printf("  -> full modeset (link)\n");
	else if (!mn_same && !p60->update_m_n)
		printf("  -> full modeset (M/N)\n");
	else
		printf("  -> fastset\n");
}

// ---- #121 B1: 60 Hz on the 120 Hz base (PLAN-seamless-120.md 2.3-2.4) ------------------------------------------
// The bridge's request: the highest-refresh fixed mode with vtotal = DIV_ROUND_CLOSEST(clock * 1000, htotal * R) for
// each lower fixed-mode rate R in the range. Linux (E-DISP-LRR, intel_panel_compute_config, intel_dp, intel_vrr)
// computes the state; the fields intel_pipe_config_compare reads in a fastset (PIPE_CONF_CHECK_TIMINGS with
// update_lrr, intel_display.c:5430-5445; link, M/N, pipe bpp, pixel rate) are compared against the 120 Hz state.
static int lrr_timing_diff(const struct drm_display_mode *a, const struct drm_display_mode *b, char *out, size_t cap)
{
	static const char *const names[] = { "crtc_clock", "crtc_hdisplay", "crtc_htotal", "crtc_hblank_start",
		"crtc_hblank_end", "crtc_hsync_start", "crtc_hsync_end", "crtc_vdisplay", "crtc_vblank_start",
		"crtc_vsync_start", "crtc_vsync_end", "crtc_vtotal", "crtc_vblank_end" };
	const int va[] = { a->crtc_clock, a->crtc_hdisplay, a->crtc_htotal, a->crtc_hblank_start, a->crtc_hblank_end,
		a->crtc_hsync_start, a->crtc_hsync_end, a->crtc_vdisplay, a->crtc_vblank_start, a->crtc_vsync_start,
		a->crtc_vsync_end, a->crtc_vtotal, a->crtc_vblank_end };
	const int vb[] = { b->crtc_clock, b->crtc_hdisplay, b->crtc_htotal, b->crtc_hblank_start, b->crtc_hblank_end,
		b->crtc_hsync_start, b->crtc_hsync_end, b->crtc_vdisplay, b->crtc_vblank_start, b->crtc_vsync_start,
		b->crtc_vsync_end, b->crtc_vtotal, b->crtc_vblank_end };
	int n = 0;

	out[0] = 0;
	for (unsigned i = 0; i < ARRAY_SIZE(names); i++)
		if (va[i] != vb[i]) {
			snprintf(out + strlen(out), cap - strlen(out), " %s", names[i]);
			n++;
		}
	return n;
}

static void lrr_print(const char *tag, const struct drm_display_mode *req, const struct prediction *p)
{
	printf("  %s: request %d kHz %dx%d -> adjusted %d kHz htotal %d vtotal %d vblank_end %d (%d Hz)\n", tag, req->clock,
	       req->htotal, req->vtotal, p->adjusted.crtc_clock, p->adjusted.crtc_htotal, p->adjusted.crtc_vtotal,
	       p->adjusted.crtc_vblank_end, drm_mode_vrefresh(&p->adjusted));
	printf("    link %d kHz x%d, pipe_bpp %d, pixel_rate %d, CDCLK %d kHz; vrr in_range %d enable %d, update_lrr %d, "
	       "vmin %d flipline %d vmax %d guardband %d\n", p->port_clock, p->lanes, p->bpp, p->pixel_rate, p->cdclk,
	       p->vrr_in_range, p->vrr_enable, p->update_lrr, p->vmin, p->flipline, p->vmax, p->guardband);
}

static void lrr_stage(void)
{
	const struct drm_display_mode *m, *hi = NULL;
	char diff[256];

	printf("== LRR (#121 B1): lower rates as the highest fixed mode with a longer vtotal\n");
	printf("  intel_vrr_is_capable %d, monitor range %u-%u Hz\n", intel_vrr_is_capable(&g_conn),
	       g_conn.base.display_info.monitor_range.min_vfreq, g_conn.base.display_info.monitor_range.max_vfreq);
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head)
		if (!hi || drm_mode_vrefresh(m) > drm_mode_vrefresh(hi))
			hi = m;
	if (!hi)
		return;
	struct prediction base = predict_mode(hi, true);
	lrr_print("base", hi, &base);
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head) {
		struct drm_display_mode req;
		struct prediction p;
		int r = drm_mode_vrefresh(m);

		if (r >= drm_mode_vrefresh(hi) || m->hdisplay != hi->hdisplay || m->vdisplay != hi->vdisplay)
			continue;
		drm_mode_copy(&req, hi);
		req.vtotal = DIV_ROUND_CLOSEST(hi->clock * 1000, hi->htotal * r);
		p = predict_mode(&req, true);
		snprintf(diff, sizeof(diff), "lrr %d Hz", r);
		lrr_print(diff, &req, &p);
		lrr_timing_diff(&base.adjusted, &p.adjusted, diff, sizeof(diff));
		printf("    against base: timings differ in:%s; link %s, M/N %s, pipe_bpp %s, pixel_rate %s, CDCLK %s\n",
		       diff[0] ? diff : " none",
		       base.port_clock == p.port_clock && base.lanes == p.lanes ? "same" : "differs",
		       intel_compare_link_m_n(&base.mn, &p.mn) ? "same" : "differs", base.bpp == p.bpp ? "same" : "differs",
		       base.pixel_rate == p.pixel_rate ? "same" : "differs", base.cdclk == p.cdclk ? "same" : "differs");
		printf("    fixed mode %d kHz for the same rate (stock request): ", m->clock);
		struct prediction dtd = predict_mode(m, true);
		printf("adjusted %d kHz htotal %d vtotal %d\n", dtd.adjusted.crtc_clock, dtd.adjusted.crtc_htotal,
		       dtd.adjusted.crtc_vtotal);
	}
}

// ---- #839 VRR7: vrr_enabled on the highest fixed mode (intel_vrr_compute_config with the fork edits) ---------------
// Linux's own range (the EDID minimum: the macOS twin), F2's floor for the mode (bsxe_kms_vrr_f2_floor_hz), the 60 Hz LRR rate
// with its floor, and
// joined pipes (#968 E-DISP-VRR-JOINER: computed under vrr_enabled, nothing without it).
static void vrr_stage(void)
{
	const struct drm_display_mode *m, *hi = NULL;
	struct drm_display_mode lrr60;
	struct prediction p;

	printf("== VRR (#839 VRR7): vrr_enabled 1\n");
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head)
		if (!hi || drm_mode_vrefresh(m) > drm_mode_vrefresh(hi))
			hi = m;
	if (!hi)
		return;
	g_vrr_enabled = true;
	p = predict_mode(hi, true);
	lrr_print("edid floor", hi, &p);
	g_vrr_floor = (int)bsxe_kms_vrr_f2_floor_hz((uint32_t)hi->clock, (uint32_t)hi->htotal, (uint32_t)hi->vtotal);
	p = predict_mode(hi, true);
	lrr_print("F2 floor", hi, &p);
	drm_mode_copy(&lrr60, hi);
	lrr60.vtotal = DIV_ROUND_CLOSEST(hi->clock * 1000, hi->htotal * 60);
	g_vrr_floor = (int)bsxe_kms_vrr_f2_floor_hz((uint32_t)lrr60.clock, (uint32_t)lrr60.htotal, (uint32_t)lrr60.vtotal);
	p = predict_mode(&lrr60, true);
	lrr_print("F2 floor, lrr 60 Hz", &lrr60, &p);
	g_vrr_floor = 0;
	g_vrr_joined = true;
	p = predict_mode(hi, true);
	lrr_print("joined", hi, &p);
	g_vrr_enabled = false;
	p = predict_mode(hi, true);
	lrr_print("joined vrr_enabled 0", hi, &p);
	g_vrr_joined = false;
}

// ---- #843 VRR11: an external DP sink (--dp): Linux's capability and intel_vrr_compute_config on each EDID mode ------
// Per mode: vrr_enabled with the EDID minimum (the macOS twin), with F2's floor, without vrr_enabled, and on
// joined pipes (#968 E-DISP-VRR-JOINER) the same three: computed under vrr_enabled, nothing without it. vsync_start/end are the Adaptive-Sync SDP fields Linux fills on an AS SDP sink.
static void dp_vrr_print(const char *tag, const struct drm_display_mode *m, const struct prediction *p)
{
	printf("  %ux%u@%d %s: ok %d vtotal %d vrr in_range %d enable %d vmin %d flipline %d vmax %d guardband %d "
	       "vsync_start %d vsync_end %d\n", m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), tag, p->ok,
	       p->adjusted.crtc_vtotal, p->vrr_in_range, p->vrr_enable, p->vmin, p->flipline, p->vmax, p->guardband,
	       p->vsync_start, p->vsync_end);
}

// ---- #968 VRR12: the joined transcoder programming (intel_vrr.c with E-DISP-VRR-JOINER) ---------------------------
// The XDR's 5K120 on pipes B+C, transcoder B: the primary's state from the joined prediction (uapi.vrr_enabled 1), the
// secondary its copy with its own uapi (vrr_enabled 0) and CRTC, as copy_joiner_crtc_state_modeset makes it. Linux's
// order (intel_display.c skl_commit_modeset_enables): intel_pre_update_crtc for each pipe forward (the primary first:
// intel_pre_plane_update's intel_vrr_disable, then intel_vrr_set_transcoder_timings when vrr_params_changed), then
// intel_update_crtc in reverse (the secondary first: the vblank evasion's intel_vrr_is_push_sent under VRR,
// commit_pipe_post_planes's intel_vrr_enable, intel_pipe_update_end's intel_vrr_send_push). Between commits the
// vblank consumes a sent push (TRANS_PUSH_SEND clears).
static struct intel_crtc g_crtc_b = { { &g_drm, { 2 }, "pipe B" }, PIPE_B };
static struct intel_crtc g_crtc_c = { { &g_drm, { 3 }, "pipe C" }, PIPE_C };

static const char *vrr_reg_name(u32 reg, char *buf, size_t len)
{
	static const struct { u32 base; const char *name; } regs[] = {
		{ _TRANS_VRR_CTL_A, "TRANS_VRR_CTL" }, { _TRANS_VRR_VMAX_A, "TRANS_VRR_VMAX" },
		{ _TRANS_VRR_VMIN_A, "TRANS_VRR_VMIN" }, { _TRANS_VRR_FLIPLINE_A, "TRANS_VRR_FLIPLINE" },
		{ _TRANS_VRR_STATUS_A, "TRANS_VRR_STATUS" }, { _TRANS_PUSH_A, "TRANS_PUSH" },
		{ _TRANS_VRR_VSYNC_A, "TRANS_VRR_VSYNC" }, { _EMP_AS_SDP_TL_A, "EMP_AS_SDP_TL" },
		{ _TRANS_CMRR_M_HI_A, "TRANS_CMRR_M_HI" }, { _TRANS_CMRR_M_LO_A, "TRANS_CMRR_M_LO" },
		{ _TRANS_CMRR_N_HI_A, "TRANS_CMRR_N_HI" }, { _TRANS_CMRR_N_LO_A, "TRANS_CMRR_N_LO" },
	};
	for (int t = TRANSCODER_A; t <= TRANSCODER_D; t++)
		for (size_t i = 0; i < ARRAY_SIZE(regs); i++)
			if (reg == g_trans_offsets[t] - g_trans_offsets[TRANSCODER_A] + regs[i].base) {
				snprintf(buf, len, "%s(%c)", regs[i].name, 'A' + t);
				return buf;
			}
	snprintf(buf, len, "0x%05x", reg);
	return buf;
}

typedef void (*vrr_state_fn)(const struct intel_crtc_state *);
static void vrr_replay(const char *commit, const char *role, const char *fn, vrr_state_fn f,
		       const struct intel_crtc_state *cs)
{
	int first = g_vrr_nops;
	char name[48];

	g_vrr_commit = commit;
	g_vrr_role = role;
	g_vrr_fn = fn;
	if (f)
		f(cs);
	else {	// the vblank evasion's read under VRR (intel_vblank.c intel_vblank_evade_init)
		bool sent = intel_vrr_is_push_sent(cs);

		printf("  evade %s %s: push_sent %d vblank_start %d\n", commit, role, sent,
		       sent ? intel_vrr_vmin_vblank_start(cs) : intel_vrr_vmax_vblank_start(cs));
	}
	printf("  call %s %s %s: %d ops\n", commit, role, fn, g_vrr_nops - first);
	for (int i = first; i < g_vrr_nops; i++)
		printf("  op %s %s %s %c %s 0x%08x\n", commit, role, fn, g_vrr_ops[i].op,
		       vrr_reg_name(g_vrr_ops[i].reg, name, sizeof(name)), g_vrr_ops[i].val);
}

static void vrr_commit_summary(const char *commit, int first)
{
	int w = 0, r = 0, p = 0;

	for (int i = first; i < g_vrr_nops; i++)
		*(g_vrr_ops[i].op == 'w' ? &w : g_vrr_ops[i].op == 'r' ? &r : &p) += 1;
	printf("  commit %s: writes %d reads %d polls %d pushes %d\n", commit, w, r, p, g_vrr_pushed[TRANSCODER_B]);
	*vrr_mmio_slot(i915_mmio_reg_offset(TRANS_PUSH(&g_display, TRANSCODER_B))) &= ~TRANS_PUSH_SEND;	// the vblank
}

static void vrr_joined_transcoder_stage(void)
{
	const struct drm_display_mode *m, *joined = NULL;
	struct intel_crtc_state on_p, on_s, off_p, off_s;
	int first;

	list_for_each_entry(m, &g_conn.base.modes, head)
		if (!joined && m->hdisplay == 5120 && m->vdisplay == 2880 && drm_mode_vrefresh(m) == 120)
			joined = m;
	printf("== joined transcoder programming (#968 VRR12)\n");
	if (!joined) {
		printf("  no 5120x2880@120 mode\n");
		return;
	}
	printf("  mode %d kHz htotal %d vtotal %d vblank_start %d vsync %d-%d\n", joined->clock, joined->htotal,
	       joined->vtotal, joined->vdisplay, joined->vsync_start, joined->vsync_end);
	g_vrr_joined = true;
	g_vrr_enabled = true;
	predict_mode(joined, true);
	on_p = g_last_cs;
	g_vrr_enabled = false;
	predict_mode(joined, true);
	off_p = g_last_cs;
	g_vrr_joined = false;
	// the pipes and the transcoder of the XDR's commit; the secondary is the primary's copy with its own uapi
	on_p.uapi.crtc = off_p.uapi.crtc = &g_crtc_b.base;
	on_p.joiner_pipes = off_p.joiner_pipes = BIT(PIPE_B) | BIT(PIPE_C);
	on_p.cpu_transcoder = off_p.cpu_transcoder = TRANSCODER_B;
	on_s = on_p;
	on_s.uapi.vrr_enabled = false;
	on_s.uapi.crtc = &g_crtc_c.base;
	off_s = off_p;
	off_s.uapi.crtc = &g_crtc_c.base;
	printf("  primary: secondary %d vrr.enable %d vmin %d vmax %d flipline %d guardband %d crtc_vblank_start %d\n",
	       intel_crtc_is_joiner_secondary(&on_p), on_p.vrr.enable, on_p.vrr.vmin, on_p.vrr.vmax, on_p.vrr.flipline,
	       on_p.vrr.guardband, on_p.hw.adjusted_mode.crtc_vblank_start);
	printf("  secondary: secondary %d vrr.enable %d uapi.vrr_enabled %d\n", intel_crtc_is_joiner_secondary(&on_s),
	       on_s.vrr.enable, on_s.uapi.vrr_enabled);
	printf("  vblank_start primary vmin %d vmax %d secondary vmin %d vmax %d\n", intel_vrr_vmin_vblank_start(&on_p),
	       intel_vrr_vmax_vblank_start(&on_p), intel_vrr_vmin_vblank_start(&on_s),
	       intel_vrr_vmax_vblank_start(&on_s));
	g_vrr_mmio_on = true;
	first = g_vrr_nops;
	vrr_replay("enable", "primary", "set_transcoder_timings", intel_vrr_set_transcoder_timings, &on_p);
	vrr_replay("enable", "secondary", "set_transcoder_timings", intel_vrr_set_transcoder_timings, &on_s);
	vrr_replay("enable", "secondary", "enable", intel_vrr_enable, &on_s);
	vrr_replay("enable", "secondary", "send_push", intel_vrr_send_push, &on_s);
	vrr_replay("enable", "primary", "enable", intel_vrr_enable, &on_p);
	vrr_replay("enable", "primary", "send_push", intel_vrr_send_push, &on_p);
	vrr_commit_summary("enable", first);
	first = g_vrr_nops;
	vrr_replay("flip", "secondary", "evade", NULL, &on_s);
	vrr_replay("flip", "secondary", "send_push", intel_vrr_send_push, &on_s);
	vrr_replay("flip", "primary", "evade", NULL, &on_p);
	vrr_replay("flip", "primary", "send_push", intel_vrr_send_push, &on_p);
	vrr_commit_summary("flip", first);
	// A flip whose requested latch is after the flipline: intel_pipe_update_end's push is not written (the bridge's
	// timer sends it through bsxe_intel_vrr_cursor_push at that time).
	first = g_vrr_nops;
	g_vrr_held = true;
	vrr_replay("held", "secondary", "send_push", intel_vrr_send_push, &on_s);
	vrr_replay("held", "primary", "send_push", intel_vrr_send_push, &on_p);
	g_vrr_held = false;
	vrr_commit_summary("held", first);
	first = g_vrr_nops;
	vrr_replay("disable", "primary", "disable", intel_vrr_disable, &on_p);
	vrr_replay("disable", "primary", "set_transcoder_timings", intel_vrr_set_transcoder_timings, &off_p);
	vrr_replay("disable", "secondary", "disable", intel_vrr_disable, &on_s);
	vrr_replay("disable", "secondary", "set_transcoder_timings", intel_vrr_set_transcoder_timings, &off_s);
	vrr_replay("disable", "secondary", "send_push", intel_vrr_send_push, &off_s);
	vrr_replay("disable", "primary", "send_push", intel_vrr_send_push, &off_p);
	vrr_commit_summary("disable", first);
	g_vrr_mmio_on = false;
}

static void dp_vrr_stage(void)
{
	const struct drm_display_mode *m;
	struct prediction p;

	printf("== DP VRR (#843 VRR11)\n");
	printf("  intel_vrr_is_capable %d, monitor range %u-%u Hz, msa_timing_par_ignored %d, as_sdp_supported %d\n",
	       intel_vrr_is_capable(&g_conn), g_conn.base.display_info.monitor_range.min_vfreq,
	       g_conn.base.display_info.monitor_range.max_vfreq,
	       drm_dp_sink_can_do_video_without_timing_msa(g_dig.dp.dpcd), g_dig.dp.as_sdp_supported);
	list_for_each_entry(m, &g_conn.base.modes, head) {
		g_vrr_enabled = true;
		p = predict_mode(m, true);
		dp_vrr_print("edid floor", m, &p);
		g_vrr_floor = (int)bsxe_kms_vrr_f2_floor_hz((uint32_t)m->clock, (uint32_t)m->htotal, (uint32_t)m->vtotal);
		p = predict_mode(m, true);
		dp_vrr_print("F2 floor", m, &p);
		g_vrr_floor = 0;
		g_vrr_enabled = false;
		p = predict_mode(m, true);
		dp_vrr_print("vrr_enabled 0", m, &p);
		g_vrr_enabled = true;
		g_vrr_joined = true;
		p = predict_mode(m, true);
		dp_vrr_print("joined", m, &p);
		g_vrr_floor = (int)bsxe_kms_vrr_f2_floor_hz((uint32_t)m->clock, (uint32_t)m->htotal, (uint32_t)m->vtotal);
		p = predict_mode(m, true);
		dp_vrr_print("joined F2 floor", m, &p);
		g_vrr_floor = 0;
		g_vrr_enabled = false;
		p = predict_mode(m, true);
		dp_vrr_print("joined vrr_enabled 0", m, &p);
		g_vrr_joined = false;
	}
	vrr_joined_transcoder_stage();
}

// ---- #868: DRRS on every rate the bridge can request (fixed modes, LRR rates, VRR) ---------------------------------
static void drrs_print(const char *what, const struct drm_display_mode *req, const struct prediction *p)
{
	printf("  drrs %s: request %d kHz %dx%d (%d Hz) -> ", what, req->clock, req->htotal, req->vtotal,
	       drm_mode_vrefresh(req));
	if (p->ok)
		printf("downclock %d kHz, has_drrs %d\n", p->downclock_khz, p->has_drrs);
	else
		printf("no uncompressed link fits: not computed\n");
}

static void drrs_stage(const char *title)
{
	const struct drm_display_mode *m, *hi = NULL;
	struct drm_display_mode req;
	char what[64];

	printf("== DRRS (#868): %s, drrs_type %d, seamless min refresh %u\n", title, intel_panel_drrs_type(&g_conn),
	       g_conn.panel.vbt.seamless_drrs_min_refresh_rate);
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head) {
		struct prediction p = predict_mode(m, true);
		drrs_print("fixed mode", m, &p);
		if (!hi || drm_mode_vrefresh(m) > drm_mode_vrefresh(hi))
			hi = m;
	}
	if (!hi)
		return;
	list_for_each_entry(m, &g_conn.panel.fixed_modes, head) {
		int r = drm_mode_vrefresh(m);
		if (r >= drm_mode_vrefresh(hi))
			continue;
		drm_mode_copy(&req, hi);
		req.vtotal = DIV_ROUND_CLOSEST(hi->clock * 1000, hi->htotal * r);
		struct prediction p = predict_mode(&req, true);
		snprintf(what, sizeof(what), "lrr %d Hz", r);
		drrs_print(what, &req, &p);
	}
	g_vrr_enabled = true;
	struct prediction p = predict_mode(hi, true);
	drrs_print("vrr_enabled", hi, &p);
	g_vrr_enabled = false;
	// control: a panel that also lists the highest mode's timing at half the clock (what DRRS needs) gets it
	struct drm_display_mode half;
	drm_mode_copy(&half, hi);
	half.clock = hi->clock / 2;
	list_add_tail(&half.head, &g_conn.panel.fixed_modes);
	p = predict_mode(hi, true);
	drrs_print("control (highest mode at half clock added)", hi, &p);
	list_del(&half.head);
}

// ---- T9: initial commit kind -----------------------------------------------------------------------------------
static void initial_stage(void)
{
	struct intel_crtc_state cs;
	memset(&cs, 0, sizeof(cs));
	cs.port_clock = 270000;   // firmware link
	printf("  T9 initial commit: Panel Replay sink %s, source %s -> intel_dp_initial_fastset_check = %s\n",
	       g_dig.dp.psr.sink_panel_replay_support ? "yes" : "no",
	       g_dig.dp.psr.source_panel_replay_support ? "yes" : "no",
	       intel_dp_initial_fastset_check(&g_dig.base, &cs) ? "fastset" : "full modeset");
}

// ---- backlight path ---------------------------------------------------------------------------------------------
static const char *backlight_type_name(int t)
{
	switch (t) {
	case INTEL_BACKLIGHT_PMIC: return "PMIC";
	case INTEL_BACKLIGHT_LPSS: return "LPSS";
	case INTEL_BACKLIGHT_DISPLAY_DDI: return "DISPLAY_DDI (PWM)";
	case INTEL_BACKLIGHT_DSI_DCS: return "DSI_DCS";
	case INTEL_BACKLIGHT_PANEL_DRIVER_INTERFACE: return "PANEL_DRIVER_INTERFACE";
	case INTEL_BACKLIGHT_VESA_EDP_AUX_INTERFACE: return "VESA_EDP_AUX_INTERFACE";
	}
	return "?";
}

static const char *backlight_stage(void)
{
	g_conn.panel.backlight.funcs = NULL;
	g_conn.panel.backlight.pwm_funcs = NULL;
	intel_backlight_init_funcs(&g_conn.panel);
	if (g_conn.panel.backlight.funcs == &intel_dp_hdr_bl_funcs)
		return "Intel HDR AUX";
	if (g_conn.panel.backlight.funcs == &intel_dp_vesa_bl_funcs)
		return "VESA eDP AUX";
	if (g_conn.panel.backlight.funcs == &pwm_bl_funcs)
		return g_conn.panel.backlight.pwm_funcs ? g_conn.panel.backlight.pwm_funcs->name : "pwm (none)";
	return "none";
}

// ---- T4: CDCLK readout from raw words ----------------------------------------------------------------------------
struct reg_word { u32 offset; u32 value; };
static struct reg_word g_regs[32];
static int g_nregs;
static u32 panel_reg_read(u32 offset)
{
	if (g_vrr_mmio_on)
		return vrr_mmio_read(offset);
	for (int i = 0; i < g_nregs; i++)
		if (g_regs[i].offset == offset)
			return g_regs[i].value;
	printf("  (register 0x%x not given: 0)\n", offset);
	return 0;
}

static void cdclk_stage(bool given)
{
	printf("== T4 CDCLK readout and bxt_sanitize_cdclk (%s)\n",
	       given ? "--regs words" : "words Linux itself programs for 192 MHz; R0 replaces them");
	if (!given) {
		struct intel_cdclk_config want = { .cdclk = 192000, .ref = 38400, .bypass = 19200 };
		want.vco = bxt_calc_cdclk_pll_vco(&g_display, 192000);
		g_nregs = 0;
		g_regs[g_nregs++] = (struct reg_word){ i915_mmio_reg_offset(BXT_DE_PLL_ENABLE),
			BXT_DE_PLL_PLL_ENABLE | BXT_DE_PLL_LOCK | (want.vco / want.ref) };
		g_regs[g_nregs++] = (struct reg_word){ i915_mmio_reg_offset(CDCLK_CTL),
			bxt_cdclk_ctl(&g_display, &want, INVALID_PIPE) };
		g_regs[g_nregs++] = (struct reg_word){ i915_mmio_reg_offset(CDCLK_SQUASH_CTL),
			CDCLK_SQUASH_ENABLE | CDCLK_SQUASH_WINDOW_SIZE(0xf) |
			CDCLK_SQUASH_WAVEFORM(cdclk_squash_waveform(&g_display, 192000)) };
		g_regs[g_nregs++] = (struct reg_word){ i915_mmio_reg_offset(SKL_DSSM), ICL_DSSM_CDCLK_PLL_REFCLK_38_4MHz };
	}
	for (int i = 0; i < g_nregs; i++)
		printf("  reg 0x%05x = 0x%08x\n", g_regs[i].offset, g_regs[i].value);
	memset(&g_display.cdclk.hw, 0, sizeof(g_display.cdclk.hw));
	bxt_sanitize_cdclk(&g_display);
	printf("  readout: cdclk %u vco %u ref %u bypass %u joined_mbus %d -> %s\n", g_display.cdclk.hw.cdclk,
	       g_display.cdclk.hw.vco, g_display.cdclk.hw.ref, g_display.cdclk.hw.bypass, g_display.cdclk.hw.joined_mbus,
	       g_display.cdclk.hw.cdclk == 0 ? "SANITIZE (Linux reprograms the CDCLK at init)" : "kept");
	g_display.cdclk.hw.ref = 38400;
	g_display.cdclk.hw.bypass = 19200;
}

// ---- main ---------------------------------------------------------------------------------------------------------
static void setup_display(void)
{
	g_display.drm = &g_drm;
	g_display.ver = 20;
	g_display.platform.lunarlake = 1;
	g_display.params.enable_dpcd_backlight = -1;   // intel_display_params.h default (auto)
	g_display.params.panel_type = -1;
	g_display.params.vbt_sdvo_panel_type = -1;
	g_display.pch_type = PCH_LNL;   // intel_pch.c intel_detect_pch: DISPLAY_VER >= 20 -> PCH_LNL
	g_display.cdclk.table = xe2lpd_cdclk_table;     // intel_init_cdclk_hooks, DISPLAY_VER >= 20
	g_display.cdclk.hw.ref = 38400;
	g_display.cdclk.hw.bypass = 19200;
	g_dig.base.port = PORT_A;
	g_dig.base.type = INTEL_OUTPUT_EDP;
	g_dig.max_lanes = 4;
	g_dig.dp.attached_connector = &g_conn;
	g_conn.encoder = &g_dig.base;
	g_conn.base.encoder = &g_dig.base.base;
	// intel_psr_init (intel_psr.c:3356-3359): source Panel Replay support is unconditional on display 20
	g_dig.dp.psr.source_panel_replay_support = DISPLAY_VER(&g_display) >= 20;
	g_dig.dp.psr.source_support = true;
}

// A VBT built from intel_vbt_defs.h's own structs, for host runs before R0 provides the Surface's: one eDP child on
// port A, LFP options (panel type, DRRS mode), LFP backlight (type, controller, PWM frequency), LFP power (DRRS,
// VRR). Knobs: "version,panel_type,drrs_mode,bl_type,bl_controller,vrr" (drrs_mode as the VBT encodes it:
// 0 static, 2 seamless, 3 none).
static u8 *synthetic_vbt(const char *knobs, size_t *len)
{
	unsigned version, pt, drrs, bl_type, bl_ctrl, vrr;
	u8 *img = calloc(1, 8192);
	struct vbt_header *vh = (struct vbt_header *)img;
	struct bdb_header *bh;
	size_t pos;
	if (sscanf(knobs, "%u,%u,%u,%u,%u,%u", &version, &pt, &drrs, &bl_type, &bl_ctrl, &vrr) != 6 || pt > 15)
		usage();
	memcpy(vh->signature, "$VBT LUNARLAKE      ", 20);
	vh->version = 100;
	vh->header_size = sizeof(*vh);
	vh->bdb_offset = sizeof(*vh);
	bh = (struct bdb_header *)(img + vh->bdb_offset);
	memcpy(bh->signature, "BIOS_DATA_BLOCK ", 16);
	bh->version = version;
	bh->header_size = sizeof(*bh);
	pos = vh->bdb_offset + sizeof(*bh);
#define VBT_BLOCK(id, type, var) \
	for (type *var = (type *)(img + pos + 3); var; img[pos] = (id), img[pos + 1] = sizeof(type) & 0xff, \
	     img[pos + 2] = sizeof(type) >> 8, pos += 3 + sizeof(type), var = NULL)
	{
		struct { struct bdb_general_definitions defs; struct child_device_config child; } __packed *g =
			(void *)(img + pos + 3);
		g->defs.child_dev_size = sizeof(g->child);
		g->child.device_type = DEVICE_TYPE_eDP;
		g->child.dvo_port = DVO_PORT_DPA;
		g->child.aux_channel = DP_AUX_A;
		g->child.handle = DEVICE_HANDLE_LFP1;
		g->child.dp_max_lane_count = 3;   // version >= 244: lanes - 1
		img[pos] = BDB_GENERAL_DEFINITIONS;
		img[pos + 1] = sizeof(*g) & 0xff;
		img[pos + 2] = sizeof(*g) >> 8;
		pos += 3 + sizeof(*g);
	}
	VBT_BLOCK(BDB_LFP_OPTIONS, struct bdb_lfp_options, o) {
		o->panel_type = pt;
		o->panel_type2 = 0xff;
		o->dps_panel_type_bits = drrs << (pt * 2);
	}
	VBT_BLOCK(BDB_LFP_BACKLIGHT, struct bdb_lfp_backlight, b) {
		b->entry_size = sizeof(b->data[0]);
		b->data[pt].type = BDB_BACKLIGHT_TYPE_PWM;
		b->data[pt].pwm_freq_hz = 1000;
		b->backlight_control[pt].type = bl_type;
		b->backlight_control[pt].controller = bl_ctrl;
		b->brightness_precision_bits[pt] = 8;
	}
	VBT_BLOCK(BDB_LFP_POWER, struct bdb_lfp_power, w) {
		w->drrs = drrs == 3 ? 0 : BIT(pt);
		w->vrr_feature_enabled = vrr ? BIT(pt) : 0;
	}
#undef VBT_BLOCK
	bh->bdb_size = pos - vh->bdb_offset;
	vh->vbt_size = pos;
	*len = pos;
	return img;
}

static void usage(void)
{
	fprintf(stderr, "PanelPredict --edid FILE [--dpcd FILE] [--vbt FILE] [--regs OFF=VAL,...] "
		"[--fw-mn DATA_M,DATA_N,LINK_M,LINK_N,TU] [--synthetic-vbt VER,PANEL,DRRS,BLTYPE,BLCTRL,VRR] [--dp]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	const char *edid_path = NULL, *dpcd_path = NULL, *vbt_path = NULL, *regs = NULL, *synth = NULL;
	u8 *edid, *dpcd_file = NULL, *vbt = NULL;
	size_t edid_len, dpcd_len = 0, vbt_len = 0;
	const struct drm_display_mode *m;
	struct prediction p60 = {0};

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--edid") && i + 1 < argc) edid_path = argv[++i];
		else if (!strcmp(argv[i], "--dpcd") && i + 1 < argc) dpcd_path = argv[++i];
		else if (!strcmp(argv[i], "--vbt") && i + 1 < argc) vbt_path = argv[++i];
		else if (!strcmp(argv[i], "--regs") && i + 1 < argc) regs = argv[++i];
		else if (!strcmp(argv[i], "--synthetic-vbt") && i + 1 < argc) synth = argv[++i];
		else if (!strcmp(argv[i], "--dp")) g_dp_sink = true;	/* #843: the sink is an external DP display */
		else if (!strcmp(argv[i], "--fw-mn") && i + 1 < argc) {
			if (sscanf(argv[++i], "%u,%u,%u,%u,%u", &g_fw_mn.data_m, &g_fw_mn.data_n, &g_fw_mn.link_m,
				   &g_fw_mn.link_n, &g_fw_mn.tu) != 5) usage();
			g_fw_mn_given = true;
		} else usage();
	}
	if (!edid_path)
		usage();
	setvbuf(stdout, NULL, _IONBF, 0);
	setup_display();
	edid = read_file(edid_path, &edid_len);
	if (dpcd_path)
		dpcd_file = read_file(dpcd_path, &dpcd_len);
	if (g_dp_sink) {	/* #843: the EDID's modes, the --dpcd image (offset 0), Linux's VRR on each */
		g_dig.base.type = INTEL_OUTPUT_DP;
		edid_stage(edid, edid_len);
		memset(g_dpcd, 0, sizeof(g_dpcd));
		if (dpcd_file)
			memcpy(g_dpcd, dpcd_file, min(dpcd_len, sizeof(g_dpcd)));
		sink_stage();
		print_rates("sink rates", g_dig.dp.sink_rates, g_dig.dp.num_sink_rates);
		print_rates("common rates", g_dig.dp.common_rates, g_dig.dp.num_common_rates);
		dp_vrr_stage();
		return 0;
	}
	if (regs) {
		for (const char *s = regs; *s && g_nregs < 32;) {
			unsigned off, val;
			int n = 0;
			if (sscanf(s, "%x=%x%n", &off, &val, &n) != 2) usage();
			g_regs[g_nregs++] = (struct reg_word){ off, val };
			s += n;
			if (*s == ',') s++;
		}
	}

	if (vbt_path || synth) {
		vbt = vbt_path ? read_file(vbt_path, &vbt_len) : synthetic_vbt(synth, &vbt_len);
		vbt_stage(vbt, vbt_len);
	} else {
		printf("== VBT: not given; panel VBT fields at Linux's defaults (init_vbt_panel_defaults)\n");
		vbt_defaults_stage();
	}

	edid_stage(edid, edid_len);
	vbt_late_stage();

	for (int s = -1; s < (int)ARRAY_SIZE(dpcd_scenarios); s++) {
		if (s < 0 && !dpcd_file)
			continue;
		if (s >= 0 && dpcd_file)
			break;
		if (s < 0) {
			memset(g_dpcd, 0, sizeof(g_dpcd));
			memcpy(g_dpcd, dpcd_file, min(dpcd_len, sizeof(g_dpcd)));
			printf("== sink: --dpcd file (%zu bytes)\n", dpcd_len);
		} else {
			dpcd_from_scenario(&dpcd_scenarios[s]);
			printf("== sink scenario: %s\n", dpcd_scenarios[s].name);
		}
		sink_stage();
		print_rates("source rates", g_dig.dp.source_rates, g_dig.dp.num_source_rates);
		print_rates("sink rates", g_dig.dp.sink_rates, g_dig.dp.num_sink_rates);
		print_rates("common rates", g_dig.dp.common_rates, g_dig.dp.num_common_rates);
		printf("  max lanes %d, use_max_params %d\n", g_dig.dp.link.max_lane_count, g_dig.dp.use_max_params);
		list_for_each_entry(m, &g_conn.base.modes, head) {
			struct prediction p;
			printf("  request %ux%u@%d (%d kHz):\n", m->hdisplay, m->vdisplay, drm_mode_vrefresh(m), m->clock);
			p = predict_mode(m, s > 0);
			print_prediction(&p);
			if (drm_mode_vrefresh(m) == 60 && s <= 0)
				p60 = p;
		}
		if (s <= 0)
			initial_stage();
	}

	for (int variant = 0; variant < 2; variant++) {
		struct intel_vbt_panel_data saved = g_conn.panel.vbt;
		u8 saved_dpcd[sizeof(g_dpcd)];
		memcpy(saved_dpcd, g_dpcd, sizeof(g_dpcd));
		if (!dpcd_file)
			dpcd_from_scenario(&dpcd_scenarios[0]);
		if (variant == 0) {
			printf("== variant: VBT DRRS type seamless (update_m_n), first sink scenario\n");
			g_conn.panel.vbt.drrs_type = DRRS_TYPE_SEAMLESS;
		} else {
			printf("== variant: VBT VRR on and DPCD MSA_TIMING_PAR_IGNORED, first sink scenario\n");
			g_conn.panel.vbt.vrr = true;
			g_dpcd[DP_DOWN_STREAM_PORT_COUNT] |= DP_MSA_TIMING_PAR_IGNORED;
		}
		sink_stage();
		printf("  intel_vrr_is_capable %d\n", intel_vrr_is_capable(&g_conn));
		list_for_each_entry(m, &g_conn.base.modes, head) {
			struct prediction p = predict_mode(m, true);
			printf("  request %ux%u@%d:\n", m->hdisplay, m->vdisplay, drm_mode_vrefresh(m));
			print_prediction(&p);
		}
		g_conn.panel.vbt = saved;
		memcpy(g_dpcd, saved_dpcd, sizeof(g_dpcd));
		sink_stage();
	}

	lrr_stage();
	vrr_stage();
	drrs_stage("VBT as parsed");
	{	// the same with the VBT forced to seamless DRRS (a panel whose VBT says none still gets the verdict)
		enum drrs_type saved = g_conn.panel.vbt.drrs_type;
		g_conn.panel.vbt.drrs_type = DRRS_TYPE_SEAMLESS;
		drrs_stage("VBT forced seamless");
		g_conn.panel.vbt.drrs_type = saved;
	}
	if (g_dpcd[DP_DOWN_STREAM_PORT_COUNT] & DP_MSA_TIMING_PAR_IGNORED) {
		// the same request on a sink without MSA_TIMING_PAR_IGNORED: Linux keeps today's choice
		u8 saved = g_dpcd[DP_DOWN_STREAM_PORT_COUNT];
		g_dpcd[DP_DOWN_STREAM_PORT_COUNT] &= ~DP_MSA_TIMING_PAR_IGNORED;
		sink_stage();
		printf("== LRR without DPCD MSA_TIMING_PAR_IGNORED\n");
		lrr_stage();
		g_dpcd[DP_DOWN_STREAM_PORT_COUNT] = saved;
		sink_stage();
	}
	claim_stage(&p60);

	printf("== backlight path (intel_backlight_init_funcs; EDID HDR static metadata from the EDID above)\n");
	if (vbt || dpcd_file) {
		printf("  VBT type %s, DPCD 0x701 0x%02x 0x702 0x%02x, 0x340 0x%02x 0x341 0x%02x -> %s\n",
		       backlight_type_name(g_conn.panel.vbt.backlight.type), g_dpcd[0x701], g_dpcd[0x702], g_dpcd[0x340],
		       g_dpcd[0x341], backlight_stage());
		printf("  controller %d, PWM %u Hz, min brightness %u, active low %d\n", g_conn.panel.vbt.backlight.controller,
		       g_conn.panel.vbt.backlight.pwm_freq_hz, g_conn.panel.vbt.backlight.min_brightness,
		       g_conn.panel.vbt.backlight.active_low_pwm);
	}
	if (!vbt || !dpcd_file) {
		static const int types[] = { INTEL_BACKLIGHT_DISPLAY_DDI, INTEL_BACKLIGHT_VESA_EDP_AUX_INTERFACE,
			INTEL_BACKLIGHT_PMIC };
		u8 saved[0x800];
		memcpy(saved, g_dpcd, sizeof(saved));
		for (unsigned t = 0; t < ARRAY_SIZE(types); t++) {
			for (int vesa = 0; vesa < 2; vesa++) {
				for (int tcon = 0; tcon < 2; tcon++) {
					g_conn.panel.vbt.backlight.type = types[t];
					if (!dpcd_file) {
						g_dpcd[DP_EDP_GENERAL_CAP_1] = vesa ? DP_EDP_TCON_BACKLIGHT_ADJUSTMENT_CAP : 0;
						g_dpcd[DP_EDP_BACKLIGHT_ADJUSTMENT_CAP] = vesa ? DP_EDP_BACKLIGHT_BRIGHTNESS_AUX_SET_CAP : 0;
						g_dpcd[INTEL_EDP_HDR_TCON_CAP0] = tcon ? 1 : 0;
						g_dpcd[INTEL_EDP_HDR_TCON_CAP1] = tcon ? INTEL_EDP_HDR_TCON_BRIGHTNESS_NITS_CAP : 0;
						drm_dp_dpcd_read(&g_dig.dp.aux, DP_EDP_DPCD_REV, g_dig.dp.edp_dpcd, sizeof(g_dig.dp.edp_dpcd));
					} else if (vesa || tcon) {
						continue;
					}
					panel_quiet = 1;
					const char *path = backlight_stage();
					panel_quiet = 0;
					printf("  VBT type %-24s VESA caps %d Intel TCON nits %d -> %s\n", backlight_type_name(types[t]),
					       vesa, tcon, path);
				}
			}
		}
		memcpy(g_dpcd, saved, sizeof(saved));
	}

	cdclk_stage(g_nregs > 0);
	free(edid);
	free(dpcd_file);
	free(vbt);
	printf("panel predict DONE\n");
	return 0;
}
