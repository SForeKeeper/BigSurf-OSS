#pragma once
// Passive readout (#676): who XNU thinks owns a window of physical pages.
//
// Every pmap_recycle_page panic since 2026-11-14 frees a page in 0x140000-0x14000c, and the pv
// records at those panics show the window's pages held by two unrelated owners at once (a zone
// page that a user object also frees, a kernel run whose pages are also scattered user pages).
// That is what two vm_page records for one physical page do. Two ways XNU can make them:
//   - two pmap_memory_regions[] entries (built from the EFI memory map in i386_vm_init) cover the
//     same pages, so pmap_next_page/pmap_next_page_hi hand them out twice;
//   - vm_pages[] holds two entries for the page (the array is in pmap_next_page order and x86
//     requires increasing physical page numbers in it; a descent marks pages handed out twice).
// This header reads both, for kern.bigsurf_watchdog.vm_owner. Pure: the kernel glue supplies the
// copies (ml_nofault_copy); the host tests run it over fake tables.
//
// Layout of kernel 25G241 (UUID 1291D44A, the KDK kernel):
//   pmap_memory_region_t, 0x28 bytes (pmap_next_page at ffffff80003e0790 indexes regions*0x28 and
//   reads alloc_up 0x4, alloc_down 0x8, alloc_frag_up 0xc, alloc_frag_down 0x10; osfmk/i386/pmap.h):
//     base 0x0, alloc_up 0x4, alloc_down 0x8, alloc_frag_up 0xc, alloc_frag_down 0x10, end 0x14,
//     type 0x18, attribute 0x20; pmap_memory_regions[] holds 128 (0x1400 bytes).
//   vm_pages[] entry, 0x38 bytes (pmap_startup's inlined vm_page_init at ffffff8000377d64 steps by
//   0x38 and stores the page number at 0x30): vmp_object (packed) 0x1c, vmp_offset 0x20,
//   vmp_wire_count 0x28, vmp_q_state low nibble of 0x2a (0 not on a queue, 1 wired, 2 compressor,
//   3 free, 10 active, 11 inactive internal; osfmk/vm/vm_page.h), vmp_phys_page 0x30.
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "EfiMap.hpp"  // bsw::pairOverlaps

namespace bsw {
namespace vmown {

constexpr uintptr_t RegionStride = 0x28;
constexpr uint32_t MaxRegions = 128;
constexpr uintptr_t PageStride = 0x38;
constexpr uintptr_t PageObject = 0x1c, PageOffset = 0x20, PageWire = 0x28, PageQState = 0x2a, PagePhys = 0x30;
constexpr uint32_t MaxWindow = 64;
constexpr unsigned HitsKept = 2;

struct Region {
    uint32_t base = 0, allocUp = 0, allocDown = 0, fragUp = 0, fragDown = 0, end = 0, type = 0;
    uint64_t attribute = 0;
};

struct Hit {
    uint32_t index = 0;
    uint32_t object = 0;   // packed vmp_object as stored
    uint64_t offset = 0;
    uint16_t wire = 0;
    uint8_t qstate = 0;
};

struct WindowPage {
    uint32_t hits = 0;     // vm_pages[] entries whose vmp_phys_page is this page
    Hit kept[HitsKept];
};

struct Scan {
    bool complete = false;     // every entry in [0, count) was read
    uint32_t scanned = 0;
    uint32_t descents = 0;     // entries whose page number is not above the previous one
    uint32_t firstDescent = 0, descPrev = 0, descCur = 0;
};

template <class T> T field(const uint8_t *p, uintptr_t off) {
    T v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

inline Region decodeRegion(const uint8_t *p) {
    Region r;
    r.base = field<uint32_t>(p, 0x0);
    r.allocUp = field<uint32_t>(p, 0x4);
    r.allocDown = field<uint32_t>(p, 0x8);
    r.fragUp = field<uint32_t>(p, 0xc);
    r.fragDown = field<uint32_t>(p, 0x10);
    r.end = field<uint32_t>(p, 0x14);
    r.type = field<uint32_t>(p, 0x18);
    r.attribute = field<uint64_t>(p, 0x20);
    return r;
}

// Reads min(count, max, MaxRegions) regions; -1 when one cannot be read.
template <class Mem> int readRegions(Mem &mem, uintptr_t regions, uint32_t count, Region *out, uint32_t max) {
    if (count > MaxRegions) count = MaxRegions;
    if (count > max) count = max;
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t raw[RegionStride];
        if (!mem.copy(regions + i * RegionStride, raw, sizeof(raw))) return -1;
        out[i] = decodeRegion(raw);
    }
    return int(count);
}

inline bool covers(const Region &r, uint32_t pn) { return r.base <= pn && pn <= r.end; }

// Pages of [base, base+n) that lie in more than one region.
inline uint32_t sharedPages(const Region *r, int count, uint32_t base, uint32_t n) {
    uint32_t shared = 0;
    for (uint32_t pn = base; pn - base < n; ++pn) {
        int c = 0;
        for (int i = 0; i < count; ++i) c += covers(r[i], pn);
        shared += c > 1;
    }
    return shared;
}

// Every pair of regions that share pages (inclusive [base, end]); keeps the first max pairs.
inline uint32_t regionOverlaps(const Region *r, int count, Overlap *out, uint32_t max) {
    return pairOverlaps(
        count < 0 ? 0 : uint32_t(count),
        [r](uint32_t k, uint64_t &first, uint64_t &last) {
            if (r[k].end < r[k].base) return false;
            first = r[k].base;
            last = r[k].end;
            return true;
        },
        out, max);
}

// One linear pass over vm_pages[] in chunks of whole entries: counts the entries naming each page
// of the window and every descent of the page number. chunk holds chunkBytes >= PageStride.
template <class Mem>
Scan scanPages(Mem &mem, uintptr_t vmPages, uint32_t count, uint32_t base, uint32_t n, WindowPage *out,
               uint8_t *chunk, size_t chunkBytes) {
    Scan s;
    if (n > MaxWindow) n = MaxWindow;
    for (uint32_t i = 0; i < n; ++i) out[i] = WindowPage{};
    const uint32_t perChunk = uint32_t(chunkBytes / PageStride);
    if (!vmPages || perChunk == 0) return s;
    uint32_t prev = 0;
    for (uint32_t i = 0; i < count;) {
        const uint32_t take = count - i < perChunk ? count - i : perChunk;
        if (!mem.copy(vmPages + uintptr_t(i) * PageStride, chunk, size_t(take) * PageStride)) return s;
        for (uint32_t j = 0; j < take; ++j, ++i) {
            const uint8_t *e = chunk + size_t(j) * PageStride;
            const uint32_t pn = field<uint32_t>(e, PagePhys);
            if (i > 0 && pn <= prev) {
                if (s.descents++ == 0) { s.firstDescent = i; s.descPrev = prev; s.descCur = pn; }
            }
            prev = pn;
            if (pn - base >= n) continue;
            WindowPage &w = out[pn - base];
            if (w.hits < HitsKept) {
                Hit &h = w.kept[w.hits];
                h.index = i;
                h.object = field<uint32_t>(e, PageObject);
                h.offset = field<uint64_t>(e, PageOffset);
                h.wire = field<uint16_t>(e, PageWire);
                h.qstate = uint8_t(field<uint8_t>(e, PageQState) & 0xf);
            }
            ++w.hits;
        }
        s.scanned = i;
    }
    s.complete = true;
    return s;
}

}  // namespace vmown
}  // namespace bsw
