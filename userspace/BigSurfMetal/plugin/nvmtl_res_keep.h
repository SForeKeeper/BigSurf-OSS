// nvmtl_res_keep.h: when a render encoder's buffer bind may skip adding the buffer to its command buffer's resource
// set (#100 D4 draw path DP8).
//
// A bit per vertex and fragment buffer index says "the buffer now bound here is in the resource set". It holds only
// for the set generation it was recorded at: the generation moves whenever members leave the set (a submission part
// takes them all, or the set is cleared), and then every bit is void. Binding the same buffer again at an index whose
// bit holds skips the add; any other buffer is added and sets the bit; a bind of a buffer the command buffer owns
// itself (setBytes) clears it. Plain C.

#ifndef NVMTL_RES_KEEP_H
#define NVMTL_RES_KEEP_H

#include <stdint.h>

#define NVMTL_RES_KEEP_SLOTS 32u

typedef struct { uint64_t gen; uint32_t added[2]; } nvmtl_res_keep;   // added[0] vertex, added[1] fragment

// 1: skip the add. same: the buffer being bound is the one the index already holds. gen: the set's generation now.
static inline int nvmtl_res_keep_skip(nvmtl_res_keep *k, uint64_t gen, int fragment, uint32_t index, int same)
{
    if (gen != k->gen) { k->added[0] = k->added[1] = 0; k->gen = gen; }
    return index < NVMTL_RES_KEEP_SLOTS && same && ((k->added[fragment ? 1 : 0] >> index) & 1u);
}
// The buffer was added to the set (or the add was skipped by the rule above).
static inline void nvmtl_res_keep_note(nvmtl_res_keep *k, int fragment, uint32_t index)
{
    if (index < NVMTL_RES_KEEP_SLOTS) k->added[fragment ? 1 : 0] |= 1u << index;
}
// The index now holds a buffer that was not added to the set.
static inline void nvmtl_res_keep_forget(nvmtl_res_keep *k, int fragment, uint32_t index)
{
    if (index < NVMTL_RES_KEEP_SLOTS) k->added[fragment ? 1 : 0] &= ~(1u << index);
}

#endif
