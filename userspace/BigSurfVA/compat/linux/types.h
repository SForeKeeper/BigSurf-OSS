/*
 * BigSurfVA compat (#450 E2): <linux/types.h> for Darwin. media-driver builds with -D__linux__, so its uapi headers
 * (xe/include/dma-buf.h; drm.h takes the BSD branch, patch media-driver/0002) ask for the kernel's fixed-width types.
 * Same definitions as the BSD branch of drm.h.
 */
#ifndef BIGSURF_VA_COMPAT_LINUX_TYPES_H
#define BIGSURF_VA_COMPAT_LINUX_TYPES_H
#include <stdint.h>
#include <stddef.h>
typedef int8_t   __s8;
typedef uint8_t  __u8;
typedef int16_t  __s16;
typedef uint16_t __u16;
typedef int32_t  __s32;
typedef uint32_t __u32;
typedef int64_t  __s64;
typedef uint64_t __u64;
typedef size_t   __kernel_size_t;
#endif
