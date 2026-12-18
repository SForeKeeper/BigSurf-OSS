/* SPDX-License-Identifier: MIT */
/* wrapper: FreeBSD ck_epoch.c, unchanged */
/* Not a kenv unit: ck_epoch.c needs no kernel fake (only ck_md.h's _KERNEL check and its two sizes), and the
 * fake's `current` macro would rename one of its locals. */
#define _KERNEL 1      /* ck_md.h is written for the FreeBSD kernel */
#define CK_MD_CACHELINE 64
#define CK_MD_PAGESIZE 4096
#include "../../../vendor/freebsd-src/sys/contrib/ck/src/ck_epoch.c"
