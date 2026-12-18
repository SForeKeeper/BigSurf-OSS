/* SPDX-License-Identifier: MIT */
/* kenv wrapper: NullMoth override linux_rcu.c (post-series); BSXE_RCU_SRC may name a work copy (E-NMX-41) or the negative control */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#define _KERNEL 1      /* ck_md.h is written for the FreeBSD kernel */
#ifndef BSXE_RCU_SRC
#define BSXE_RCU_SRC "../../../shim/nullmoth/override/src/linux_rcu.c"
#endif
#include BSXE_RCU_SRC
