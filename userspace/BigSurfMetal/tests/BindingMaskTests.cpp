#include <cassert>
#include <cstdint>
#include <vector>
#include "../plugin/nvmtl_spirv_mask.h"

// A module of OpDecorate %id Binding b, one per number, between a SPIR-V header and an OpNop.
static std::vector<uint32_t> module(std::initializer_list<uint32_t> bindings) {
    std::vector<uint32_t> w = {0x07230203u, 0x00010300u, 0, 64, 0};
    uint32_t id = 1;
    for (uint32_t b : bindings) w.insert(w.end(), {(4u << 16) | 71u, id++, 33u, b});
    w.push_back((1u << 16) | 0u);
    return w;
}
static bool bit(const uint64_t m[4], unsigned i) { return (m[i >> 6] >> (i & 63)) & 1; }
static unsigned bits(const uint64_t m[4]) {
    unsigned n = 0;
    for (int k = 0; k < 4; k++) n += (unsigned)__builtin_popcountll(m[k]);
    return n;
}

int main() {
    {   // Buffer 0, texture 1 (33), sampler 1 (161) and the address table give exactly those slots.
        auto w = module({0, 33, 161, NVMTL_ADDRESS_BINDING_NUMBER});
        uint64_t m[4];
        assert(nvmtl_spirv_mask(w.data(), w.size() * 4, m) == 1);
        assert(bit(m, 0) && bit(m, 33) && bit(m, 161) && bit(m, NVMTL_ADDRESS_BINDING) && bits(m) == 4);
    }
    {   // [[color(0)]] (binding 192) is not a slot: same mask, success; it does not set the address table's slot 192.
        auto a = module({0, 33, 161});
        auto b = module({0, 192, 33, 199, 161, 300});
        uint64_t ma[4], mb[4];
        assert(nvmtl_spirv_mask(a.data(), a.size() * 4, ma) == 1);
        assert(nvmtl_spirv_mask(b.data(), b.size() * 4, mb) == 1);
        for (int k = 0; k < 4; k++) assert(ma[k] == mb[k]);
        assert(!bit(mb, NVMTL_ADDRESS_BINDING));
    }
    {   // Storage textures (480 + j) are not in the mask and do not fail it.
        auto w = module({5, NVMTL_STEX_BINDING_NUMBER, NVMTL_STEX_BINDING_NUMBER + NVMTL_NSTEX - 1});
        uint64_t m[4];
        assert(nvmtl_spirv_mask(w.data(), w.size() * 4, m) == 1 && bit(m, 5) && bits(m) == 1);
    }
    {   // A truncated module or a bad magic fails: the caller writes every slot.
        auto w = module({0, 33});
        uint64_t m[4];
        assert(nvmtl_spirv_mask(w.data(), (w.size() - 3) * 4, m) == 0);
        w[0] = 0;
        assert(nvmtl_spirv_mask(w.data(), w.size() * 4, m) == 0);
        assert(nvmtl_spirv_mask(nullptr, 0, m) == 0);
    }
    return 0;
}
