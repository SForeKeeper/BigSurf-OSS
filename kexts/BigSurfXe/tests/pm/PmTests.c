// SPDX-License-Identifier: MIT
/*
 * #683 H2.2 / #684 H2.3: bsxe_sx_suspend/bsxe_sx_resume (glue/stages/bsxe_stage_pm.c) around the fork-edited
 * xe_pm_suspend/xe_pm_resume and xe_bo_evict.c of 6.14, with the bridge's framebuffer GGTT rewrite
 * (glue/display/bsxe_kms_pm.c), on the doubles of pm_double.h. tools/tests/test_xe_pm.py replaces the ACTUAL_* lines.
 *
 * Cases: the S4 suspend/resume call orders, with GT C6 off on every GT under XE_FW_GT before
 * the tile workarounds (E-PM-2, #748); after a simulated GGTT wipe the pinned kernel BOs
 * and the bridge's framebuffer nodes have their PTEs again before Linux's display recommit, and the TT BOs (native,
 * userptr, imports) went through the flat-CCS eviction; xe_pcode_ready and GuC-load failures end wedged with the bridge
 * resumed; failed suspends undo themselves and the next one runs; a framebuffer that cannot be validated loses its node.
 * Budgets: the suspend writes no PTE, the resume one per page of the BOs that need it, each xe step once per GT.
 */
#include "pm_double.h"

#include "bsxe_display.h"
#include "bsxe_kms_internal.h"
#include "bsxe_stage_xe.h"

static struct xe_device dbl_xe;
static bool dbl_have_xe = true;
static int dbl_pcode_error, dbl_evict_error, dbl_pc_start_error;
static bool dbl_display_s2idle, dbl_display_late_s2idle;
static uint64_t dbl_flips;
static int dbl_boost_on, dbl_hold_on, dbl_ptes, dbl_ggtt_ok_at_commit = -1;
static struct xe_bo dbl_bos[8];
static unsigned dbl_nbos;
static struct drm_framebuffer dbl_fbs[4];

struct xe_vm;

/* ---- TTM and BO doubles -------------------------------------------------------------------------------------------- */
static struct ttm_resource_manager *ttm_manager_type(struct ttm_device *bdev, int type)
{
	return type <= XE_PL_TT ? &bdev->man[type] : NULL;	/* no VRAM on the integrated part */
}
static u64 ttm_resource_manager_usage(struct ttm_resource_manager *man) { (void)man; return 0; }
/* TTM moves every unpinned TT BO to system; an import's move drops its dma-buf mapping (xe_bo_move_dmabuf). */
static int ttm_resource_manager_evict_all(struct ttm_device *bdev, struct ttm_resource_manager *man)
{
	(void)bdev;
	assert(man->type == XE_PL_TT);
	if (dbl_evict_error)
		return dbl_evict_error;
	for (unsigned i = 0; i < dbl_nbos; i++) {
		struct xe_bo *bo = &dbl_bos[i];

		if (bo->ttm.mem_type != XE_PL_TT || !list_empty(&bo->pinned_link))
			continue;
		bo->ttm.mem_type = XE_PL_SYSTEM;
		bo->sg_mapped = false;
	}
	dbl_note("evict-tt");
	return 0;
}
static void xe_bo_get(struct xe_bo *bo) { bo->refs++; }
static void xe_bo_put(struct xe_bo *bo) { assert(bo->refs > 0); bo->refs--; }
static int xe_bo_lock(struct xe_bo *bo, bool intr) { (void)intr; assert(!bo->ttm.resv.held); bo->ttm.resv.held = 1; return 0; }
static void xe_bo_unlock(struct xe_bo *bo) { assert(bo->ttm.resv.held); bo->ttm.resv.held = 0; }
static int xe_bo_evict_pinned(struct xe_bo *bo) { assert(bo->ttm.resv.held); bo->pinned_evicted = true; return 0; }
static int xe_bo_restore_pinned(struct xe_bo *bo) { assert(bo->ttm.resv.held); bo->pinned_evicted = false; return 0; }
static void xe_tile_migrate_wait(struct xe_tile *tile) { (void)tile; }
static void xe_bo_runtime_pm_release_mmap_offset(struct xe_bo *bo) { (void)bo; }
static int xe_bo_validate(struct xe_bo *bo, struct xe_vm *vm, bool allow_res_evict)
{
	(void)vm; (void)allow_res_evict;
	assert(bo->ttm.resv.held);
	if (bo->validate_error) {
		int e = bo->validate_error;

		bo->validate_error = 0;
		return e;
	}
	bo->ttm.mem_type = XE_PL_TT;
	if (bo->ttm.type == ttm_bo_type_sg)
		bo->sg_mapped = true;	/* dma_buf_map_attachment: the same runs (bsxe_kms_buf_map) */
	return 0;
}
/* xe_ggtt.c's PTE writer: an import's pages come from its sg table, which must be mapped. */
static void xe_ggtt_map_bo(struct xe_ggtt *ggtt, struct xe_bo *bo)
{
	assert(ggtt->lock.held && bo->ggtt_node[0]);
	if (bo->ttm.type == ttm_bo_type_sg)
		assert(bo->sg_mapped && bo->ttm.mem_type == XE_PL_TT);
	for (unsigned i = 0; i < DBL_PAGES; i++) {
		ggtt->gsm[bo->ggtt_node[0]->start / 4096 + i] = bo->pages[i] | 1;
		dbl_ptes++;
	}
}
static void xe_ggtt_remove_bo(struct xe_ggtt *ggtt, struct xe_bo *bo)
{
	mutex_lock(&ggtt->lock);
	for (unsigned i = 0; i < DBL_PAGES; i++)
		ggtt->gsm[bo->ggtt_node[0]->start / 4096 + i] = 0;	/* scratch */
	mutex_unlock(&ggtt->lock);
	bo->ggtt_node[0] = NULL;
	dbl_note("ggtt-remove:%s", bo->name);
}

