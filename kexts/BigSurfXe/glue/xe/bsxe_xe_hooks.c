// SPDX-License-Identifier: MIT
/*
 * xe-side BigSurf hooks called from the fork edits (PLAN.md section 5.1): GGTT reservations (E-GGTT-1/-2),
 * the PAT check around xe_pat_init (E-PAT-1), the suppressed-FLR count (E-FLR-3) and the power-gating
 * switch (E-PG-1). Declarations: glue/include/bsxe_hooks.h. This file is an xe-group unit: it is built with
 * xe's flags, force includes and include order, and it sees xe's internal headers.
 *
 * Data comes from glue/xnu/probe (X12) through bsxe_ggtt_publish and bsxe_pat_publish in stage 2a, before
 * xe_pci_probe runs in stage 2 (E-GGTT-1 consumes the GGTT list in xe_ggtt_init_early, ahead of G2; E-PAT-1
 * reads the PAT baseline in xe_gt_init_hwconfig, after G2). Every hook fails closed: without a published
 * baseline, xe does not reach the hardware step the baseline protects.
 *
 * One device per boot (PLAN.md decisions: one probe per boot), so the state below is static. Publication and
 * consumption are serialised by a small lock-free slot (struct bsxe_slot); the stage worker is the only
 * expected writer, the slot only turns a misuse into an error instead of a torn read.
 */
#include <linux/atomic.h>
#include <linux/bug.h>
#include <linux/errno.h>
#include <linux/kernel.h>

#include <drm/drm_managed.h>
#include <drm/drm_print.h>

#include "regs/xe_gt_regs.h"
#include "regs/xe_gtt_defs.h"
#include "regs/xe_reg_defs.h"
#include "xe_bo.h"
#include "xe_device.h"
#include "xe_force_wake.h"
#include "xe_ggtt.h"
#include "xe_gt.h"
#include "xe_gt_mcr.h"
#include "xe_guc_pc.h"
#include "xe_mmio.h"
#include "xe_pat.h"
#include "xe_wopcm.h"

#include "BigSurfPowerStandbyABI.h"
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
#include "bsxe_kms.h"
#include "bsxe_kms_internal.h"
#endif
#include "bsxe_pat_policy.h"
#include "bsxe_xe_compat.h"

/* D29: the C ABI's numbers are the ones xe units see. */
_Static_assert(BSXE_ENODEV == ENODEV, "BSXE_ENODEV differs from the errno.h xe units see");
_Static_assert(BSXE_EIO == EIO, "BSXE_EIO differs from the errno.h xe units see");
_Static_assert(BSXE_ERANGE == ERANGE, "BSXE_ERANGE differs from the errno.h xe units see");
_Static_assert(BSXE_E2BIG == E2BIG, "BSXE_E2BIG differs from the errno.h xe units see");
_Static_assert(BSXE_EBUSY == EBUSY, "BSXE_EBUSY differs from the errno.h xe units see");
_Static_assert(BSXE_ECANCELED == ECANCELED, "BSXE_ECANCELED differs from the errno.h xe units see");

/* Balloon limit: glue/core BalloonPlan.hpp kBalloonMax (glue-plan.md section 4.5). */
#define BSXE_GGTT_MAX 64u

/* ___xe_bo_create_locked and xe_evict_flags can leave a BO in SYSTEM.
 * XNU maps pinned physical pages and cannot refault after VM_BIND migrates
 * a BO. Validate under the pin's reservation as vma_lock_and_validate does. */
int bsxe_mmap_validate_placement(struct ttm_buffer_object *tbo)
{
	if (!xe_bo_is_xe_bo(tbo))
		return 0;
	return xe_bo_validate(ttm_to_xe_bo(tbo), NULL, false);
}

/*
 * The PAT register of index i, as 6.14 xe_pat.c defines it (_PAT_INDEX is private to that file). Primary
 * GT: MCR register; media GT: plain register in the media GT's MMIO window (xe2_dump, xe_pat.c:326-375).
 */
#define BSXE_PAT_INDEX(index) _PICK_EVEN_2RANGES(index, 8, 0x4800, 0x4804, 0x4848, 0x484c)

/* ---- publication slot ------------------------------------------------------------------------------------- */

