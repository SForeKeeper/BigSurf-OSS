#ifndef NVMTL_SET_REUSE_H
#define NVMTL_SET_REUSE_H
#include <stdint.h>

// Whether a draw can keep the descriptor set it bound last for a stage (PLAN-drawpath DP3). Slots are the 256 low
// slots of the set layout (buffers, textures, samplers, the address table at addr_slot, the first storage textures).
// A set holds valid descriptors for lastw; a pipeline reads pm (all ones when it has no valid mask) and storage
// textures below hi. chg holds the slots rebound since the set was made, addr_dirty says the address table's inputs
// (buffer addresses and offsets, texture heap slots) changed since the set's table was written.
enum { NVMTL_SET_KEEP = 0,        // bind the same set with the same table
       NVMTL_SET_KEEP_TABLE = 1,  // bind the same set, write a new table and pass it as the dynamic offset
       NVMTL_SET_NEW = 2 };       // a new set: copy nvmtl_set_copy_mask() from the old one when live, write the rest
typedef struct {
    const uint64_t *pm, *lastw, *chg;
    uint32_t hi, last_hi, addr_slot;
    int live;             // the old set belongs to this command buffer and no storage texture was rebound
    int addr_dirty;
    int table_dyn;        // the table is a dynamic uniform buffer: a new table needs no new descriptor
    int table_same_page;  // the next table lands in the buffer the old set's table descriptor points at
} nvmtl_set_reuse_in;

static inline int nvmtl_set_reuse(const nvmtl_set_reuse_in *in)
{
    if (!in->live || in->hi > in->last_hi) return NVMTL_SET_NEW;
    for (int k = 0; k < 4; k++)
        if ((in->pm[k] & ~in->lastw[k]) || (in->pm[k] & in->chg[k])) return NVMTL_SET_NEW;
    const int reads_table = (in->pm[in->addr_slot >> 6] >> (in->addr_slot & 63)) & 1;
    if (!reads_table || !in->addr_dirty) return NVMTL_SET_KEEP;
    return in->table_dyn && in->table_same_page ? NVMTL_SET_KEEP_TABLE : NVMTL_SET_NEW;
}
// The slots a new set copies from the old one: what the old set holds, storage textures below last_hi included and
// above it excluded, minus everything rebound since.
static inline void nvmtl_set_copy_mask(const uint64_t lastw[4], const uint64_t chg[4], uint32_t last_hi, uint32_t stex_base,
                                       uint32_t nstex, uint64_t out[4])
{
    for (int k = 0; k < 4; k++) out[k] = lastw[k];
    for (uint32_t j = 0; j < nstex && stex_base + j < 256; j++) {
        const uint32_t i = stex_base + j;
        if (j < last_hi) out[i >> 6] |= 1ull << (i & 63); else out[i >> 6] &= ~(1ull << (i & 63));
    }
    for (int k = 0; k < 4; k++) out[k] &= ~chg[k];
}
#endif
