// SPDX-License-Identifier: MIT
// #128 X6e: Linux's own DIP writers with the bridge's EDR packet.
// predict_sdp.py pastes the vendored hsw_write_infoframe, hsw_read_infoframe and their type maps (intel_hdmi.c), and
// intel_write_dp_sdp and intel_dp_set_infoframes (intel_dp.c), at the ACTUAL_ marker; the doubles below are the
// display (Xe2_LPD, display 20, DSC present), transcoder B (where the XDR runs) and the register file as a log.
// The calls are the ones the glue makes: bsxe_kms_sdp_write (glue/xe/bsxe_kms_fb.c) calls dig_port->write_infoframe
// (hsw_write_infoframe for every DDI port, intel_hdmi.c:3030) with HDMI_PACKET_TYPE_GAMUT_METADATA and 36 bytes, or
// clears VIDEO_DIP_ENABLE_GMP_HSW with intel_de_rmw. Checks: the register sequence and budget, the bytes read back,
// Linux's enable/fastset clearing GMP and keeping the PPS SDP, the PPS write keeping GMP, the disable clearing both.
#include "panel_double.h"

// ---- doubles: DRM and i915 types --------------------------------------------------------------------------------
// ACTUAL_HEADERS
enum transcoder { INVALID_TRANSCODER = -1, TRANSCODER_A = 0, TRANSCODER_B, TRANSCODER_C, TRANSCODER_D };
struct drm_device { int unused; };
struct intel_display { struct drm_device *drm; int ver; struct { bool has_dsc; } runtime; };
static struct intel_display g_display = { .ver = 20, .runtime = { .has_dsc = true } };
#define to_intel_display(x) (&g_display)
#define DISPLAY_VER(d) ((d)->ver)
#define IS_DISPLAY_VER(d, a, b) (DISPLAY_VER(d) >= (a) && DISPLAY_VER(d) <= (b))
#define HAS_DSC(d) ((d)->runtime.has_dsc)
#define HAS_AS_SDP(d) (DISPLAY_VER(d) >= 13)
struct drm_connector_state { int unused; };
struct drm_dp_vsc_sdp { int unused; };
struct drm_dp_as_sdp { int unused; };
struct hdmi_drm_infoframe { int unused; };
struct intel_crtc_state {
	enum transcoder cpu_transcoder;
	bool has_psr, has_panel_replay;
	struct {
		u32 enable;
		struct drm_dp_vsc_sdp vsc;
		struct { struct hdmi_drm_infoframe drm; } drm;
		struct drm_dp_as_sdp as_sdp;
	} infoframes;
};
struct intel_encoder { int unused; };
struct intel_digital_port {
	struct intel_encoder base;
	void (*write_infoframe)(struct intel_encoder *encoder, const struct intel_crtc_state *crtc_state,
				unsigned int type, const void *frame, ssize_t len);
};
static struct intel_digital_port g_dig;
#define enc_to_dig_port(e) (&g_dig)
// Linux packs these only for a type its crtc state enables; the bridge sets no HDR metadata, VSC or AS SDP.
static int g_packs;
static ssize_t drm_dp_vsc_sdp_pack(const struct drm_dp_vsc_sdp *v, struct dp_sdp *s) { (void)v; (void)s; g_packs++; return -1; }
static ssize_t intel_dp_hdr_metadata_infoframe_sdp_pack(struct intel_display *d, const struct hdmi_drm_infoframe *f,
							 struct dp_sdp *s, size_t n) { (void)d; (void)f; (void)s; (void)n; g_packs++; return -1; }
static ssize_t intel_dp_as_sdp_pack(const struct drm_dp_as_sdp *a, struct dp_sdp *s, size_t n) { (void)a; (void)s; (void)n; g_packs++; return -1; }

// ---- doubles: registers -----------------------------------------------------------------------------------------
typedef struct { u32 reg; } i915_reg_t;
#define _MMIO(r) ((const i915_reg_t){ .reg = (r) })
#define INVALID_MMIO_REG _MMIO(0)
#define REG_BIT(n) ((u32)(1U << (n)))
#define REG_GENMASK(h, l) ((u32)GENMASK(h, l))
static const u32 g_trans_offsets[] = { 0x60000, 0x61000, 0x62000, 0x63000 };
#define _MMIO_TRANS2(display, tran, reg) _MMIO(g_trans_offsets[tran] - g_trans_offsets[TRANSCODER_A] + (reg))
static u32 g_regs[0x10000];		// 0x60000-0x6ffff
static int g_reads, g_writes, g_posting;
struct de_op { char kind; u32 reg, val; };
static struct de_op g_log[64];
static int g_nlog;
static u32 *reg_at(u32 reg) { if (reg < 0x60000 || reg >= 0x70000) { printf("FAIL: register 0x%x\n", reg); exit(1); } return &g_regs[(reg - 0x60000) / 4]; }
static void logop(char kind, u32 reg, u32 val) { if (g_nlog < 64) g_log[g_nlog++] = (struct de_op){ kind, reg, val }; }
static u32 intel_de_read(struct intel_display *d, i915_reg_t r) { (void)d; g_reads++; logop('r', r.reg, *reg_at(r.reg)); return *reg_at(r.reg); }
static void intel_de_write(struct intel_display *d, i915_reg_t r, u32 v) { (void)d; g_writes++; logop('w', r.reg, v); *reg_at(r.reg) = v; }
static void intel_de_posting_read(struct intel_display *d, i915_reg_t r) { (void)d; g_posting++; logop('p', r.reg, *reg_at(r.reg)); }
static u32 intel_de_rmw(struct intel_display *d, i915_reg_t r, u32 clear, u32 set)
{
	u32 old = intel_de_read(d, r);

	intel_de_write(d, r, (old & ~clear) | set);
	return old;
}
// ACTUAL_CODE

