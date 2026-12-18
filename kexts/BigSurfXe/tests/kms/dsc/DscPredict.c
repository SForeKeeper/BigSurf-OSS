// SPDX-License-Identifier: MIT
// #126 X3: runs Linux's own DP link, joiner, DSC and FEC code on
// an external sink's DPCD and modes and prints what Linux would choose and program: uncompressed or DSC and why
// (intel_dp_compute_link_config), joined pipes, FEC, slices, VDSC engines, input and compressed bpp, the link, the
// rate-control parameters, then the enable steps in intel_ddi.c's pre-enable order with every DPCD write, every
// register write and the PPS SDP. predict_dsc.py pastes the vendored code at the ACTUAL_ markers. One display
// (Xe2_LPD, display version 20), one SST DP connector on a Type-C port with a C20 PHY, one CRTC on the pipe given.
#include "panel_double.h"

// ACTUAL_HEADERS

// ---- doubles: DRM core ---------------------------------------------------------------------------------------
#define cpu_to_be16(x) __builtin_bswap16(x)
#define BITS_PER_BYTE 8
#define EXPORT_SYMBOL_IF_KUNIT(x)
#define for_each_set_bit(bit, addr, size) \
	for ((bit) = 0; (bit) < (size); (bit)++) if (*(addr) & (1UL << (bit)))
#define str_enable_disable(b) ((b) ? "enable" : "disable")
#define USEC_PER_MSEC 1000
struct drm_device { int unused; };
struct drm_mode_object { u32 id; };
struct drm_display_info { unsigned int bpc; u32 color_formats; bool is_hdmi; };
struct drm_encoder { struct drm_mode_object base; const char *name; };
struct drm_connector {
	struct drm_device *dev;
	struct drm_mode_object base;
	const char *name;
	int connector_type;
	struct drm_display_info display_info;
};
struct drm_crtc { struct drm_device *dev; struct drm_mode_object base; const char *name; };
struct drm_connector_state { struct drm_connector *connector; struct drm_crtc *crtc; int max_bpc, max_requested_bpc; };
struct drm_dp_mst_port { struct drm_dp_aux *passthrough_aux; };
static struct drm_device g_drm;

// The DPCD: an array; AUX writes are logged and can be made to fail per address (a NAK or timeout the sink or the
// LTTPR can produce). Once DP_TP_CTL has FEC on, the port reports FEC_ENABLE_LIVE in DP_TP_STATUS (unless the run
// says it never does: --fec-not-live) and the sink sets "decode enable detected" in DPCD 0x280 (unless
// --fec-not-detected: a sink that decodes FEC but does not report it). #127 X4 --fec-stale: a sink whose FEC decoder
// still counts as on from an earlier FEC session whose end it never saw (Linux clears DP_TP_CTL FEC only after
// DP_TP_CTL is off, so no decode-disable sequence reaches the wire), so the first decode-enable sequence is no
// transition and is not reported.
static u8 g_dpcd[0x300];
static int g_fail_aux = -1;
static bool g_fec_not_live, g_fec_not_detected, g_fec_stale, g_sink_fec_on;
static int g_aux_writes;
static ssize_t drm_dp_dpcd_read(struct drm_dp_aux *aux, unsigned int off, void *buf, size_t size)
{
	(void)aux;
	if ((int)off == g_fail_aux)
		return -EIO;
	if (off + size > sizeof(g_dpcd))
		return -EIO;
	memcpy(buf, g_dpcd + off, size);
	return size;
}
static ssize_t drm_dp_dpcd_readb(struct drm_dp_aux *aux, unsigned int off, u8 *v) { return drm_dp_dpcd_read(aux, off, v, 1); }
static ssize_t drm_dp_dpcd_writeb(struct drm_dp_aux *aux, unsigned int off, u8 v)
{
	(void)aux;
	g_aux_writes++;
	if ((int)off == g_fail_aux) {
		printf("  aux write 0x%03x <- 0x%02x: -EIO\n", off, v);
		return -EIO;
	}
	printf("  aux write 0x%03x <- 0x%02x\n", off, v);
	if (off == DP_FEC_STATUS)
		g_dpcd[off] &= ~v;		// write-1-to-clear
	else
		g_dpcd[off] = v;
	return 1;
}
// readx_poll_timeout as linux/iopoll.h: poll every sleep_us until cond or timeout_us; time is counted, not slept
static int g_poll_reads;
#define readx_poll_timeout(op, addr, val, cond, sleep_us, timeout_us) ({ \
	int __left = (timeout_us), __ret = 0; \
	for (;;) { \
		(val) = op(addr); g_poll_reads++; \
		if (cond) break; \
		if (__left <= 0) { (val) = op(addr); __ret = (cond) ? 0 : -ETIMEDOUT; break; } \
		__left -= (sleep_us); \
	} \
	__ret; })
