// SPDX-License-Identifier: MIT
/*
 * #100: what a job timeout does under the wedged_mode the port selects. Compiled as they
 * are: the "wedged-mode" init step of glue/xe/bsxe_xe_module.c (boot-arg / env value, 0-2 or the default), xe's
 * guc_submit_hint_wedged (xe_guc_submit.c: the TDR's wedge-or-recover decision) and guc_policies_init
 * (xe_guc_ads.c: whether the GuC may reset a hung engine itself), against a device double whose
 * xe_device_declare_wedged records the wedge. tools/tests/test_xe_wedged_mode.py replaces the ACTUAL_* lines.
 *
 * Usage: wedged-tests <boot-arg value or "none">; prints the outcome of one TDR and of the ADS policy.
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;

#define BIT(n) (1u << (n))
// ACTUAL_POLICY_DEFINES

struct xe_modparam { int wedged_mode; };
static struct xe_modparam xe_modparam = { .wedged_mode = BSXE_WEDGED_MODE_DEFAULT };

struct xe_device { struct { int mode; int flag; int declared; } wedged; };
struct xe_guc { struct xe_device *xe; };
struct xe_guc_ads { struct xe_device *xe; u32 global_flags, is_valid, dpc, wi; };

static struct xe_device *guc_to_xe(struct xe_guc *guc) { return guc->xe; }
static struct xe_device *ads_to_xe(struct xe_guc_ads *ads) { return ads->xe; }
static bool xe_device_wedged(struct xe_device *xe) { return xe->wedged.flag; }
static void xe_device_declare_wedged(struct xe_device *xe)
{
	if (xe->wedged.mode == 0)
		return;
	xe->wedged.flag = 1;
	xe->wedged.declared++;
}
#define ads_blob_write(ads_, field_, val_) do {						\
	if (!strcmp(#field_, "policies.global_flags")) (ads_)->global_flags = (val_);	\
	else if (!strcmp(#field_, "policies.is_valid")) (ads_)->is_valid = (val_);	\
	else if (!strcmp(#field_, "policies.dpc_promote_time")) (ads_)->dpc = (val_);	\
	else (ads_)->wi = (val_);							\
} while (0)

static const char *boot_arg;	/* argv[1]; NULL: no boot-arg */
static int bsxe_wedged_mode_wanted(int dflt) { return boot_arg ? atoi(boot_arg) : dflt; }
static int last_rc;
static char last_pairs[128];
static void bsxe_log_v1(const char *ev, int rc, const char *pairs)
{
	(void)ev;
	last_rc = rc;
	snprintf(last_pairs, sizeof(last_pairs), "%s", pairs);
}

// ACTUAL_WEDGED_SELECT

// ACTUAL_HINT_WEDGED

// ACTUAL_POLICIES_INIT

int main(int argc, char **argv)
{
	struct xe_device xe = { 0 };
	struct xe_guc guc = { .xe = &xe };
	struct xe_guc_ads ads = { .xe = &xe };
	bool wedged;

	boot_arg = argc > 1 && strcmp(argv[1], "none") ? argv[1] : NULL;
	bsxe_xe_wedged_select();
	xe.wedged.mode = xe_modparam.wedged_mode;	/* xe_device_create, xe_device.c:597 */
	guc_policies_init(&ads);
	wedged = guc_submit_hint_wedged(&guc);		/* one job timeout */
	printf("mode=%d rc=%d line=[%s] engine-reset=%s tdr=%s declared=%d\n", xe.wedged.mode, last_rc, last_pairs,
	       ads.global_flags & GLOBAL_POLICY_DISABLE_ENGINE_RESET ? "off" : "on", wedged ? "wedge" : "recover",
	       xe.wedged.declared);
	return 0;
}