enum { BSXE_SLOT_EMPTY = 0, BSXE_SLOT_BUSY = 1, BSXE_SLOT_PUBLISHED = 2, BSXE_SLOT_CONSUMED = 3 };

struct bsxe_slot {
	atomic_t state;
};

/* Moves the slot from `from` to BUSY; the caller then owns the data until bsxe_slot_put. */
static bool bsxe_slot_take(struct bsxe_slot *slot, int from)
{
	if (atomic_cmpxchg(&slot->state, from, BSXE_SLOT_BUSY) != from)
		return false;
	smp_mb();	/* data reads and writes stay after the take */
	return true;
}

static void bsxe_slot_put(struct bsxe_slot *slot, int to)
{
	smp_mb();	/* data writes are visible before the new state */
	atomic_set(&slot->state, to);
}

static void bsxe_log(int rc, const char *fmt, ...) __printf(2, 3);

static void bsxe_log(int rc, const char *fmt, ...)
{
	char pairs[192];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(pairs, sizeof(pairs), fmt, ap);
	va_end(ap);
	bsxe_log_v1("step", rc, pairs);
}

/* ---- GGTT reservations (E-GGTT-1, E-GGTT-2; D11) ---------------------------------------------------------- */

static struct {
	struct bsxe_slot slot;		/* EMPTY -> PUBLISHED -> CONSUMED (reserve) -> EMPTY (release) */
	unsigned int n;
	struct bsxe_range r[BSXE_GGTT_MAX];
} bsxe_ggtt_pub;

static struct {
	struct xe_ggtt *ggtt;		/* non-NULL while balloons are held */
	struct xe_device *xe;		/* bsxe_xe_device(): set with the drmm release action */
	unsigned int n;
	struct xe_ggtt_node *node[BSXE_GGTT_MAX];
	struct bsxe_range r[BSXE_GGTT_MAX];
} bsxe_ggtt_held;

static bool bsxe_page_aligned(unsigned long long v)
{
	return (v & (XE_PAGE_SIZE - 1)) == 0;
}

/*
 * The list X12 publishes is BalloonPlan's output: page aligned, sorted, disjoint, inside [wopcm,
 * GUC_GGTT_TOP), at most BSXE_GGTT_MAX. Anything else is refused here, so no xe_tile_assert in
 * xe_ggtt_node_insert_balloon can fire on our input.
 */
int bsxe_ggtt_publish(const struct bsxe_range *r, unsigned n)
{
	unsigned int i;

	if (n > BSXE_GGTT_MAX) {
		bsxe_log(-BSXE_E2BIG, "what=ggtt-publish n=%u max=%u", n, BSXE_GGTT_MAX);
		return -BSXE_E2BIG;
	}
	if (n > 0 && r == NULL)
		return -BSXE_ERANGE;
	for (i = 0; i < n; i++) {
		bool ok = r[i].start < r[i].end && r[i].end <= GUC_GGTT_TOP &&
			  bsxe_page_aligned(r[i].start) && bsxe_page_aligned(r[i].end) &&
			  (i == 0 || r[i].start >= r[i - 1].end);

		if (!ok) {
			bsxe_log(-BSXE_ERANGE, "what=ggtt-publish index=%u start=0x%llx end=0x%llx", i,
				 r[i].start, r[i].end);
			return -BSXE_ERANGE;
		}
	}

	/* A list already handed to xe stays until the device's release action returns the slot to EMPTY. */
	if (!bsxe_slot_take(&bsxe_ggtt_pub.slot, BSXE_SLOT_EMPTY) &&
	    !bsxe_slot_take(&bsxe_ggtt_pub.slot, BSXE_SLOT_PUBLISHED)) {
		bsxe_log(-BSXE_EBUSY, "what=ggtt-publish busy=1");
		return -BSXE_EBUSY;
	}
	for (i = 0; i < n; i++)
		bsxe_ggtt_pub.r[i] = r[i];
	bsxe_ggtt_pub.n = n;
	bsxe_slot_put(&bsxe_ggtt_pub.slot, BSXE_SLOT_PUBLISHED);
	bsxe_log(0, "what=ggtt-publish n=%u", n);
	return 0;
}

