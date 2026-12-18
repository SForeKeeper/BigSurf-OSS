// Host tests for the vm_owner readout (VmOwner.hpp, #676) over fake pmap_memory_regions[] and
// vm_pages[] tables laid out as kernel 25G241 lays them out.
#include "../VmOwner.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bsw::vmown;

struct FakeMem {
    std::set<uintptr_t> unreadable;  // first byte of a copy that fails (ml_nofault_copy short read)
    unsigned copies = 0;
    bool copy(uintptr_t src, void *dst, size_t n) {
        ++copies;
        for (uintptr_t a : unreadable)
            if (a >= src && a < src + n) return false;
        memcpy(dst, reinterpret_cast<const void *>(src), n);
        return true;
    }
};

static void putRegion(std::vector<uint8_t> &t, uint32_t i, uint32_t base, uint32_t up, uint32_t down, uint32_t end) {
    uint8_t *p = t.data() + i * RegionStride;
    const uint32_t v[6] = {base, up, down, end + 1, end, end};  // empty fragment: frag_up > frag_down
    memcpy(p, v, sizeof(v));
    const uint32_t type = 7;
    const uint64_t attr = 0xf;
    memcpy(p + 0x18, &type, 4);
    memcpy(p + 0x20, &attr, 8);
}

static void putPage(std::vector<uint8_t> &t, uint32_t i, uint32_t pn, uint32_t object, uint8_t q, uint16_t wire) {
    uint8_t *p = t.data() + size_t(i) * PageStride;
    memset(p, 0xa5, PageStride);
    const uint64_t offset = uint64_t(i) << 12;
    memcpy(p + PageObject, &object, 4);
    memcpy(p + PageOffset, &offset, 8);
    memcpy(p + PageWire, &wire, 2);
    p[PageQState] = uint8_t(0x80 | q);  // bit 7 is vmp_canonical, outside the nibble
    memcpy(p + PagePhys, &pn, 4);
}

static void regionsDecodeAndOverlap() {
    std::vector<uint8_t> t(4 * RegionStride);
    putRegion(t, 0, 0x100, 0x180, 0x1ff, 0x1ff);
    putRegion(t, 1, 0x104400, 0x104400, 0x13ffff, 0x14000f);  // window at the top of region 1
    putRegion(t, 2, 0x140000, 0x140010, 0x87f7fe, 0x87f7fe);  // region 2 starts inside region 1
    FakeMem mem;
    Region r[MaxRegions];
    CHECK(readRegions(mem, uintptr_t(t.data()), 3, r, MaxRegions) == 3);
    CHECK(r[1].base == 0x104400 && r[1].allocDown == 0x13ffff && r[1].end == 0x14000f);
    CHECK(r[1].fragUp == 0x140010 && r[1].fragDown == 0x14000f && r[1].type == 7 && r[1].attribute == 0xf);
    CHECK(sharedPages(r, 3, 0x140000, 16) == 16);
    CHECK(sharedPages(r, 3, 0x140010, 16) == 0);
    CHECK(sharedPages(r, 2, 0x140000, 16) == 0);
    // count clamps to the caller's buffer and to the table size; a failed copy is reported.
    CHECK(readRegions(mem, uintptr_t(t.data()), 1000, r, 2) == 2);
    mem.unreadable.insert(uintptr_t(t.data()) + RegionStride);
    CHECK(readRegions(mem, uintptr_t(t.data()), 3, r, MaxRegions) == -1);
}

static void regionOverlapPairs() {
    // r1 0x104400-0x87f7ff with r2 0x140000-0x14000c inside it, as on the Surface, plus r3 sharing
    // r1's last page; r0 and r4 touch r1 and r3 end to end and share nothing.
    std::vector<uint8_t> t(5 * RegionStride);
    putRegion(t, 0, 0x100, 0x100, 0x1043ff, 0x1043ff);
    putRegion(t, 1, 0x104400, 0x104400, 0x87f7ff, 0x87f7ff);
    putRegion(t, 2, 0x140000, 0x140000, 0x14000c, 0x14000c);
    putRegion(t, 3, 0x87f7ff, 0x87f7ff, 0x87f900, 0x87f900);
    putRegion(t, 4, 0x87f901, 0x87f901, 0x880000, 0x880000);
    FakeMem mem;
    Region r[MaxRegions];
    CHECK(readRegions(mem, uintptr_t(t.data()), 5, r, MaxRegions) == 5);
    bsw::Overlap o[8];
    CHECK(regionOverlaps(r, 5, o, 8) == 2);
    CHECK(o[0].i == 1 && o[0].j == 2 && o[0].first == 0x140000 && o[0].last == 0x14000c);
    CHECK(o[1].i == 1 && o[1].j == 3 && o[1].first == 0x87f7ff && o[1].last == 0x87f7ff);
    CHECK(regionOverlaps(r, 5, o, 1) == 2 && regionOverlaps(r, 2, o, 8) == 0 && regionOverlaps(r, -1, o, 8) == 0);
}

