#pragma once
// Passive readout (#676): the raw EFI memory map boot.efi/OpenCore handed XNU in boot_args.
//
// i386_vm_init (osfmk/i386/i386_vm_init.c) builds pmap_memory_regions[] from this map strictly in
// map order and merges only adjacent descriptors, so a boot region that lies inside another one
// comes from a descriptor whose pages another descriptor also covers. This header decodes the
// boot_args fields and the descriptors for kern.bigsurf_watchdog.efi_map and lists every pair of
// descriptors that share pages and every place the map is not in ascending order. Pure: the
// kernel glue supplies the copies (ml_nofault_copy); the host tests run it over synthetic maps.
//
// Layout of kernel 25G241 (KDK DWARF):
//   PE_state (PE_state_t, 0xb0 bytes): bootArgs (void *, kernel virtual) at 0xa0.
//   boot_args (0x1000 bytes): Revision u16 0x0, Version u16 0x2, efiMode u8 0x4, debugMode u8 0x5,
//     flags u16 0x6, MemoryMap u32 0x408 (physical), MemoryMapSize u32 0x40c,
//     MemoryMapDescriptorSize u32 0x410, MemoryMapDescriptorVersion u32 0x414, deviceTreeP u32 0x430,
//     deviceTreeLength u32 0x434, kaddr u32 0x438, ksize u32 0x43c, efiRuntimeServicesPageStart u32
//     0x440, efiRuntimeServicesPageCount u32 0x444, efiRuntimeServicesVirtualPageStart u64 0x448,
//     efiSystemTable u32 0x450, kslide u32 0x454, performanceDataStart/Size u32 0x458/0x45c,
//     keyStoreDataStart/Size u32 0x460/0x464, bootMemStart u64 0x468, bootMemSize u64 0x470,
//     PhysicalMemorySize u64 0x478, apfsDataStart/Size u32 0x4e0/0x4e4.
//   EfiMemoryRange (0x28 bytes): Type u32 0x0, PhysicalStart u64 0x8, VirtualStart u64 0x10,
//     NumberOfPages u64 0x18, Attribute u64 0x20. XNU steps by MemoryMapDescriptorSize and reads
//     MemoryMapSize / MemoryMapDescriptorSize entries from ml_static_ptovirt(MemoryMap).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace bsw {

// A pair of entries i < j whose inclusive page ranges intersect in [first, last].
struct Overlap {
    uint32_t i = 0, j = 0;
    uint64_t first = 0, last = 0;
};

// Every intersecting pair of n inclusive ranges; range(k, first, last) returns false for an entry
// without pages. Keeps the first max pairs in out and returns how many there are.
template <class Range> uint32_t pairOverlaps(uint32_t n, Range range, Overlap *out, uint32_t max) {
    uint32_t found = 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint64_t f1, l1;
        if (!range(i, f1, l1)) continue;
        for (uint32_t j = i + 1; j < n; ++j) {
            uint64_t f2, l2;
            if (!range(j, f2, l2) || l2 < f1 || l1 < f2) continue;
            if (found < max) out[found] = Overlap{i, j, f1 > f2 ? f1 : f2, l1 < l2 ? l1 : l2};
            ++found;
        }
    }
    return found;
}

