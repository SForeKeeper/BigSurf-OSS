// SPDX-License-Identifier: MIT
/*
 * xe-side calls of the D1 stage bodies (PLAN.md section 7.2 X13; glue-plan.md section 2.1 stages 3-5, R,
 * sections 6.3, 7.3, 7.4). An xe-group unit: built with xe's flags, force includes and include order, so it sees
 * xe's internal headers. Every xe entry point used here exists in the vendored 6.14 tree and none is reached
 * through the probe split: the calls run after xe_pci_probe has returned (stages 4, 5, R, 6) or while xe is
 * parked at G2/G3 on the same worker thread (the gate checks), never concurrently with xe's own probe.
 *
 * ABI: bsxe_stage_xe.h. The device is bsxe_xe_device() (glue/xe, set by the GGTT reservation hook).
 *
 * Work whose fence misses its deadline is parked, not freed: the GPU may still write the BO, so its pages must
 * stay allocated until the fence signals (bsxe_sx_drain). The batch buffer is always released with
 * xe_bb_free(bb, fence), which defers the suballocation until the fence signals (xe_sa_bo_free).
 */
#include <linux/delay.h>
#include <linux/dma-fence.h>
#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/sizes.h>
#include <linux/string.h>

#if BSXE_UAPI
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#endif
#if BSXE_UAPI && IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
#include "display/xe_display.h"
#include "bsxe_display.h"
#endif
#include <uapi/drm/xe_drm.h>

#include "abi/guc_actions_slpc_abi.h"
#include "instructions/xe_mi_commands.h"
#include "regs/xe_engine_regs.h"
#include "regs/xe_gt_regs.h"
#include "regs/xe_guc_regs.h"
#include "regs/xe_reg_defs.h"
#include "regs/xe_regs.h"
#include "xe_bb.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_exec_queue.h"
#include "xe_force_wake.h"
#include "xe_ggtt.h"
#include "xe_gt.h"
#include "xe_gt_idle.h"
#include "xe_gt_mcr.h"
#include "xe_gt_throttle.h"
#include "xe_gt_tlb_invalidation.h"
#include "xe_guc_ct.h"
#include "xe_guc_exec_queue_types.h"
#include "xe_guc_pc.h"
#include "xe_hw_engine.h"
#include "xe_lrc.h"
#include "xe_map.h"
#include "xe_migrate.h"
#include "xe_mmio.h"
#include "xe_pat.h"
#include "xe_pm.h"
#include "xe_sched_job.h"
#include "xe_uc_fw.h"

#include "bsxe_xe_compat.h"
#include "bsxe_stage_xe.h"
#include "bsxe_boost.h"

/* The PAT register of index i (xe_pat.c:22-24; _PAT_INDEX is private to that file, as in bsxe_xe_hooks.c). */
#define BSXE_SX_PAT_INDEX(index) _PICK_EVEN_2RANGES(index, 8, 0x4800, 0x4804, 0x4848, 0x484c)
#define BSXE_SX_GTS_MAX 2u
#define BSXE_SX_STORE_BYTES SZ_4K
#define BSXE_SX_LATE_POLL_MS 10u	/* bsxe_sx_late_wait: sweep granularity of the one wait */

/* uabi engine class of each xe_engine_class (xe_query.c:30-37, static there). */
static const unsigned int bsxe_sx_user_class[XE_ENGINE_CLASS_MAX] = {
	[XE_ENGINE_CLASS_RENDER] = DRM_XE_ENGINE_CLASS_RENDER,
	[XE_ENGINE_CLASS_COPY] = DRM_XE_ENGINE_CLASS_COPY,
	[XE_ENGINE_CLASS_VIDEO_DECODE] = DRM_XE_ENGINE_CLASS_VIDEO_DECODE,
	[XE_ENGINE_CLASS_VIDEO_ENHANCE] = DRM_XE_ENGINE_CLASS_VIDEO_ENHANCE,
	[XE_ENGINE_CLASS_COMPUTE] = DRM_XE_ENGINE_CLASS_COMPUTE,
};

/* Worker-owned state (one device per boot). */
static struct {
	unsigned int hold_ref[BSXE_SX_GTS_MAX];	/* forcewake references of the XE_FORCEWAKE_ALL hold */
	int holding;
	struct {
		struct dma_fence *fence;
		struct xe_bo *bo;
		u64 t0;		/* submission (bsxe_sx_now_ns): the late wait reports time to signal from here */
	} park[BSXE_SX_PARK_MAX];
	unsigned int parked;
	unsigned int untracked;	/* parks refused for lack of a slot: leaked and never drained, so detach is refused */
} bsxe_sx;

static long bsxe_sx_jiffies(unsigned int ms)
{
	return (long)msecs_to_jiffies(ms);
}

static u64 bsxe_sx_now_ns(void)
{
	return (u64)ktime_get_ns();
}

static struct xe_device *bsxe_sx_xe(void)
{
	return bsxe_xe_device();
}

static struct xe_gt *bsxe_sx_gt(struct xe_device *xe, unsigned int id)
{
	if (id >= xe->info.gt_count || id >= BSXE_SX_GTS_MAX)
		return NULL;
	return xe_device_get_gt(xe, (u8)id);
}

int bsxe_sx_present(void)
{
	return bsxe_sx_xe() != NULL;
}

int bsxe_sx_read_info(struct bsxe_sx_info *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_tile *tile;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	tile = xe_device_get_root_tile(xe);
	out->graphics_verx100 = xe->info.graphics_verx100;
	out->media_verx100 = xe->info.media_verx100;
	out->dma_bits = xe->info.dma_mask_size;
	out->tiles = xe->info.tile_count;
	out->gts = xe->info.gt_count;
	out->ggtt_bytes = tile->mem.ggtt ? tile->mem.ggtt->size : 0;
	out->has_flat_ccs = xe_device_has_flat_ccs(xe);
	return 0;
}

