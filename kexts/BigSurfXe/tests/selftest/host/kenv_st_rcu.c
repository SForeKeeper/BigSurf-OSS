/* SPDX-License-Identifier: MIT */
/* kenv wrapper: self-test bsxe_st_rcu.c, host build */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#define GP_DEADLINE_MS 5000   /* host: sanitizer builds on a shared machine; see bsxe_st_rcu.c */
#define READER_HOLD_MAX_MS 5000   /* the classic reader's wait for the helper; the kernel keeps 5 ms */
#include "../../../glue/selftest/bsxe_st_rcu.c"