/* ---- xe and display doubles ------------------------------------------------------------------------------------------ */
static int xe_device_sysfs_init(struct xe_device *xe) { (void)xe; return 0; }
static void xe_gt_suspend_prepare(struct xe_gt *gt) { dbl_note("gt-prepare:%u", gt->id); }
static int xe_gt_suspend(struct xe_gt *gt)
{
	dbl_note("gt-suspend:%u", gt->id);
	gt->uc.guc.submission_state.enabled = false;	/* xe_gt_sanitize precedes the fallible steps */
	if (gt->fw.fail)
		return -ETIMEDOUT;
	gt->uc.guc.submission_state.stopped = true;
	if (gt->suspend_error)
		return gt->suspend_error;
	return 0;
}
static int xe_gt_resume(struct xe_gt *gt)
{
	dbl_note("gt-resume:%u", gt->id);
	assert(gt->uc.guc.submission_state.stopped);
	if (gt->resume_error)
		return gt->resume_error;	/* GuC load failed: submission stays disabled */
	gt->uc.guc.submission_state.enabled = true;	/* xe_guc_post_load_init */
	gt->uc.guc.submission_state.stopped = false;
	return 0;
}
#define IS_SRIOV_VF(xe) false
static int xe_guc_read_stopped(struct xe_guc *guc) { return guc->submission_state.stopped; }
static int xe_guc_pc_start(int *pc)
{
	dbl_note("guc-pc-start:%d", *pc);
	return dbl_pc_start_error;
}
/* 6.14 forcewake: the ref mask of the domains that acked, 0 when none did (xe_force_wake.c) */
static struct xe_force_wake *gt_to_fw(struct xe_gt *gt) { return &gt->fw; }
static unsigned int xe_force_wake_get(struct xe_force_wake *fw, unsigned int domains)
{
	if (fw->fail)
		return 0;
	fw->held++;
	return domains;
}
static void xe_force_wake_put(struct xe_force_wake *fw, unsigned int fw_ref)
{
	if (!fw_ref)
		return;
	assert(fw->held > 0);
	fw->held--;
}
/* 6.14 xe_gt_idle_disable_c6 asserts XE_FW_GT held (xe_gt_idle.c:372-382) */
static void xe_gt_idle_disable_c6(struct xe_gt *gt) { assert(gt->fw.held > 0); dbl_note("c6-off:%u", gt->id); }
static void xe_irq_suspend(struct xe_device *xe) { (void)xe; dbl_note("irq-suspend"); }
static void xe_irq_resume(struct xe_device *xe) { (void)xe; dbl_note("irq-resume"); }
static int xe_pcode_ready(struct xe_device *xe, bool locked) { (void)xe; (void)locked; dbl_note("pcode"); return dbl_pcode_error; }
static void xe_wa_apply_tile_workarounds(struct xe_tile *tile) { (void)tile; dbl_note("wa-tile"); }
static void xe_device_declare_wedged(struct xe_device *xe) { xe->wedged = 1; dbl_note("wedged"); }