/*
 * drmm action registered by bsxe_ggtt_reserve after ggtt_fini_early (xe_ggtt.c:254), so it runs before
 * drm_mm_takedown (drm-kmod drm_managed_release walks the list newest first). xe_ggtt_node_remove_balloon
 * only takes the node out of the drm_mm and frees it; it does not write PTEs (xe_ggtt.c:474-490), so the
 * firmware's mappings stay for the stage-6 verification.
 */
static void bsxe_ggtt_release(struct drm_device *drm, void *arg)
{
	unsigned int i, n = bsxe_ggtt_held.n;

	(void)drm;
	(void)arg;
	for (i = 0; i < n; i++) {
		xe_ggtt_node_remove_balloon(bsxe_ggtt_held.node[i]);
		bsxe_ggtt_held.node[i] = NULL;
	}
	bsxe_ggtt_held.n = 0;
	bsxe_ggtt_held.ggtt = NULL;
	bsxe_ggtt_held.xe = NULL;
	bsxe_slot_put(&bsxe_ggtt_pub.slot, BSXE_SLOT_EMPTY);
	bsxe_log(0, "what=ggtt-release n=%u", n);
}

int bsxe_ggtt_reserve(struct xe_ggtt *ggtt)
{
	struct xe_device *xe = tile_to_xe(ggtt->tile);
	unsigned long long lo = xe_wopcm_size(xe), hi = ggtt->size;
	unsigned int i, n;
	int err;

	if (bsxe_ggtt_held.ggtt != NULL) {
		bsxe_log(-BSXE_EBUSY, "what=ggtt-reserve held=1");
		return -BSXE_EBUSY;
	}
	if (!bsxe_slot_take(&bsxe_ggtt_pub.slot, BSXE_SLOT_PUBLISHED)) {
		bsxe_log(-BSXE_ENODEV, "what=ggtt-reserve published=0");
		return -BSXE_ENODEV;
	}
	n = bsxe_ggtt_pub.n;
	for (i = 0; i < n; i++) {
		if (bsxe_ggtt_pub.r[i].start < lo || bsxe_ggtt_pub.r[i].end > hi) {
			bsxe_slot_put(&bsxe_ggtt_pub.slot, BSXE_SLOT_PUBLISHED);
			bsxe_log(-BSXE_ERANGE, "what=ggtt-reserve index=%u start=0x%llx end=0x%llx mm_start=0x%llx mm_end=0x%llx",
				 i, bsxe_ggtt_pub.r[i].start, bsxe_ggtt_pub.r[i].end, lo, hi);
			return -BSXE_ERANGE;
		}
		bsxe_ggtt_held.r[i] = bsxe_ggtt_pub.r[i];
	}
	bsxe_ggtt_held.ggtt = ggtt;
	bsxe_ggtt_held.n = 0;
	bsxe_slot_put(&bsxe_ggtt_pub.slot, BSXE_SLOT_CONSUMED);

	/* Registered before the first balloon so a partial reservation is released with the device. */
	err = drmm_add_action_or_reset(&xe->drm, bsxe_ggtt_release, NULL);
	if (err) {
		bsxe_log(err, "what=ggtt-reserve step=drmm");
		return err;
	}
	/* From here the release action clears it again; the stage bodies (glue/stages) read it. */
	bsxe_ggtt_held.xe = xe;

	for (i = 0; i < n; i++) {
		struct xe_ggtt_node *node = xe_ggtt_node_init(ggtt);

		if (IS_ERR(node)) {
			err = (int)PTR_ERR(node);
			bsxe_log(err, "what=ggtt-reserve step=node index=%u", i);
			return err;
		}
		err = xe_ggtt_node_insert_balloon(node, bsxe_ggtt_held.r[i].start, bsxe_ggtt_held.r[i].end);
		if (err) {
			xe_ggtt_node_fini(node);
			bsxe_log(err, "what=ggtt-reserve step=balloon index=%u start=0x%llx end=0x%llx", i,
				 bsxe_ggtt_held.r[i].start, bsxe_ggtt_held.r[i].end);
			return err;
		}
		bsxe_ggtt_held.node[i] = node;
		bsxe_ggtt_held.n = i + 1;
	}
	bsxe_log(0, "what=ggtt-reserve n=%u mm_start=0x%llx mm_end=0x%llx", n, lo, hi);
	return 0;
}

