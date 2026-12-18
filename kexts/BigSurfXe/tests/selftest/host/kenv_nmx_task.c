/* SPDX-License-Identifier: MIT */
/*
 * kenv wrapper: NullMoth bsdcompat nmx_task.c (callout(9) and taskqueue(9) on XNU), unchanged. BSXE_TASK_SRC may
 * name a fork-xe.py work copy (E-NMX-TQEXIT, E-NMX-TQBUSY) or the negative control (run_host.py).
 */
#define BSXE_KENV 1
#define BSXE_ST_HOST 1
#include "hostkpi.h"

int vsnprintf(char *str, size_t size, const char *format, va_list ap);

/* bsdcompat sys/malloc.h: malloc(9)/free(9) take a malloc type; the host ignores it and always zeroes */
#define MALLOC_DEFINE(type, shortdesc, longdesc) extern int hk_malloc_define_unused
#define malloc(size, type, flags) hos_calloc(size)
#define free(addr, type) hos_free(addr)

#ifndef BSXE_TASK_SRC
#define BSXE_TASK_SRC "../../../shim/nullmoth/bsdcompat/src/nmx_task.c"
#endif
#include BSXE_TASK_SRC
