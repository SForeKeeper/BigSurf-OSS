/* SPDX-License-Identifier: MIT */
/*
 * The xe device across S4 and suspend-to-idle (bsxe_stage_xe.h). An xe-group unit like bsxe_stage_xe.c. Linux runs xe_pci_suspend/xe_pci_resume (xe_pci.c:923-968)
 * through SET_SYSTEM_SLEEP_PM_OPS, which also serve hibernation's freeze/poweroff/restore; the PCI half of those is
 * IOPCIFamily's and the service's (PmCore.hpp). This file is the xe half and the glue's own state around it:
 *   - the waitboost and the forcewake hold are the glue's (stage 4 tail, uAPI register), not xe's: they are released
 *     before xe_gt_suspend and taken again after a resume that brought the GuC back, as Linux has neither across a
 *     suspend;
 *   - the KMS bridge parks before xe_display_pm_suspend saves Linux's atomic state, and resumes after
 *     xe_display_pm_resume recommitted it;
 *   - the KMS bridge's framebuffer GGTT nodes are written again before xe_pm_resume, so the recommit never scans
 *     stale entries;
 *   - the vendored xe_pm_resume drops xe_gt_resume's result (Linux checks it from v6.15 on); each GT's GuC
 *     submission flag, which xe_gt_sanitize cleared at the suspend and only a complete xe_uc_init_hw sets again
 *     (xe_guc_post_load_init), is read once afterwards;
 *   - a failed resume declares the device wedged, so its ioctls answer -ECANCELED (xe_device.c:202-203) and ANV
 *     reports the device lost instead of waiting on a GPU without firmware. Linux returns the error to the PM core,
 *     which only logs it.
 */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/suspend.h>

#include "display/xe_display.h"
#include "xe_bo_evict.h"
#include "xe_device.h"
#include "xe_gt.h"
#include "xe_guc_pc.h"
#include "xe_guc_submit.h"
#include "xe_pm.h"
#include "xe_sriov.h"

#include "bsxe_boost.h"
#include "bsxe_hooks.h"
#include "bsxe_stage_xe.h"
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
#include "bsxe_display.h"
#include "bsxe_kms_internal.h"
#endif

/* LinuxKPI's linux_acpi.c is excluded on Darwin. The PM thread owns the Linux system-suspend target. */
suspend_state_t pm_suspend_target_state = PM_SUSPEND_ON;

static struct {
	enum bsxe_sx_sleep suspended;
	int held, boosted;		/* what the suspend released */
} bsxe_sx_pm_state;

static void bsxe_sx_pm_sleep_target(enum bsxe_sx_sleep target)
{
	WRITE_ONCE(pm_suspend_target_state, target == BSXE_SX_S0IX ? PM_SUSPEND_TO_IDLE : PM_SUSPEND_ON);
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	/* xe_display.c uses the ACPI target, where suspend-to-idle stays in S0. */
	bsxe_display_set_sleep_target(target == BSXE_SX_S4 ? BSXE_DISPLAY_SLEEP_S4 : BSXE_DISPLAY_SLEEP_S0);
#endif
}

static void bsxe_sx_pm_bridge(int suspend)
{
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	if (suspend) {
		bsxe_display_sampler_pause(1);	/* its PPS lock powers the display core on */
		bsxe_kms_pm_suspend();
	} else {
		bsxe_kms_pm_resume();
		bsxe_display_sampler_pause(0);
	}
#endif
}

/* The glue's hold and waitboost back after the device is live again (they were on at the suspend). */
static void bsxe_sx_pm_glue_back(struct xe_device *xe)
{
	if (bsxe_sx_pm_state.held)
		bsxe_sx_hold(1);
	if (bsxe_sx_pm_state.boosted)
		bsxe_boost_start(xe);
	bsxe_sx_pm_state.held = bsxe_sx_pm_state.boosted = 0;
}

/* xe_pm_suspend can fail after eviction and after sanitizing some GTs, but before IRQ and display-late suspend.
 * Bring back the memory and GTs before XNU can reopen the uAPI gate. Linux keeps tasks frozen during this failure
 * cleanup; XNU has no freezer, so every affected GT must be usable or the caller keeps the gate closed for release.
 * A forcewake failure can clear enabled before submission stops; that GT takes the PC path instead of full resume.
 * Linux's S4 error path already resumed display, while the S0ix fork leaves it for this ordered unwind.
 */
