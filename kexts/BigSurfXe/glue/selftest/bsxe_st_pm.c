/* SPDX-License-Identifier: MIT */
/*
 * Runtime-PM and power-on classes.
 *
 * pm_runtime_*: glue-plan.md §6.2 is the shim contract xe 6.14 relies on (xe_pm.c). The LinuxKPI stub of
 * pm_runtime_get_if_active() once returned -EINVAL, so xe dropped every G2H message (NullMoth-Xe 0011);
 * BigSurf keeps that fork edit (E-NMX-11, PLAN.md D19) and also checks the header here, so a re-pin of
 * freebsd-src that changes the stubs is caught in stage 1. Failure codes: -1 get_if_active <= 0,
 * -2 get_if_in_use <= 0, -3 get_sync != 0, -4 resume_and_get != 0, -5 suspended != 0, -6 allocation.
 *
 * pm-first-on: IOKit sets the initial power state ("on") as soon as a power driver registers; NullMoth
 * forwarded it as device_resume, which restarted a running GT and left GuC submission paused (NullMoth-Xe
 * 0031). The glue registers no power driver (glue-plan.md §6.3); the service reports what it did in
 * struct bsxe_st_env. Failure code -1: a power-on was forwarded that no forwarded suspend preceded.
 */
#include <linux/device.h>
#include <linux/pm_runtime.h>

#include "bsxe_st_case.h"

static struct device *pm_dev(void)
{
	/* the LinuxKPI stubs ignore the device; a zeroed one stands in for xe's drm.dev */
	return bsxe_port_zalloc(sizeof(struct device));
}

int bsxe_st_pm_if_active(struct bsxe_st_ctx *ctx)
{
	struct device *dev = pm_dev();
	int r;

	if (dev == NULL)
		return -6;
	r = pm_runtime_get_if_active(dev);
	bsxe_st_note_int(ctx, "ret", r);
	if (r > 0)
		pm_runtime_put(dev);
	bsxe_port_free(dev);
	return r > 0 ? BSXE_ST_PASS : -1;
}

int bsxe_st_pm_if_in_use(struct bsxe_st_ctx *ctx)
{
	struct device *dev = pm_dev();
	int r;

	if (dev == NULL)
		return -6;
	r = pm_runtime_get_if_in_use(dev);
	bsxe_st_note_int(ctx, "ret", r);
	if (r > 0)
		pm_runtime_put(dev);
	bsxe_port_free(dev);
	return r > 0 ? BSXE_ST_PASS : -2;
}

int bsxe_st_pm_sync(struct bsxe_st_ctx *ctx)
{
	struct device *dev = pm_dev();
	int sync, resume, suspended, rc = BSXE_ST_PASS;

	if (dev == NULL)
		return -6;
	sync = pm_runtime_get_sync(dev);
	pm_runtime_put(dev);
	resume = pm_runtime_resume_and_get(dev);
	pm_runtime_put(dev);
	suspended = pm_runtime_suspended(dev);
	bsxe_st_note_int(ctx, "get-sync", sync);
	bsxe_st_note_int(ctx, "resume-and-get", resume);
	bsxe_st_note_int(ctx, "suspended", suspended);
	if (sync != 0)
		rc = -3;
	else if (resume != 0)
		rc = -4;
	else if (suspended != 0)
		rc = -5;
	bsxe_port_free(dev);
	return rc;
}

int bsxe_st_pm_first_on(struct bsxe_st_ctx *ctx)
{
	const struct bsxe_st_env *env = ctx->env;

	bsxe_st_note_int(ctx, "pm-driver", env->pm_driver_registered);
	bsxe_st_note_int(ctx, "on-forwards", env->power_on_forwards);
	bsxe_st_note_int(ctx, "suspends", env->suspends_forwarded);
	/* every forwarded power-on must pair with an earlier forwarded suspend (NullMoth-Xe 0031's rule) */
	if (env->power_on_forwards > env->suspends_forwarded)
		return -1;
	return BSXE_ST_PASS;
}
