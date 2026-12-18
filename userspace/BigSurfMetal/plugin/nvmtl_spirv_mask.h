#ifndef NVMTL_SPIRV_MASK_H
#define NVMTL_SPIRV_MASK_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The descriptor set layout both stages' sets use. Slot i of the layout is binding number i below the address table,
// the address table is slot NVMTL_ADDRESS_BINDING at number 640, and storage texture j is slot NVMTL_STEX_BASE + j at
// number 480 + j.
#define NVMTL_NBUF   32
#define NVMTL_NTEX   128
#define NVMTL_NSAMP  32
#define NVMTL_ADDRESS_BINDING (NVMTL_NBUF + NVMTL_NTEX + NVMTL_NSAMP)
#define NVMTL_ADDRESS_BINDING_NUMBER 640
#define NVMTL_BINDING_NUMBER(i) ((i) == NVMTL_ADDRESS_BINDING ? NVMTL_ADDRESS_BINDING_NUMBER : \
                                 (i) >= NVMTL_STEX_BASE ? NVMTL_STEX_BINDING_NUMBER + ((i) - NVMTL_STEX_BASE) : (i))
#define NVMTL_NSTEX 128
#define NVMTL_STEX_BASE (NVMTL_ADDRESS_BINDING + 1)
#define NVMTL_STEX_BINDING_NUMBER 480
#define NVMTL_NBIND (NVMTL_STEX_BASE + NVMTL_NSTEX)

// The layout slots a SPIR-V module declares in descriptor set 0/1 (OpDecorate Binding), as a 256-bit mask: binding
// numbers below the address table set their own bit, the address table sets bit NVMTL_ADDRESS_BINDING. Storage
// textures are not in the mask (the caller writes them up to the module's highest one). Any other number (192-199
// [[color(n)]] framebuffer fetch, 200-479 tile memory) is not a slot of the layout, so there is nothing to write for
// it: it is skipped (upstream 0043). Returns 1 with the mask, 0 when the module cannot be read (the caller then writes
// every slot).
static inline int nvmtl_spirv_mask(const void *p, size_t n, uint64_t out[4])
{
    const uint32_t *w = (const uint32_t *)p; size_t nw = n / 4;
    memset(out, 0, 4 * sizeof *out);
    if (!p || nw < 5 || w[0] != 0x07230203u) return 0;
    for (size_t i = 5; i < nw; ) {
        uint32_t wc = w[i] >> 16, op = w[i] & 0xffffu;
        if (!wc || i + wc > nw) return 0;
        if (op == 71 && wc == 4 && w[i + 2] == 33) {
            uint32_t b = w[i + 3];
            if (b == NVMTL_ADDRESS_BINDING_NUMBER) out[NVMTL_ADDRESS_BINDING >> 6] |= 1ull << (NVMTL_ADDRESS_BINDING & 63);
            else if (b < NVMTL_ADDRESS_BINDING) out[b >> 6] |= 1ull << (b & 63);
        }
        i += wc;
    }
    return 1;
}
#endif
