// SPDX-License-Identifier: MIT
/*
 * xe's module glue for BigSurfXe: the module parameters with BigSurf's defaults and the init/exit steps that
 * set up xe's caches and register its PCI driver. Replaces 6.14 xe_module.c and NullMoth's
 * override/xe/nmx_xe_module.c (neither is compiled); written from both (build-plan.md section 4.3).
 *
 * Differences from 6.14 and NullMoth, each a D0 decision:
 *   probe_display false    display stays with macOS (#96; E-DISP-1 also forces it off in xe_pci.c)
 *   guc_log_level 0        nothing on macOS reads a GuC log (NullMoth: 0; 6.14 default 3)
 *   huc/gsc path ""        empty disables the firmware (xe_uc_fw.c:263-267); NULL would mean "auto"
 *   huc switch             #112 K1: the "huc" init step sets the HuC path to NULL (auto: xe/lnl_huc.bin) when
 *                          bsxe_huc_wanted() and the kext embeds the blob; otherwise it stays "" (disabled)
 *   wedged_mode 1          Linux's default in every profile (#100); boot-arg bigsurf-xe-wedged-mode / env
 *                          xe.wedged_mode select 0-2 at init ("wedged-mode" step), 2 being D2's OD4
 *   force_probe ""         Lunar Lake probes without it (xe_pci.c:337-340); no NullMoth PTL list
 *   xe_pm_module_init      kept from 6.14's init list (NullMoth dropped it)
 *   parameters read-only   the BigSurf glue owns runtime tunables (debug.bigsurfxe_env); LinuxKPI has no
 *                          string parameters, so the paths above are compile-time only
 */
#include <linux/errno.h>
#include <linux/module.h>
#include <linux/moduleparam.h>

#include <drm/drm_drv.h>

#include "xe_hw_fence.h"
#include "xe_module.h"
#include "xe_observation.h"
#include "xe_pci.h"
#include "xe_pm.h"
#include "xe_sched_job.h"

#include "bsxe_xe_compat.h"

struct xe_modparam xe_modparam = {
	.force_execlist = false,
	.probe_display = false,
	.force_vram_bar_size = 0,
	.guc_log_level = 0,
	.guc_firmware_path = NULL,	/* auto: xe/lnl_guc_70.bin, served by the embedded table (E-SHIM-FW) */
	.huc_firmware_path = "",
	.gsc_firmware_path = "",
	.force_probe = "",
	.wedged_mode = BSXE_WEDGED_MODE_DEFAULT,	/* Linux's 1; the "wedged-mode" init step may change it */
};

module_param_named(force_execlist, xe_modparam.force_execlist, bool, 0444);
module_param_named(probe_display, xe_modparam.probe_display, bool, 0444);
module_param_named(vram_bar_size, xe_modparam.force_vram_bar_size, uint, 0444);
module_param_named(guc_log_level, xe_modparam.guc_log_level, int, 0444);
module_param_named(wedged_mode, xe_modparam.wedged_mode, int, 0444);

static int bsxe_xe_check_nomodeset(void)
{
	return drm_firmware_drivers_only() ? -ENODEV : 0;
}

/*
 * #112 K1: Linux's own off switch is the empty huc_firmware_path (xe_uc_fw.c:693-697: HuC DISABLED, nothing
 * requested, uploaded or authenticated). With the switch on, NULL lets xe pick xe/lnl_huc.bin from its table and
 * run its load (xe_uc.c:189) and GuC authentication (xe_uc.c:214) as on Linux. The blob must be in the embedded
 * table: Linux fails the GT init when the file it selected is missing (xe_uc_fw.c:722-737, xe_huc.c:105-107),
 * and a profile without the HuC row (firmware/firmware.lock) booted with the switch on must keep today's GT.
 */
/* BEGIN HUC_SELECT: tools/tests/test_xe_huc.py compiles the function below */
static int bsxe_xe_huc_select(void)
{
	const void *data;
	__SIZE_TYPE__ size;
	char pairs[64];
	int wanted = bsxe_huc_wanted();
	int blob = wanted ? bsxe_fw_lookup("xe/lnl_huc.bin", &data, &size) : 0;

	xe_modparam.huc_firmware_path = wanted && !blob ? NULL : "";
	snprintf(pairs, sizeof(pairs), "what=huc-switch wanted=%d blob=%d on=%d", wanted, -blob,
		 xe_modparam.huc_firmware_path == NULL);
	bsxe_log_v1("step", 0, pairs);
	return 0;
}
/* END HUC_SELECT */

