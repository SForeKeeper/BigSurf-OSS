// SPDX-License-Identifier: MIT
// #604: Linux's own colour code with the bridge's gamma table (contract version 6). predict_gamma.py pastes the
// vendored intel_color.c functions the 1024-entry table reaches on Xe2_LPD (display 20, gamma_lut_size 1024):
// lut_is_legacy and icl_gamma_mode (icl_color_check's mode), check_lut_size (check_luts' size rule),
// intel_color_lut_pack, ilk_lut_10 and ilk_lut_10_pack, ilk_lut_write(_indexed), bdw_load_lut_10, ivb_load_lut_ext_max,
// glk_load_lut_ext2_max and icl_load_luts (the load from Linux's vblank work), ivb_lut_10_size, bdw_read_lut_10,
// icl_has_pre/post_csc_lut and icl_read_luts (the readout bsxe_display_gamma_read runs), drm_color_lut_extract
// (drm_color_mgmt.h), intel_crtc_needs_color_update (intel_display_types.h) and intel_crtc_needs_vblank_work
// (intel_crtc.c), at the ACTUAL_ marker, then the bridge's blob fill (bsxe_kms_op_gamma) at ACTUAL_BRIDGE_FILL.
// Checks: 1024 entries give the 10-bit mode with post-CSC gamma, 256 the 8-bit mode, none no post-CSC gamma; the
// size rule takes 1024; the load writes 1033 registers, the palette holds the 10-bit table and Linux's readout
// gives back the entries; a CRTC-only commit (no DSB, no preload) takes the vblank work, a DSB flip does not.
// #617: intel_color_load_luts with E-DISP-LUTLOADED and the glue's record (ACTUAL_LUT_RECORD): each load records the
// LUT loaded (entries, FNV-1a over the head's table, entries 0/511/1023, a load counter) and asks for publication
// once; a new table changes the hash and the picks, gamma off records 0 entries, a DSB colour load records nothing.
#include "panel_double.h"
#include "bsxe_display.h"

// ---- doubles: DRM and i915 types --------------------------------------------------------------------------------
struct drm_color_lut { u16 red, green, blue, reserved; };
struct drm_property_blob { size_t length; void *data; };
static inline int drm_color_lut_size(const struct drm_property_blob *blob) { return blob->length / sizeof(struct drm_color_lut); }
static int g_blobs;
static struct drm_property_blob *drm_property_create_blob(void *dev, size_t length, const void *data)
{
	struct drm_property_blob *b = calloc(1, sizeof(*b) + length);

