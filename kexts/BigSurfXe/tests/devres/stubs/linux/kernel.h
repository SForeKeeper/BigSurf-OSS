/* Host stub for linux_devres.c: KASSERT, attributes, errno. */
#ifndef STUB_LINUX_KERNEL_H
#define STUB_LINUX_KERNEL_H
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define KASSERT(c, m) assert(c)
#define CACHE_LINE_SIZE 64
#ifndef __aligned
#define __aligned(x) __attribute__((aligned(x)))
#endif
#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef __DECONST
#define __DECONST(type, var) ((type)(uintptr_t)(const void *)(var))
#endif
#endif