static int bsxe_sx_pm_abort(struct xe_device *xe, struct bsxe_sx_pm *out, bool resume_display)
{
	struct xe_gt *gt;
	u8 id;
	int err, ret;
	const bool uses_pc = xe_device_uc_enabled(xe) && !IS_SRIOV_VF(xe);

#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	out->fb_rc = bsxe_kms_fb_ggtt_restore(&out->fbs);
#else
	(void)out;
#endif
	err = xe_bo_restore_kernel(xe);
	if (!err) {
		for_each_gt(gt, xe, id) {
			if (!gt->uc.guc.submission_state.enabled &&
			    (!uses_pc || xe_guc_read_stopped(&gt->uc.guc))) {
				ret = xe_gt_resume(gt);
			} else if (uses_pc) {
				ret = xe_guc_pc_start(&gt->uc.guc.pc);
				if (!ret)
					gt->uc.guc.submission_state.enabled = true;
			} else {
				continue;
			}
			if (ret && !err)
				err = ret;
		}
	}
	if (resume_display)
		xe_display_pm_resume(xe);
	ret = xe_bo_restore_user(xe);
	return err ? err : ret;
}

int bsxe_sx_suspend(enum bsxe_sx_sleep target, struct bsxe_sx_pm *out)
{
	struct xe_device *xe = bsxe_xe_device();
	int err;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	if (bsxe_sx_pm_state.suspended)
		return -EBUSY;
	if (target == BSXE_SX_AWAKE)
		return -EINVAL;
	bsxe_sx_pm_state.boosted = out->boosted = bsxe_boost_running();
	bsxe_boost_stop();	/* the drop, while the GT is still held (as bsxe_sx_quiesce) */
	bsxe_sx_pm_state.held = out->held = bsxe_sx_holding();
	bsxe_sx_hold(0);
	bsxe_sx_pm_bridge(1);
	bsxe_sx_pm_sleep_target(target);
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	if (target == BSXE_SX_S0IX)
		bsxe_kms_flip_samples(NULL, 0, &out->flips);
#endif
	err = xe_pm_suspend(xe);
	out->xe_rc = err;
	if (err) {
		out->unwind_rc = bsxe_sx_pm_abort(xe, out, target == BSXE_SX_S0IX);
		if (out->unwind_rc) {
			xe_device_declare_wedged(xe);
			out->wedged = 1;
			bsxe_sx_pm_state.held = bsxe_sx_pm_state.boosted = 0;
		}
		bsxe_sx_pm_sleep_target(BSXE_SX_AWAKE);
		bsxe_sx_pm_bridge(0);
		bsxe_sx_pm_glue_back(xe);
		return err;
	}
	bsxe_sx_pm_state.suspended = target;
	return 0;
}

int bsxe_sx_resume(struct bsxe_sx_pm *out)
{
	struct xe_device *xe = bsxe_xe_device();
	struct xe_gt *gt;
	u8 id;
	int err;

	memset(out, 0, sizeof(*out));
	if (!xe)
		return -ENODEV;
	if (!bsxe_sx_pm_state.suspended)
		return -EINVAL;
	out->held = bsxe_sx_pm_state.held;
	out->boosted = bsxe_sx_pm_state.boosted;
#if IS_ENABLED(CONFIG_DRM_XE_DISPLAY)
	out->fb_rc = bsxe_kms_fb_ggtt_restore(&out->fbs);
	if (bsxe_sx_pm_state.suspended == BSXE_SX_S0IX)
		bsxe_kms_flip_samples(NULL, 0, &out->flips);
#endif
	err = xe_pm_resume(xe);
	out->xe_rc = err;
	if (!err) {
		for_each_gt(gt, xe, id) {
			if (gt->uc.guc.submission_state.enabled)
				out->guc_gts |= 1u << id;
			else
				out->guc_rc = err = -EIO;
		}
	}
	bsxe_sx_pm_sleep_target(BSXE_SX_AWAKE);
	bsxe_sx_pm_state.suspended = BSXE_SX_AWAKE;
	if (err) {
		xe_device_declare_wedged(xe);
		out->wedged = 1;
		bsxe_sx_pm_state.held = bsxe_sx_pm_state.boosted = 0;
	}
	bsxe_sx_pm_bridge(0);
	if (!err)
		bsxe_sx_pm_glue_back(xe);
	return err;
}
