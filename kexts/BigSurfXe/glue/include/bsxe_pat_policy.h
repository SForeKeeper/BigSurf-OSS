/* SPDX-License-Identifier: MIT */
/*
 * E-PAT-1 decisions (D16 as changed by addendum A53), kept pure so the host suites test the text the xe-group hook
 * (glue/xe/bsxe_xe_hooks.c) runs. Plain C and no includes: the same header serves xe C units and host C++.
 *
 * Before xe_pat_init (after_write 0): the register must still hold what stage 2a recorded (hw == fw), otherwise
 * the baseline is stale. xe's table value does not enter: xe programs its own table unconditionally, as Linux does
 * (xe_pat.c), and on the Surface the firmware leaves every PAT entry at reset 0 (hardware b7).
 * After xe_pat_init (after_write 1): the register reads back as xe's table value (hw == table).
 * Returns 1 to pass, 0 to fail.
 */
#ifndef BSXE_PAT_POLICY_H
#define BSXE_PAT_POLICY_H

static inline int bsxe_pat_decide(unsigned int fw, unsigned int hw, unsigned int table, int after_write)
{
	return after_write ? hw == table : hw == fw;
}

#endif
