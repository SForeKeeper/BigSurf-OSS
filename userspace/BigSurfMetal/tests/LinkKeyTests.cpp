#include <cassert>
#include <cstdint>
#include <cstring>
#include <utility>
#include "../plugin/nvmtl_link_key.h"

static const uint8_t c1[] = {1}, c2[] = {2, 0, 0, 0}, c2b[] = {2, 0, 1, 0};

struct Link {
    uint8_t kernel[32] = {7};
    const char *stage = "fragment", *name = "custom_effect_fragment";
    nvmtl_link_cand cand[2] = {{"custom_fn", {1}, "glow_v1"}, {"helper", {2}, ""}};
    nvmtl_link_const k[2] = {{3, 1, c1}, {9, 4, c2}};
    void key(uint8_t out[32]) { nvmtl_link_key(kernel, stage, name, cand, 2, k, 2, out); }
};
static bool same(Link a, Link b) {
    uint8_t x[32], y[32]; a.key(x); b.key(y); return !memcmp(x, y, 32);
}

int main() {
    Link base;
    {   // The same link gives the same key; the order of candidates and constants does not matter.
        assert(same(base, base));
        Link r = base; std::swap(r.cand[0], r.cand[1]); std::swap(r.k[0], r.k[1]);
        assert(same(base, r));
    }
    {   // Each input changes the key.
        Link l = base; l.k[1].bytes = c2b; assert(!same(base, l));
        l = base; l.k[0].index = 4; assert(!same(base, l));
        l = base; l.stage = "vertex"; assert(!same(base, l));
        l = base; l.name = "primitive_custom_fragment"; assert(!same(base, l));
        l = base; l.cand[0].digest[31] = 1; assert(!same(base, l));
        l = base; l.cand[0].spec = "clampToEdges_v1"; assert(!same(base, l));
        l = base; l.cand[0].symbol = "custom_fn2"; assert(!same(base, l));
        l = base; l.kernel[5] = 9; assert(!same(base, l));
    }
    {   // Field boundaries are kept: moving a byte from stage to name changes the key.
        Link a = base, b = base; a.stage = "ab"; a.name = "c"; b.stage = "a"; b.name = "bc"; assert(!same(a, b));
    }
    {   // No candidates and no constants is a valid key, distinct from one candidate.
        uint8_t k0[32] = {}, x[32], y[32];
        nvmtl_link_key(k0, "fragment", "f", nullptr, 0, nullptr, 0, x);
        nvmtl_link_cand c = {"s", {}, ""};
        nvmtl_link_key(k0, "fragment", "f", &c, 1, nullptr, 0, y);
        assert(memcmp(x, y, 32));
    }
    return 0;
}