/*
 * Before xe_ggtt_initial_clear writes the scratch PTE into every hole: each balloon must still be the node
 * we inserted. On a loss the hook warns, marks the device wedged and returns -BSXE_EIO; E-GGTT-2 then leaves
 * xe_ggtt_init through its err label before the clear (addendum A19), so xe_gt_init(gt0) fails and
 * xe_device_probe unwinds before G3 is reached. The wedged flag only keeps the failure visible to the stage
 * result; it is not what stops the probe. The flag is set directly: xe_device_declare_wedged also wedges the GuC submission state, which is not initialised yet when
 * xe_ggtt_init runs (gt_fw_domain_init, xe_gt.c:418), so calling it here would take an uninitialised mutex.
 */
int bsxe_ggtt_assert_reserved(struct xe_ggtt *ggtt)
{
	struct xe_device *xe = tile_to_xe(ggtt->tile);
	unsigned int i, lost = 0;

	if (bsxe_ggtt_held.ggtt != ggtt) {
		lost = 1;
	} else {
		for (i = 0; i < bsxe_ggtt_held.n; i++) {
			const struct xe_ggtt_node *node = bsxe_ggtt_held.node[i];

			if (!xe_ggtt_node_allocated(node) || node->base.start != bsxe_ggtt_held.r[i].start ||
			    node->base.start + node->base.size != bsxe_ggtt_held.r[i].end)
				lost++;
		}
	}
	if (!lost) {
		bsxe_log(0, "what=ggtt-assert n=%u", bsxe_ggtt_held.n);
		return 0;
	}
	drm_WARN(&xe->drm, 1, "BigSurf: %u GGTT reservation(s) lost before the initial clear\n", lost);
	bsxe_log(-BSXE_EIO, "what=ggtt-assert lost=%u", lost);
	if (xe->wedged.mode)
		atomic_set(&xe->wedged.flag, 1);
	return -BSXE_EIO;
}

/* The device the stage bodies (X13) act on; see bsxe_hooks.h. */
struct xe_device *bsxe_xe_device(void)
{
	return bsxe_ggtt_held.xe;
}

/* ---- PAT (E-PAT-1; D16) ----------------------------------------------------------------------------------- */

static struct {
	struct bsxe_slot slot;		/* EMPTY <-> PUBLISHED; readers take and put back PUBLISHED */
	struct bsxe_pat_baseline b;
} bsxe_pat_pub;

int bsxe_pat_publish(const struct bsxe_pat_baseline *b)
{
	if (b == NULL)
		return -BSXE_ERANGE;
	if (!bsxe_slot_take(&bsxe_pat_pub.slot, BSXE_SLOT_EMPTY) &&
	    !bsxe_slot_take(&bsxe_pat_pub.slot, BSXE_SLOT_PUBLISHED)) {
		bsxe_log(-BSXE_EBUSY, "what=pat-publish busy=1");
		return -BSXE_EBUSY;
	}
	bsxe_pat_pub.b = *b;
	bsxe_slot_put(&bsxe_pat_pub.slot, b->published ? BSXE_SLOT_PUBLISHED : BSXE_SLOT_EMPTY);
	bsxe_log(0, "what=pat-publish published=%d index=%u gt=0x%x media=0x%x", b->published, b->index,
		 b->fw_value_gt, b->fw_value_media);
	return 0;
}

static bool bsxe_pat_baseline_get(struct bsxe_pat_baseline *out)
{
	if (!bsxe_slot_take(&bsxe_pat_pub.slot, BSXE_SLOT_PUBLISHED))
		return false;
	*out = bsxe_pat_pub.b;
	bsxe_slot_put(&bsxe_pat_pub.slot, BSXE_SLOT_PUBLISHED);
	return true;
}

/* The hardware value at `index` on this GT. Called with XE_FW_GT held (xe_gt_init_hwconfig, xe_gt.c:559). */
static u32 bsxe_pat_read(struct xe_gt *gt, unsigned int index)
{
	if (xe_gt_is_media_type(gt))
		return xe_mmio_read32(&gt->mmio, XE_REG(BSXE_PAT_INDEX(index)));
	return xe_gt_mcr_unicast_read_any(gt, XE_REG_MCR(BSXE_PAT_INDEX(index)));
}

