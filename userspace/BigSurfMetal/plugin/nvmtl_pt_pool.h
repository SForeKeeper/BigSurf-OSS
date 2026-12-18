// #920 (SM0): the pass timer's query-pool free list. A sampled Metal command buffer stays sampled across its parts
// (NVMTLEventSync.m restarts keep pt_sample), and every part with a timed pass holds its own pool until it retires, so
// the pools in use at once are the sampled parts in flight, which the submit cap (NVMTL_GSUB_INFLIGHT, 16 by default)
// bounds, not one per sampled buffer. The list keeps every pool it gets back up to NVMTL_PT_KEEP, so after the peak the
// frame path makes and destroys none: `query pools made` is the peak of sampled parts in flight (9 seen on the
// Surface with an 8-entry list, which then destroyed the ninth on return and made it again at the next peak).
#pragma once
#include <stddef.h>

enum { NVMTL_PT_KEEP = 32 };
typedef struct { void *slot[NVMTL_PT_KEEP]; unsigned n; } nvmtl_pt_list;

// A kept pool, or NULL: the caller makes one (and counts it as made).
static inline void *nvmtl_pt_list_pop(nvmtl_pt_list *l) { return l->n ? l->slot[--l->n] : NULL; }
// 1: kept. 0: the list is full and the caller destroys the pool.
static inline int nvmtl_pt_list_push(nvmtl_pt_list *l, void *pool)
{
    if (l->n >= NVMTL_PT_KEEP) return 0;
    l->slot[l->n++] = pool; return 1;
}