#define ETIMEDOUT 60

// ---- doubles: i915 display ------------------------------------------------------------------------------------
enum pipe { INVALID_PIPE = -1, PIPE_A = 0, PIPE_B, PIPE_C, PIPE_D, _PIPE_EDP, I915_MAX_PIPES = _PIPE_EDP };
enum transcoder { INVALID_TRANSCODER = -1, TRANSCODER_A = 0, TRANSCODER_B, TRANSCODER_C, TRANSCODER_D,
		  TRANSCODER_EDP, TRANSCODER_DSI_0, TRANSCODER_DSI_1 };
enum port { PORT_NONE = -1, PORT_A = 0, PORT_B, PORT_C, PORT_D, PORT_E, PORT_F, PORT_G, PORT_H, PORT_I,
	    PORT_TC1 = PORT_D, PORT_TC2, PORT_TC3, PORT_TC4 };
enum intel_output_format { INTEL_OUTPUT_FORMAT_RGB, INTEL_OUTPUT_FORMAT_YCBCR420, INTEL_OUTPUT_FORMAT_YCBCR444 };
enum intel_output_type { INTEL_OUTPUT_UNUSED = 0, INTEL_OUTPUT_HDMI = 6, INTEL_OUTPUT_DP = 7, INTEL_OUTPUT_EDP = 8,
			 INTEL_OUTPUT_DSI = 9, INTEL_OUTPUT_DDI = 10, INTEL_OUTPUT_DP_MST = 11 };
#define MISSING_CASE_RET(x) MISSING_CASE(x)

struct intel_display {
	struct drm_device *drm;
	int ver;
	struct {
		unsigned battlemage : 1, dg2 : 1, alderlake_p : 1, alderlake_s : 1, dg1 : 1, rocketlake : 1,
			jasperlake : 1, elkhartlake : 1, geminilake : 1, broxton : 1, haswell : 1, haswell_ulx : 1,
			broadwell : 1, cherryview : 1;
	} platform;
	struct { int max_cdclk_freq, max_dotclk_freq; } cdclk;
	struct { bool has_dsc; } runtime;
};
#define drm_i915_private intel_display
static struct intel_display g_display;
#define to_intel_display(x) (&g_display)
#define to_i915(x) (&g_display)
#define DISPLAY_VER(d) ((d)->ver)
#define DISPLAY_VERx100(d) ((d)->ver * 100)
#define IS_DISPLAY_VER(d, a, b) (DISPLAY_VER(d) >= (a) && DISPLAY_VER(d) <= (b))
#define IS_ROCKETLAKE(d) ((d)->platform.rocketlake)
#define IS_BROADWELL(d) ((d)->platform.broadwell)
#define IS_HASWELL(d) ((d)->platform.haswell)
#define IS_CHERRYVIEW(d) ((d)->platform.cherryview)
#define IS_BATTLEMAGE(d) ((d)->platform.battlemage)
#define HAS_DSC(d) ((d)->runtime.has_dsc)
#define HAS_DSC_MST(d) (DISPLAY_VER(d) >= 12 && HAS_DSC(d))
#define HAS_BIGJOINER(d) (DISPLAY_VER(d) >= 11 && HAS_DSC(d))
#define HAS_UNCOMPRESSED_JOINER(d) (DISPLAY_VER(d) >= 13)
#define HAS_ULTRAJOINER(d) ((DISPLAY_VER(d) >= 20 || ((d)->platform.dg2 && DISPLAY_VER(d) == 14)) && HAS_DSC(d))
#define HAS_DOUBLE_WIDE(d) (DISPLAY_VER(d) < 4)