int bsxe_sx_read_uc(unsigned int id, struct bsxe_sx_uc *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;
	const struct xe_uc_fw_version *v;
	unsigned int fw_ref;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	v = &gt->uc.guc.fw.versions.found[XE_UC_FW_VER_RELEASE];
	out->guc_status = gt->uc.guc.fw.status;
	out->guc_major = v->major;
	out->guc_minor = v->minor;
	out->guc_patch = v->patch;
	out->submission = gt->uc.guc.submission_state.enabled;
	out->ct = xe_guc_ct_enabled(&gt->uc.guc.ct);
	out->huc_status = gt->uc.huc.fw.status;
	v = &gt->uc.huc.fw.versions.found[XE_UC_FW_VER_RELEASE];
	out->huc_major = v->major;
	out->huc_minor = v->minor;
	out->huc_patch = v->patch;
	out->gsc_status = gt->uc.gsc.fw.status;
	out->wedged = xe_device_wedged(xe);

	xe_pm_runtime_get(xe);
	fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);
	if (fw_ref) {
		out->guc_hw_status = xe_mmio_read32(&gt->mmio, GUC_STATUS);
		out->huc_load_info = xe_mmio_read32(&gt->mmio, HUC_KERNEL_LOAD_INFO);
		xe_force_wake_put(gt_to_fw(gt), fw_ref);
	}
	xe_pm_runtime_put(xe);
	return 0;
}

int bsxe_sx_read_pat(unsigned int id, struct bsxe_sx_pat *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;
	unsigned int fw_ref;
	int i;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	if (xe->pat.n_entries <= 0 || xe->pat.table == NULL)
		return -ENODEV;
	/* The register layout below is xe2's (xe_pat_init_early, xe_pat.c:385-397). */
	if (GRAPHICS_VER(xe) != 20 && GRAPHICS_VER(xe) != 30)
		return -ENODEV;

	xe_pm_runtime_get(xe);
	fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);
	if (!fw_ref) {
		xe_pm_runtime_put(xe);
		return -EIO;
	}
	for (i = 0; i < xe->pat.n_entries; i++) {
		/* xe2_dump, xe_pat.c:339-343 */
		u32 got = xe_gt_is_media_type(gt) ?
			xe_mmio_read32(&gt->mmio, XE_REG(BSXE_SX_PAT_INDEX(i))) :
			xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(BSXE_SX_PAT_INDEX(i)));
		u32 want = xe->pat.table[i].value;

		if (got != want && out->mismatches++ == 0) {
			out->first_bad = (unsigned int)i;
			out->got = got;
			out->want = want;
		}
	}
	out->entries = (unsigned int)xe->pat.n_entries;
	xe_force_wake_put(gt_to_fw(gt), fw_ref);
	xe_pm_runtime_put(xe);
	return 0;
}

/* The n-th uabi engine in bsxe_sx_engines order, or NULL. */
static struct xe_hw_engine *bsxe_sx_engine_at(struct xe_device *xe, unsigned int n, unsigned int *gt_id)
{
	struct xe_hw_engine *hwe;
	enum xe_hw_engine_id hid;
	struct xe_gt *gt;
	unsigned int seen = 0;
	u8 id;

	for_each_gt(gt, xe, id) {
		for_each_hw_engine(hwe, gt, hid) {
			if (xe_hw_engine_is_reserved(hwe))
				continue;
			if (seen++ == n) {
				*gt_id = id;
				return hwe;
			}
		}
	}
	return NULL;
}

int bsxe_sx_engines(struct bsxe_sx_engine *out, unsigned int cap, unsigned int *count)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_hw_engine *hwe;
	unsigned int n = 0, gt_id = 0;

	*count = 0;
	if (!xe)
		return -ENODEV;
	while ((hwe = bsxe_sx_engine_at(xe, n, &gt_id)) != NULL) {
		if (n < cap) {
			struct bsxe_sx_engine *e = &out[n];

			memset(e, 0, sizeof(*e));
			strscpy(e->name, hwe->name ? hwe->name : "?", sizeof(e->name));
			e->hw_class = hwe->class;
			e->hw_instance = hwe->instance;
			e->cls = hwe->class < XE_ENGINE_CLASS_MAX ? bsxe_sx_user_class[hwe->class] : 0xff;
			e->instance = hwe->logical_instance;
			e->gt = gt_id;
		}
		n++;
	}
	*count = n;
	return 0;
}

int bsxe_sx_holding(void)
{
	return bsxe_sx.holding;
}

static void bsxe_sx_release_hold(struct xe_device *xe)
{
	struct xe_gt *gt;
	u8 id;

	for_each_gt(gt, xe, id) {
		if (id < BSXE_SX_GTS_MAX && bsxe_sx.hold_ref[id]) {
			xe_force_wake_put(gt_to_fw(gt), bsxe_sx.hold_ref[id]);
			bsxe_sx.hold_ref[id] = 0;
		}
	}
	bsxe_sx.holding = 0;
}

/*
 * The session reference has three users on three threads: the stage bodies on the worker, the system suspend and
 * resume on the power thread, and the runtime standby's GT step on BigSurfPower's work loop. The service keeps
 * the first two apart and admits the third only while no stage runs; this lock covers a stage that is requested
 * after that admission, which would otherwise read hold_ref while the standby writes it. DEFINE_MUTEX is a SYSINIT
 * of the shim port, whose start precedes the attach that creates xe; bsxe_sx_hold takes the lock only once it has
 * found xe.
 */
static DEFINE_MUTEX(bsxe_sx_hold_lock);

static int bsxe_sx_hold_locked(struct xe_device *xe, int on);

int bsxe_sx_hold(int on)
{
	struct xe_device *xe = bsxe_sx_xe();
	int err;

	if (!xe)
		return -ENODEV;
	mutex_lock(&bsxe_sx_hold_lock);
	err = bsxe_sx_hold_locked(xe, on);
	mutex_unlock(&bsxe_sx_hold_lock);
	return err;
}

