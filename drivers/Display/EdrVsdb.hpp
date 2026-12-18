// CoreDisplay 25G241 InstallDisplayIDEXT enables Intel's type-1 EDR packet route only for an Apple DisplayID block
// with tag 0x7e, OUI 00-10-fa, type 5, version 1 and SDP type 1. AppleCLCD2 publishes the Studio Display XDR's
// native tag-0x7f type-5/version-1/SDP-type-2 declaration instead. A native SDP declaration is authoritative: adding
// a second, conflicting type changes the protocol macOS selects and can send a packet the sink did not advertise.
// These plain helpers inspect or add the legacy type-1 block without IOKit.
#pragma once
#include <stdint.h>
#include <string.h>

namespace edrvsdb {
constexpr unsigned kBlockBytes = 19;          // 3 header + 16 payload
constexpr uint16_t kMinNits = 4, kDefaultMaxNits = 600;
constexpr uint8_t kMaxDimming = 255, kMinDimming = 84;   // 1.0 and 0.33

// cd/m2 (1..4095) in CoreDisplay's encoding as {lo, hi}.
inline void encode(uint16_t nits, uint8_t *out)
{
    unsigned k = 0;
    while (k < 11 && (2u << k) <= nits) ++k;                  // 2^k <= nits < 2^(k+1)
    const unsigned m = nits ? (unsigned(nits) << (12 - k)) - 4096 : 0;
    const unsigned e = nits ? k + 4 : 0;
    out[0] = uint8_t(m); out[1] = uint8_t(e << 4 | (m >> 8));
}

inline bool appleOui(const uint8_t *b) { return (b[0] == 0x00 && b[1] == 0x10 && b[2] == 0xfa) || (b[0] == 0xfa && b[1] == 0x10 && b[2] == 0x00); }

constexpr uint8_t kConflictingSdpTypes = 0xff;
struct Section {
    uint8_t *ext;
    unsigned bytes, used;
    bool type5, sdpBlock;
    uint8_t nativeSdpType, legacySdpType;
};
// One DisplayID extension block (tag 0x70): its section length, used data bytes and Apple EDR declarations. The
// native tag is 0x7f; the legacy Intel/CoreDisplay block is tag 0x7e. False means the section is malformed.
inline bool scan(uint8_t *ext, Section &s)
{
    s = Section{ext, ext[2], 0, false, false, 0, 0};
    if (ext[0] != 0x70 || s.bytes > 121) return false;
    const uint8_t *d = ext + 5;
    unsigned i = 0;
    while (i + 3 <= s.bytes) {
        const uint8_t tag = d[i], revision = d[i + 1], len = d[i + 2];
        if (!tag && !len) break;
        if (i + 3 + len > s.bytes) return false;
        const uint8_t *payload = d + i + 3;
        if (len >= 4 && appleOui(payload)) {
            const bool type5 = payload[3] == 5;
            if (tag == 0x7f && revision == 0 && type5) {
                s.type5 = true;
                if (len >= 6 && payload[4] == 1) s.nativeSdpType = payload[5];
            }
            if (tag == 0x7e) {
                s.sdpBlock = true;
                if (revision == 0 && len >= 6 && type5 && payload[4] == 1) s.legacySdpType = payload[5];
            }
        }
        i += 3u + len;
    }
    s.used = i;
    return true;
}

inline uint8_t mergedType(uint8_t current, uint8_t next)
{
    if (!next) return current;
    if (!current || current == next) return next;
    return kConflictingSdpTypes;
}

// The Apple SDP type declared anywhere in the EDID. A conflict is distinct from no declaration so callers refuse
// transmission rather than treating two incompatible declarations as a legacy sink.
inline uint8_t declaredSdpType(const uint8_t *edid, unsigned bytes)
{
    if (!edid || bytes < 256 || bytes % 128) return 0;
    uint8_t type = 0;
    for (unsigned b = 128; b < bytes; b += 128) {
        if (edid[b] != 0x70) continue;
        Section s;
        if (!scan(const_cast<uint8_t *>(edid + b), s)) continue;
        type = mergedType(type, s.nativeSdpType);
        type = mergedType(type, s.legacySdpType);
    }
    return type;
}

inline uint8_t sum(const uint8_t *p, unsigned n) { uint8_t v = 0; for (unsigned i = 0; i < n; ++i) v = uint8_t(v + p[i]); return v; }

// Adds the legacy type-1 block only when the Apple display has a type-5 block but declares no native SDP type and
// has no legacy block already. The target extension must have free padding or room below the 121-byte section limit.
// The DisplayID section checksum and EDID block checksum are recomputed; every other byte stays unchanged.
inline bool add(uint8_t *edid, unsigned bytes, uint16_t maxNits)
{
    if (!edid || bytes < 256 || bytes % 128 || edid[8] != 0x06 || edid[9] != 0x10 || !maxNits || maxNits > 4095) return false;
    Section target{};
    bool found = false;
    for (unsigned b = 128; b < bytes; b += 128) {
        Section s;
        if (edid[b] != 0x70 || !scan(edid + b, s)) continue;
        if (s.sdpBlock || s.nativeSdpType) return false;
        if (s.type5 && !found) { target = s; found = true; }
    }
    if (!found || target.used + kBlockBytes > 121) return false;
    uint8_t *sec = target.ext + 1;                  // version, bytes, product type, extension count, data, checksum
    const unsigned bytesAfter = target.used + kBlockBytes > target.bytes ? target.used + kBlockBytes : target.bytes;
    for (unsigned i = 4 + target.used; i < 4 + bytesAfter && i < 4 + target.bytes; ++i)
        if (sec[i]) return false;                   // the padding must be free
    uint8_t *blk = sec + 4 + target.used;
    memset(sec + 4 + target.used, 0, 127 - 1 - 4 - target.used);   // padding, old checksum and the EDID checksum
    const uint8_t head[9] = {0x7e, 0x00, 0x10, 0x00, 0x10, 0xfa, 0x05, 0x01, 0x01};
    memcpy(blk, head, sizeof head);
    encode(kMinNits, blk + 9);
    encode(maxNits, blk + 11);
    blk[13] = kMaxDimming; blk[14] = kMinDimming;
    encode(1, blk + 15); encode(1, blk + 17);       // contrast enhancement 1.0 .. 1.0
    sec[1] = uint8_t(bytesAfter);
    sec[4 + bytesAfter] = uint8_t(0x100 - sum(sec, 4 + bytesAfter));
    target.ext[127] = uint8_t(0x100 - sum(target.ext, 127));
    return true;
}

// bigsurf-edr-vsdb: 1 selects the historical 600 cd/m2 ceiling; 100..4095 selects that ceiling; other values are off.
// A sink that declares any native SDP type is never modified, so leaving the switch set is harmless for type-2 XDRs.
inline uint16_t maxNitsFromSwitch(int value)
{
    if (value == 1) return kDefaultMaxNits;
    return value >= 100 && value <= 4095 ? uint16_t(value) : 0;
}
}