// ---- checks ----------------------------------------------------------------------------------------------------
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); failures++; } } while (0)
static void reset_counts(void) { g_reads = g_writes = g_posting = g_nlog = 0; }

// The bridge's packet: CoreDisplay's first SDP packed as updateAndEnableEDRDIP packs it (AGDCTests.cpp).
static const u8 packet[36] = { 0x00, 0x04, 0x20, 0x00, 0x10, 0x08, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
			       0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 0, 0 };

// bsxe_kms_sdp_write's two calls (glue/xe/bsxe_kms_fb.c), with the glue's arguments.
static void glue_write(const struct intel_crtc_state *cs) { g_dig.write_infoframe(&g_dig.base, cs, HDMI_PACKET_TYPE_GAMUT_METADATA, packet, 36); }
static void glue_clear(const struct intel_crtc_state *cs)
{
	intel_de_rmw(&g_display, HSW_TVIDEO_DIP_CTL(&g_display, cs->cpu_transcoder), VIDEO_DIP_ENABLE_GMP_HSW, 0);
}

int main(void)
{
	struct intel_crtc_state cs = { .cpu_transcoder = TRANSCODER_B };
	const u32 ctl = HSW_TVIDEO_DIP_CTL(&g_display, TRANSCODER_B).reg;
	const u32 gmp0 = HSW_TVIDEO_DIP_GMP_DATA(&g_display, TRANSCODER_B, 0).reg;
	u8 back[36];

	g_dig.write_infoframe = hsw_write_infoframe;
	CHECK(ctl == 0x61200 && gmp0 == 0x612e0);	// Apple's 0x60200 / 0x602e0 + (transcoder << 12)
	// DSC on: the PPS SDP's enable is set (intel_dsc_dp_pps_write ran in the pre-enable)
	*reg_at(ctl) = VDIP_ENABLE_PPS;
	reset_counts();
	glue_write(&cs);
	// budget: 1 read, GMP off, 9 data words, GMP on, 1 posting read; the order of Apple's three phases
	CHECK(g_reads == 1 && g_writes == 11 && g_posting == 1 && g_nlog == 13);
	CHECK(g_log[0].kind == 'r' && g_log[0].reg == ctl);
	CHECK(g_log[1].kind == 'w' && g_log[1].reg == ctl && g_log[1].val == VDIP_ENABLE_PPS);
	for (int i = 0; i < 9; i++) {
		u32 word;

		memcpy(&word, packet + 4 * i, 4);
		CHECK(g_log[2 + i].kind == 'w' && g_log[2 + i].reg == gmp0 + 4u * (u32)i && g_log[2 + i].val == word);
	}
	CHECK(g_log[2].val == 0x00200400u && g_log[3].val == 0x00ff0810u);	// header 00 04 20 00; DB0-3 10 08 ff 00
	CHECK(g_log[11].kind == 'w' && g_log[11].reg == ctl && g_log[11].val == (VDIP_ENABLE_PPS | VIDEO_DIP_ENABLE_GMP_HSW));
	CHECK(g_log[12].kind == 'p' && g_log[12].reg == ctl);
	CHECK(*reg_at(ctl) == (VDIP_ENABLE_PPS | VIDEO_DIP_ENABLE_GMP_HSW));
	// the ext report's readback is hsw_read_infoframe's
	hsw_read_infoframe(&g_dig.base, &cs, HDMI_PACKET_TYPE_GAMUT_METADATA, back, sizeof(back));
	CHECK(!memcmp(back, packet, 36));
	// a PPS SDP written after it (intel_dsc_dp_pps_write's call) leaves the GMP enable
	{
		u8 pps[132] = { 0, 0x10, 0x7f, 0x10 };

		hsw_write_infoframe(&g_dig.base, &cs, DP_SDP_PPS, pps, sizeof(pps));
		CHECK(*reg_at(ctl) == (VDIP_ENABLE_PPS | VIDEO_DIP_ENABLE_GMP_HSW));
	}
	// Linux's enable and fastset (intel_ddi_enable_dp, intel_ddi_update_pipe_dp): GMP cleared, PPS kept, no GMP
	// data written (no HDR metadata in the state); the bridge's re-send after the commit sets it again
	reset_counts();
	intel_dp_set_infoframes(&g_dig.base, true, &cs, NULL);
	CHECK(*reg_at(ctl) == VDIP_ENABLE_PPS && g_packs == 0);
	for (int i = 0; i < g_nlog; i++)
		CHECK(!(g_log[i].kind == 'w' && g_log[i].reg >= gmp0 && g_log[i].reg < gmp0 + 36));
	glue_write(&cs);
	CHECK(*reg_at(ctl) == (VDIP_ENABLE_PPS | VIDEO_DIP_ENABLE_GMP_HSW));
	// the glue's clear touches the GMP enable only
	glue_clear(&cs);
	CHECK(*reg_at(ctl) == VDIP_ENABLE_PPS);
	glue_write(&cs);
	// Linux's disable (post_disable): every enable off, PPS included
	intel_dp_set_infoframes(&g_dig.base, false, &cs, NULL);
	CHECK(*reg_at(ctl) == 0);
	// without DSC nothing else is set; the write still sets GMP alone
	*reg_at(ctl) = 0;
	glue_write(&cs);
	CHECK(*reg_at(ctl) == VIDEO_DIP_ENABLE_GMP_HSW);
	if (failures)
		return 1;
	printf("sdp write PASS\n");
	return 0;
}