static int bsxe_sx_hold_locked(struct xe_device *xe, int on)
{
	struct xe_gt *gt;
	u8 id;

	if (!on) {
		if (bsxe_sx.holding) {
			bsxe_sx_release_hold(xe);
			xe_pm_runtime_put(xe);
		}
		return 0;
	}
	if (bsxe_sx.holding)
		return -EBUSY;
	xe_pm_runtime_get(xe);
	bsxe_sx.holding = 1;
	for_each_gt(gt, xe, id) {
		unsigned int ref;

		if (id >= BSXE_SX_GTS_MAX)
			break;
		ref = xe_force_wake_get(gt_to_fw(gt), XE_FORCEWAKE_ALL);
		bsxe_sx.hold_ref[id] = ref;
		if (!xe_force_wake_ref_has_domain(ref, XE_FORCEWAKE_ALL)) {
			bsxe_sx_release_hold(xe);
			xe_pm_runtime_put(xe);
			return -EIO;
		}
	}
	return 0;
}

/* Keeps a fence (reference held) and its BO until bsxe_sx_drain sees the fence signalled. *slot: its park slot,
 * or -1 when none was free. */
static int bsxe_sx_park(struct dma_fence *fence, struct xe_bo *bo, u64 t0, int *slot)
{
	*slot = -1;
	if (bsxe_sx.parked >= BSXE_SX_PARK_MAX) {
		bsxe_sx.untracked++;	/* counted by bsxe_sx_drain: the GPU may still write these pages */
		return -EBUSY;	/* never freed: leaking beats freeing pages the GPU may write */
	}
	bsxe_sx.park[bsxe_sx.parked].fence = fence;
	bsxe_sx.park[bsxe_sx.parked].bo = bo;
	bsxe_sx.park[bsxe_sx.parked].t0 = t0;
	*slot = (int)bsxe_sx.parked;
	bsxe_sx.parked++;
	return 0;
}

unsigned int bsxe_sx_drain(unsigned int timeout_ms, struct bsxe_sx_drain_report *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	unsigned int i, kept = 0, drained = 0;
	/* agy review 4, F-08: one deadline for every parked fence, not timeout_ms each (32 x 2 s would outlive the
	 * stage-6 watchdog, 60 s). F-13: the device stays awake while the BOs are unpinned and freed. */
	const unsigned long deadline = jiffies + (unsigned long)bsxe_sx_jiffies(timeout_ms);

	if (out)
		memset(out, 0, sizeof(*out));
	if (xe)
		xe_pm_runtime_get(xe);
	for (i = 0; i < bsxe_sx.parked; i++) {
		struct dma_fence *fence = bsxe_sx.park[i].fence;
		long remaining = (long)(deadline - jiffies);
		long left = dma_fence_wait_timeout(fence, false, remaining > 0 ? remaining : 0);

		if (left > 0) {
			if (out && drained < BSXE_SX_PARK_MAX)
				out->errors[drained] = fence->error;
			drained++;
			dma_fence_put(fence);
			xe_bo_unpin_map_no_vm(bsxe_sx.park[i].bo);
		} else {
			bsxe_sx.park[kept++] = bsxe_sx.park[i];
		}
	}
	if (out) {
		out->drained = drained;
		out->wedged = xe ? xe_device_wedged(xe) : 0;
	}
	if (xe)
		xe_pm_runtime_put(xe);
	bsxe_sx.parked = kept;
	if (out)
		out->pending = kept + bsxe_sx.untracked;
	return kept + bsxe_sx.untracked;
}

/*
 * A55: what xe's own job timeout (5 s, xe_exec_queue_create's sched timeout) did with work we parked: a ban with
 * -ETIME (~15 s, never started), a GT reset (~5 s, started and hung) or a GuC schedule-enable timeout and reset.
 * One deadline for all fences; a sweep every BSXE_SX_LATE_POLL_MS (waiting on the first pending fence in between)
 * gives each its own time to signal, so a slow first fence does not inflate the others. Frees nothing.
 */
unsigned int bsxe_sx_late_wait(unsigned int timeout_ms, struct bsxe_sx_late *out, unsigned int cap,
			       unsigned int *count, int *wedged)
{
	struct xe_device *xe = bsxe_sx_xe();
	const unsigned long deadline = jiffies + (unsigned long)bsxe_sx_jiffies(timeout_ms);
	unsigned int i, n = bsxe_sx.parked, pending;

	*count = n;
	*wedged = 0;
	if (n > cap)
		n = cap;
	for (i = 0; i < n; i++)
		memset(&out[i], 0, sizeof(out[i]));
	if (xe)
		xe_pm_runtime_get(xe);
	for (;;) {
		struct dma_fence *first = NULL;
		long remaining;

		pending = 0;
		for (i = 0; i < n; i++) {
			struct dma_fence *fence = bsxe_sx.park[i].fence;

			if (out[i].signalled)
				continue;
			if (dma_fence_is_signaled(fence)) {
				out[i].signalled = 1;
				out[i].ms = (unsigned int)((bsxe_sx_now_ns() - bsxe_sx.park[i].t0) / 1000000u);
				out[i].error = fence->error;
				continue;
			}
			if (!first)
				first = fence;
			pending++;
		}
		remaining = (long)(deadline - jiffies);
		if (!pending || remaining <= 0)
			break;
		if (remaining > bsxe_sx_jiffies(BSXE_SX_LATE_POLL_MS))
			remaining = bsxe_sx_jiffies(BSXE_SX_LATE_POLL_MS);
		dma_fence_wait_timeout(first, false, remaining > 0 ? remaining : 1);
	}
	if (xe) {
		*wedged = xe_device_wedged(xe);
		xe_pm_runtime_put(xe);
	}
	return pending + (bsxe_sx.parked - n);
}