struct intel_encoder { struct drm_encoder base; enum port port; enum intel_output_type type; void *devdata; };
struct intel_crtc_state;
struct intel_dp {
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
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
	struct { int max_bpc, min_tmds_clock, max_tmds_clock, pcon_max_frl_bw; } dfp;
	void *tunnel;
	struct intel_connector *attached_connector;
	// debugfs i915_dsc_fec_support, i915_dsc_bpc, i915_dsc_output_format, i915_dsc_fractional_bpp
	bool force_dsc_en;
	int force_dsc_output_format;
	bool force_dsc_fractional_bpp_en;
	int force_dsc_bpc;
};
struct intel_digital_port {
	struct intel_encoder base;
	struct intel_dp dp;
	int max_lanes;
	void (*write_infoframe)(struct intel_encoder *encoder, const struct intel_crtc_state *crtc_state,
				unsigned int type, const void *frame, ssize_t len);
};
struct intel_connector {
	struct drm_connector base;
	struct intel_encoder *encoder;
	struct intel_dp *mst_port;
	struct drm_dp_mst_port *port;
	int force_joined_pipes;
	struct { struct { struct { int max_link_rate, bpp; bool dsc_disable; } edp; } vbt; } panel;
	struct {
		u8 dsc_dpcd[DP_DSC_RECEIVER_CAP_SIZE];
		u8 fec_capability;
		u8 dsc_hblank_expansion_quirk;
		struct drm_dp_aux *dsc_decompression_aux;
		bool dsc_decompression_enabled;
	} dp;
};
static struct intel_digital_port g_dig;
static struct intel_connector g_conn;
#define to_intel_connector(c) container_of(c, struct intel_connector, base)
#define enc_to_intel_dp(e) (&g_dig.dp)
#define enc_to_dig_port(e) (&g_dig)
#define dp_to_dig_port(d) (&g_dig)
#define intel_attached_dp(c) (&g_dig.dp)
static bool intel_dp_tunnel_bw_alloc_is_enabled(struct intel_dp *dp) { (void)dp; return false; }   // not built
static int drm_dp_tunnel_available_bw(void *t) { (void)t; return 0; }
static int drm_dp_tunnel_max_dprx_rate(void *t) { (void)t; return 0; }
static int drm_dp_tunnel_max_dprx_lane_count(void *t) { (void)t; return 0; }
static bool intel_encoder_is_combo(struct intel_encoder *e) { (void)e; return false; }   // LNL: C10/C20 PHYs
static bool intel_encoder_is_c10phy(struct intel_encoder *e) { return e->port == PORT_A || e->port == PORT_B; }
static int intel_tc_port_max_lane_count(struct intel_digital_port *d) { return d->max_lanes; }
static int intel_bios_dp_max_link_rate(void *devdata) { (void)devdata; return 0; }   // VBT child: no limit
static int intel_bios_dp_max_lane_count(void *devdata) { (void)devdata; return 0; }
// intel_dp.c intel_dp_link_config_init builds the link-training fallback table; the compute does not read it
static void intel_dp_link_config_init(struct intel_dp *d) { (void)d; }

struct intel_crtc { struct drm_crtc base; enum pipe pipe; };
static struct intel_crtc g_crtc;
static struct intel_crtc g_crtc2;	/* #127 X4: the joiner secondary (pipe + 1) */
#define to_intel_crtc(c) container_of(c, struct intel_crtc, base)
struct intel_crtc_state {
	struct { struct drm_display_mode adjusted_mode, mode; } hw;
	struct { struct drm_crtc *crtc; } uapi;
	enum intel_output_format output_format, sink_format;
	enum transcoder cpu_transcoder, mst_master_transcoder;
	int pipe_bpp, port_clock, lane_count, pixel_rate, max_link_bpp_x16;
	bool fec_enable;
	u8 joiner_pipes;
	struct {
		bool compression_enable;
		int num_streams;
		u16 compressed_bpp_x16;
		u8 slice_count;
		struct drm_dsc_config config;
	} dsc;
	struct intel_link_m_n { u32 tu; } dp_m_n;
};
static bool intel_crtc_has_type(const struct intel_crtc_state *s, enum intel_output_type t) { (void)s; return t == INTEL_OUTPUT_DP; }
struct link_config_limits {
	int min_rate, max_rate;
	int min_lane_count, max_lane_count;
	struct { int min_bpp, max_bpp; } pipe;
	struct { int min_bpp_x16, max_bpp_x16; } link;
};
// intel_dp_compute_link_config's atomic state is used only by the MST AUX refcount walk, not reached on SST
struct intel_atomic_state { struct { struct drm_device *dev; } base; };
#define for_each_oldnew_connector_in_state(st, c, o, n, i) for ((i) = 0, (c) = NULL, (o) = NULL, (n) = NULL; (i) < 0; (i)++)
static void intel_dp_test_compute_config(struct intel_dp *d, struct intel_crtc_state *s, struct link_config_limits *l)
{ (void)d; (void)s; (void)l; }   // DP compliance test requests only
static int intel_dp_hdmi_compute_bpc(struct intel_dp *d, const struct intel_crtc_state *s, int bpc, bool r)
{ (void)d; (void)s; (void)bpc; (void)r; abort(); }   // no DFP on this sink (DPCD 0x005 = 0)
static int intel_dp_mtp_tu_compute_config(struct intel_dp *d, struct intel_crtc_state *s, int a, int b,
					  struct drm_connector_state *c, int t, bool dsc)
{ (void)d; (void)s; (void)a; (void)b; (void)c; (void)t; (void)dsc; abort(); }   // 128b/132b only; no UHBR here
struct drm_display_mode;
static const struct drm_display_mode *intel_panel_highest_mode(struct intel_connector *c, const struct drm_display_mode *m)
{ (void)c; (void)m; abort(); }   // eDP with seamless M/N only
#define HAS_DOUBLE_BUFFERED_M_N(d) (DISPLAY_VER(d) >= 9)
static enum drrs_type intel_panel_drrs_type(struct intel_connector *c) { (void)c; return DRRS_TYPE_NONE; }   // no VBT panel
static bool intel_dp_is_uhbr(const struct intel_crtc_state *s) { return drm_dp_is_uhbr_rate(s->port_clock); }

