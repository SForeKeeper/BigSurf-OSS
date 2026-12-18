/* SPDX-License-Identifier: MIT */
/* host stub: <sys/param.h> as nmx_lock.c uses it: NULL and bsdcompat sys/cdefs.h's __containerof */
#ifndef LOCKMEM_SYS_PARAM_H
#define LOCKMEM_SYS_PARAM_H
#include <sys/types.h>
#define __containerof(x, s, m) ((s *)((char *)(x) - __builtin_offsetof(s, m)))
#define NULL ((void *)0)
#endif