namespace efimap {

constexpr uintptr_t PEStateBootArgs = 0xa0;
constexpr size_t BootArgsBytes = 0x4e8;  // through apfsDataSize
constexpr uint32_t DescriptorBytes = 0x28;
constexpr uint32_t MaxDescriptors = 512;
constexpr uint32_t MaxListed = 64;  // overlapping pairs and descents kept for the text

struct BootArgs {
    uint16_t revision = 0, version = 0, flags = 0;
    uint8_t efiMode = 0, debugMode = 0;
    uint32_t memoryMap = 0, memoryMapSize = 0, descriptorSize = 0, descriptorVersion = 0;
    uint32_t deviceTreeP = 0, deviceTreeLength = 0, kaddr = 0, ksize = 0;
    uint32_t rtPageStart = 0, rtPageCount = 0;
    uint64_t rtVirtualPageStart = 0;
    uint32_t efiSystemTable = 0, kslide = 0, perfStart = 0, perfSize = 0, keyStoreStart = 0, keyStoreSize = 0;
    uint64_t bootMemStart = 0, bootMemSize = 0, physicalMemorySize = 0;
    uint32_t apfsStart = 0, apfsSize = 0;
};

struct Descriptor {
    uint32_t type = 0;
    uint64_t physicalStart = 0, virtualStart = 0, pages = 0, attribute = 0;
    uint64_t firstPage() const { return physicalStart >> 12; }
    uint64_t lastPage() const { return firstPage() + pages - 1; }  // valid when pages > 0
};

enum class Status { Ok, NoMap, BadStride, Short };

struct Map {
    Status status = Status::NoMap;
    uint32_t total = 0;  // MemoryMapSize / MemoryMapDescriptorSize
    uint32_t read = 0;   // descriptors decoded into the caller's array
};

template <class T> T at(const uint8_t *p, size_t off) {
    T v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

inline BootArgs decodeBootArgs(const uint8_t *p) {
    BootArgs b;
    b.revision = at<uint16_t>(p, 0x0);
    b.version = at<uint16_t>(p, 0x2);
    b.efiMode = p[0x4];
    b.debugMode = p[0x5];
    b.flags = at<uint16_t>(p, 0x6);
    b.memoryMap = at<uint32_t>(p, 0x408);
    b.memoryMapSize = at<uint32_t>(p, 0x40c);
    b.descriptorSize = at<uint32_t>(p, 0x410);
    b.descriptorVersion = at<uint32_t>(p, 0x414);
    b.deviceTreeP = at<uint32_t>(p, 0x430);
    b.deviceTreeLength = at<uint32_t>(p, 0x434);
    b.kaddr = at<uint32_t>(p, 0x438);
    b.ksize = at<uint32_t>(p, 0x43c);
    b.rtPageStart = at<uint32_t>(p, 0x440);
    b.rtPageCount = at<uint32_t>(p, 0x444);
    b.rtVirtualPageStart = at<uint64_t>(p, 0x448);
    b.efiSystemTable = at<uint32_t>(p, 0x450);
    b.kslide = at<uint32_t>(p, 0x454);
    b.perfStart = at<uint32_t>(p, 0x458);
    b.perfSize = at<uint32_t>(p, 0x45c);
    b.keyStoreStart = at<uint32_t>(p, 0x460);
    b.keyStoreSize = at<uint32_t>(p, 0x464);
    b.bootMemStart = at<uint64_t>(p, 0x468);
    b.bootMemSize = at<uint64_t>(p, 0x470);
    b.physicalMemorySize = at<uint64_t>(p, 0x478);
    b.apfsStart = at<uint32_t>(p, 0x4e0);
    b.apfsSize = at<uint32_t>(p, 0x4e4);
    return b;
}

inline Descriptor decodeDescriptor(const uint8_t *p) {
    Descriptor d;
    d.type = at<uint32_t>(p, 0x0);
    d.physicalStart = at<uint64_t>(p, 0x8);
    d.virtualStart = at<uint64_t>(p, 0x10);
    d.pages = at<uint64_t>(p, 0x18);
    d.attribute = at<uint64_t>(p, 0x20);
    return d;
}

// Reads the map at kernel virtual address map as i386_vm_init does: size / stride entries, stride
// bytes apart. Decodes the first min(total, max) into out; stops at the first failed copy (Short).
template <class Mem> Map readMap(Mem &mem, uintptr_t map, uint32_t size, uint32_t stride, Descriptor *out, uint32_t max) {
    Map m;
    if (!map) return m;
    if (stride < DescriptorBytes) { m.status = Status::BadStride; return m; }
    m.total = size / stride;
    const uint32_t n = m.total < max ? m.total : max;
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t raw[DescriptorBytes];
        if (!mem.copy(map + uintptr_t(i) * stride, raw, sizeof(raw))) { m.status = Status::Short; return m; }
        out[i] = decodeDescriptor(raw);
        m.read = i + 1;
    }
    m.status = Status::Ok;
    return m;
}

inline uint32_t overlaps(const Descriptor *d, uint32_t n, Overlap *out, uint32_t max) {
    return pairOverlaps(
        n,
        [d](uint32_t k, uint64_t &first, uint64_t &last) {
            if (!d[k].pages) return false;
            first = d[k].firstPage();
            last = d[k].lastPage();
            return true;
        },
        out, max);
}

// Indices i with start[i] < start[i-1]; keeps the first max and returns how many there are.
inline uint32_t unsorted(const Descriptor *d, uint32_t n, uint32_t *out, uint32_t max) {
    uint32_t found = 0;
    for (uint32_t i = 1; i < n; ++i) {
        if (d[i].physicalStart >= d[i - 1].physicalStart) continue;
        if (found < max) out[found] = i;
        ++found;
    }
    return found;
}

inline const char *typeName(uint32_t type) {
    static const char *const names[] = {"Reserved", "LoaderCode", "LoaderData", "BootCode", "BootData",
                                        "RtCode", "RtData", "Conventional", "Unusable", "AcpiReclaim",
                                        "AcpiNvs", "Mmio", "MmioPort", "PalCode", "Persistent", "Unaccepted"};
    return type < sizeof(names) / sizeof(names[0]) ? names[type] : "Other";
}

}  // namespace efimap
}  // namespace bsw