/* Waits for `fence` (reference held by the caller). 1 signalled, 0 deadline passed, < 0 wait error. */
static long bsxe_sx_wait(struct dma_fence *fence, unsigned int timeout_ms, int *fence_err)
{
	long left = dma_fence_wait_timeout(fence, false, bsxe_sx_jiffies(timeout_ms));

	if (left > 0) {
		*fence_err = fence->error;
		return 1;
	}
	*fence_err = left < 0 ? (int)left : 0;
	return left < 0 ? left : 0;
}

int bsxe_sx_migrate_clear(unsigned int bytes, unsigned int timeout_ms, struct bsxe_sx_clear *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_tile *tile;
	struct dma_fence *fence;
	struct xe_bo *bo;
	unsigned int off;
	u64 t0;
	long done;
	int err = 0;

	memset(out, 0, sizeof(*out));
	out->bytes = bytes;
	if (!xe)
		return -ENODEV;
	if (bytes == 0 || (bytes & (XE_PAGE_SIZE - 1)))
		return -ERANGE;
	tile = xe_device_get_root_tile(xe);
	if (!tile->migrate)
		return -ENODEV;

	xe_pm_runtime_get(xe);
	/* xe_bo_vmap (xe_bo.c:2097-2099) maps only contiguous BOs, force_contiguous = PINNED | GGTT (A54, b8 -EINVAL). */
	bo = xe_bo_create_pin_map(xe, tile, NULL, bytes, ttm_bo_type_kernel,
				  XE_BO_FLAG_SYSTEM | XE_BO_FLAG_NEEDS_CPU_ACCESS | XE_BO_FLAG_PINNED);
	if (IS_ERR(bo)) {
		err = (int)PTR_ERR(bo);
		goto out;
	}
	xe_map_memset(xe, &bo->vmap, 0, 0xa5, bytes);

	/* xe_sched_job_add_deps walks the BO's reservation object (xe_migrate.c:1150-1153): hold its lock. */
	err = xe_bo_lock(bo, false);
	if (err) {
		xe_bo_unpin_map_no_vm(bo);
		goto out;
	}
	t0 = bsxe_sx_now_ns();
	fence = xe_migrate_clear(tile->migrate, bo, bo->ttm.resource, XE_MIGRATE_CLEAR_FLAG_FULL);
	xe_bo_unlock(bo);
	if (IS_ERR_OR_NULL(fence)) {
		err = fence ? (int)PTR_ERR(fence) : -EIO;
		xe_bo_unpin_map_no_vm(bo);
		goto out;
	}

	done = bsxe_sx_wait(fence, timeout_ms, &out->fence_err);
	out->ns = bsxe_sx_now_ns() - t0;
	if (done <= 0) {
		int slot;

		out->timed_out = done == 0;
		err = bsxe_sx_park(fence, bo, t0, &slot);
		goto out;
	}
	dma_fence_put(fence);
	for (off = 0; off < bytes; off += 4) {
		if (xe_map_rd(xe, &bo->vmap, off, u32) != 0 && out->nonzero++ == 0)
			out->first_nonzero = off;
	}
	xe_bo_unpin_map_no_vm(bo);
out:
	xe_pm_runtime_put(xe);
	return err;
}

/* tlb_invalidation_seqno_past (xe_gt_tlb_invalidation.c:166-178, static there): seqno_recv has reached seqno. */
static int bsxe_sx_tlb_seqno_past(int seqno, int recv)
{
	if (seqno - recv < -(TLB_INVALIDATION_SEQNO_MAX / 2))
		return 0;
	if (seqno - recv > (TLB_INVALIDATION_SEQNO_MAX / 2))
		return 1;
	return recv >= seqno;
}

/*
 * xe_gt_tlb_invalidation_ggtt returns 0 also when the GuC never acknowledged: the TDR (xe_gt_tlb_fence_timeout)
 * signals the on-stack fence with -ETIME and the call still returns 0, and the MMIO fallback (CT or submission
 * off) has no acknowledgement at all. The GuC's acknowledgement is seqno_recv reaching the seqno the call used,
 * which is gt->tlb_invalidation.seqno or later (send_tlb_invalidation; processed in order).
 */
int bsxe_sx_tlb_ggtt(unsigned int id)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;
	int err, seqno, via_guc;

	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	xe_pm_runtime_get(xe);
	via_guc = xe_guc_ct_enabled(&gt->uc.guc.ct) && gt->uc.guc.submission_state.enabled;
	seqno = READ_ONCE(gt->tlb_invalidation.seqno);
	err = xe_gt_tlb_invalidation_ggtt(gt);
	if (err == 0 && !via_guc)
		err = -ENOTCONN;	/* MMIO path: nothing acknowledges it */
	else if (err == 0 && !bsxe_sx_tlb_seqno_past(seqno, READ_ONCE(gt->tlb_invalidation.seqno_recv)))
		err = -ETIME;		/* the TDR signalled the fence: no G2H TLB_INVALIDATION_DONE */
	xe_pm_runtime_put(xe);
	return err;
}

/*
 * A55 (hardware b9: rcs0's first store timed out, got=0x0 was the memset placeholder): a read-only snapshot of a
 * store that missed its deadline, taken while the queue is still referenced. Reads only: the word, the LRC seqno
 * words, the GuC queue state and the engine/GuC registers. The registers need XE_FORCEWAKE_ALL: the stage-4 hold
 * covers stage 5; without it (R) a reference is taken for the reads and dropped again.
 */
static void bsxe_sx_store_diag(struct xe_device *xe, struct xe_hw_engine *hwe, struct xe_exec_queue *q,
			       struct xe_bo *bo, u32 lrc_seqno, struct bsxe_sx_store *out)
{
	struct bsxe_sx_store_diag *d = &out->diag;
	struct xe_gt *gt = hwe->gt;
	struct xe_mmio *mmio = &gt->mmio;
	const u32 base = hwe->mmio_base;
	unsigned int fw_ref = 0;