static void duplicateEntryFound() {
    // 40 ascending pages around the window, then two entries naming window pages a second time
    // (a later region handing out 0x140003 and 0x140004 again).
    const uint32_t n = 42;
    std::vector<uint8_t> t(n * PageStride);
    for (uint32_t i = 0; i < 40; ++i) putPage(t, i, 0x13fff0 + i, 0x1000 + i, 10, 0);
    putPage(t, 40, 0x140003, 0x2222, 3, 0);
    putPage(t, 41, 0x140004, 0x3333, 1, 2);
    FakeMem mem;
    WindowPage w[16];
    uint8_t chunk[PageStride * 5 + 7];  // not a multiple of the stride
    const Scan s = scanPages(mem, uintptr_t(t.data()), n, 0x140000, 16, w, chunk, sizeof(chunk));
    CHECK(s.complete && s.scanned == n);
    CHECK(s.descents == 1 && s.firstDescent == 40 && s.descPrev == 0x140017 && s.descCur == 0x140003);
    CHECK(w[0].hits == 1 && w[0].kept[0].index == 0x10 && w[0].kept[0].object == 0x1010);
    CHECK(w[0].kept[0].qstate == 10 && w[0].kept[0].offset == uint64_t(0x10) << 12);
    CHECK(w[3].hits == 2 && w[3].kept[1].index == 40 && w[3].kept[1].object == 0x2222 && w[3].kept[1].qstate == 3);
    CHECK(w[4].hits == 2 && w[4].kept[1].wire == 2 && w[4].kept[1].qstate == 1);
    for (unsigned i = 5; i < 16; ++i) CHECK(w[i].hits == 1);
    CHECK(mem.copies == (n + 4) / 5);
}

static void cleanTableAndLimits() {
    const uint32_t n = 100;
    std::vector<uint8_t> t(n * PageStride);
    for (uint32_t i = 0; i < n; ++i) putPage(t, i, 0x200 + 3 * i, 0, 3, 0);
    FakeMem mem;
    WindowPage w[MaxWindow];
    uint8_t chunk[PageStride * 16];
    Scan s = scanPages(mem, uintptr_t(t.data()), n, 0x200, 6, w, chunk, sizeof(chunk));
    CHECK(s.complete && s.descents == 0);
    CHECK(w[0].hits == 1 && w[1].hits == 0 && w[2].hits == 0 && w[3].hits == 1);
    // a page number below the window does not wrap into it
    s = scanPages(mem, uintptr_t(t.data()), n, 0x203, 1, w, chunk, sizeof(chunk));
    CHECK(w[0].hits == 1 && w[0].kept[0].index == 1);
    // a short read stops the scan and reports it incomplete with the entries read so far
    mem.unreadable.insert(uintptr_t(t.data()) + 40 * PageStride);
    s = scanPages(mem, uintptr_t(t.data()), n, 0x200, 6, w, chunk, sizeof(chunk));
    CHECK(!s.complete && s.scanned == 32);
    // no table, or a buffer smaller than one entry
    s = scanPages(mem, 0, n, 0x200, 6, w, chunk, sizeof(chunk));
    CHECK(!s.complete && s.scanned == 0);
    s = scanPages(mem, uintptr_t(t.data()), n, 0x200, 6, w, chunk, PageStride - 1);
    CHECK(!s.complete && s.scanned == 0);
}

int main() {
    regionsDecodeAndOverlap();
    regionOverlapPairs();
    duplicateEntryFound();
    cleanTableAndLimits();
    printf("VmOwnerTests: %u checks passed\n", checks);
    return 0;
}