// ---- doubles: registers -----------------------------------------------------------------------------------------
typedef struct { u32 reg; } i915_reg_t;
#define _MMIO(r) ((const i915_reg_t){ .reg = (r) })
#define INVALID_MMIO_REG _MMIO(0)
#define REG_BIT(n) ((u32)(1U << (n)))
#define REG_GENMASK(h, l) ((u32)GENMASK(h, l))
#define REG_FIELD_PREP(mask, val) ((((u32)(val)) << __builtin_ctz(mask)) & (mask))
#define REG_FIELD_GET(mask, val) ((((u32)(val)) & (mask)) >> __builtin_ctz(mask))
#define _PICK_EVEN(__index, __a, __b) ((__a) + (__index) * ((__b) - (__a)))
#define _PICK_EVEN_2RANGES(__index, __c_index, __a, __b, __c, __d) \
	((__index) < (__c_index) ? _PICK_EVEN(__index, __a, __b) : _PICK_EVEN((__index) - (__c_index), __c, __d))
#define _PIPE(pipe, a, b) _PICK_EVEN(pipe, a, b)
#define _MMIO_PIPE(pipe, a, b) _MMIO(_PIPE(pipe, a, b))
#define _TRANS(tran, a, b) _PICK_EVEN(tran, a, b)
#define _MMIO_TRANS(tran, a, b) _MMIO(_TRANS(tran, a, b))
#define _PORT(port, a, b) _PICK_EVEN(port, a, b)
#define _MMIO_PORT(port, a, b) _MMIO(_PORT(port, a, b))
// display 20 transcoder offsets as intel_display_device.c's XE_LPD/XE2_LPD tables give them (TRANSCODER_A..D)
static const u32 g_trans_offsets[] = { 0x60000, 0x61000, 0x62000, 0x63000 };
#define _MMIO_TRANS2(display, tran, reg) _MMIO(g_trans_offsets[tran] - g_trans_offsets[TRANSCODER_A] + (reg))
// ACTUAL_REGISTERS

struct de_write { u32 reg, val; };
static struct de_write g_writes[256];
static int g_nwrites;
static u32 de_value(u32 reg)
{
	for (int i = g_nwrites - 1; i >= 0; i--)
		if (g_writes[i].reg == reg)
			return g_writes[i].val;
	return 0;
}
static void intel_de_write(struct intel_display *d, i915_reg_t r, u32 v)
{
	(void)d;
	if (g_nwrites < (int)ARRAY_SIZE(g_writes))
		g_writes[g_nwrites++] = (struct de_write){ r.reg, v };
}
static u32 g_dp_tp_ctl_reg, g_dp_tp_status_reg;
static u32 intel_de_read(struct intel_display *d, i915_reg_t r)
{
	(void)d;
	if (r.reg == g_dp_tp_status_reg)	// FEC_ENABLE_LIVE follows DP_TP_CTL's FEC enable when the sink decodes it
		return (de_value(g_dp_tp_ctl_reg) & DP_TP_CTL_FEC_ENABLE) && !g_fec_not_live ?
		       DP_TP_STATUS_FEC_ENABLE_LIVE : 0;
	return de_value(r.reg);
}
static u32 intel_de_rmw(struct intel_display *d, i915_reg_t r, u32 clear, u32 set)
{
	u32 old = intel_de_read(d, r);

	intel_de_write(d, r, (old & ~clear) | set);
	if (r.reg == g_dp_tp_ctl_reg && (set & DP_TP_CTL_FEC_ENABLE)) {
		if (!g_fec_not_detected && !g_sink_fec_on)
			g_dpcd[DP_FEC_STATUS] |= DP_FEC_DECODE_EN_DETECTED;	// the sink sees FEC-coded symbols
		g_sink_fec_on = true;
	}
	return old;
}
static int intel_de_wait_for_set(struct intel_display *d, i915_reg_t r, u32 mask, unsigned int ms)
{
	(void)ms;
	return (intel_de_read(d, r) & mask) == mask ? 0 : -ETIMEDOUT;
}
static int intel_de_wait_for_clear(struct intel_display *d, i915_reg_t r, u32 mask, unsigned int ms)
{
	(void)ms;
	return intel_de_read(d, r) & mask ? -ETIMEDOUT : 0;
}