#define bsxe_display_set_sleep_target display_target_write
// ACTUAL_ACPI_TARGET
#undef bsxe_display_set_sleep_target
// ACTUAL_TO_IDLE

static bool dbl_ggtt_restored(void);
static void xe_display_pm_suspend(struct xe_device *xe)
{
	(void)xe;
	dbl_display_s2idle = suspend_to_idle();
	dbl_note("display-suspend:s%u", acpi_target_system_state());
}
static void xe_display_pm_suspend_late(struct xe_device *xe)
{
	(void)xe;
	dbl_display_late_s2idle = suspend_to_idle();
	dbl_note("display-suspend-late:s%u", acpi_target_system_state());
}
static void xe_display_pm_resume_early(struct xe_device *xe) { (void)xe; dbl_note("display-resume-early"); }
/* intel_display_driver_resume's recommit pins and scans the framebuffers: the entries must be right by now */
static void xe_display_pm_resume(struct xe_device *xe)
{
	(void)xe;
	dbl_ggtt_ok_at_commit = dbl_ggtt_restored();
	dbl_note("display-resume");
}
static void xe_display_pm_runtime_suspend(struct xe_device *xe) { (void)xe; }
static void xe_display_pm_runtime_suspend_late(struct xe_device *xe) { (void)xe; }
static void xe_display_pm_runtime_resume(struct xe_device *xe) { (void)xe; }

/* ---- glue doubles ---------------------------------------------------------------------------------------------------- */
struct xe_device *bsxe_xe_device(void) { return dbl_have_xe ? &dbl_xe : NULL; }
int bsxe_boost_running(void) { return dbl_boost_on; }
void bsxe_boost_stop(void) { if (dbl_boost_on) dbl_note("boost-stop"); dbl_boost_on = 0; }
void bsxe_boost_start(struct xe_device *xe) { (void)xe; dbl_boost_on = 1; dbl_note("boost-start"); }
int bsxe_sx_holding(void) { return dbl_hold_on; }
int bsxe_sx_hold(int on)
{
	if (dbl_hold_on != on)
		dbl_note("hold:%d", on);
	dbl_hold_on = on;
	return 0;
}
int bsxe_kms_pm_suspend(void) { dbl_note("kms-suspend"); return 0; }
void bsxe_kms_pm_resume(void) { dbl_note("kms-resume"); }
void bsxe_display_sampler_pause(int on) { dbl_note("sampler:%d", on); }
void bsxe_display_set_sleep_target(uint32_t state)
{
	display_target_write(state);
	dbl_note("target:%u", state);
}
uint32_t bsxe_kms_flip_samples(struct bsxe_kms_flip_sample *out, uint32_t cap, uint64_t *recorded)
{
	assert(!out && !cap);
	*recorded = dbl_flips;
	return 0;
}
struct drm_device *bsxe_kms_drm(void) { return dbl_xe.info.probe_display ? &dbl_xe.drm : NULL; }
static uint32_t dbl_noted_fbs;
static int32_t dbl_noted_ret;
static uint32_t dbl_noted_dropped;
void bsxe_kms_pm_ggtt_note(uint32_t fbs, uint32_t dropped, int32_t ret)
{
	dbl_noted_fbs = fbs;
	dbl_noted_dropped = dropped;
	dbl_noted_ret = ret;
}