/*
 * Shared part of both checks: the baseline, the index and the firmware value for this GT.
 * Returns 0 and sets index and fw, or a negative BSXE_E* value (already logged).
 */
static int bsxe_pat_context(struct xe_gt *gt, const char *what, unsigned int *index, u32 *fw)
{
	struct xe_device *xe = gt_to_xe(gt);
	struct bsxe_pat_baseline b;

	if (!bsxe_pat_baseline_get(&b)) {
		bsxe_log(-BSXE_ENODEV, "what=%s gt=%u published=0", what, gt->info.id);
		return -BSXE_ENODEV;
	}
	/* The register layout above is xe2's (xe_pat_init_early picks xe2_pat_ops for graphics 20 and 30). */
	if (GRAPHICS_VER(xe) != 20 && GRAPHICS_VER(xe) != 30) {
		bsxe_log(-BSXE_ENODEV, "what=%s gt=%u graphics_ver=%u", what, gt->info.id, GRAPHICS_VER(xe));
		return -BSXE_ENODEV;
	}
	if (xe->pat.n_entries <= 0 || b.index >= (unsigned int)xe->pat.n_entries) {
		bsxe_log(-BSXE_ERANGE, "what=%s gt=%u index=%u n_entries=%d", what, gt->info.id, b.index,
			 xe->pat.n_entries);
		return -BSXE_ERANGE;
	}
	*index = b.index;
	*fw = xe_gt_is_media_type(gt) ? b.fw_value_media : b.fw_value_gt;
	return 0;
}

/* Precheck and verify failures (A53): the stage-3 result reports kRcPatMismatch instead of kRcXeProbe. */
static atomic_t bsxe_pat_failed;

/*
 * Before xe_pat_init writes the table (A53): the register at the scanout's index must still hold what stage 2a
 * recorded, otherwise the baseline is stale. xe then programs its own table as Linux does; reprogram=1 when that
 * changes the scanout's entry (table != fw).
 */
int bsxe_pat_precheck(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);
	unsigned int index;
	u32 fw, table, hw;
	int err;

	err = bsxe_pat_context(gt, "pat-precheck", &index, &fw);
	if (err)
		return err;
	if (xe->pat.ops == NULL) {
		/* xe_pat_init writes nothing (VF); nothing to protect. */
		bsxe_log(0, "what=pat-precheck gt=%u program=0", gt->info.id);
		return 0;
	}
	table = xe->pat.table[index].value;
	hw = bsxe_pat_read(gt, index);
	err = bsxe_pat_decide(fw, hw, table, 0) ? 0 : -BSXE_EIO;
	if (err)
		atomic_inc(&bsxe_pat_failed);
	bsxe_log(err, "what=pat-precheck gt=%u index=%u fw=0x%x hw=0x%x table=0x%x reprogram=%d", gt->info.id, index,
		 fw, hw, table, table != fw);
	return err;
}

/* After xe_pat_init, on each GT (primary and media alike): the register reads back as xe's table value (A53). */
int bsxe_pat_verify(struct xe_gt *gt)
{
	struct xe_device *xe = gt_to_xe(gt);
	unsigned int index;
	u32 fw, want, hw;
	int err;

	err = bsxe_pat_context(gt, "pat-verify", &index, &fw);
	if (err)
		return err;
	if (xe->pat.ops == NULL)
		return 0;
	want = xe->pat.table[index].value;
	hw = bsxe_pat_read(gt, index);
	err = bsxe_pat_decide(fw, hw, want, 1) ? 0 : -BSXE_EIO;
	if (err)
		atomic_inc(&bsxe_pat_failed);
	bsxe_log(err, "what=pat-verify gt=%u index=%u fw=0x%x hw=0x%x want=0x%x", gt->info.id, index, fw, hw, want);
	return err;
}

/* Read by the stage bodies (glue/stages) when xe_pci_probe failed: a PAT check caused it. */
unsigned bsxe_pat_failures(void)
{
	return (unsigned)atomic_read(&bsxe_pat_failed);
}

/* ---- driver FLR (E-FLR-3; D17) ---------------------------------------------------------------------------- */

static atomic_t bsxe_flr_count;