	d->valid = 1;
	out->got = xe_map_rd(xe, &bo->vmap, 0, u32);
	d->lrc_seqno = lrc_seqno;
	d->lrc_start_seqno = (u32)xe_lrc_start_seqno(q->lrc[0]);
	d->lrc_seqno_now = (u32)xe_lrc_seqno(q->lrc[0]);
	d->lrc_ggtt = xe_lrc_ggtt_addr(q->lrc[0]);
	if (xe_device_uc_enabled(xe) && q->guc) {
		d->guc_state = (u32)atomic_read(&q->guc->state);
		d->guc_id = q->guc->id;
	}
	if (!bsxe_sx.holding) {
		fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FORCEWAKE_ALL);
		if (!xe_force_wake_ref_has_domain(fw_ref, XE_FORCEWAKE_ALL)) {
			xe_force_wake_put(gt_to_fw(gt), fw_ref);
			return;	/* d->regs stays 0 */
		}
	}
	d->regs = 1;
	d->ring_head = xe_mmio_read32(mmio, RING_HEAD(base));
	d->ring_tail = xe_mmio_read32(mmio, RING_TAIL(base));
	d->ring_start = xe_mmio_read32(mmio, RING_START(base));
	d->ring_ctl = xe_mmio_read32(mmio, RING_CTL(base));
	d->acthd = xe_mmio_read32(mmio, RING_ACTHD(base));
	d->ipehr = xe_mmio_read32(mmio, RING_IPEHR(base));
	d->eir = xe_mmio_read32(mmio, RING_EIR(base));
	d->esr = xe_mmio_read32(mmio, RING_ESR(base));
	d->mi_mode = xe_mmio_read32(mmio, RING_MI_MODE(base));
	d->bbaddr = xe_mmio_read32(mmio, RING_BBADDR(base));
	d->execlist_lo = xe_mmio_read32(mmio, RING_EXECLIST_STATUS_LO(base));
	d->guc_status = xe_mmio_read32(mmio, GUC_STATUS);
	if (fw_ref)
		xe_force_wake_put(gt_to_fw(gt), fw_ref);
}

int bsxe_sx_run_store(unsigned int engine, int wc, unsigned int value, unsigned int timeout_ms,
		  struct bsxe_sx_store *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_hw_engine *hwe;
	struct xe_exec_queue *q;
	struct xe_sched_job *job;
	struct dma_fence *fence;
	struct xe_tile *tile;
	struct xe_bb *bb;
	struct xe_bo *bo;
	unsigned int gt_id = 0;
	u32 lrc_seqno;
	u64 t0;
	long done;
	int err = 0;

	memset(out, 0, sizeof(*out));
	out->want = value;
	out->park_slot = -1;
	if (!xe)
		return -ENODEV;
	hwe = bsxe_sx_engine_at(xe, engine, &gt_id);
	if (!hwe)
		return -ERANGE;
	tile = xe_device_get_root_tile(xe);

	xe_pm_runtime_get(xe);
	bo = xe_bo_create_pin_map(xe, tile, NULL, BSXE_SX_STORE_BYTES, ttm_bo_type_kernel,
				  XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT | (wc ? XE_BO_FLAG_PAGETABLE : 0));
	if (IS_ERR(bo)) {
		err = (int)PTR_ERR(bo);
		goto out;
	}
	xe_map_memset(xe, &bo->vmap, 0, 0, BSXE_SX_STORE_BYTES);

	/* A kernel queue without a VM runs its batch in the GGTT, as xe_gt_record_default_lrcs (xe_gt.c:279-283). */
	q = xe_exec_queue_create(xe, NULL, (u32)BIT(hwe->logical_instance), 1, hwe, EXEC_QUEUE_FLAG_KERNEL, 0);
	if (IS_ERR(q)) {
		err = (int)PTR_ERR(q);
		xe_bo_unpin_map_no_vm(bo);
		goto out;
	}
	bb = xe_bb_new(hwe->gt, 4, false);
	if (IS_ERR(bb)) {
		err = (int)PTR_ERR(bb);
		goto put_q;
	}
	/* emit_store_imm_ggtt, xe_ring_ops.c:73-80 */
	bb->cs[bb->len++] = MI_STORE_DATA_IMM | MI_SDI_GGTT | MI_SDI_NUM_DW(1);
	bb->cs[bb->len++] = xe_bo_ggtt_addr(bo);
	bb->cs[bb->len++] = 0;
	bb->cs[bb->len++] = value;

	/* emit_nop_job, xe_gt.c:165-195 */
	job = xe_bb_create_job(q, bb);
	if (IS_ERR(job)) {
		err = (int)PTR_ERR(job);
		xe_bb_free(bb, NULL);
		goto put_q;
	}
	t0 = bsxe_sx_now_ns();
	xe_sched_job_arm(job);
	fence = dma_fence_get(&job->drm.s_fence->finished);
	lrc_seqno = xe_sched_job_lrc_seqno(job);	/* set by arm; the job may be freed once pushed */
	xe_sched_job_push(job);

	done = bsxe_sx_wait(fence, timeout_ms, &out->fence_err);
	out->ns = bsxe_sx_now_ns() - t0;
	xe_bb_free(bb, fence);
	if (done <= 0) {
		out->timed_out = done == 0;
		bsxe_sx_store_diag(xe, hwe, q, bo, lrc_seqno, out);
		err = bsxe_sx_park(fence, bo, t0, &out->park_slot);
		goto put_q_kept;
	}
	dma_fence_put(fence);
	out->got = xe_map_rd(xe, &bo->vmap, 0, u32);
put_q:
	xe_bo_unpin_map_no_vm(bo);
put_q_kept:
	xe_exec_queue_put(q);
out:
	xe_pm_runtime_put(xe);
	return err;
}

