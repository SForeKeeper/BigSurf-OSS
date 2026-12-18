// SPDX-License-Identifier: MIT
/*
 * #128 X5b-1 host test: the pipe CRC of glue/xe/bsxe_kms_fb.c (bsxe_kms_crc_pipe, bsxe_kms_crc_run, cut in below by
 * tools/tests/test_xe_kms.py with Linux's register definitions from intel_pipe_crc_regs.h and Linux's
 * intel_crtc_joined_pipe_mask) on a register double: the write/read sequence, the budget (2 writes, n reads, n + 2
 * vblank waits per pipe), both pipes of a joined head, and nothing written for a head that is not lit or a pipe
 * whose power well is off.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "bsxe_kms.h"
#include "bsxe_kms_internal.h"

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1u << (n))
#define REG_BIT(n) (1u << (n))
#define REG_GENMASK(h, l) (((~0u) >> (31 - (h))) & ~((1u << (l)) - 1))
#define REG_FIELD_PREP(mask, v) ((u32)(v) << __builtin_ctz(mask))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#include <stddef.h>

enum pipe { INVALID_PIPE = -1, PIPE_A = 0, PIPE_B, PIPE_C, PIPE_D, I915_MAX_PIPES };
typedef struct { u32 reg; } i915_reg_t;
/* display 20's transcoder and pipe register blocks are 0x1000 apart from A (intel_display_device.c offsets) */
#define _MMIO(r) ((i915_reg_t){ .reg = (r) })
#define _MMIO_TRANS2(display, pipe, reg) _MMIO((reg) + 0x1000 * (pipe))
#define _MMIO_PIPE(pipe, a, b) _MMIO((a) + (pipe) * ((b) - (a)))

struct drm_crtc { int index; };
struct intel_crtc { struct drm_crtc base; enum pipe pipe; int vblank_waits; };
#define to_intel_crtc(c) container_of((c), struct intel_crtc, base)
struct intel_crtc_state { struct { bool active, enable; } hw; struct { struct drm_crtc *crtc; } uapi; u8 joiner_pipes; };
struct intel_display { struct xe_device *drm; };
struct xe_device { u32 powered; };	/* pipe bits whose POWER_DOMAIN_PIPE is enabled */
typedef int intel_wakeref_t;
#define to_xe_device(d) (d)
#define POWER_DOMAIN_PIPE(p) (p)
#define with_intel_display_power_if_enabled(xe, domain, wf) \
	for ((wf) = ((xe)->powered & BIT(domain)) ? 1 : 0; (wf); (wf) = 0)

// ACTUAL_CRC_REGS

static int failures;
#define CHECK(c) do { if (!(c)) { failures++; fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, #c); } } while (0)

/* the register double: a log of accesses; the result register of pipe p reads 0xc0de0000 + p << 8 + frame */
struct access { char kind; u32 reg, value; };
static struct access log_[256];
static int logs, frame;
static void intel_de_write(struct intel_display *d, i915_reg_t r, u32 v) { (void)d; log_[logs++] = (struct access){ 'w', r.reg, v }; }
static u32 intel_de_read(struct intel_display *d, i915_reg_t r)
{
	u32 v = 0xc0de0000u + ((r.reg >> 12 & 0xf) << 8) + (u32)frame;

	(void)d;
	log_[logs++] = (struct access){ 'r', r.reg, v };
	return v;
}
static void intel_crtc_wait_for_next_vblank(struct intel_crtc *crtc) { crtc->vblank_waits++; frame++; log_[logs++] = (struct access){ 'v', 0, 0 }; }

// ACTUAL_JOINED_MASK

// ACTUAL_CRC

static void reset(void) { logs = 0; frame = 0; memset(log_, 0, sizeof(log_)); }

static void test_one_pipe(void)
{
	struct xe_device xe = { .powered = BIT(PIPE_B) };
	struct intel_display display = { .drm = &xe };
	struct intel_crtc crtc = { .pipe = PIPE_B };
	struct intel_crtc_state cs = { .hw = { true, true }, .uapi = { &crtc.base } };
	struct bsxe_kms_crc out = { 0 };
	const char want[] = "wvvvrvrvrvrvrvrvrvrw";

	reset();
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, 8, &out) == 0);
	CHECK(out.count == 1 && out.n == 8 && out.pipe[0] == PIPE_B);
	CHECK(logs == (int)strlen(want));
	for (int i = 0; i < logs && i < (int)strlen(want); i++)
		CHECK(log_[i].kind == want[i]);
	CHECK(log_[0].reg == 0x61050 && log_[0].value == 0xc0000000u);	/* PIPE_CRC_CTL(B) = enable | DMUX */
	CHECK(log_[4].reg == 0x61064);					/* PIPE_CRC_RES_1_IVB(B) */
	CHECK(log_[logs - 1].reg == 0x61050 && log_[logs - 1].value == 0);
	CHECK(crtc.vblank_waits == 10);					/* n + 2 */
	for (int i = 0; i < 8; i++)
		CHECK(out.crc[0][i] == 0xc0de0100u + 3 + (u32)i);	/* one value per frame, after the two settling waits */
}

static void test_joined_head(void)
{
	struct xe_device xe = { .powered = BIT(PIPE_B) | BIT(PIPE_C) };
	struct intel_display display = { .drm = &xe };
	struct intel_crtc crtc = { .pipe = PIPE_B };
	struct intel_crtc_state cs = { .hw = { true, true }, .uapi = { &crtc.base }, .joiner_pipes = BIT(PIPE_B) | BIT(PIPE_C) };
	struct bsxe_kms_crc out = { 0 };
	int writes = 0, reads = 0;

	reset();
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, 4, &out) == 0);
	CHECK(out.count == 2 && out.pipe[0] == PIPE_B && out.pipe[1] == PIPE_C);
	for (int i = 0; i < logs; i++) {
		writes += log_[i].kind == 'w';
		reads += log_[i].kind == 'r';
	}
	CHECK(writes == 4 && reads == 8 && crtc.vblank_waits == 12);	/* per pipe: 2, n, n + 2 */
	CHECK(out.crc[1][0] >> 8 == 0xc0de02u);				/* pipe C's result register */
	/* the secondary's well off: only the primary is sampled */
	xe.powered = BIT(PIPE_B);
	memset(&out, 0, sizeof(out));
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, 1, &out) == 0 && out.count == 1);
}

static void test_not_lit(void)
{
	struct xe_device xe = { .powered = BIT(PIPE_A) };
	struct intel_display display = { .drm = &xe };
	struct intel_crtc crtc = { .pipe = PIPE_A };
	struct intel_crtc_state cs = { .hw = { false, true }, .uapi = { &crtc.base } };
	struct bsxe_kms_crc out = { 0 };

	reset();
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, 8, &out) == -ENODEV && logs == 0 && out.count == 0);
	cs.hw.active = true;
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, 0, &out) == -EINVAL && logs == 0);
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, BSXE_KMS_CRC_MAX + 1, &out) == -EINVAL && logs == 0);
	xe.powered = 0;
	CHECK(bsxe_kms_crc_run(&display, &crtc, &cs, 8, &out) == -ENODEV && logs == 0);
}

int main(void)
{
	test_one_pipe();
	test_joined_head();
	test_not_lit();
	if (failures)
		return 1;
	printf("pipe crc PASS\n");
	return 0;
}
