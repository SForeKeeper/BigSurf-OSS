#include <cassert>
#include <cstdint>
#include <initializer_list>
#include "../plugin/nvmtl_spirv_mask.h"
#include "../plugin/nvmtl_set_reuse.h"

struct Mask { uint64_t w[4] = {0, 0, 0, 0}; };
static Mask bits(std::initializer_list<unsigned> slots) {
    Mask m;
    for (unsigned s : slots) m.w[s >> 6] |= 1ull << (s & 63);
    return m;
}
static const unsigned TEX0 = NVMTL_NBUF, SAMP0 = NVMTL_NBUF + NVMTL_NTEX, ADDR = NVMTL_ADDRESS_BINDING;

static int decide(const Mask &pm, const Mask &lastw, const Mask &chg, int addr_dirty, int dyn = 1, int same_page = 1,
                  uint32_t hi = 0, uint32_t last_hi = 0, int live = 1) {
    nvmtl_set_reuse_in in = {pm.w, lastw.w, chg.w, hi, last_hi, ADDR, live, addr_dirty, dyn, same_page};
    return nvmtl_set_reuse(&in);
}

int main() {
    const Mask frag = bits({ADDR, TEX0, SAMP0}), vert = bits({ADDR, 0});
    {   // A slot the pipeline does not read changed: keep the set.
        assert(decide(frag, frag, bits({TEX0 + 5}), 0) == NVMTL_SET_KEEP);
        assert(decide(frag, frag, bits({}), 0) == NVMTL_SET_KEEP);
    }
    {   // A slot it reads changed: a new set that copies what the old one holds minus what changed.
        assert(decide(frag, frag, bits({TEX0}), 1) == NVMTL_SET_NEW);
        Mask cm;
        nvmtl_set_copy_mask(frag.w, bits({TEX0}).w, 0, NVMTL_STEX_BASE, NVMTL_NSTEX, cm.w);
        const Mask want = bits({ADDR, SAMP0});
        for (int k = 0; k < 4; k++) assert(cm.w[k] == want.w[k]);
    }
    {   // Only a buffer the stage reaches through the address table moved: keep the set, write a new table in the
        // same page; a full page, a storage-buffer table or a stage that reads that buffer's descriptor needs a new set.
        const Mask moved = bits({3}), pm = bits({ADDR, TEX0});
        assert(decide(pm, pm, moved, 1) == NVMTL_SET_KEEP_TABLE);
        assert(decide(pm, pm, moved, 1, 1, 0) == NVMTL_SET_NEW);
        assert(decide(pm, pm, moved, 1, 0, 1) == NVMTL_SET_NEW);
        assert(decide(bits({ADDR, 3}), bits({ADDR, 3}), moved, 1) == NVMTL_SET_NEW);
        // A stage without the table ignores its inputs.
        assert(decide(bits({TEX0}), bits({TEX0}), moved, 1) == NVMTL_SET_KEEP);
        assert(decide(vert, vert, bits({}), 1) == NVMTL_SET_KEEP_TABLE);
    }
    {   // The old set must hold every slot the pipeline reads, and its storage textures.
        assert(decide(frag, bits({ADDR, TEX0}), bits({}), 0) == NVMTL_SET_NEW);
        assert(decide(frag, frag, bits({}), 0, 1, 1, 3, 2) == NVMTL_SET_NEW);   // last_hi grows: new
        assert(decide(frag, frag, bits({}), 0, 1, 1, 2, 3) == NVMTL_SET_KEEP);  // last_hi shrinks: keep
        // Copy mask: storage textures below last_hi are copied, those above are not.
        Mask cm;
        const Mask held = bits({NVMTL_STEX_BASE + 4});
        nvmtl_set_copy_mask(held.w, bits({}).w, 2, NVMTL_STEX_BASE, NVMTL_NSTEX, cm.w);
        assert((cm.w[NVMTL_STEX_BASE >> 6] >> (NVMTL_STEX_BASE & 63)) & 1);
        assert((cm.w[(NVMTL_STEX_BASE + 1) >> 6] >> ((NVMTL_STEX_BASE + 1) & 63)) & 1);
        assert(!((cm.w[(NVMTL_STEX_BASE + 4) >> 6] >> ((NVMTL_STEX_BASE + 4) & 63)) & 1));
    }
    {   // A pipeline without a valid mask reads every slot: any change is a new set; no old set, no reuse.
        Mask all; for (int k = 0; k < 4; k++) all.w[k] = ~0ull;
        assert(decide(all, all, bits({TEX0 + 100}), 0) == NVMTL_SET_NEW);
        assert(decide(all, all, bits({}), 0) == NVMTL_SET_KEEP);
        assert(decide(frag, frag, bits({}), 0, 1, 1, 0, 0, 0) == NVMTL_SET_NEW);
    }
    return 0;
}