int bsxe_sx_c6(int enable)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;
	int err = 0;
	u8 id;

	if (!xe)
		return -ENODEV;
	xe_pm_runtime_get(xe);
	for_each_gt(gt, xe, id) {
		/* xe_gt_idle_enable_c6/disable_c6 assert XE_FW_GT (xe_gt_idle.c:357-382). */
		unsigned int fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);

		if (!fw_ref) {
			err = -EIO;
			continue;
		}
		if (enable)
			xe_gt_idle_enable_c6(gt);
		else
			xe_gt_idle_disable_c6(gt);
		xe_force_wake_put(gt_to_fw(gt), fw_ref);
	}
	xe_pm_runtime_put(xe);
	return err;
}

/*
 * Runtime standby RC6 idle hysteresis in 1,280 ns hardware units: 781 * 1,280 ns = 999.68 us (~1.00 ms) (#1041).
 * Linux gen11_rc6_enable (drivers/gpu/drm/i915/gt/intel_rc6.c) writes 25 (32 us) when GuC RC is off, whereas
 * xe_gt_idle_enable_c6 (drivers/gpu/drm/xe/xe_gt_idle.c) writes 0x3B9ACA (5.0 s) for skip_guc_pc bring-up, which
 * Stage R's 8 s ping test exercises (StageCore.hpp). A 1.00 ms standby window keeps back-to-back submissions inside
 * one dark wake burst from thrashing RC6 entry and exit while returning GT0 and GT1 to RC6 1.0 ms after the burst
 * finishes rather than holding any_gfx awake.
 */
#define BSXE_STANDBY_RC_HYSTERESIS 0x30DU

/*
 * Software unslice ratio request on RPNSWREQ, matching pc_set_cur_freq and encode_freq (50/3 MHz units) in
 * drivers/gpu/drm/xe/xe_guc_pc.c, which are static there. Caller holds XE_FW_GT and may sleep 100-300 us.
 */
static void bsxe_sx_set_cur_freq(struct xe_gt *gt, u32 freq)
{
	u32 rpnswreq = REG_FIELD_PREP(REQ_RATIO_MASK, DIV_ROUND_CLOSEST(freq * 3U, 50U));

	xe_mmio_write32(&gt->mmio, RP_CONTROL, RPSWCTL_ENABLE);
	xe_mmio_write32(&gt->mmio, RPNSWREQ, rpnswreq);
	usleep_range(100, 300);
	xe_mmio_write32(&gt->mmio, RP_CONTROL, RPSWCTL_DISABLE);
}

/*
 * Standby unslice target in MHz for a GT without active SLPC (#1041). Caller holds XE_FW_GT.
 * Requests the efficient frequency RPe (800 MHz primary GT0, 400 MHz media GT1 on Lunar Lake) rather than rpn_freq
 * (100 MHz): both sit at the same Vmin GT rail floor, whereas 100 MHz stretches background dark DRM_IOCTL_XE_EXEC
 * submissions ~8x longer, holding GT0 out of RC6 and keeping userspace fence waiters (BigSurfMetal nvmtl_wit_wait)
 * spinning CPU cores in C0. Under skip_guc_pc (or an early SLPC failure before pc_init_freqs),
 * mtl_init_fused_rp_values (drivers/gpu/drm/xe/xe_guc_pc.c) populates rp0_freq and rpn_freq only and leaves
 * pc->rpe_freq zero, so the helper reads MTL_MPE_FREQUENCY / MTL_GT_RPE_FREQUENCY under MTL_RPE_MASK in 50/3 MHz
 * units (matching mtl_get_rpe_freq and decode_freq in drivers/gpu/drm/xe/xe_guc_pc.c), falls back to rpn_freq if RPe
 * is zero, and clamps into [rpn_freq, rp0_freq].
 */
static u32 bsxe_sx_standby_freq(struct xe_gt *gt)
{
	struct xe_guc_pc *pc = &gt->uc.guc.pc;
	u32 freq = pc->rpe_freq;

	if (!freq) {
		u32 reg = xe_mmio_read32(&gt->mmio,
					 xe_gt_is_media_type(gt) ? MTL_MPE_FREQUENCY : MTL_GT_RPE_FREQUENCY);

		freq = DIV_ROUND_CLOSEST(REG_FIELD_GET(MTL_RPE_MASK, reg) * 50U, 3U);
	}
	if (!freq)
		freq = pc->rpn_freq;
	if (!freq)
		return 0;
	if (pc->rpn_freq && freq < pc->rpn_freq)
		freq = pc->rpn_freq;
	if (pc->rp0_freq && freq > pc->rp0_freq)
		freq = pc->rp0_freq;
	return freq;
}

/*
 * Per-GT standby RC6 and unslice frequency bracket (#1041). Caller holds XE_FW_GT and may sleep 100-300 us.
 * Without active SLPC (level 0 skip_guc_pc, or a level-1 SLPC start failure that fell back via E-PC-3/E-PC-5),
 * enter lowers the fixed unslice request to bsxe_sx_standby_freq before enabling RC6 with 1.00 ms hysteresis, and
 * exit disables RC6 and restores rp0_freq before the display relights; with active SLPC, RPNSWREQ stays untouched.
 * RC_CONTROL is written immediately after RC_IDLE_HYSTERSIS so the hardware timeout counter latches the 1.00 ms
 * threshold rather than xe_gt_idle_enable_c6's 5.0 s value.
 */
static void bsxe_sx_standby_gt_c6(struct xe_gt *gt, int enable)
{
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_guc_pc *pc = &gt->uc.guc.pc;
	bool host_freq = xe->info.skip_guc_pc || !pc->freq_ready;

	if (enable) {
		if (host_freq) {
			u32 freq = bsxe_sx_standby_freq(gt);

			if (freq)
				bsxe_sx_set_cur_freq(gt, freq);
		}
		xe_gt_idle_enable_c6(gt);
		if (!IS_SRIOV_VF(xe)) {
			xe_mmio_write32(&gt->mmio, RC_IDLE_HYSTERSIS, BSXE_STANDBY_RC_HYSTERESIS);
			xe_mmio_write32(&gt->mmio, RC_CONTROL,
					RC_CTL_HW_ENABLE | RC_CTL_TO_MODE | RC_CTL_RC6_ENABLE);
		}
	} else {
		xe_gt_idle_disable_c6(gt);
		if (host_freq && pc->rp0_freq)
			bsxe_sx_set_cur_freq(gt, pc->rp0_freq);
	}
}