// the PPS SDP as hsw_write_infoframe receives it (dig_port->write_infoframe for a DDI port, intel_hdmi.c:3030)
static u8 g_pps_sdp[sizeof(struct drm_dsc_pps_infoframe)];
static int g_pps_sdp_len;
static void record_infoframe(struct intel_encoder *e, const struct intel_crtc_state *s, unsigned int type,
			     const void *frame, ssize_t len)
{
	(void)e; (void)s;
	printf("  write_infoframe type 0x%x len %zd\n", type, len);
	memcpy(g_pps_sdp, frame, min((size_t)len, sizeof(g_pps_sdp)));
	g_pps_sdp_len = (int)len;
}

// #127 X4: the glue's side of E-DISP-FECRETRY (glue/xe/bsxe_display_xe.c): the recorded waits
static int g_fec_ret = 1, g_fec_waits;
void bsxe_display_fec_waited(enum port port, int ret)
{
	(void)port;
	g_fec_ret = ret;
	g_fec_waits++;
}

// ---- the vendored code -----------------------------------------------------------------------------------------
// ACTUAL_CODE

// ---- inputs ------------------------------------------------------------------------------------------------------
static int hex_bytes(const char *s, u8 *out, int cap)
{
	int n = 0;
	while (*s && n < cap) {
		while (*s == ' ' || *s == ':')
			s++;
		if (!s[0] || !s[1])
			break;
		char b[3] = { s[0], s[1], 0 };
		out[n++] = (u8)strtoul(b, NULL, 16);
		s += 2;
	}
	return n;
}

struct mode_arg { int clock, hdisplay, htotal, vdisplay, vtotal; };

static void set_mode(struct drm_display_mode *m, const struct mode_arg *a)
{
	memset(m, 0, sizeof(*m));
	m->clock = m->crtc_clock = a->clock;
	m->hdisplay = m->crtc_hdisplay = a->hdisplay;
	m->htotal = m->crtc_htotal = a->htotal;
	m->vdisplay = m->crtc_vdisplay = a->vdisplay;
	m->vtotal = m->crtc_vtotal = a->vtotal;
}

// intel_dp_detect's DP-sink reads in its order (intel_dp_get_dpcd, intel_dp_detect_dsc_caps/intel_dp_get_dsc_sink_cap
// copy 0x060-0x06f and 0x090), then intel_dp_reset_link_params' maxima
static void sink_stage(void)
{
	struct intel_dp *dp = &g_dig.dp;

	memcpy(dp->dpcd, g_dpcd, sizeof(dp->dpcd));
	memcpy(g_conn.dp.dsc_dpcd, g_dpcd + DP_DSC_SUPPORT, sizeof(g_conn.dp.dsc_dpcd));
	g_conn.dp.fec_capability = g_dpcd[DP_FEC_CAPABILITY];
	intel_dp_set_sink_rates(dp);
	intel_dp_set_max_sink_lane_count(dp);
	intel_dp_set_source_rates(dp);
	intel_dp_set_common_rates(dp);
	dp->link.max_rate = intel_dp_max_common_rate(dp);
	dp->link.max_lane_count = intel_dp_max_common_lane_count(dp);
}

static void print_regs(int from)
{
	for (int i = from; i < g_nwrites; i++)
		printf("  reg 0x%05x <- 0x%08x\n", g_writes[i].reg, g_writes[i].val);
}

