#ifndef NVMTL_DESC_RECYCLE_H
#define NVMTL_DESC_RECYCLE_H
#include <stdint.h>
#include <stdlib.h>

// Retired descriptor sets are kept for reuse instead of freed (upstream 0026). ANV zeroes and initialises every binding
// of a set at vkAllocateDescriptorSets (321 bindings, about 45 KB per set), with one or two sets per draw. A recycled
// set keeps its last descriptors: the caller writes every binding the pipeline's mask names again, and a pipeline
// without a valid mask writes all of them. The caller holds the lock that guards its pools; pools are never reset or
// destroyed while their sets are listed here. Handles are opaque pointers (64-bit Vulkan non-dispatchable handles).
#define NVMTL_DESC_RECYCLE_CAP 65536u

typedef struct { void *pool, *set; } nvmtl_desc_recycled;
typedef struct { nvmtl_desc_recycled *e; unsigned n, cap; } nvmtl_desc_recycle;

// Keeps one retired set. 0: refused (list at its cap, or out of memory); the caller frees the set.
static inline int nvmtl_desc_recycle_put(nvmtl_desc_recycle *r, void *pool, void *set)
{
    if (r->n == r->cap) {
        unsigned cap = r->cap ? r->cap * 2 : 1024;
        if (cap > NVMTL_DESC_RECYCLE_CAP) return 0;
        nvmtl_desc_recycled *grown = (nvmtl_desc_recycled *)realloc(r->e, cap * sizeof *grown);
        if (!grown) return 0;
        r->e = grown; r->cap = cap;
    }
    r->e[r->n].pool = pool; r->e[r->n].set = set; r->n++;
    return 1;
}
// Up to n kept sets, all of one pool (*pool), newest first. 0 when none are kept.
static inline unsigned nvmtl_desc_recycle_take(nvmtl_desc_recycle *r, unsigned n, void **out, void **pool)
{
    unsigned got = 0;
    if (!r->n) return 0;
    *pool = r->e[r->n - 1].pool;
    while (got < n && r->n && r->e[r->n - 1].pool == *pool) out[got++] = r->e[--r->n].set;
    return got;
}
#endif