/* xe_bo_evict.h */
int xe_bo_evict_all(struct xe_device *xe);
int xe_bo_restore_kernel(struct xe_device *xe);
int xe_bo_restore_user(struct xe_device *xe);
int xe_pm_set_vram_threshold(struct xe_device *xe, u32 threshold);

/* ---- the code under test ------------------------------------------------------------------------------------------ */
// ACTUAL_XE_PM
// ACTUAL_BO_EVICT
// ACTUAL_STAGE_PM
// ACTUAL_KMS_PM

/* ---- fixture --------------------------------------------------------------------------------------------------------- */
static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __func__, __LINE__, #c); failures++; } } while (0)
#define CHECK_LOG(want) do { if (strcmp(dbl_log, (want))) { \
	printf("FAIL %s:%d: log\n  got  %s\n  want %s\n", __func__, __LINE__, dbl_log, (want)); failures++; } } while (0)

enum { BO_GUC, BO_LRC, BO_NATIVE, BO_USERPTR, BO_FB1, BO_FB2, BO_ADOPTED };

static struct xe_bo *add_bo(const char *name, enum ttm_bo_type type, int mem, bool pinned, bool ggtt, u64 node)
{
	struct xe_bo *bo = &dbl_bos[dbl_nbos++];

	memset(bo, 0, sizeof(*bo));
	bo->name = name;
	bo->ttm.type = type;
	bo->ttm.mem_type = mem;
	bo->size = DBL_PAGES * 4096;
	bo->tile = &dbl_xe.tiles[0];
	bo->sg_mapped = type == ttm_bo_type_sg;
	INIT_LIST_HEAD(&bo->pinned_link);
	for (unsigned i = 0; i < DBL_PAGES; i++)
		bo->pages[i] = 0x100000000ull * (dbl_nbos) + 4096ull * i;
	if (pinned) {
		bo->vmap.vaddr = bo;
		list_add_tail(&bo->pinned_link, &dbl_xe.pinned.kernel_bo_present);
	}
	if (ggtt) {
		bo->flags |= XE_BO_FLAG_GGTT;
		bo->node.start = node;
		bo->ggtt_node[0] = &bo->node;
		mutex_lock(&dbl_xe.ggtt.lock);
		xe_ggtt_map_bo(&dbl_xe.ggtt, bo);
		mutex_unlock(&dbl_xe.ggtt.lock);
	}
	return bo;
}

static void add_fb(struct xe_bo *bo)
{
	struct drm_framebuffer *fb = &dbl_fbs[bo - dbl_bos - BO_FB1];

	fb->obj[0] = &bo->gem;
	list_add_tail(&fb->head, &dbl_xe.drm.mode_config.fb_list);
}

/* LNL: one tile, the primary and media GTs, flat CCS; the GuC up; display probed with the bridge's two framebuffers
 * (each with its own GGTT node) and the adopted firmware framebuffer (an import without one); a pinned GuC BO and LRC
 * in the GGTT; a native and a userptr BO in TT. The forcewake hold and the waitboost on, as after stage 4 / uAPI. */
