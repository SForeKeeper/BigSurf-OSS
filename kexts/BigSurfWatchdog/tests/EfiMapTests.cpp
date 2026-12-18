// Host tests for the efi_map readout (EfiMap.hpp, #676) over synthetic boot_args and EFI memory
// maps laid out as boot.efi/OpenCore pass them to kernel 25G241.
#include "../EfiMap.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <set>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bsw;
using namespace bsw::efimap;

struct FakeMem {
    std::set<uintptr_t> unreadable;  // first byte of a copy that fails (ml_nofault_copy short read)
    bool copy(uintptr_t src, void *dst, size_t n) {
        for (uintptr_t a : unreadable)
            if (a >= src && a < src + n) return false;
        memcpy(dst, reinterpret_cast<const void *>(src), n);
        return true;
    }
};

struct Entry {
    uint32_t type;
    uint64_t firstPage, pages;
};

// A map with the given stride; bytes past the 40-byte descriptor are filled to catch a wrong stride.
static std::vector<uint8_t> makeMap(const std::vector<Entry> &e, uint32_t stride) {
    std::vector<uint8_t> m(e.size() * stride, 0xcc);
    for (size_t i = 0; i < e.size(); ++i) {
        uint8_t *p = m.data() + i * stride;
        const uint32_t pad = 0;
        const uint64_t phys = e[i].firstPage << 12, virt = 0, attr = 0xf;
        memcpy(p + 0x0, &e[i].type, 4);
        memcpy(p + 0x4, &pad, 4);
        memcpy(p + 0x8, &phys, 8);
        memcpy(p + 0x10, &virt, 8);
        memcpy(p + 0x18, &e[i].pages, 8);
        memcpy(p + 0x20, &attr, 8);
    }
    return m;
}

static void bootArgsDecode() {
    uint8_t raw[BootArgsBytes];
    for (size_t i = 0; i < sizeof(raw); ++i) raw[i] = uint8_t(i * 7 + 1);
    const BootArgs b = decodeBootArgs(raw);
    auto u32 = [&](size_t off) { uint32_t v; memcpy(&v, raw + off, 4); return v; };
    auto u64 = [&](size_t off) { uint64_t v; memcpy(&v, raw + off, 8); return v; };
    CHECK(b.revision == uint16_t(raw[0] | raw[1] << 8) && b.efiMode == raw[4] && b.debugMode == raw[5]);
    CHECK(b.memoryMap == u32(0x408) && b.memoryMapSize == u32(0x40c) && b.descriptorSize == u32(0x410));
    CHECK(b.descriptorVersion == u32(0x414) && b.kslide == u32(0x454) && b.efiSystemTable == u32(0x450));
    CHECK(b.rtVirtualPageStart == u64(0x448) && b.physicalMemorySize == u64(0x478) && b.bootMemSize == u64(0x470));
    CHECK(b.apfsStart == u32(0x4e0) && b.apfsSize == u32(0x4e4));
}

static void sortedCleanMap() {
    const std::vector<Entry> e = {{3, 0x0, 0x9f}, {0, 0x9f, 0x41}, {7, 0x100, 0x104300}, {2, 0x104400, 0x77b400}, {11, 0xe0, 0x20}};
    // The MMIO entry sits below the previous start: one descent, still no shared pages.
    for (uint32_t stride : {48u, 40u}) {
        const std::vector<uint8_t> raw = makeMap(e, stride);
        FakeMem mem;
        Descriptor d[MaxDescriptors];
        const Map m = readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()), stride, d, MaxDescriptors);
        CHECK(m.status == Status::Ok && m.total == 5 && m.read == 5);
        CHECK(d[3].type == 2 && d[3].firstPage() == 0x104400 && d[3].lastPage() == 0x87f7ff && d[3].attribute == 0xf);
        Overlap o[MaxListed];
        CHECK(overlaps(d, m.read, o, MaxListed) == 0);
        uint32_t at[MaxListed];
        CHECK(unsorted(d, m.read, at, MaxListed) == 1 && at[0] == 4);
    }
}

