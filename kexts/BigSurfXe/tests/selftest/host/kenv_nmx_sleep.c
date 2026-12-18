/* SPDX-License-Identifier: MIT */
/* kenv wrapper: NullMoth bsdcompat nmx_sleep.c (sleepqueue on XNU event waits), unchanged */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#include "../../../shim/nullmoth/bsdcompat/src/nmx_sleep.c"