static void predict(const struct mode_arg *a, enum pipe pipe, int sink_bpc, bool enable)
{
	struct intel_crtc_state cs;
	struct drm_connector_state conn_state = { &g_conn.base, &g_crtc.base, 0, 12 };
	struct intel_atomic_state state = { { &g_drm } };
	int ret;

	memset(&cs, 0, sizeof(cs));
	g_crtc.pipe = pipe;
	cs.uapi.crtc = &g_crtc.base;
	cs.cpu_transcoder = (enum transcoder)pipe;
	set_mode(&cs.hw.mode, a);
	set_mode(&cs.hw.adjusted_mode, a);
	cs.output_format = cs.sink_format = INTEL_OUTPUT_FORMAT_RGB;
	cs.max_link_bpp_x16 = INT_MAX;   // intel_link_bw_init_limits: no link BW limit on a single SST pipe
	// drm_atomic_connector_check: max_bpc = EDID bpc capped by the max bpc property (12, intel_attach_dp_properties);
	// compute_baseline_pipe_bpp then compute_sink_pipe_bpp give the pipe 3 x max_bpc
	conn_state.max_bpc = min(sink_bpc ? sink_bpc : 8, conn_state.max_requested_bpc);
	cs.pipe_bpp = 3 * conn_state.max_bpc;
	g_aux_writes = 0;
	printf("== mode %dx%d clock %d kHz (htotal %d vtotal %d) on pipe %c, force_dsc_en %d force_dsc_bpc %d\n",
	       a->hdisplay, a->vdisplay, a->clock, a->htotal, a->vtotal, 'A' + pipe, g_dig.dp.force_dsc_en,
	       g_dig.dp.force_dsc_bpc);
	ret = intel_dp_compute_link_config(&g_dig.base, &cs, &conn_state, true);
	if (ret) {
		printf("  compute: %d\n", ret);
		return;
	}
	cs.pixel_rate = cs.hw.adjusted_mode.crtc_clock;
	printf("  result: joined pipes %d (joiner_pipes 0x%x), dsc %d, fec %d, link %d kHz x%d, pipe_bpp %d, "
	       "compressed_bpp_x16 %d (" FXP_Q4_FMT "), slices %d, vdsc per pipe %d, required %d of %d kB/s\n",
	       intel_crtc_num_joined_pipes(&cs), cs.joiner_pipes, cs.dsc.compression_enable, cs.fec_enable,
	       cs.port_clock, cs.lane_count, cs.pipe_bpp, cs.dsc.compressed_bpp_x16,
	       FXP_Q4_ARGS(cs.dsc.compressed_bpp_x16), cs.dsc.slice_count, cs.dsc.num_streams,
	       intel_dp_config_required_rate(&cs), intel_dp_max_link_data_rate(&g_dig.dp, cs.port_clock, cs.lane_count));
	if (!cs.dsc.compression_enable)
		return;
	// the test dsc_compute_link_config passed (is_bw_sufficient_for_dsc_config, SST: 64 time slots)
	printf("  dsc link check: available %u > required %u (bpp_x16 x FEC clock %d kHz)\n",
	       (u32)cs.port_clock * cs.lane_count * 64 * 16 / 8,
	       (u32)cs.dsc.compressed_bpp_x16 * intel_dp_mode_to_fec_clock(cs.hw.adjusted_mode.clock),
	       intel_dp_mode_to_fec_clock(cs.hw.adjusted_mode.clock));
	{
		const struct drm_dsc_config *c = &cs.dsc.config;

		printf("  dsc config: v%d.%d bpc %d bpp_x16 %d slice %dx%d pic %dx%d line_buf %d block_pred %d "
		       "convert_rgb %d chunk %d initial_xmit_delay %d initial_dec_delay %d scale %d final_offset %d "
		       "rc_model %d first_line_bpg %d\n",
		       c->dsc_version_major, c->dsc_version_minor, c->bits_per_component, c->bits_per_pixel,
		       c->slice_width, c->slice_height, c->pic_width, c->pic_height, c->line_buf_depth,
		       c->block_pred_enable, c->convert_rgb, c->slice_chunk_size, c->initial_xmit_delay,
		       c->initial_dec_delay, c->initial_scale_value, c->final_offset, c->rc_model_size,
		       c->first_line_bpg_offset);
		printf("  vdsc min cdclk %d kHz\n", intel_vdsc_min_cdclk(&cs));
	}
	if (!enable)
		return;
	// mtl_ddi_pre_enable_dp's DSC/FEC steps in order (intel_ddi.c:2805-2847; link training between FEC_READY
	// and DP_TP_CTL FEC), hsw_crtc_enable's intel_dsc_enable (intel_display.c:1816), then the transcoder enable's
	// FEC status wait (intel_ddi.c:3545)
	g_dp_tp_ctl_reg = dp_tp_ctl_reg(&g_dig.base, &cs).reg;
	g_dp_tp_status_reg = dp_tp_status_reg(&g_dig.base, &cs).reg;
	g_nwrites = 0;
	g_poll_reads = 0;
	printf("  -- enable\n");
	intel_dp_sink_enable_decompression(&state, &g_conn, &cs);
	intel_dp_sink_set_fec_ready(&g_dig.dp, &cs, true);
	printf("  (link training)\n");
	// what intel_dp_stop_link_train leaves on the SST port (the Surface's dp-tp-ctl before FEC: 0x80040300)
	intel_de_write(&g_display, dp_tp_ctl_reg(&g_dig.base, &cs), DP_TP_CTL_ENABLE | DP_TP_CTL_MODE_SST |
		       DP_TP_CTL_ENHANCED_FRAME_ENABLE | DP_TP_CTL_LINK_TRAIN_NORMAL);
	g_sink_fec_on = g_fec_stale;
	intel_ddi_enable_fec(&g_dig.base, &cs);
	intel_dsc_dp_pps_write(&g_dig.base, &cs);
	intel_dsc_enable(&cs);
	if (cs.joiner_pipes) {
		// #127 X4: hsw_crtc_enable runs intel_dsc_enable for every joined pipe (for_each_pipe_crtc_modeset_enable,
		// intel_display.c:1811-1814) on the secondary's copy of the primary's state (copy_joiner_crtc_state_modeset)
		struct intel_crtc_state cs2 = cs;

		g_crtc2 = g_crtc;
		g_crtc2.pipe = (enum pipe)(pipe + 1);
		cs2.uapi.crtc = &g_crtc2.base;
		intel_dsc_enable(&cs2);
	}
	bsxe_ddi_wait_for_fec_live(&g_dig.base, &cs);
	ret = g_fec_ret;
	printf("  fec status wait: %d (%d DPCD polls)\n", ret, g_poll_reads);
	printf("  fec waits %d: %d, sink 0x280 0x%02x\n", g_fec_waits, g_fec_ret, g_dpcd[DP_FEC_STATUS]);
	print_regs(0);
	printf("  dss_ctl1 0x%08x dss_ctl2 0x%08x dp_tp_ctl 0x%08x\n", de_value(ICL_PIPE_DSS_CTL1(pipe).reg),
	       de_value(ICL_PIPE_DSS_CTL2(pipe).reg), de_value(g_dp_tp_ctl_reg));
	printf("  dsc0 pps:");
	for (int i = 0; i <= 18; i++)
		if (i <= 10 || i >= 16)
			printf(" %08x", de_value(ICL_DSC0_PPS(pipe, i).reg));
	printf("\n  dsc1 pps:");
	for (int i = 0; i <= 18; i++)
		if (i <= 10 || i >= 16)
			printf(" %08x", de_value(ICL_DSC1_PPS(pipe, i).reg));
	if (cs.joiner_pipes) {
		printf("\n  secondary pipe %c dss_ctl1 0x%08x dss_ctl2 0x%08x\n  sec dsc0 pps:", 'A' + pipe + 1,
		       de_value(ICL_PIPE_DSS_CTL1(pipe + 1).reg), de_value(ICL_PIPE_DSS_CTL2(pipe + 1).reg));
		for (int i = 0; i <= 18; i++)
			if (i <= 10 || i >= 16)
				printf(" %08x", de_value(ICL_DSC0_PPS(pipe + 1, i).reg));
		printf("\n  sec dsc1 pps:");
		for (int i = 0; i <= 18; i++)
			if (i <= 10 || i >= 16)
				printf(" %08x", de_value(ICL_DSC1_PPS(pipe + 1, i).reg));
	}
	printf("\n  pps sdp (%d bytes):", g_pps_sdp_len);
	for (int i = 0; i < g_pps_sdp_len; i++)
		printf("%s%02x", i % 32 ? " " : "\n    ", g_pps_sdp[i]);
	printf("\n  sink: dpcd 0x120 0x%02x 0x160 0x%02x 0x280 0x%02x, decompression_enabled %d\n",
	       g_dpcd[DP_FEC_CONFIGURATION], g_dpcd[DP_DSC_ENABLE], g_dpcd[DP_FEC_STATUS],
	       g_conn.dp.dsc_decompression_enabled);
	g_conn.dp.dsc_decompression_enabled = false;	// intel_dp_sink_disable_decompression at the next disable
}

