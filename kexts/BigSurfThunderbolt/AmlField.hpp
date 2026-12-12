// #966: where a firmware variable lives, read from the platform's own ACPI tables (BigSurfThunderbolt's readout).
//
// The values that say what the firmware decided before macOS started (\U4CM, \IOMB, ...) are fields of the
// firmware's NVS OperationRegions. AppleACPIPlatform evaluates an object by a single name segment on the ACPI
// device whose scope holds it; the root scope has no such device, and absolute paths ("\U4CM") are refused (run
// 1121l: every one read back unread). The tables say where each field is, so it is read from memory instead:
//
//   DefOpRegion := 5B 80 NameString RegionSpace RegionOffset RegionLen
//   DefField    := 5B 81 PkgLength NameString FieldFlags FieldList
//   FieldList   := NamedField (NameSeg PkgLength) | ReservedField (00 PkgLength) | AccessField (01 type attrib) |
//                  ExtendedAccessField (03 type attrib length) ...            (ACPI 6.5, 20.2.5.2)
//   DefName     := 08 NameString DataRefObject
//
// field() finds the Field declaration that names the variable and adds up the bit lengths before it;
// regionBase() finds that region's SystemMemory address, a constant or a Name holding one (ITNV at ITNB, TCNV at
// TCNB). A candidate that does not parse to its package end is a 5B 81 inside other data and is skipped. A
// region whose offset is computed (a method call) is not found.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace bstb {
namespace aml {
struct Field {
    char region[5] = {0, 0, 0, 0, 0};
    uint64_t bitOffset = 0;
    uint32_t bitWidth = 0;
};

inline bool nameSeg(const uint8_t *t, size_t n, size_t at) {
    if (at + 4 > n) return false;
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t c = t[at + i];
        const bool lead = (c >= 'A' && c <= 'Z') || c == '_';
        if (!(lead || (i && c >= '0' && c <= '9'))) return false;
    }
    return true;
}

// PkgLength: the count of following bytes in bits 7:6 of the lead byte.
inline bool pkgLength(const uint8_t *t, size_t n, size_t at, size_t &length, size_t &used) {
    if (at >= n) return false;
    const unsigned more = t[at] >> 6;
    if (at + more >= n) return false;
    used = 1 + more;
    if (!more) {
        length = t[at] & 0x3f;
        return true;
    }
    length = t[at] & 0x0f;
    for (unsigned i = 0; i < more; ++i) length |= size_t(t[at + 1 + i]) << (4 + 8 * i);
    return true;
}

// NameString: root and parent prefixes, then one segment, two (2E) or a counted list (2F). `last` is where the
// final segment starts, `next` the byte after the string.
inline bool nameString(const uint8_t *t, size_t n, size_t at, size_t &last, size_t &next) {
    while (at < n && (t[at] == '\\' || t[at] == '^')) ++at;
    if (at >= n) return false;
    size_t segments = 1;
    if (t[at] == 0x2e) {
        segments = 2;
        ++at;
    } else if (t[at] == 0x2f) {
        if (at + 1 >= n || !t[at + 1]) return false;
        segments = t[at + 1];
        at += 2;
    }
    for (size_t i = 0; i < segments; ++i)
        if (!nameSeg(t, n, at + 4 * i)) return false;
    last = at + 4 * (segments - 1);
    next = at + 4 * segments;
    return true;
}

inline bool same(const uint8_t *t, size_t at, const char *name) {
    return t[at] == uint8_t(name[0]) && t[at + 1] == uint8_t(name[1]) && t[at + 2] == uint8_t(name[2]) &&
           t[at + 3] == uint8_t(name[3]);
}

// An integer constant: ZeroOp, OneOp, Byte, Word, DWord or QWord prefix.
inline bool constant(const uint8_t *t, size_t n, size_t at, uint64_t &value, size_t &next) {
    if (at >= n) return false;
    unsigned bytes = 0;
    switch (t[at]) {
    case 0x00: value = 0; next = at + 1; return true;
    case 0x01: value = 1; next = at + 1; return true;
    case 0x0a: bytes = 1; break;
    case 0x0b: bytes = 2; break;
    case 0x0c: bytes = 4; break;
    case 0x0e: bytes = 8; break;
    default: return false;
    }
    if (at + 1 + bytes > n) return false;
    value = 0;
    for (unsigned i = 0; i < bytes; ++i) value |= uint64_t(t[at + 1 + i]) << (8 * i);
    next = at + 1 + bytes;
    return true;
}