	(void)dev;
	b->length = length;
	b->data = b + 1;
	if (data)
		memcpy(b->data, data, length);
	g_blobs++;
	return b;
}
enum pipe { INVALID_PIPE = -1, PIPE_A = 0, PIPE_B, PIPE_C, PIPE_D };
struct drm_device { int unused; };
struct intel_crtc_state;
struct intel_color_funcs { void (*load_luts)(const struct intel_crtc_state *); };
struct intel_display {
	struct drm_device *drm;
	int ver;
	struct { struct { int degamma_lut_size, gamma_lut_size; } color; } info;
	struct { const struct intel_color_funcs *color; } funcs;
};
static struct intel_display g_display = { .ver = 20, .info = { .color = { 129, 1024 } } };
#define to_intel_display(x) (&g_display)
#define DISPLAY_VER(d) ((d)->ver)
#define DISPLAY_INFO(d) (&(d)->info)
struct intel_crtc { enum pipe pipe; struct { struct { int id; } base; const char *name; } base; };
struct intel_dsb;
struct intel_crtc_state {
	struct { struct intel_crtc *crtc; bool color_mgmt_changed, mode_changed; } uapi;
	struct { bool active; const struct drm_property_blob *gamma_lut, *degamma_lut; } hw;
	bool c8_planes, preload_luts, use_dsb, fastset;
	u32 gamma_mode;
	const struct drm_property_blob *pre_csc_lut, *post_csc_lut;
	struct intel_dsb *dsb_color_vblank;
};
#define to_intel_crtc(c) (c)
static bool intel_crtc_needs_modeset(const struct intel_crtc_state *s) { return s->uapi.mode_changed; }
static bool intel_crtc_needs_fastset(const struct intel_crtc_state *s) { return s->fastset; }
static bool intel_color_uses_dsb(const struct intel_crtc_state *s) { return s->dsb_color_vblank; }
// #617 record doubles: the lock (a load and the publication's copy) and the publication request
typedef struct { int held; } spinlock_t;
#define DEFINE_SPINLOCK(x) spinlock_t x = { 0 }
static void spin_lock(spinlock_t *l) { if (l->held++) { printf("FAIL: lock held\n"); exit(1); } }
static void spin_unlock(spinlock_t *l) { l->held--; }
static int g_lut_changed;
void bsxe_display_lut_changed(void) { g_lut_changed++; }
// ACTUAL_LUT_RECORD
static void intel_dsb_reg_write(struct intel_dsb *d, ...) { (void)d; printf("FAIL: DSB write\n"); exit(1); }
static void intel_dsb_reg_write_indexed(struct intel_dsb *d, ...) { (void)d; printf("FAIL: DSB write\n"); exit(1); }
#undef MISSING_CASE
#define MISSING_CASE(x) do { printf("FAIL: missing case 0x%x\n", (unsigned)(x)); exit(1); } while (0)
// the other modes' loads: a 1024-entry table must not reach them
static void glk_load_degamma_lut(const struct intel_crtc_state *s, const struct drm_property_blob *b) { (void)s; (void)b; printf("FAIL: degamma load\n"); exit(1); }
static void ilk_load_lut_8(const struct intel_crtc_state *s, const struct drm_property_blob *b) { (void)s; (void)b; printf("FAIL: 8-bit load\n"); exit(1); }
static void icl_program_gamma_superfine_segment(const struct intel_crtc_state *s) { (void)s; printf("FAIL: multi segment\n"); exit(1); }
static void icl_program_gamma_multi_segment(const struct intel_crtc_state *s) { (void)s; printf("FAIL: multi segment\n"); exit(1); }
static struct drm_property_blob *glk_read_degamma_lut(struct intel_crtc *c) { (void)c; printf("FAIL: degamma read\n"); exit(1); }
static struct drm_property_blob *ilk_read_lut_8(struct intel_crtc *c) { (void)c; printf("FAIL: 8-bit read\n"); exit(1); }
static struct drm_property_blob *icl_read_lut_multi_segment(struct intel_crtc *c) { (void)c; printf("FAIL: multi read\n"); exit(1); }

// ---- doubles: registers -----------------------------------------------------------------------------------------
typedef struct { u32 reg; } i915_reg_t;
#define _MMIO(r) ((const i915_reg_t){ .reg = (r) })
#define REG_BIT(n) ((u32)(1U << (n)))
#define REG_GENMASK(h, l) ((u32)GENMASK(h, l))
#define REG_FIELD_PREP(mask, v) ((u32)(((u32)(v) << __builtin_ctz(mask)) & (mask)))
#define REG_FIELD_GET(mask, v) ((u32)(((v) & (mask)) >> __builtin_ctz(mask)))
#define _PICK_EVEN(i, a, b) ((a) + (i) * ((b) - (a)))
#define _PIPE(pipe, a, b) _PICK_EVEN(pipe, a, b)
#define _MMIO_PIPE(pipe, a, b) _MMIO(_PIPE(pipe, a, b))
// the palette of pipe B: PREC_PAL_INDEX's index and auto-increment, PREC_PAL_DATA's 1024 words
static u32 g_pal[1024], g_index, g_auto, g_other[64], g_other_regs[64];
static int g_writes, g_reads, g_data_writes, g_nother;
static u32 reg_index(void), reg_data(void);
static void intel_de_write_fw(struct intel_display *d, i915_reg_t r, u32 v)
{
	(void)d;
	g_writes++;
	if (r.reg == reg_index()) {
		g_index = v & 0x3ff;
		g_auto = v & (1u << 15);
	} else if (r.reg == reg_data()) {
		g_data_writes++;
		g_pal[g_index] = v;
		if (g_auto)
			g_index = (g_index + 1) & 0x3ff;
	} else if (g_nother < 64) {
		g_other_regs[g_nother] = r.reg;
		g_other[g_nother++] = v;
	}
}
static u32 intel_de_read_fw(struct intel_display *d, i915_reg_t r)
{
	u32 v;

	(void)d;
	g_reads++;
	if (r.reg != reg_data()) {
		printf("FAIL: read of 0x%x\n", r.reg);
		exit(1);
	}
	v = g_pal[g_index];
	if (g_auto)
		g_index = (g_index + 1) & 0x3ff;
	return v;
}
#define LEGACY_LUT_LENGTH 256