/* Called from xe_driver_flr_fini; E-FLR-1 makes the FLR that follows a no-op. */
void bsxe_flr_suppressed(struct xe_device *xe, int needed)
{
	int count;

	(void)xe;
	if (!needed)
		return;
	count = atomic_inc_return(&bsxe_flr_count);
	bsxe_log(0, "what=flr-suppressed needed=1 flr-suppressed-count=%d", count);
}

/* Read by the registry publisher (glue/xnu/service, X6) for flr-suppressed-count. */
unsigned bsxe_flr_suppressed_count(void)
{
	return (unsigned)atomic_read(&bsxe_flr_count);
}

/* ---- power gating (E-PG-1; D13) --------------------------------------------------------------------------- */

int bsxe_powergate_enabled(void)
{
	int on = bsxe_tunable("xe.pg", BSXE_POWERGATE_DEFAULT || bsxe_gpu_power_level() >= 3) != 0;	/* #109 level 3 */

	bsxe_log(0, "what=powergate enabled=%d", on);
	return on;
}

/* ---- GPU power level (E-PC-1, E-PC-3, E-PC-4) ----------------------------------------------------------- */

/* Per GT: 0 = no fallback, else the errno of the failed start, or 1 when SLPC never reached RUNNING (ret 0). */
static atomic_t bsxe_pc_fallback[BSXE_GPU_POWER_GTS];

int bsxe_gpu_power_slpc(void)
{
	int level = bsxe_gpu_power_level();

	bsxe_log(0, "what=gpu-power-slpc level=%d slpc=%d", level, level >= 1);
	return level >= 1;
}

int bsxe_gpu_power_rc6(void)
{
	int level = bsxe_gpu_power_level();

	bsxe_log(0, "what=gpu-power-rc6 level=%d guc-rc=%d", level, level >= 2);
	return level >= 2;
}

void bsxe_guc_pc_start_failed(unsigned int gt, int err)
{
	if (gt < BSXE_GPU_POWER_GTS)
		atomic_set(&bsxe_pc_fallback[gt], err ? err : 1);
	bsxe_log(err, "what=guc-pc-fallback gt=%u err=%d", gt, err);
}

int bsxe_guc_pc_fallback(unsigned int gt)
{
	return gt < BSXE_GPU_POWER_GTS ? atomic_read(&bsxe_pc_fallback[gt]) : 0;
}

/* One GT's forcewake state for the standby snapshot: which domains xe holds awake and how many references keep
 * them so. Linux's force_wake_domains_show (xe_gt_idle.c) reads the same counts under the same lock and prints
 * them per domain together with each domain's control register; the register is left out here because
 * awake_domains is xe's record of what it wrote there, and the snapshot's hardware reads are budgeted. */
static void bsxe_standby_forcewake(struct xe_gt *gt, u16 *awake, u16 *refs)
{
	struct xe_force_wake *fw = gt_to_fw(gt);
	unsigned long flags;
	unsigned int i, sum = 0;

	spin_lock_irqsave(&fw->lock, flags);
	for (i = 0; i < XE_FW_DOMAIN_ID_COUNT; i++)
		sum += fw->domains[i].ref;
	*awake = (u16)fw->awake_domains;
	spin_unlock_irqrestore(&fw->lock, flags);
	*refs = (u16)min_t(unsigned int, sum, 0xffff);
}

/* One GT's idle readings for the standby snapshot; the caller is bsxe_standby_snapshot. The order matters because
 * the last step wakes the GT:
 *   1. The residency counter and the C state. Both are mirror registers that Linux's gtidle sysfs reads without
 *      forcewake (idle_residency_ms and idle_status, xe_gt_idle.c), so they show the GT as the interval left it. A
 *      media GT counts its idle state in MTL_MEDIA_MC6; GT_GFX_RC6 read through it is the primary GT's counter
 *      again, and Linux picks the register the same way (xe_gt_idle_init).
 *   2. xe's forcewake record, before step 3 adds a reference of its own to it.
 *   3. RC_CONTROL and RC_STATE under the GT forcewake domain, as xe_gt_idle_pg_print reads POWERGATE_ENABLE in the
 *      same register block. A domain that does not acknowledge leaves the two without a reading: Linux returns
 *      -ETIMEDOUT there, and the snapshot carries on because none of its other readings depends on the domain.
 * Four hardware reads at most (BSXE_STANDBY_GT_READS), counted in read_ops. */