// The Field declaration in table `t` that names `name` (4 characters).
inline bool field(const uint8_t *t, size_t n, const char *name, Field &out) {
    for (size_t i = 0; i + 2 < n; ++i) {
        if (t[i] != 0x5b || t[i + 1] != 0x81) continue;
        size_t length = 0, used = 0, region = 0, p = 0;
        if (!pkgLength(t, n, i + 2, length, used) || length < used) continue;
        const size_t end = i + 2 + length;
        if (end > n || !nameString(t, end, i + 2 + used, region, p) || p >= end) continue;
        ++p;  // FieldFlags
        uint64_t bit = 0;
        Field found;
        bool have = false, valid = true;
        while (valid && p < end) {
            size_t bits = 0;
            if (t[p] == 0x00) {
                valid = pkgLength(t, end, p + 1, bits, used);
                p += 1 + used;
            } else if (t[p] == 0x01) {
                p += 3;
                continue;
            } else if (t[p] == 0x03) {
                p += 4;
                continue;
            } else if (nameSeg(t, end, p)) {
                valid = pkgLength(t, end, p + 4, bits, used);
                if (valid && !have && same(t, p, name)) {
                    have = true;
                    found.bitOffset = bit;
                    found.bitWidth = uint32_t(bits);
                    for (unsigned k = 0; k < 4; ++k) found.region[k] = char(t[region + k]);
                }
                p += 4 + used;
            } else {
                valid = false;
            }
            bit += bits;
        }
        if (valid && p == end && have) {
            out = found;
            return true;
        }
    }
    return false;
}

// Name (NAME, constant) in table `t`.
inline bool nameConstant(const uint8_t *t, size_t n, const char *name, uint64_t &value) {
    for (size_t i = 0; i + 6 <= n; ++i) {
        size_t last = 0, next = 0, end = 0;
        if (t[i] != 0x08 || !nameString(t, n, i + 1, last, next) || next != last + 4 || !same(t, last, name)) continue;
        if (constant(t, n, next, value, end)) return true;
    }
    return false;
}

// What OperationRegion (REGION, SystemMemory, offset, length) in table `t` gives as its offset: a constant
// (named false) or the Name that holds it (named true, `holder` set). The caller resolves the Name with
// nameConstant() over all tables.
inline bool regionBase(const uint8_t *t, size_t n, const char *region, uint64_t &base, bool &named, char holder[5]) {
    for (size_t i = 0; i + 8 <= n; ++i) {
        size_t last = 0, next = 0, end = 0;
        if (t[i] != 0x5b || t[i + 1] != 0x80 || !nameString(t, n, i + 2, last, next) || !same(t, last, region)) continue;
        if (next >= n || t[next] != 0x00) continue;  // RegionSpace: SystemMemory
        if (constant(t, n, next + 1, base, end)) {
            named = false;
            return true;
        }
        size_t holderAt = 0;
        if (!nameString(t, n, next + 1, holderAt, end)) continue;
        for (unsigned k = 0; k < 4; ++k) holder[k] = char(t[holderAt + k]);
        holder[4] = 0;
        named = true;
        return true;
    }
    return false;
}

// One table as the caller holds it.
struct Table {
    const uint8_t *bytes;
    size_t length;
};

// The physical address and width of firmware variable `name`: its Field in any table, that region's base in
// any table. Only byte-aligned fields of 1 to 8 bytes are given.
inline bool locate(const Table *tables, size_t count, const char *name, uint64_t &address, uint32_t &bytes) {
    for (size_t a = 0; a < count; ++a) {
        Field f;
        if (!field(tables[a].bytes, tables[a].length, name, f)) continue;
        if (f.bitOffset % 8 || f.bitWidth % 8 || !f.bitWidth || f.bitWidth > 64) return false;
        for (size_t b = 0; b < count; ++b) {
            uint64_t base = 0;
            bool named = false;
            char holder[5] = {0, 0, 0, 0, 0};
            if (!regionBase(tables[b].bytes, tables[b].length, f.region, base, named, holder)) continue;
            if (named) {
                bool resolved = false;
                for (size_t c = 0; c < count && !resolved; ++c)
                    resolved = nameConstant(tables[c].bytes, tables[c].length, holder, base);
                if (!resolved) return false;
            }
            address = base + f.bitOffset / 8;
            bytes = f.bitWidth / 8;
            return true;
        }
        return false;
    }
    return false;
}
}  // namespace aml
}  // namespace bstb
