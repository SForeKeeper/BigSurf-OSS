#include <cassert>
#include <cstdint>
#include <memory>
#include "../plugin/nvmtl_keyset.h"

int main() {
    {   // Add then has; an absent key is absent; a duplicate add takes no second slot.
        auto s = std::make_unique<nvmtl_keyset>();
        assert(!nvmtl_keyset_has(s.get(), 0x1234));
        assert(nvmtl_keyset_add(s.get(), 0x1234));
        assert(nvmtl_keyset_has(s.get(), 0x1234));
        assert(!nvmtl_keyset_has(s.get(), 0x1235));
        assert(nvmtl_keyset_add(s.get(), 0x1234));
        assert(s->count == 1);
        assert(nvmtl_keyset_add(s.get(), 0));   // key 0 is kept as 1
        assert(nvmtl_keyset_has(s.get(), 0));
    }
    {   // Fill to capacity: every member stays, a new key is refused, a member is still accepted.
        auto s = std::make_unique<nvmtl_keyset>();
        for (uint64_t i = 1; i <= NVMTL_KEYSET_N; ++i) assert(nvmtl_keyset_add(s.get(), i * 0x10001ull));
        assert(s->count == NVMTL_KEYSET_N);
        assert(!nvmtl_keyset_add(s.get(), 0xdeadbeefull));
        assert(!nvmtl_keyset_has(s.get(), 0xdeadbeefull));
        for (uint64_t i = 1; i <= NVMTL_KEYSET_N; ++i) assert(nvmtl_keyset_has(s.get(), i * 0x10001ull));
        assert(nvmtl_keyset_add(s.get(), 7 * 0x10001ull));
        assert(s->count == NVMTL_KEYSET_N);
    }
    {   // Keys that share a home slot are all found.
        auto s = std::make_unique<nvmtl_keyset>();
        uint64_t same[4]; unsigned n = 0;
        for (uint64_t k = 1; n < 4; ++k) if (nvmtl_keyset_home(k) == nvmtl_keyset_home(1)) same[n++] = k;
        for (uint64_t k : same) assert(nvmtl_keyset_add(s.get(), k));
        for (uint64_t k : same) assert(nvmtl_keyset_has(s.get(), k));
    }
    return 0;
}