// ACTUAL_CODE

static u32 reg_index(void) { return PREC_PAL_INDEX(PIPE_B).reg; }
static u32 reg_data(void) { return PREC_PAL_DATA(PIPE_B).reg; }

// ---- the bridge -----------------------------------------------------------------------------------------------
#define BSXE_KMS_GAMMA_ENTRIES 1024
static struct drm_property_blob *bridge_blob(const uint16_t *lut)
{
	struct drm_property_blob *blob = drm_property_create_blob(NULL, sizeof(struct drm_color_lut) * BSXE_KMS_GAMMA_ENTRIES, NULL);
	struct drm_color_lut *out = blob->data;
	uint32_t i;

	// ACTUAL_BRIDGE_FILL
	return blob;
}

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); failures++; } } while (0)

// FNV-1a 32 over the head's table as the framebuffer holds it: 3 x 1024 little-endian 16-bit entries, red first
static uint32_t table_hash(const uint16_t *t)
{
	uint32_t h = 2166136261u;

	for (int i = 0; i < 3 * 1024; i++) {
		h = (h ^ (t[i] & 0xffu)) * 16777619u;
		h = (h ^ (uint32_t)(t[i] >> 8)) * 16777619u;
	}
	return h;
}

static const struct intel_color_funcs icl_color_funcs = { .load_luts = icl_load_luts };
static void off_load_luts(const struct intel_crtc_state *s) { (void)s; }
static const struct intel_color_funcs off_color_funcs = { .load_luts = off_load_luts };

// #617: the record follows each LUT Linux loads on pipe B
static void check_lut_record(struct intel_crtc_state *s, uint16_t *lut)
{
	struct bsxe_display_lut rec[BSXE_DISPLAY_LUT_PIPES];
	struct drm_property_blob *night, *warmer;
	uint32_t first;
	int i;

	g_display.funcs.color = &icl_color_funcs;
	s->dsb_color_vblank = NULL;
	night = bridge_blob(lut);
	s->post_csc_lut = night;
	g_writes = g_reads = 0;
	intel_color_load_luts(s);
	bsxe_display_lut_records(rec);
	CHECK(g_writes == 1033 && g_reads == 0 && g_lut_changed == 1);	// Linux's load, no read, one publication
	CHECK(rec[PIPE_B].loads == 1 && rec[PIPE_B].entries == 1024 && rec[PIPE_B].hash == table_hash(lut));
	CHECK(rec[PIPE_B].pick[0][0] == 0 && rec[PIPE_B].pick[0][1] == lut[511] && rec[PIPE_B].pick[0][2] == 65535);
	CHECK(rec[PIPE_B].pick[1][2] == 55705 && rec[PIPE_B].pick[2][1] == lut[2048 + 511] &&
	      rec[PIPE_B].pick[2][2] == 36044);
	CHECK(rec[PIPE_A].loads == 0 && rec[PIPE_C].loads == 0);
	first = rec[PIPE_B].hash;
	// a new white point: blue up to 70 %
	for (i = 0; i < 1024; i++)
		lut[2048 + i] = (uint16_t)(45875u * i / 1023);
	warmer = bridge_blob(lut);
	s->post_csc_lut = warmer;
	intel_color_load_luts(s);
	bsxe_display_lut_records(rec);
	CHECK(rec[PIPE_B].loads == 2 && rec[PIPE_B].hash == table_hash(lut) && rec[PIPE_B].hash != first);
	CHECK(rec[PIPE_B].pick[2][2] == 45875 && rec[PIPE_B].pick[0][2] == 65535 && g_lut_changed == 2);
	// a DSB colour load (mainline's dsb_color_vblank) leaves the palette to the DSB: no load, no record
	s->dsb_color_vblank = (struct intel_dsb *)1;
	intel_color_load_luts(s);
	s->dsb_color_vblank = NULL;
	bsxe_display_lut_records(rec);
	CHECK(rec[PIPE_B].loads == 2 && g_lut_changed == 2);
	// gamma off: the 8-bit mode without a LUT, whose load returns at once (ilk_load_lut_8 on a NULL blob)
	g_display.funcs.color = &off_color_funcs;
	s->post_csc_lut = NULL;
	intel_color_load_luts(s);
	bsxe_display_lut_records(rec);
	CHECK(rec[PIPE_B].loads == 3 && rec[PIPE_B].entries == 0 && rec[PIPE_B].hash == 0 && rec[PIPE_B].pick[2][2] == 0);
	CHECK(g_lut_changed == 3);
}