static void setup(void)
{
	memset(&dbl_xe, 0, sizeof(dbl_xe));
	memset(dbl_log, 0, sizeof(dbl_log));
	dbl_ops = 0;
	dbl_nbos = 0;
	dbl_pcode_error = dbl_evict_error = dbl_pc_start_error = 0;
	dbl_display_s2idle = dbl_display_late_s2idle = false;
	dbl_flips = 0;
	bsxe_sleep_target = ACPI_STATE_S0;
	pm_suspend_target_state = PM_SUSPEND_ON;
	dbl_have_xe = true;
	dbl_ggtt_ok_at_commit = -1;
	memset(&bsxe_sx_pm_state, 0, sizeof(bsxe_sx_pm_state));
	dbl_xe.info.platform = XE_LUNARLAKE;
	dbl_xe.info.has_flat_ccs = true;
	dbl_xe.info.probe_display = true;
	dbl_xe.info.tile_count = 1;
	dbl_xe.info.gt_count = 2;
	dbl_xe.tiles[0].xe = &dbl_xe;
	dbl_xe.tiles[0].mem.ggtt = &dbl_xe.ggtt;
	dbl_xe.ggtt.tile = &dbl_xe.tiles[0];
	for (u8 i = 0; i < 2; i++) {
		dbl_xe.gts[i].id = i;
		dbl_xe.gts[i].uc.guc.pc = i;
		dbl_xe.gts[i].uc.guc.submission_state.enabled = true;
	}
	dbl_xe.ttm.man[XE_PL_TT].type = XE_PL_TT;
	INIT_LIST_HEAD(&dbl_xe.pinned.kernel_bo_present);
	INIT_LIST_HEAD(&dbl_xe.pinned.evicted);
	INIT_LIST_HEAD(&dbl_xe.pinned.external_vram);
	INIT_LIST_HEAD(&dbl_xe.drm.mode_config.fb_list);
	add_bo("guc", ttm_bo_type_kernel, XE_PL_TT, true, true, 0x0000);
	add_bo("lrc", ttm_bo_type_kernel, XE_PL_TT, true, true, 0x8000);
	add_bo("native", ttm_bo_type_device, XE_PL_TT, false, false, 0);
	add_bo("userptr", ttm_bo_type_device, XE_PL_TT, false, false, 0);
	add_fb(add_bo("fb1", ttm_bo_type_sg, XE_PL_TT, false, true, 0x40000));
	add_fb(add_bo("fb2", ttm_bo_type_sg, XE_PL_TT, false, true, 0x80000));
	add_fb(add_bo("adopted", ttm_bo_type_sg, XE_PL_TT, false, false, 0));
	dbl_hold_on = dbl_boost_on = 1;
	dbl_ptes = 0;
}

/* Every BO with a GGTT node has its pages in the GSM. */
static bool dbl_ggtt_restored(void)
{
	for (unsigned b = 0; b < dbl_nbos; b++) {
		struct xe_bo *bo = &dbl_bos[b];

		if (!bo->ggtt_node[0])
			continue;
		for (unsigned i = 0; i < DBL_PAGES; i++)
			if (dbl_xe.ggtt.gsm[bo->ggtt_node[0]->start / 4096 + i] != (bo->pages[i] | 1))
				return false;
	}
	return true;
}

static void wipe_ggtt(void) { memset(dbl_xe.ggtt.gsm, 0xa5, sizeof(dbl_xe.ggtt.gsm)); }

static void clear_log(void)
{
	dbl_log[0] = 0;
	dbl_ops = 0;
	dbl_ptes = 0;
}

static const char *const suspend_log =
	"boost-stop,hold:0,sampler:1,kms-suspend,target:4,gt-prepare:0,gt-prepare:1,display-suspend:s4,evict-tt,"
	"gt-suspend:0,gt-suspend:1,irq-suspend,display-suspend-late:s4";
static const char *const resume_log =
	"c6-off:0,c6-off:1,wa-tile,pcode,display-resume-early,irq-resume,gt-resume:0,gt-resume:1,"
	"display-resume,target:0,kms-resume,sampler:0,hold:1,boost-start";

