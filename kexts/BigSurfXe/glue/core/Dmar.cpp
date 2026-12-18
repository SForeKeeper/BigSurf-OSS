// SPDX-License-Identifier: MIT
#include "Dmar.hpp"

namespace bsxe {

namespace {
uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t le64(const uint8_t *p) { return le32(p) | (static_cast<uint64_t>(le32(p + 4)) << 32); }

constexpr uint16_t kTypeDrhd = 0;
constexpr uint8_t kScopeEndpoint = 1;
}  // namespace

int parseDmar(const uint8_t *t, size_t size, DmarInfo &out) {
    byteZero(&out, sizeof out);
    out.gfxUnit = -1;
    if (!t || size < kDmarHeaderBytes) return -kEINVAL;
    if (t[0] != 'D' || t[1] != 'M' || t[2] != 'A' || t[3] != 'R') return -kEINVAL;
    const uint32_t length = le32(t + 4);
    if (length < kDmarHeaderBytes || length > size) return -kEINVAL;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < length; ++i) sum = static_cast<uint8_t>(sum + t[i]);
    if (sum != 0) return -kEINVAL;
    out.hostAddressWidth = t[36];
    out.flags = t[37];

    uint32_t off = kDmarHeaderBytes;
    while (off < length) {
        if (length - off < 4) return -kEINVAL;
        const uint16_t type = le16(t + off);
        const uint16_t slen = le16(t + off + 2);
        if (slen < 4 || slen > length - off) return -kEINVAL;
        ++out.structureCount;
        if (type == kTypeDrhd) {
            if (slen < 16) return -kEINVAL;
            DmarUnit u{};
            u.flags = t[off + 4];
            u.segment = le16(t + off + 6);
            u.base = le64(t + off + 8);
            uint32_t s = off + 16;
            const uint32_t send = off + slen;
            while (s < send) {
                if (send - s < 2) return -kEINVAL;
                const uint8_t stype = t[s];
                const uint8_t sl = t[s + 1];
                if (sl < 6 || sl > send - s || ((sl - 6) & 1)) return -kEINVAL;
                ++u.scopes;
                const uint8_t bus = t[s + 5];
                const unsigned pathEntries = (sl - 6) / 2u;
                if (stype == kScopeEndpoint && u.segment == 0 && bus == 0 && pathEntries == 1 &&
                    t[s + 6] == 2 && t[s + 7] == 0) {
                    if (u.gfx) return -kEINVAL;
                    u.gfx = true;
                }
                s += sl;
            }
            if (u.gfx) {
                if (out.gfxUnit >= 0) return -kEINVAL;
                if (out.unitCount < kDmarMaxUnits) out.gfxUnit = static_cast<int>(out.unitCount);
            }
            if (out.unitCount < kDmarMaxUnits) out.units[out.unitCount] = u;
            ++out.unitCount;
        }
        off += slen;
    }
    return 0;
}

}  // namespace bsxe
