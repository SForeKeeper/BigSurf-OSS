// SPDX-License-Identifier: MIT
/*
 * #684 H2.3: the bridge's framebuffer GGTT
 * nodes after S4. Stage profile disp only (a glue/display unit).
 *
 * The firmware re-initializes the GGTT on the way out of S4. xe_bo_restore_kernel writes the PTEs of the BOs on
 * xe->pinned.kernel_bo_present again (xe_bo_evict.c:155-165); a framebuffer BO the bridge gave a node at creation
 * (bsxe_kms_ggtt_bind, glue/xe/bsxe_kms_fb.c) is not on that list, and __xe_pin_fb_vma_ggtt reuses an existing
 * bo->ggtt_node without writing (xe_fb_pin.c:216-217), so Linux's recommit would scan stale entries. Before
 * xe_pm_resume each such BO is validated back into TT (xe_bo_evict_all moved it to system on this flat-CCS part and
 * dropped its dma-buf mapping, xe_bo.c:684-688; validating maps the attachment again from the same page runs, a CPU
 * step) and its PTEs are written as xe_bo_restore_kernel writes a pinned BO's: xe_ggtt_map_bo under ggtt->lock, no
 * invalidation (no GT engine reads these entries, and the GuC is not loaded yet). A BO that cannot be validated loses
 * its node instead.
 *
 * Which BOs: every framebuffer on the device's fb_list whose BO is an import (ttm_bo_type_sg: the bridge's
 * framebuffers are all imports, bsxe_kms_bo) and has a GGTT node of its own on the root tile; only
 * xe_ggtt_insert_bo gives a BO that node, and the bridge's bind is its only caller for an import. The adopted
 * firmware framebuffer has no node of its own (its pins use per-pin nodes) and is skipped. fb_lock holds every
 * listed framebuffer, and with it its BO, until the walk ends (intel_user_framebuffer_destroy removes the
 * framebuffer from the list before it drops the BO).
 */
#include <linux/list.h>
#include <linux/mutex.h>

#include <drm/drm_device.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_mode_config.h>

#include "xe_bo.h"
#include "xe_device.h"
#include "xe_ggtt.h"

#include "bsxe_kms_internal.h"

int bsxe_kms_fb_ggtt_restore(uint32_t *fbs)
{
	struct drm_device *dev = bsxe_kms_drm();
	struct drm_framebuffer *fb;
	struct xe_ggtt *ggtt;
	uint32_t dropped = 0;
	int err = 0;

	*fbs = 0;
	if (!dev)
		return 0;	/* display not probed: the bridge made no framebuffer */
	ggtt = xe_device_get_root_tile(to_xe_device(dev))->mem.ggtt;
	mutex_lock(&dev->mode_config.fb_lock);
	list_for_each_entry(fb, &dev->mode_config.fb_list, head) {
		struct xe_bo *bo;
		int ret;

		if (!fb->obj[0])
			continue;
		bo = gem_to_xe_bo(fb->obj[0]);
		if (bo->ttm.type != ttm_bo_type_sg || !bo->ggtt_node[ggtt->tile->id])
			continue;
		ret = xe_bo_lock(bo, false);
		if (!ret) {
			ret = xe_bo_validate(bo, NULL, false);
			if (!ret) {
				mutex_lock(&ggtt->lock);
				xe_ggtt_map_bo(ggtt, bo);
				mutex_unlock(&ggtt->lock);
				(*fbs)++;
			}
			xe_bo_unlock(bo);
		}
		if (ret) {
			/* The node goes (its entries back to scratch, xe_ggtt_node_remove): the next pin of this
			 * framebuffer takes Linux's per-pin path, which validates and writes, or fails the commit,
			 * instead of a plane scanning entries the firmware left. */
			xe_ggtt_remove_bo(ggtt, bo);
			dropped++;
			if (!err)
				err = ret;
		}
	}
	mutex_unlock(&dev->mode_config.fb_lock);
	bsxe_kms_pm_ggtt_note(*fbs, dropped, err);
	return err;
}