int main(void)
{
	static uint16_t lut[3 * 1024];
	struct intel_crtc crtc = { .pipe = PIPE_B, .base = { { 1 }, "pipe B" } };
	struct intel_crtc_state s = { .uapi = { .crtc = &crtc, .color_mgmt_changed = true }, .hw = { .active = true } };
	struct drm_property_blob *blob, *legacy, *back;
	int i;

	// Night Shift-like: red full, green 85 %, blue 55 %
	for (i = 0; i < 1024; i++) {
		lut[i] = (uint16_t)(65535u * i / 1023);
		lut[1024 + i] = (uint16_t)(55705u * i / 1023);
		lut[2048 + i] = (uint16_t)(36044u * i / 1023);
	}
	blob = bridge_blob(lut);
	CHECK(drm_color_lut_size(blob) == 1024);
	{
		const struct drm_color_lut *l = blob->data;

		CHECK(l[1023].red == 65535 && l[1023].green == 55705 && l[1023].blue == 36044 && l[0].red == 0);
		CHECK(l[511].green == lut[1024 + 511] && l[7].reserved == 0);
	}
	// the mode icl_color_check picks
	s.hw.gamma_lut = blob;
	s.gamma_mode = icl_gamma_mode(&s);
	CHECK(s.gamma_mode == (POST_CSC_GAMMA_ENABLE | GAMMA_MODE_MODE_10BIT));
	CHECK(check_lut_size(&crtc, "gamma", blob, 1024) == 0);
	legacy = drm_property_create_blob(NULL, sizeof(struct drm_color_lut) * 256, NULL);
	s.hw.gamma_lut = legacy;
	CHECK(icl_gamma_mode(&s) == (POST_CSC_GAMMA_ENABLE | GAMMA_MODE_MODE_8BIT));	// why the bridge never sends 256
	CHECK(check_lut_size(&crtc, "gamma", legacy, 1024) != 0);
	s.hw.gamma_lut = NULL;
	CHECK(icl_gamma_mode(&s) == GAMMA_MODE_MODE_8BIT);				// off: no post-CSC gamma
	s.hw.gamma_lut = blob;
	// the commit's load (intel_assign_luts: post_csc_lut = gamma_lut), budget 2 index + 1024 data + 1 index + 6 max
	s.post_csc_lut = blob;
	g_writes = g_data_writes = 0;
	icl_load_luts(&s);
	CHECK(g_writes == 1033 && g_data_writes == 1024 && g_nother == 6 && g_index == 0);
	CHECK(g_pal[1023] == ((1023u << 20) | (870u << 10) | 563u));	// drm_color_lut_extract(.., 10) of 65535/55705/36044
	CHECK(g_pal[0] == 0 && REG_FIELD_GET(PREC_PALETTE_10_BLUE_MASK, g_pal[1023]) < REG_FIELD_GET(PREC_PALETTE_10_RED_MASK, g_pal[1023]));
	for (i = 0; i < g_nother; i++)
		CHECK(g_other[i] == 1u << 16);
	// Linux's readout of what it loaded (bsxe_display_gamma_read): the 10-bit entries widened to 16 bits
	g_reads = 0;
	icl_read_luts(&s);
	back = (struct drm_property_blob *)s.post_csc_lut;
	CHECK(back != blob && drm_color_lut_size(back) == 1024 && g_reads == 1024);
	{
		const struct drm_color_lut *l = back->data;

		CHECK(l[1023].red == 65535 && l[1023].blue == intel_color_lut_pack(563, 10) && l[1023].blue < l[1023].red);
		CHECK(l[0].red == 0 && l[511].green == intel_color_lut_pack(drm_color_lut_extract(lut[1024 + 511], 10), 10));
	}
	// who loads it: the bridge's CRTC-only commit has no plane, so use_dsb is false; with the old state holding a
	// LUT there is no preload either, and the vblank work loads it. A DSB flip carrying the change would not.
	s.preload_luts = false;
	s.use_dsb = false;
	CHECK(intel_crtc_needs_color_update(&s) && intel_crtc_needs_vblank_work(&s));
	s.use_dsb = true;
	CHECK(!intel_crtc_needs_vblank_work(&s));
	check_lut_record(&s, lut);
	if (failures)
		return 1;
	printf("gamma lut PASS\n");
	return 0;
}
