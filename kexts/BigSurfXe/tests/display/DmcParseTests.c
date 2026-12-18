/*
 * #107 S1: i915 intel_dmc.c's own firmware parser (the CSS/package/DMC-header code, pasted by the runner at
 * ACTUAL_DMC_PARSE) on the DMC blob firmware-disp/firmware.lock pins (i915/xe2lpd_dmc.bin, argv[1]) for a
 * Lunar Lake display (DISPLAY_VER 20), with the real register definitions (intel_dmc_regs.h, i915_reg_defs.h).
 * argv[2] is the display stepping the hardware reports ("A0", "B0", ...); the runner tries those LNL ships.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <linux/bits.h>
#include "intel_dmc_regs.h"

#define __packed __attribute__((packed))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define GFP_KERNEL 0
#define kmalloc(n, f) malloc(n)
#define fallthrough __attribute__((fallthrough))
#define PIPE_A 0

struct drm_device { int errors; };
struct work_struct { int unused; };
struct firmware { size_t size; const u8 *data; };
struct intel_dmc;
struct intel_display {
	struct drm_device *drm;
	int ver;
	const char *step;
	struct { struct intel_dmc *dmc; } dmc;
};
struct drm_i915_private { int unused; };
static struct drm_i915_private the_i915;
#define to_i915(drm) ((void)(drm), &the_i915)
#define WARN_ON(x) ({ bool __w = (x); if (__w) fprintf(stderr, "WARN_ON %s\n", #x); __w; })
#define IS_TIGERLAKE(i915) ((void)(i915), 0)
#define IS_ALDERLAKE_S(i915) ((void)(i915), 0)
#define DISPLAY_VER(d) ((d)->ver)
#define INTEL_DISPLAY_STEP(d) ((d)->step)
#define intel_step_name(s) (s)
#define drm_err(drm, ...) ((drm)->errors++, fprintf(stderr, "err: " __VA_ARGS__))
#define drm_warn(drm, ...) ((drm)->errors++, fprintf(stderr, "warn: " __VA_ARGS__))
#define drm_dbg(drm, ...) ((void)(drm))
#define drm_dbg_kms(drm, ...) ((void)(drm))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define XE2LPD_DMC_MAX_FW_SIZE 0x8000	/* intel_dmc.c:111 */

// ACTUAL_DMC_PARSE

static u8 *slurp(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	assert(f);
	fseek(f, 0, SEEK_END);
	*size = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	u8 *buf = malloc(*size);
	assert(buf && fread(buf, 1, *size, f) == *size);
	fclose(f);
	return buf;
}

static int parse(const u8 *data, size_t size, const char *step, struct intel_dmc *dmc, struct drm_device *drm)
{
	static struct intel_display display;
	display = (struct intel_display){drm, 20, step, {dmc}};
	memset(dmc, 0, sizeof(*dmc));
	dmc->display = &display;
	dmc->max_fw_size = XE2LPD_DMC_MAX_FW_SIZE;
	struct firmware fw = {size, data};
	return parse_dmc_fw(dmc, &fw);
}

int main(int argc, char **argv)
{
	assert(argc == 3);
	size_t size;
	u8 *blob = slurp(argv[1], &size);
	struct intel_dmc dmc;
	struct drm_device drm = {0};

	assert(parse(blob, size, argv[2], &dmc, &drm) == 0);
	assert(drm.errors == 0);
	assert(DMC_VERSION_MAJOR(dmc.version) == 2 && DMC_VERSION_MINOR(dmc.version) == 29);
	assert(dmc.dmc_info[DMC_FW_MAIN].present && dmc.dmc_info[DMC_FW_MAIN].payload);
	assert(dmc.dmc_info[DMC_FW_MAIN].dmc_fw_size * 4 <= XE2LPD_DMC_MAX_FW_SIZE);
	assert(dmc.dmc_info[DMC_FW_MAIN].mmio_count > 0);
	int pipes = 0;
	for (int id = DMC_FW_PIPEA; id < DMC_FW_MAX; id++) {
		if (!dmc.dmc_info[id].payload)
			continue;
		pipes++;
		/* every pipe DMC program writes only its own pipe DMC range (ADLP_PIPE_MMIO_*, display >= 13) */
		for (u32 i = 0; i < dmc.dmc_info[id].mmio_count; i++) {
			u32 a = i915_mmio_reg_offset(dmc.dmc_info[id].mmioaddr[i]);
			assert(a >= ADLP_PIPE_MMIO_START && a <= ADLP_PIPE_MMIO_END);
		}
	}
	printf("main %u dwords, %u mmio writes; pipe programs %d\n", dmc.dmc_info[DMC_FW_MAIN].dmc_fw_size,
	       dmc.dmc_info[DMC_FW_MAIN].mmio_count, pipes);

	/* a torn copy: cut inside the CSS header, or right after the package table (no program bytes), is refused */
	{
		size_t header = sizeof(struct intel_css_header) + sizeof(struct intel_package_header);
		size_t cuts[] = {64, header, header + 64};
		for (size_t k = 0; k < ARRAY_SIZE(cuts); k++) {
			struct drm_device d = {0};
			assert(parse(blob, cuts[k], argv[2], &dmc, &d) != 0 && d.errors > 0);
		}
	}
	printf("dmc parse PASS\n");
	return 0;
}