static void bsxe_standby_gt(struct xe_gt *gt, unsigned int id, struct bsxe_standby_snapshot *out)
{
	struct xe_guc_pc *pc = &gt->uc.guc.pc;
	unsigned int fw_ref;

	out->rc6_residency[id] = xe_gt_is_media_type(gt) ? xe_guc_pc_mc6_residency(pc) : xe_guc_pc_rc6_residency(pc);
	out->rc6_valid_mask |= BIT(id);
	switch (xe_guc_pc_c_status(pc)) {
	case GT_IDLE_C0:
		out->gt_c_state[id] = BSXE_STANDBY_GT_C0;
		break;
	case GT_IDLE_C6:
		out->gt_c_state[id] = BSXE_STANDBY_GT_C6;
		break;
	default:
		out->gt_c_state[id] = BSXE_STANDBY_GT_C_OTHER;
		break;
	}
	out->gt_c_valid_mask |= BIT(id);
	out->read_ops += 2;

	bsxe_standby_forcewake(gt, &out->fw_awake[id], &out->fw_refs[id]);

	fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FW_GT);
	if (xe_force_wake_ref_has_domain(fw_ref, XE_FW_GT)) {
		out->rc_control[id] = xe_mmio_read32(&gt->mmio, RC_CONTROL);
		out->rc_state[id] = xe_mmio_read32(&gt->mmio, RC_STATE);
		out->rc_reg_valid_mask |= BIT(id);
		out->read_ops += 2;
	}
	xe_force_wake_put(gt_to_fw(gt), fw_ref);
}

/* BigSurfPowerStandbyABI.h: one standby snapshot, for the service's standby platform function (thread context, may
 * sleep). The service has checked under its command gate that no system suspend or unload is in progress, so the
 * device is in D0 with its GTs up; nothing here repeats that check. The hardware reads are counted in read_ops
 * against BSXE_STANDBY_READ_BUDGET: the display half's (bsxe_display_standby_snapshot) and bsxe_standby_gt's per
 * GT. Each snapshot wakes every GT once for its RC_CONTROL read (bsxe_standby_gt step 3), which restarts that GT's
 * RC6 idle time; the standby samples only at the two ends of an interval. The service adds gt_hold and gt_standby
 * and the bit that covers them. */
int bsxe_standby_snapshot(struct bsxe_standby_snapshot *out)
{
	struct xe_device *xe = bsxe_xe_device();
	struct xe_gt *gt;
	u8 id;
	int ret;

	if (!out || !xe)
		return -ENODEV;
	memset(out, 0, sizeof(*out));
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	ret = bsxe_display_standby_snapshot(out);
#else
	ret = -ENODEV;	/* a build without the display code has no display to sample or turn off */
#endif
	out->rc6_policy = bsxe_gpu_power_level() >= 2;
	out->valid |= BSXE_STANDBY_RC6_POLICY;
	for_each_gt(gt, xe, id) {
		if (id >= BSXE_STANDBY_MAX_GTS)
			return -E2BIG;
		bsxe_standby_gt(gt, id, out);
		out->gt_count = max_t(u32, out->gt_count, id + 1);
	}
	if (out->rc6_valid_mask)
		out->valid |= BSXE_STANDBY_RC6_RESIDENCY | BSXE_STANDBY_FORCEWAKE | BSXE_STANDBY_RC_STATE;
	out->gpu_power_level = (u32)bsxe_gpu_power_level();
	out->exec_calls = bsxe_ep_calls();
	/* The per-process rows are written by bsxe_ep_end, which runs only with bigsurf-gpu-stats; without it they
	 * would read as an interval in which nobody submitted. */
	if (bsxe_gpu_stats) {
		struct bsxe_ep_client clients[BSXE_EP_CLIENTS];
		unsigned long long last_ns;
		unsigned int i;

		_Static_assert(BSXE_EP_CLIENTS == BSXE_STANDBY_EXEC_CLIENTS && BSXE_EP_COMM == sizeof(out->exec_clients[0].comm),
			       "the standby ABI carries bsxe_ep_clients_copy's rows");
		bsxe_ep_clients_copy(clients, &out->exec_other, &last_ns);
		for (i = 0; i < BSXE_EP_CLIENTS; i++) {
			out->exec_clients[i].pid = clients[i].pid;
			out->exec_clients[i].calls = clients[i].calls;
			memcpy(out->exec_clients[i].comm, clients[i].comm, BSXE_EP_COMM);
		}
		out->exec_last_ns = last_ns;
		out->valid |= BSXE_STANDBY_EXEC_CLIENTS_VALID;
	}
	if (!bsxe_standby_read_budget_ok(out))
		return -E2BIG;
	return ret;
}

