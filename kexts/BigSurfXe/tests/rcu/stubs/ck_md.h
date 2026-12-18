/* SPDX-License-Identifier: MIT */
/* Host double of bsdcompat/include/ck_md.h, which refuses to compile outside a kernel: the same choices for x86_64
 * (TSO, 64-byte lines, no RTM, no pointer packing, no builtins), with SMP. The other ck headers are the port's. */
#pragma once
#define CK_MD_CACHELINE (64)
#define CK_MD_PAGESIZE (4096)
#define CK_MD_RTM_DISABLE
#define CK_MD_POINTER_PACK_DISABLE
#define CK_MD_VMA_BITS_UNKNOWN
#define CK_PR_DISABLE_DOUBLE
#define CK_MD_CC_BUILTIN_DISABLE 1
#define CK_MD_TSO
#define CK_VERSION "0.7.0"
#define CK_GIT_SHA "db5db44"
