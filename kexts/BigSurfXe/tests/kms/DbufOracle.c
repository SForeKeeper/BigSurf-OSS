// SPDX-License-Identifier: MIT
/*
 * #107 S2 B4 host test oracle: Linux's DBUF slice arithmetic for skl_dbuf_is_misconfigured (skl_watermark.c), cut in
 * by tools/tests/test_xe_kms.py, on Xe2 LPD's DBUF (intel_display_device.c: 4096 blocks, slices S1-S4).
 * linux_dbuf_misconfigured repeats skl_wm_get_hw_state's per-pipe readout and the misconfiguration test for pipe A
 * as the only active pipe.
 */
#include <stdbool.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define REG_GENMASK(h, l) ((~0u >> (31 - (h))) & ~((1u << (l)) - 1))
#define REG_FIELD_GET(mask, v) (((v) & (mask)) >> __builtin_ctz(mask))
#define WARN_ON(c) ((void)(c))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define hweight8(x) __builtin_popcount((u8)(x))
#define ffs(x) __builtin_ffs(x)
static int fls(unsigned x) { return x ? 32 - __builtin_clz(x) : 0; }
enum pipe { PIPE_A, PIPE_B, PIPE_C, PIPE_D, I915_MAX_PIPES };
enum dbuf_slice { DBUF_S1, DBUF_S2, DBUF_S3, DBUF_S4, I915_MAX_DBUF_SLICES };
struct drm_i915_private { int unused; };
struct dbuf_info { int size; u8 slice_mask; };
static const struct { struct dbuf_info dbuf; } xe2_lpd = { { 4096, 0xf } };
#define DISPLAY_INFO(i915) (&xe2_lpd)

// ACTUAL_DBUF

int linux_dbuf_misconfigured(const u32 cfg[6], bool joined_mbus, u8 *used, u8 *allowed)
{
	struct drm_i915_private i915;
	struct skl_ddb_entry pipe_ddb = { 0, 0 }, e;
	unsigned int offset;
	u8 slices;

	for (int i = 0; i < 6; i++) {
		skl_ddb_entry_init_from_hw(&e, cfg[i]);
		skl_ddb_entry_union(&pipe_ddb, &e);
	}
	slices = compute_dbuf_slices(PIPE_A, BIT(PIPE_A), joined_mbus, adlp_allowed_dbufs);
	offset = mbus_ddb_offset(&i915, slices);
	pipe_ddb.start += offset;
	pipe_ddb.end += offset;
	*used = (u8)skl_ddb_dbuf_slice_mask(&i915, &pipe_ddb);
	*allowed = slices;
	return (*used & ~slices) != 0;
}