int bsxe_sx_standby_c6(int enable)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;
	int err = 0;
	u8 id;

	if (!xe)
		return -ENODEV;
	xe_pm_runtime_get(xe);
	for_each_gt(gt, xe, id) {
		unsigned int fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);

		if (!xe_force_wake_ref_has_domain(fw_ref, XE_FW_GT)) {
			xe_force_wake_put(gt_to_fw(gt), fw_ref);
			err = -EIO;
			continue;
		}
		bsxe_sx_standby_gt_c6(gt, enable);
		xe_force_wake_put(gt_to_fw(gt), fw_ref);
	}
	xe_pm_runtime_put(xe);
	return err;
}

int bsxe_sx_residency(unsigned int id, unsigned long long *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;

	*out = 0;
	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	xe_pm_runtime_get(xe);
	*out = xe_gt_is_media_type(gt) ? xe_guc_pc_mc6_residency(&gt->uc.guc.pc) :
					 xe_guc_pc_rc6_residency(&gt->uc.guc.pc);
	xe_pm_runtime_put(xe);
	return 0;
}

#define BSXE_SX_FREQ(raw_) DIV_ROUND_CLOSEST((raw_) * 50, 3)	/* xe_guc_pc.c decode_freq */

/*
 * RPe as Linux's rpe_freq reads it (xe_guc_pc_get_rpe_freq -> mtl_update_rpe_value, Xe_LPG and later; this GT is
 * Xe2 on Lunar Lake): pcode's live register, readable without forcewake. Unlike Linux it does not store the value
 * into pc->rpe_freq, nor lower pc->rpn_freq to it (pc_update_rp_values): those fields are pc state that
 * pc_init_freqs, the waitboost and the standby step read under their own ordering, and a readout must not move
 * them.
 */
static u32 bsxe_sx_rpe_live(struct xe_gt *gt)
{
	u32 reg = xe_mmio_read32(&gt->mmio, xe_gt_is_media_type(gt) ? MTL_MPE_FREQUENCY : MTL_GT_RPE_FREQUENCY);

	return BSXE_SX_FREQ(REG_FIELD_GET(MTL_RPE_MASK, reg));
}

/*
 * SLPC's min and max as pc_get_min_freq and pc_get_max_freq decode them from the task state, or -EAGAIN when SLPC
 * holds no limits (skip_guc_pc at GPU power level 0, or a start that fell back before pc_init_freqs set
 * freq_ready), which is what Linux's min_freq_show and max_freq_show answer then. Linux first sends
 * QUERY_TASK_STATE and waits for its G2H under freq_lock; this reads the task state the GuC wrote at its last query
 * instead, because both callers must not wait on the CT channel (the pipe gate, and a sampler polling every few
 * milliseconds). Without the lock a read racing a GT reset can see one stale pair; freq_ready is cleared again by
 * xe_guc_pc_stop before the page is rewritten.
 */
static int bsxe_sx_slpc_limits(struct xe_device *xe, struct xe_guc_pc *pc, u32 *min, u32 *max)
{
	u32 task;

	*min = *max = 0;
	if (xe->info.skip_guc_pc || !READ_ONCE(pc->freq_ready))
		return -EAGAIN;
	task = xe_map_rd_field(xe, &pc->bo->vmap, 0, struct slpc_shared_data, task_state_data.freq);
	*min = BSXE_SX_FREQ(FIELD_GET(SLPC_MIN_UNSLICE_FREQ_MASK, task));
	*max = BSXE_SX_FREQ(FIELD_GET(SLPC_MAX_UNSLICE_FREQ_MASK, task));
	return 0;
}

/*
 * The GT frequency for the display's trace (#100), without blocking: the caller holds the display pipe's gate
 * (Accel's requestFlip and the trace window start). act is sysfs act_freq's read, one mirror register
 * (xe_guc_pc_get_act_freq, 0 in RC6). limits takes no lock, sends no GuC request and takes no forcewake: min/max come
 * from bsxe_sx_slpc_limits, RPe from pcode's register and RP0 from xe's fused value, so RPe and RP0 are there
 * whether or not SLPC runs.
 */
int bsxe_sx_gt_freq(unsigned int id, int limits, unsigned int *freq)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;
	struct xe_guc_pc *pc;
	u32 min, max;
	int err;

	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	pc = &gt->uc.guc.pc;
	freq[0] = xe_guc_pc_get_act_freq(pc);
	if (!limits)
		return 0;
	err = bsxe_sx_slpc_limits(xe, pc, &min, &max);
	freq[1] = min;
	freq[2] = max;
	freq[3] = bsxe_sx_rpe_live(gt);
	freq[4] = pc->rp0_freq;
	return err;
}

/*
 * One GT's frequency sample for debug.bigsurfxe_gt_freq (bsxe_stage_xe.h). Each field is read the way xe's sysfs
 * show function for it reads it (xe_gt_freq.c freq0/, xe_gt_throttle.c status, xe_gt_idle.c idle_status), under one
 * runtime-PM reference where Linux takes one per attribute. Departures: RPe (bsxe_sx_rpe_live) and min/max
 * (bsxe_sx_slpc_limits). cur is the only read that needs XE_FW_GT (xe_guc_pc_get_cur_freq takes it); with RC6
 * enabled (standby) each sample therefore wakes the GT, as each read of Linux's cur_freq does.
 */
