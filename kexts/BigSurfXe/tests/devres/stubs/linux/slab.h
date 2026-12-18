#ifndef STUB_LINUX_SLAB_H
#define STUB_LINUX_SLAB_H
#include <stdlib.h>
typedef unsigned gfp_t;
#define GFP_KERNEL 0u
static inline void *kmalloc(size_t n, gfp_t g) { (void)g; return malloc(n); }
static inline void kfree(const void *p) { free((void *)p); }
#endif
