/* SPDX-License-Identifier: MIT */
/* host stub: panic (LockMemDoubles.c; a case that expects one catches it) and libc's bzero */
#ifndef LOCKMEM_SYS_SYSTM_H
#define LOCKMEM_SYS_SYSTM_H
#include <sys/types.h>
void panic(const char *fmt, ...) __attribute__((noreturn));
void bzero(void *s, size_t n);
#endif
