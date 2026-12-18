/* SPDX-License-Identifier: MIT */
/* kenv wrapper: FreeBSD linux_schedule.c; pristine unless BSXE_SCHED_SRC names the fork-edited work copy */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#ifndef BSXE_SCHED_SRC
#define BSXE_SCHED_SRC "../../../vendor/freebsd-src/sys/compat/linuxkpi/common/src/linux_schedule.c"
#endif
#include BSXE_SCHED_SRC