/* BigSurfPowerStandbyABI.h BSXE_STANDBY_DISPLAY_OFF and _ON, for the service's standby platform function (thread
 * context; blocks for the commits). This is the display half of Linux's runtime suspend and the only half run:
 *
 *  - Off is the atomic DPMS off of every lit head (bsxe_kms_standby_enter), the state in which Linux's runtime
 *    suspend finds the display, since a lit CRTC holds a display power reference and with it a runtime-PM reference.
 *  - bsxe_display_standby_idle then leaves the display engine in the dynamic DC state Linux's power wells select
 *    (DC6 with the DMC firmware loaded). The vendored xe_display_pm_runtime_suspend adds only intel_hpd_poll_enable,
 *    for the interrupts xe_pm_runtime_suspend disables next; here xe_irq_suspend does not run, so hotplug interrupts
 *    keep arriving and polling is not enabled. Linux 7.3's intel_display_power_runtime_suspend (display core
 *    uninitialised, DC9) is not run either: it needs every later display power request to resume the device first,
 *    which Linux's runtime PM does and the shim does not implement, while the framebuffer and the hotplug pass keep
 *    making such requests during the standby.
 *  - On is the DPMS on of the heads still held (bsxe_kms_standby_exit); its commit trains the link. Nothing of
 *    xe_display_pm_runtime_resume is owed, because intel_hpd_init and intel_hpd_poll_disable undo steps not taken.
 *
 * The GTs, the interrupts and the user-space interface are not suspended. -ENODEV without the display code. */
int bsxe_standby_display_off(uint32_t *changed, uint32_t *held, int32_t *recovery_rc)
{
	int ret = -ENODEV;

	*changed = *held = 0;
	*recovery_rc = 0;
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	{
		struct bsxe_kms_standby_call call;

		ret = bsxe_kms_standby_enter(&call);
		*changed = call.changed;
		*held = call.held;
		*recovery_rc = call.recovery_rc;
		if (!ret)
			bsxe_display_standby_idle();
	}
#endif
	return ret;
}

/* BigSurfPowerStandbyABI.h heads_asleep, for the service's standby platform function after BSXE_STANDBY_DISPLAY_OFF
 * and for BSXE_STANDBY_DISPLAY_SLEPT (thread context; blocks for the head mutexes, makes no commit): the heads
 * macOS display sleep keeps dark through their framebuffers, 0 when a head is lit or the display code is absent.
 *
 * With such heads the display engine is brought to the same idle state as after the standby's own off
 * (bsxe_display_standby_idle): the framebuffer's power op is one DPMS-off commit and leaves the power wells'
 * delayed release pending, as Linux's does until its autosuspend delay runs out. */
uint32_t bsxe_standby_display_asleep(void)
{
	uint32_t asleep = 0;

#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	asleep = bsxe_kms_standby_asleep();
	if (asleep)
		bsxe_display_standby_idle();
#endif
	return asleep;
}

/* BSXE_STANDBY_WATCH: the function told of macOS display sleep and wake (bsxe_kms_sleep_watch), NULL for none.
 * Callable before stage 1 (takes no shim lock); -ENODEV without the display code. */
int bsxe_standby_display_watch(void (*fn)(uint32_t asleep))
{
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	bsxe_kms_sleep_watch(fn);
	return 0;
#else
	return -ENODEV;
#endif
}

int bsxe_standby_display_on(uint32_t *changed, uint32_t *held)
{
	int ret = -ENODEV;

	*changed = *held = 0;
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	{
		struct bsxe_kms_standby_call call;

		ret = bsxe_kms_standby_exit(&call);
		*changed = call.changed;
		*held = call.held;
	}
#endif
	return ret;
}