static int bsxe_sx_gt_sample_one(struct xe_gt *gt, struct bsxe_sx_gt_sample *out)
{
	struct xe_device *xe = gt_to_xe(gt);
	struct xe_guc_pc *pc = &gt->uc.guc.pc;
	u32 cur = 0;
	int err;

	xe_pm_runtime_get(xe);
	out->act = xe_guc_pc_get_act_freq(pc);
	err = xe_guc_pc_get_cur_freq(pc, &cur);
	out->cur = cur;
	out->rpn = pc->rpn_freq;
	out->rpe = bsxe_sx_rpe_live(gt);
	out->rp0 = pc->rp0_freq;
	out->minmax_err = bsxe_sx_slpc_limits(xe, pc, &out->min, &out->max);
	out->reasons = xe_gt_throttle_get_limit_reasons(gt) & GT0_PERF_LIMIT_REASONS_MASK;	/* read_status */
	out->c_state = xe_guc_pc_c_status(pc);
	xe_pm_runtime_put(xe);
	return err;
}

int bsxe_sx_gt_read(unsigned int id, struct bsxe_sx_gt_sample *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_gt *gt;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	return bsxe_sx_gt_sample_one(gt, out);
}
#undef BSXE_SX_FREQ

int bsxe_sx_quiesce(void)
{
	struct xe_device *xe = bsxe_sx_xe();

	if (!xe)
		return -ENODEV;
	bsxe_boost_stop();	/* #109 O6: the drop, while the GT is still held */
	/* IrisXe nmx_i915_awake.c:52-58: a held GT power reference made shutdown wait; release first. */
	bsxe_sx_hold(0);
	xe_device_shutdown(xe);
	return 0;
}

#if BSXE_UAPI
static unsigned int bsxe_sx_minor_node(const struct drm_minor *minor)
{
	if (minor == NULL)
		return 0;
#ifdef __FreeBSD__
	return minor->bsd_device != NULL;	/* drm_dev_alias (nmx_drm_os.c) made the node */
#else
	return 1;
#endif
}

int bsxe_sx_uapi_register(unsigned int *nodes)
{
	struct xe_device *xe = bsxe_sx_xe();
	int err;

	*nodes = 0;
	if (!xe)
		return -ENODEV;
	err = drm_dev_register(&xe->drm, 0);
	if (err)
		return err;
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	/*
	 * #108: Linux's next call (xe_device.c:759, removed by E-DRM-1). Until it, intel_display_driver_check_access
	 * admits only the stage-3 worker that probed the outputs: connector detect keeps the old status and
	 * intel_atomic_check answers -ENODEV for the KMS bridge, an ioctl or a hotplug work. It enables user access,
	 * HPD detection work, output polling and the power domains' on-demand switching; without probe_display it
	 * returns at once. Its pair, xe_display_unregister, runs in xe_device_remove (stage 6), as in Linux.
	 */
	xe_display_register(xe);
	if (xe->info.probe_display)
		bsxe_display_step(xe, BSXE_DISPLAY_STEP_REGISTERED, 0);
#endif
	*nodes = bsxe_sx_minor_node(xe->drm.render) + bsxe_sx_minor_node(xe->drm.primary);
	bsxe_boost_start(xe);	/* #109 O6; a no-op at level 0 */
	return 0;
}

int bsxe_sx_uapi_unregister(void)
{
	struct xe_device *xe = bsxe_sx_xe();

	if (!xe)
		return -ENODEV;
	bsxe_boost_stop();
	drm_dev_unregister(&xe->drm);
	return 0;
}
#endif

/* #109 PLAN-gpu-power.md 3.4: no forcewake, no H2G, no sleep (see bsxe_stage_xe.h). */
#define BSXE_SX_MHZ(raw_) DIV_ROUND_CLOSEST((raw_) * 50, 3)	/* xe_guc_pc.c decode_freq */
int bsxe_sx_power(unsigned int id, struct bsxe_sx_power *out)
{
	struct xe_device *xe = bsxe_sx_xe();
	struct xe_guc_pc *pc;
	struct xe_gt *gt;
	u32 rpe;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	gt = bsxe_sx_gt(xe, id);
	if (!gt)
		return -ERANGE;
	pc = &gt->uc.guc.pc;
	out->media = xe_gt_is_media_type(gt);
	out->slpc = !xe->info.skip_guc_pc;
	out->freq_ready = READ_ONCE(pc->freq_ready);
	out->fallback = bsxe_guc_pc_fallback(id);
	if (out->slpc && pc->bo) {
		u32 task = xe_map_rd_field(xe, &pc->bo->vmap, 0, struct slpc_shared_data, task_state_data.freq);

		out->global_state = xe_map_rd_field(xe, &pc->bo->vmap, 0, struct slpc_shared_data, header.global_state);
		out->min_mhz = BSXE_SX_MHZ(FIELD_GET(SLPC_MIN_UNSLICE_FREQ_MASK, task));
		out->max_mhz = BSXE_SX_MHZ(FIELD_GET(SLPC_MAX_UNSLICE_FREQ_MASK, task));
	}
	out->act_mhz = xe_guc_pc_get_act_freq(pc);
	out->c_state = xe_guc_pc_c_status(pc);
	out->rpn_mhz = pc->rpn_freq;
	out->rpe_mhz = pc->rpe_freq;
	out->rp0_mhz = pc->rp0_freq;
	rpe = xe_mmio_read32(&gt->mmio, out->media ? MTL_MPE_FREQUENCY : MTL_GT_RPE_FREQUENCY);
	out->rpe_live_mhz = BSXE_SX_MHZ(REG_FIELD_GET(MTL_RPE_MASK, rpe));
	out->residency = (unsigned int)(out->media ? xe_guc_pc_mc6_residency(pc) : xe_guc_pc_rc6_residency(pc));
	out->limit_reasons = xe_gt_throttle_get_limit_reasons(gt);
	return 0;
}
#undef BSXE_SX_MHZ