static void test_orders_and_ggtt(void)
{
	struct bsxe_sx_pm pm;

	setup();
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);
	CHECK_LOG(suspend_log);
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON && !dbl_display_s2idle && !dbl_display_late_s2idle);
	CHECK(pm.xe_rc == 0 && pm.held == 1 && pm.boosted == 1);
	CHECK(dbl_ptes == 0);						/* budget: the suspend writes no entry */
	CHECK(dbl_bos[BO_GUC].pinned_evicted && dbl_bos[BO_LRC].pinned_evicted);
	for (int b = BO_NATIVE; b <= BO_ADOPTED; b++)	/* the flat-CCS eviction of every TT BO */
		CHECK(dbl_bos[b].ttm.mem_type == XE_PL_SYSTEM);
	CHECK(!dbl_bos[BO_FB1].sg_mapped && !dbl_bos[BO_FB2].sg_mapped);
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == -EBUSY);

	wipe_ggtt();							/* the firmware's GGTT */
	clear_log();
	CHECK(bsxe_sx_resume(&pm) == 0);
	CHECK_LOG(resume_log);
	CHECK(dbl_ggtt_ok_at_commit == 1);				/* every node right before the recommit */
	CHECK(dbl_xe.gts[0].fw.held == 0 && dbl_xe.gts[1].fw.held == 0);	/* E-PM-2 put what it took */
	CHECK(pm.fbs == 2 && pm.fb_rc == 0 && pm.guc_rc == 0 && pm.guc_gts == 0x3 && !pm.wedged);
	CHECK(dbl_noted_fbs == 2 && dbl_noted_dropped == 0 && dbl_noted_ret == 0);
	CHECK(dbl_ptes == 4 * DBL_PAGES);				/* budget: GuC, LRC, fb1, fb2: one write per page */
	CHECK(dbl_bos[BO_FB1].ttm.mem_type == XE_PL_TT && dbl_bos[BO_FB1].sg_mapped);
	CHECK(dbl_bos[BO_NATIVE].ttm.mem_type == XE_PL_SYSTEM);	/* user BOs come back on their next use */
	CHECK(!dbl_bos[BO_GUC].pinned_evicted && dbl_hold_on && dbl_boost_on && acpi_target_system_state() == 0 && !dbl_xe.wedged);
	CHECK(bsxe_sx_resume(&pm) == -EINVAL);

	/* the next sleep runs it all again */
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);
	CHECK_LOG(suspend_log);
	wipe_ggtt();
	CHECK(bsxe_sx_resume(&pm) == 0 && dbl_ggtt_ok_at_commit == 1);

	/* without the hold and the waitboost (power level 2+, boost off) neither comes back */
	setup();
	dbl_hold_on = dbl_boost_on = 0;
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0 && pm.held == 0 && pm.boosted == 0);
	CHECK(bsxe_sx_resume(&pm) == 0 && !dbl_hold_on && !dbl_boost_on);
	CHECK(!strstr(dbl_log, "hold") && !strstr(dbl_log, "boost"));

	dbl_have_xe = false;
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == -ENODEV && bsxe_sx_resume(&pm) == -ENODEV);
}

static void test_resume_failures(void)
{
	struct bsxe_sx_pm pm;

	/* xe_pcode_ready times out: nothing else runs, wedged, the bridge resumed, no hold or boost */
	setup();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);
	dbl_pcode_error = -ETIMEDOUT;
	clear_log();
	CHECK(bsxe_sx_resume(&pm) == -ETIMEDOUT);
	CHECK_LOG("c6-off:0,c6-off:1,wa-tile,pcode,target:0,wedged,kms-resume,sampler:0");
	CHECK(pm.wedged && pm.xe_rc == -ETIMEDOUT && dbl_xe.wedged && !dbl_hold_on && !dbl_boost_on);
	CHECK(bsxe_sx_resume(&pm) == -EINVAL);				/* resumed, if wedged */
	dbl_pcode_error = 0;
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);				/* the next sleep suspends again */

	/* the media GT's GuC does not load: xe_pm_resume returns 0 (6.14 drops xe_gt_resume's result); the check
	 * after it wedges */
	setup();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);
	dbl_xe.gts[1].resume_error = -EIO;
	clear_log();
	CHECK(bsxe_sx_resume(&pm) == -EIO);
	CHECK_LOG("c6-off:0,c6-off:1,wa-tile,pcode,display-resume-early,irq-resume,gt-resume:0,"
		  "gt-resume:1,display-resume,target:0,wedged,kms-resume,sampler:0");
	CHECK(pm.xe_rc == 0 && pm.guc_rc == -EIO && pm.guc_gts == 0x1 && pm.wedged && !dbl_hold_on && !dbl_boost_on);

	/* the media GT's forcewake does not ack: E-PM-2 writes nothing to it (Linux v7.3's xe_gt_idle_disable_c6 returns
	 * -ETIMEDOUT, which xe_pm_resume ignores) and the resume goes on */
	setup();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);
	dbl_xe.gts[1].fw.fail = 1;
	clear_log();
	CHECK(bsxe_sx_resume(&pm) == 0);
	CHECK(strncmp(dbl_log, "c6-off:0,wa-tile,pcode,", 23) == 0);
	CHECK(!pm.wedged && dbl_xe.gts[0].fw.held == 0 && dbl_xe.gts[1].fw.held == 0);

	/* a framebuffer that cannot be validated loses its node; the others and the device resume */
	setup();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);
	wipe_ggtt();
	dbl_bos[BO_FB2].validate_error = -ENOMEM;
	clear_log();
	CHECK(bsxe_sx_resume(&pm) == 0);
	CHECK(pm.fbs == 1 && pm.fb_rc == -ENOMEM && !pm.wedged && dbl_noted_ret == -ENOMEM && dbl_noted_dropped == 1);
	CHECK(dbl_bos[BO_FB2].ggtt_node[0] == NULL && strstr(dbl_log, "ggtt-remove:fb2"));
	CHECK(dbl_ggtt_ok_at_commit == 1);
	for (unsigned i = 0; i < DBL_PAGES; i++)
		CHECK(dbl_xe.ggtt.gsm[0x80000 / 4096 + i] == 0);	/* scratch, not the firmware's entries */
}