int main(int argc, char **argv)
{
	struct mode_arg modes[8];
	int nmodes = 0, sink_bpc = 8, pipe = PIPE_B;
	bool enable = true;

	g_display.drm = &g_drm;
	g_display.ver = 20;
	g_display.runtime.has_dsc = true;	// xe2_lpd_display .has_dsc = 1; DFSM/DE_CAP fuses read on the Surface
	g_display.cdclk.max_cdclk_freq = 652800;	// intel_update_max_cdclk: display 11+, 38.4 MHz reference
	g_display.cdclk.max_dotclk_freq = intel_compute_max_dotclk(&g_display);
	g_dig.base.port = PORT_TC1 + 1;	// a Type-C port with a C20 PHY (the XDR's, slot 1)
	g_dig.base.type = INTEL_OUTPUT_DP;
	g_dig.max_lanes = 4;
	g_dig.write_infoframe = record_infoframe;
	g_dig.dp.attached_connector = &g_conn;
	g_conn.base.dev = &g_drm;
	g_conn.base.connector_type = DRM_MODE_CONNECTOR_DisplayPort;
	g_conn.encoder = &g_dig.base;
	g_conn.dp.dsc_decompression_aux = &g_dig.dp.aux;	// intel_dp_init_connector: SST uses the port's AUX
	g_crtc.base.dev = &g_drm;

	for (int i = 1; i < argc; i++) {
		const char *k = argv[i], *v = i + 1 < argc ? argv[i + 1] : "";

		if (!strcmp(k, "--dpcd-000")) { hex_bytes(v, g_dpcd, DP_RECEIVER_CAP_SIZE); i++; }
		else if (!strcmp(k, "--dpcd-060")) { hex_bytes(v, g_dpcd + DP_DSC_SUPPORT, DP_DSC_RECEIVER_CAP_SIZE); i++; }
		else if (!strcmp(k, "--dpcd-090")) { g_dpcd[DP_FEC_CAPABILITY] = (u8)strtoul(v, NULL, 0); i++; }
		else if (!strcmp(k, "--lttpr")) { hex_bytes(v, g_dig.dp.lttpr_common_caps, DP_LTTPR_COMMON_CAP_SIZE); i++; }
		else if (!strcmp(k, "--bpc")) { sink_bpc = atoi(v); i++; }
		else if (!strcmp(k, "--pipe")) { pipe = atoi(v); i++; }
		else if (!strcmp(k, "--force-dsc")) { g_dig.dp.force_dsc_en = true; g_dig.dp.force_dsc_bpc = 10; }
		else if (!strcmp(k, "--fail-aux")) { g_fail_aux = (int)strtoul(v, NULL, 0); i++; }
		else if (!strcmp(k, "--fec-not-detected")) g_fec_not_detected = true;
		else if (!strcmp(k, "--fec-not-live")) g_fec_not_live = true;
		else if (!strcmp(k, "--fec-stale")) g_fec_stale = true;
		else if (!strcmp(k, "--no-enable")) enable = false;
		else if (!strcmp(k, "--mode") && nmodes < 8) {
			struct mode_arg *m = &modes[nmodes++];
			if (sscanf(v, "%d,%d,%d,%d,%d", &m->clock, &m->hdisplay, &m->htotal, &m->vdisplay, &m->vtotal) != 5)
				return 2;
			i++;
		} else {
			fprintf(stderr, "unknown argument %s\n", k);
			return 2;
		}
	}
	sink_stage();
	printf("== sink: dpcd rev 0x%02x, dsc 0x%02x rev 0x%02x slices max %d (sink), slice width max %d, line buf %d, "
	       "bpp incr %d, fec 0x%02x; rates", g_dpcd[0], g_conn.dp.dsc_dpcd[0], g_conn.dp.dsc_dpcd[1],
	       drm_dp_dsc_sink_max_slice_count(g_conn.dp.dsc_dpcd, false),
	       drm_dp_dsc_sink_max_slice_width(g_conn.dp.dsc_dpcd), drm_dp_dsc_sink_line_buf_depth(g_conn.dp.dsc_dpcd),
	       drm_dp_dsc_sink_bpp_incr(g_conn.dp.dsc_dpcd), g_conn.dp.fec_capability);
	for (int i = 0; i < g_dig.dp.num_common_rates; i++)
		printf(" %d", g_dig.dp.common_rates[i]);
	printf("; max %d x%d; max dotclk %d\n", g_dig.dp.link.max_rate, g_dig.dp.link.max_lane_count,
	       g_display.cdclk.max_dotclk_freq);
	for (int i = 0; i < nmodes; i++)
		predict(&modes[i], (enum pipe)pipe, sink_bpc, enable);
	return 0;
}
