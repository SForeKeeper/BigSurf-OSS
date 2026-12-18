// SPDX-License-Identifier: MIT
#ifndef NVMTL_NULL_MASK_H
#define NVMTL_NULL_MASK_H
// #711: the fragment texture-slot null mask (bsn.h BSN_NULL_TEX_MASK). Bit i is set while the app has a nil binding
// on texture slot i; the encoder clears the slot so the draw samples the dummy, and the shader's air.is_null_texture_*
// query reads the bit. One mask per command buffer, pushed again only when it changes.
#include <stdint.h>

#define NVMTL_NULL_MASK_SLOTS 32u

// The mask after slot INDEX is bound to a real texture (BOUND != 0) or to nil. Slots outside the mask keep it.
static inline uint32_t nvmtl_null_mask_bind(uint32_t mask, unsigned index, int bound)
{
    if (index >= NVMTL_NULL_MASK_SLOTS) return mask;
    const uint32_t bit = 1u << index;
    return bound ? (mask & ~bit) : (mask | bit);
}

// Whether MASK must be pushed after a change to NEXT: the value this command buffer holds differs.
static inline int nvmtl_null_mask_push(uint32_t mask, uint32_t next)
{
    return mask != next;
}
#endif