static void test_suspend_failures(void)
{
	struct bsxe_sx_pm pm;

	/* the eviction runs out of memory: E-PM-1 resumes the display, the glue undoes its steps in reverse */
	setup();
	dbl_evict_error = -ENOMEM;
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == -ENOMEM);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:4,gt-prepare:0,gt-prepare:1,display-suspend:s4,display-resume,"
		  "guc-pc-start:0,guc-pc-start:1,target:0,kms-resume,sampler:0,hold:1,boost-start");
	CHECK(pm.xe_rc == -ENOMEM && dbl_hold_on && dbl_boost_on && acpi_target_system_state() == 0);
	CHECK(bsxe_sx_resume(&pm) == -EINVAL);				/* nothing to resume */
	dbl_evict_error = 0;
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0);				/* retried: the whole sequence */
	CHECK_LOG(suspend_log);

	/* The media GT fails after GT0 stopped and its own sanitize disabled submission. Linux resumes display on the
	 * error, but XNU has no task freezer: restore both GTs before the caller may reopen the uAPI gate. */
	setup();
	dbl_xe.gts[1].suspend_error = -ETIMEDOUT;
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == -ETIMEDOUT);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:4,gt-prepare:0,gt-prepare:1,display-suspend:s4,evict-tt,"
		  "gt-suspend:0,gt-suspend:1,display-resume,gt-resume:0,gt-resume:1,target:0,kms-resume,sampler:0,"
		  "hold:1,boost-start");
	CHECK(!pm.unwind_rc && !pm.wedged && dbl_xe.gts[0].uc.guc.submission_state.enabled);
	CHECK(dbl_xe.gts[1].uc.guc.submission_state.enabled && dbl_hold_on && dbl_boost_on);
	CHECK(acpi_target_system_state() == 0);
	dbl_xe.gts[1].suspend_error = 0;
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == 0); /* safe retry runs the complete sequence */

	/* If a stopped GT cannot restart, mark xe terminally wedged and report an unsafe unwind. PmCore keeps the gate
	 * closed until the service freezes it and releases ownership; no hold or waitboost is put back on dead firmware. */
	setup();
	dbl_xe.gts[0].suspend_error = -ETIMEDOUT;
	dbl_xe.gts[0].resume_error = -EIO;
	clear_log();
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == -ETIMEDOUT);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:4,gt-prepare:0,gt-prepare:1,display-suspend:s4,evict-tt,"
		  "gt-suspend:0,display-resume,gt-resume:0,guc-pc-start:1,wedged,target:0,kms-resume,sampler:0");
	CHECK(pm.unwind_rc == -EIO && pm.wedged && dbl_xe.wedged);
	CHECK(!dbl_hold_on && !dbl_boost_on && acpi_target_system_state() == 0);
}

