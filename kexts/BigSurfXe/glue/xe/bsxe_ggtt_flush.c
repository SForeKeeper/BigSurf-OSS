// SPDX-License-Identifier: MIT
/*
 * #108 R2: the time xe's LNL GGTT write-flush writes take (fork edit E-KMS-FLUSH in xe_ggtt.c
 * ggtt_update_access_counter, the dummy GMD_ID write every max_gtt_writes PTEs). xe_ggtt.c is built in every
 * profile, so the hook lives here; only profile disp's KMS bridge (bsxe_kms_bridge.c flips, bsxe_kms_fb.c binds)
 * turns the accounting on.
 */
#include <linux/compiler.h>
#include <linux/ktime.h>
#include <linux/types.h>

#include "bsxe_kms_internal.h"

/* Callers are serialized: BigSurfAccel pins and flips on its pipe gate, the bridge's own framebuffers under its
 * locks; a concurrent bind or flip can only blur the numbers. */
static bool bsxe_kms_flush_on;
static ktime_t bsxe_kms_flush_t0;
static uint64_t bsxe_kms_flush_ns;
static uint32_t bsxe_kms_flush_n;

void bsxe_kms_ggtt_flush(int begin)
{
	if (!READ_ONCE(bsxe_kms_flush_on))
		return;
	if (begin) {
		bsxe_kms_flush_t0 = ktime_get();
		return;
	}
	bsxe_kms_flush_ns += (uint64_t)ktime_to_ns(ktime_sub(ktime_get(), bsxe_kms_flush_t0));
	bsxe_kms_flush_n++;
}

void bsxe_kms_flush_timing(int on, uint64_t *ns, uint32_t *writes)
{
	if (on) {
		bsxe_kms_flush_ns = 0;
		bsxe_kms_flush_n = 0;
		WRITE_ONCE(bsxe_kms_flush_on, true);
		return;
	}
	WRITE_ONCE(bsxe_kms_flush_on, false);
	*ns = bsxe_kms_flush_ns;
	*writes = bsxe_kms_flush_n;
}