static void staleTrailingDescriptor() {
    // Descriptors 2..4 merged into one run 0x104400-0x87f7ff, and a trailing descriptor still names
    // 0x140000-0x14000c inside it.
    const std::vector<Entry> e = {{3, 0x0, 0x9f}, {7, 0x100, 0x104300}, {7, 0x104400, 0x77b400}, {7, 0x140000, 0xd}};
    const std::vector<uint8_t> raw = makeMap(e, 48);
    FakeMem mem;
    Descriptor d[MaxDescriptors];
    const Map m = readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()), 48, d, MaxDescriptors);
    CHECK(m.status == Status::Ok && m.read == 4);
    Overlap o[MaxListed];
    CHECK(overlaps(d, m.read, o, MaxListed) == 1);
    CHECK(o[0].i == 2 && o[0].j == 3 && o[0].first == 0x140000 && o[0].last == 0x14000c);
    uint32_t at[MaxListed];
    CHECK(unsorted(d, m.read, at, MaxListed) == 0);  // ascending starts, overlapping pages
    // a zero-page descriptor has no pages to share; ranges touching end to end do not overlap
    const std::vector<Entry> f = {{7, 0x100, 0x100}, {7, 0x150, 0}, {7, 0x200, 0x10}};
    const std::vector<uint8_t> raw2 = makeMap(f, 40);
    const Map m2 = readMap(mem, uintptr_t(raw2.data()), uint32_t(raw2.size()), 40, d, MaxDescriptors);
    CHECK(m2.read == 3 && overlaps(d, m2.read, o, MaxListed) == 0);
    // only max pairs are kept, all are counted
    CHECK(overlaps(d, 0, o, MaxListed) == 0);
    const std::vector<Entry> g = {{7, 0x0, 0x100}, {7, 0x10, 1}, {7, 0x20, 1}, {7, 0x30, 1}};
    const std::vector<uint8_t> raw3 = makeMap(g, 40);
    readMap(mem, uintptr_t(raw3.data()), uint32_t(raw3.size()), 40, d, MaxDescriptors);
    CHECK(overlaps(d, 4, o, 2) == 3 && o[1].j == 2 && o[1].first == 0x20 && o[1].last == 0x20);
}

static void shortAndRejected() {
    std::vector<Entry> e;
    for (uint64_t i = 0; i < 10; ++i) e.push_back({7, i * 0x100, 0x80});
    const std::vector<uint8_t> raw = makeMap(e, 48);
    FakeMem mem;
    Descriptor d[MaxDescriptors];
    mem.unreadable.insert(uintptr_t(raw.data()) + 6 * 48 + 8);
    Map m = readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()), 48, d, MaxDescriptors);
    CHECK(m.status == Status::Short && m.total == 10 && m.read == 6);
    mem.unreadable.clear();
    // stride 0 and below one descriptor are refused; no map address
    CHECK(readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()), 0, d, MaxDescriptors).status == Status::BadStride);
    CHECK(readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()), 39, d, MaxDescriptors).status == Status::BadStride);
    CHECK(readMap(mem, 0, uint32_t(raw.size()), 48, d, MaxDescriptors).status == Status::NoMap);
    // a size that is not a multiple of the stride drops the partial tail, as XNU's division does
    m = readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()) - 1, 48, d, MaxDescriptors);
    CHECK(m.status == Status::Ok && m.total == 9 && m.read == 9);
    // more descriptors than the caller holds: all are counted, max are read
    m = readMap(mem, uintptr_t(raw.data()), uint32_t(raw.size()), 48, d, 4);
    CHECK(m.status == Status::Ok && m.total == 10 && m.read == 4);
}

int main() {
    bootArgsDecode();
    sortedCleanMap();
    staleTrailingDescriptor();
    shortAndRejected();
    printf("EfiMapTests: %u checks passed\n", checks);
    return 0;
}
