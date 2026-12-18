#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
#include "../plugin/nvmtl_lk2.h"

static std::vector<uint8_t> image(const std::vector<uint8_t> &spv, const char *air) {
    std::vector<uint8_t> f(nvmtl_lk2_size((uint32_t)spv.size(), (uint32_t)strlen(air)));
    nvmtl_lk2_pack(f.data(), spv.data(), (uint32_t)spv.size(), air, (uint32_t)strlen(air));
    return f;
}
static int unpack(const std::vector<uint8_t> &f, size_t len) {
    const uint8_t *s; const char *a; uint32_t sl, al;
    return nvmtl_lk2_unpack(f.data(), len, &s, &sl, &a, &al);
}

int main() {
    std::vector<uint8_t> spv(24, 0xab);
    const uint32_t magic = 0x07230203u; memcpy(spv.data(), &magic, 4);
    const char *air = "define void @f() { ret void }";
    {   // Round trip.
        std::vector<uint8_t> f = image(spv, air);
        const uint8_t *s; const char *a; uint32_t sl, al;
        assert(nvmtl_lk2_unpack(f.data(), f.size(), &s, &sl, &a, &al));
        assert(sl == spv.size() && !memcmp(s, spv.data(), sl));
        assert(al == strlen(air) && !memcmp(a, air, al));
        assert(nvmtl_lk2_accept(f.data(), f.size()));
    }
    {   // Truncated anywhere, including at the header and section boundaries, or with a byte too many.
        std::vector<uint8_t> f = image(spv, air);
        for (size_t len = 0; len < f.size(); ++len) assert(!unpack(f, len));
        std::vector<uint8_t> g = f; g.push_back(0); assert(!unpack(g, g.size()));
    }
    {   // Wrong magic; SPIR-V without its magic word; SPIR-V length not a multiple of 4; no AIR.
        std::vector<uint8_t> f = image(spv, air); f[0] = 'X'; assert(!unpack(f, f.size()));
        std::vector<uint8_t> bad = spv; bad[0] = 0; f = image(bad, air); assert(!unpack(f, f.size()));
        std::vector<uint8_t> odd = spv; odd.push_back(0); odd.push_back(0); f = image(odd, air); assert(!unpack(f, f.size()));
        f = image(spv, ""); assert(!unpack(f, f.size()));
    }
    {   // Lengths that exceed the file.
        std::vector<uint8_t> f = image(spv, air); uint32_t big = 0xfffffff0u; memcpy(&f[12], &big, 4);
        assert(!unpack(f, f.size()));
    }
    assert(!nvmtl_lk2_unpack(nullptr, 0, nullptr, nullptr, nullptr, nullptr));
    return 0;
}
