// SPDX-License-Identifier: MIT
/*
 * #741: the DSB command buffers of each pipe are kept for the next commit instead of being freed. Stage profile disp
 * only; called from intel_dsb_prepare and intel_dsb_cleanup (fork edit E-DISP-DSBPOOL) and from intel_crtc_destroy
 * (E-DISP-DSBPOOL-FREE).
 *
 * Linux allocates a buffer object per DSB on every commit (xe_dsb_buffer.c intel_dsb_buffer_create:
 * xe_bo_create_pin_map) and the commit's cleanup work frees it (intel_dsb_buffer_cleanup: xe_bo_unpin_map_no_vm).
 * Here the allocation, the kernel mapping and their release are xnu memory calls (nmx_xnu_mem_alloc, an
 * IOMemoryDescriptor mapped into kernel_map, nmx_xnu_unmap, nmx_xnu_mem_free), which wait on xnu VM locks that
 * other threads hold for milliseconds (#741 runs F, B1: the commit worker blocks ~3 ms on an xnu lck_mtx, twice per
 * late flip on the joined pipes, once per CRTC). Kept buffers take the commit tail and the cleanup work off those
 * calls; their pages stay pinned and in the GGTT, as they are while a commit holds them.
 *
 * A buffer goes back to its pipe's pool only from intel_dsb_cleanup, which runs in the commit's cleanup work after
 * the commit tail waited for that DSB (intel_atomic_dsb_wait_commit, which halts a DSB that did not go idle), or for
 * a DSB that was never committed. So a pooled buffer is never one a DSB engine still executes. Each CRTC state holds
 * up to two DSBs (dsb_commit, dsb_color_vblank), and a commit's tail prepares its DSBs while the previous commit's
 * are still held for its cleanup work, so four buffers per pipe cover the steady state. An empty pool or a request
 * larger than a kept buffer allocates as Linux does; a buffer that finds the pool full is freed as Linux does.
 */
#include <linux/atomic.h>
#include <linux/kernel.h>

#include "intel_dsb_buffer.h"

#define BSXE_DSB_POOL_PIPES	4	/* I915_MAX_PIPES */
#define BSXE_DSB_POOL_DEPTH	4

bool bsxe_dsb_buf_get(struct intel_crtc *crtc, int pipe, struct intel_dsb_buffer *buf, size_t size);
void bsxe_dsb_buf_put(int pipe, struct intel_dsb_buffer *buf);
void bsxe_dsb_pool_release(int pipe);

enum { BSXE_DSB_EMPTY = 0, BSXE_DSB_BUSY = 1, BSXE_DSB_KEPT = 2 };

static struct bsxe_dsb_slot {
	atomic_t state;
	struct intel_dsb_buffer buf;
} bsxe_dsb_pool[BSXE_DSB_POOL_PIPES][BSXE_DSB_POOL_DEPTH];

static bool bsxe_dsb_take(struct bsxe_dsb_slot *s, int from)
{
	if (atomic_cmpxchg(&s->state, from, BSXE_DSB_BUSY) != from)
		return false;
	smp_mb();	/* buffer reads and writes stay after the take */
	return true;
}

static void bsxe_dsb_give(struct bsxe_dsb_slot *s, int to)
{
	smp_mb();	/* buffer writes are visible before the new state */
	atomic_set(&s->state, to);
}

bool bsxe_dsb_buf_get(struct intel_crtc *crtc, int pipe, struct intel_dsb_buffer *buf, size_t size)
{
	if (pipe >= 0 && pipe < BSXE_DSB_POOL_PIPES) {
		for (int i = 0; i < BSXE_DSB_POOL_DEPTH; i++) {
			struct bsxe_dsb_slot *s = &bsxe_dsb_pool[pipe][i];

			if (!bsxe_dsb_take(s, BSXE_DSB_KEPT))
				continue;
			if (s->buf.buf_size >= size) {
				*buf = s->buf;
				bsxe_dsb_give(s, BSXE_DSB_EMPTY);
				return true;
			}
			bsxe_dsb_give(s, BSXE_DSB_KEPT);
		}
	}
	return intel_dsb_buffer_create(crtc, buf, size);
}

void bsxe_dsb_buf_put(int pipe, struct intel_dsb_buffer *buf)
{
	if (pipe >= 0 && pipe < BSXE_DSB_POOL_PIPES) {
		for (int i = 0; i < BSXE_DSB_POOL_DEPTH; i++) {
			struct bsxe_dsb_slot *s = &bsxe_dsb_pool[pipe][i];

			if (!bsxe_dsb_take(s, BSXE_DSB_EMPTY))
				continue;
			s->buf = *buf;
			bsxe_dsb_give(s, BSXE_DSB_KEPT);
			return;
		}
	}
	intel_dsb_buffer_cleanup(buf);
}

/* The CRTC goes away (drm_mode_config_cleanup): its kept buffers are freed. */
void bsxe_dsb_pool_release(int pipe)
{
	if (pipe < 0 || pipe >= BSXE_DSB_POOL_PIPES)
		return;
	for (int i = 0; i < BSXE_DSB_POOL_DEPTH; i++) {
		struct bsxe_dsb_slot *s = &bsxe_dsb_pool[pipe][i];

		if (!bsxe_dsb_take(s, BSXE_DSB_KEPT))
			continue;
		intel_dsb_buffer_cleanup(&s->buf);
		bsxe_dsb_give(s, BSXE_DSB_EMPTY);
	}
}