/*
 * #100: xe's wedged_mode is Linux's default, 1, in every profile. A job timeout then runs
 * Linux's recovery (xe_guc_submit.c guc_exec_queue_timedout_job): schedule disable and timestamp check through the
 * GuC, ban and deregister of the guilty queue, GuC engine reset (enabled in the ADS policy, xe_guc_ads.c:466), and
 * a GT reset when the GuC does not answer (xe_gt.c gt_reset); xe still wedges where Linux does (GT reset or GuC
 * load failure). 2 is D2's OD4 (any timeout wedges, GuC engine reset off), kept as an opt-in: boot-arg
 * bigsurf-xe-wedged-mode=2, or env xe.wedged_mode before a hand-started probe. A value outside Linux's 0-2 keeps
 * the default and the ring line says so (rc -EINVAL).
 */
/* BEGIN WEDGED_SELECT: tools/tests/test_xe_wedged_mode.py compiles the function below */
static int bsxe_xe_wedged_select(void)
{
	char pairs[64];
	int wanted = bsxe_wedged_mode_wanted(BSXE_WEDGED_MODE_DEFAULT);
	int ok = wanted >= 0 && wanted <= 2;

	xe_modparam.wedged_mode = ok ? wanted : BSXE_WEDGED_MODE_DEFAULT;
	snprintf(pairs, sizeof(pairs), "what=wedged-mode wanted=%d mode=%d", wanted, xe_modparam.wedged_mode);
	bsxe_log_v1("step", ok ? 0 : -EINVAL, pairs);
	return 0;
}
/* END WEDGED_SELECT */

static const struct {
	const char *name;
	int (*init)(void);
	void (*exit)(void);
} bsxe_xe_steps[] = {
	{ "nomodeset", bsxe_xe_check_nomodeset, NULL },
	{ "huc", bsxe_xe_huc_select, NULL },
	{ "wedged-mode", bsxe_xe_wedged_select, NULL },
	{ "hw-fence", xe_hw_fence_module_init, xe_hw_fence_module_exit },
	{ "sched-job", xe_sched_job_module_init, xe_sched_job_module_exit },
	{ "pci-driver", xe_register_pci_driver, xe_unregister_pci_driver },
	{ "observation", xe_observation_sysctl_register, xe_observation_sysctl_unregister },
	{ "pm", xe_pm_module_init, NULL },
};

static unsigned int bsxe_xe_done;	/* steps that succeeded, so exit undoes exactly those */

static void bsxe_xe_exit(void)
{
	while (bsxe_xe_done > 0) {
		bsxe_xe_done--;
		if (bsxe_xe_steps[bsxe_xe_done].exit != NULL)
			bsxe_xe_steps[bsxe_xe_done].exit();
	}
}

/* LKPI_DRIVER_MODULE drops the return value, so a failure is logged here and every done step is undone. */
static int bsxe_xe_init(void)
{
	char pairs[64];

	for (bsxe_xe_done = 0; bsxe_xe_done < ARRAY_SIZE(bsxe_xe_steps); bsxe_xe_done++) {
		int err = bsxe_xe_steps[bsxe_xe_done].init();

		if (err) {
			snprintf(pairs, sizeof(pairs), "what=xe-module-init step=%s",
				 bsxe_xe_steps[bsxe_xe_done].name);
			bsxe_log_v1("step", err, pairs);
			bsxe_xe_exit();
			return err;
		}
	}
	bsxe_log_v1("step", 0, "what=xe-module-init");
	return 0;
}

/* The macro's event handler ignores its module and argument parameters (drm-kmod linuxkpi/bsd module.h). */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-parameter"
LKPI_DRIVER_MODULE(xe, bsxe_xe_init, bsxe_xe_exit);
#pragma clang diagnostic pop
MODULE_DEPEND(xe, drmn, 2, 2, 2);
MODULE_DEPEND(xe, ttm, 1, 1, 1);
MODULE_DEPEND(xe, linuxkpi, 1, 1, 1);
MODULE_DEPEND(xe, dmabuf, 1, 1, 1);
MODULE_DEPEND(xe, firmware, 1, 1, 1);