static void test_suspend_to_idle(void)
{
	struct bsxe_sx_pm pm;

	setup();
	dbl_flips = 42;
	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == 0);
	CHECK(pm_suspend_target_state == PM_SUSPEND_TO_IDLE);
	CHECK(dbl_display_s2idle && dbl_display_late_s2idle && pm.flips == 42);
	CHECK(bsxe_sx_suspend(BSXE_SX_S4, &pm) == -EBUSY);
	CHECK(pm_suspend_target_state == PM_SUSPEND_TO_IDLE);
	wipe_ggtt();
	CHECK(bsxe_sx_resume(&pm) == 0);
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON);
	CHECK(dbl_ggtt_ok_at_commit && pm.flips == 42 && pm.guc_gts == 3 && !pm.wedged);
	CHECK(dbl_boost_on && dbl_hold_on);

	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == 0);
	dbl_pcode_error = -ETIMEDOUT;
	CHECK(bsxe_sx_resume(&pm) == -ETIMEDOUT && pm.wedged);
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON);
}

static void test_suspend_to_idle_abort(void)
{
	struct bsxe_sx_pm pm;

	setup();
	dbl_evict_error = -ENOMEM;
	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == -ENOMEM);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:0,gt-prepare:0,gt-prepare:1,display-suspend:s0,"
		  "guc-pc-start:0,guc-pc-start:1,display-resume,target:0,kms-resume,sampler:0,hold:1,boost-start");
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON && !pm.unwind_rc && !pm.wedged);
	CHECK(bsxe_sx_resume(&pm) == -EINVAL);
	dbl_evict_error = 0;
	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == 0 && bsxe_sx_resume(&pm) == 0);

	setup();
	dbl_xe.gts[1].suspend_error = -ETIMEDOUT;
	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == -ETIMEDOUT);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:0,gt-prepare:0,gt-prepare:1,display-suspend:s0,"
		  "evict-tt,gt-suspend:0,gt-suspend:1,gt-resume:0,gt-resume:1,display-resume,target:0,"
		  "kms-resume,sampler:0,hold:1,boost-start");
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON && !pm.unwind_rc && !pm.wedged);
	CHECK(dbl_ggtt_ok_at_commit && dbl_xe.gts[0].uc.guc.submission_state.enabled);
	CHECK(dbl_xe.gts[1].uc.guc.submission_state.enabled);

	setup();
	dbl_xe.gts[1].fw.fail = 1;
	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == -ETIMEDOUT);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:0,gt-prepare:0,gt-prepare:1,display-suspend:s0,"
		  "evict-tt,gt-suspend:0,gt-suspend:1,gt-resume:0,guc-pc-start:1,display-resume,target:0,"
		  "kms-resume,sampler:0,hold:1,boost-start");
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON && !pm.unwind_rc && !pm.wedged);
	CHECK(dbl_xe.gts[1].uc.guc.submission_state.enabled);

	setup();
	dbl_xe.gts[0].suspend_error = -ETIMEDOUT;
	dbl_xe.gts[0].resume_error = -EIO;
	CHECK(bsxe_sx_suspend(BSXE_SX_S0IX, &pm) == -ETIMEDOUT);
	CHECK_LOG("boost-stop,hold:0,sampler:1,kms-suspend,target:0,gt-prepare:0,gt-prepare:1,display-suspend:s0,"
		  "evict-tt,gt-suspend:0,gt-resume:0,guc-pc-start:1,display-resume,wedged,target:0,kms-resume,sampler:0");
	CHECK(pm_suspend_target_state == PM_SUSPEND_ON && pm.unwind_rc == -EIO && pm.wedged);
	CHECK(!dbl_hold_on && !dbl_boost_on && dbl_xe.gts[1].uc.guc.submission_state.enabled);
}

/* Without display (profiles d0-d2 have no bridge): the rewrite finds nothing to do. */
static void test_no_display(void)
{
	uint32_t fbs = 7;

	setup();
	dbl_xe.info.probe_display = false;
	CHECK(bsxe_kms_fb_ggtt_restore(&fbs) == 0 && fbs == 0);
}

int main(void)
{
	test_orders_and_ggtt();
	test_resume_failures();
	test_suspend_failures();
	test_suspend_to_idle();
	test_suspend_to_idle_abort();
	test_no_display();
	if (failures) {
		printf("pm FAIL %d\n", failures);
		return 1;
	}
	printf("pm PASS\n");
	return 0;
}
