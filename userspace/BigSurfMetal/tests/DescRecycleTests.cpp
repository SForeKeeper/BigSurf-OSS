#include <cassert>
#include <cstdint>
#include "../plugin/nvmtl_desc_recycle.h"

static void *h(uintptr_t i) { return reinterpret_cast<void *>(i * 16); }

int main() {
    {   // Take from an empty list is 0.
        nvmtl_desc_recycle r{};
        void *out[32], *pool = nullptr;
        assert(nvmtl_desc_recycle_take(&r, 32, out, &pool) == 0);
    }
    {   // Put, then take returns the sets of one pool as one run; the other pool's sets come next.
        nvmtl_desc_recycle r{};
        assert(nvmtl_desc_recycle_put(&r, h(1), h(10)) && nvmtl_desc_recycle_put(&r, h(1), h(11)));
        assert(nvmtl_desc_recycle_put(&r, h(2), h(20)) && nvmtl_desc_recycle_put(&r, h(2), h(21)) && nvmtl_desc_recycle_put(&r, h(2), h(22)));
        void *out[32], *pool = nullptr;
        assert(nvmtl_desc_recycle_take(&r, 32, out, &pool) == 3 && pool == h(2));
        assert(out[0] == h(22) && out[1] == h(21) && out[2] == h(20));
        assert(nvmtl_desc_recycle_take(&r, 1, out, &pool) == 1 && pool == h(1) && out[0] == h(11));
        assert(nvmtl_desc_recycle_take(&r, 32, out, &pool) == 1 && pool == h(1) && out[0] == h(10));
        assert(nvmtl_desc_recycle_take(&r, 32, out, &pool) == 0);
        free(r.e);
    }
    {   // The cap refuses: the caller frees that set.
        nvmtl_desc_recycle r{};
        for (unsigned i = 0; i < NVMTL_DESC_RECYCLE_CAP; i++) assert(nvmtl_desc_recycle_put(&r, h(1), h(i + 1)));
        assert(!nvmtl_desc_recycle_put(&r, h(1), h(1)));
        assert(r.n == NVMTL_DESC_RECYCLE_CAP);
        void *out[32], *pool = nullptr;
        assert(nvmtl_desc_recycle_take(&r, 32, out, &pool) == 32 && r.n == NVMTL_DESC_RECYCLE_CAP - 32);
        assert(nvmtl_desc_recycle_put(&r, h(1), h(1)));
        free(r.e);
    }
    return 0;
}
