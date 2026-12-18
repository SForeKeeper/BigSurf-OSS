/* SPDX-License-Identifier: MIT */
#ifndef BSXE_VBLANK_CAPTURE_H
#define BSXE_VBLANK_CAPTURE_H

#include <stdbool.h>
#include <stdint.h>

enum bsxe_vblank_source {
	BSXE_VBL_RESET, BSXE_VBL_SCANOUT, BSXE_VBL_NOISY_SCANOUT,
	BSXE_VBL_CLOCK, BSXE_VBL_INVALID
};
enum bsxe_scanout_position { BSXE_POS_NONE, BSXE_POS_SCANLINE, BSXE_POS_PIXEL, BSXE_POS_TIMESTAMP };

/* Committed DRM count and time, together with the final selected query inputs. */
struct bsxe_vblank_source_sample {
	uint64_t count, ns, start_ns, end_ns;
	uint32_t hardware_before, hardware_after, hardware_mask, source;
	uint32_t pipe, irq, position_kind;
	int32_t raw_position, vpos, hpos, clock_khz, htotal, vtotal, limit_ns;
};

struct bsxe_vblank_capture {
	struct bsxe_vblank_source_sample *samples;
	uint32_t capacity, count, recorded;
	bool freeze;
};

static inline bool bsxe_vblank_capture_open(const struct bsxe_vblank_capture *capture)
{
	return capture && (!capture->freeze || capture->recorded <= capture->capacity);
}

/* Writer and attach/detach serialize under DRM's existing vblank_time_lock.
 * Keep the prefix, and disclose all subsequently dropped records. */
static inline void bsxe_vblank_capture_record(struct bsxe_vblank_capture *capture,
					       struct bsxe_vblank_source_sample sample)
{
	if (capture->recorded < UINT32_MAX)
		capture->recorded++;
	if (capture->count < capture->capacity)
		capture->samples[capture->count++] = sample;
}

/* TRANS_PUSH immediately after SEND, in Mach uptime units. */
struct bsxe_vrr_push_sample {
	uint64_t tick;
	uint32_t transcoder, cursor;
};

struct bsxe_vrr_push_capture {
	struct bsxe_vrr_push_sample *samples;
	uint32_t capacity, count, recorded;
};

static inline void bsxe_vrr_push_capture_record(struct bsxe_vrr_push_capture *capture,
						struct bsxe_vrr_push_sample sample)
{
	if (capture->recorded < UINT32_MAX)
		capture->recorded++;
	if (capture->count < capture->capacity)
		capture->samples[capture->count++] = sample;
}

#endif
