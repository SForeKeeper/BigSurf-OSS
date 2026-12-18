// SPDX-License-Identifier: MIT
// Kernel mapping helpers for the glue's own accesses (glue-plan §4.3-4.4; PLAN.md §2 X7).
//
// The shim's own vmap/ttm_bo_kmap path stays NullMoth's nmx_vm.cpp (per-run physical descriptors combined with
// IOMultiMemoryDescriptor, kIOMapWriteCombineCache for WC). These helpers serve the glue: read-only UC views
// (VT-d GSTS for the DMA qualification), and WC views of system RAM for stage checks, with the W1 discipline:
// a WC alias of RAM is created only after every line of the range has been clflushed, so a dirty line left by
// a write-back alias (XNU's physmap, a shim chunk's kernel mapping) is written back before any WC store and
// cannot later be evicted over it. Caches are physically tagged, so flushing through the new alias suffices.
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>

#include "bsxe_platform.hpp"

namespace bsxe {
namespace {

constexpr uint64_t kPage = 4096;
constexpr uintptr_t kLine = 64;

IOOptionBits cacheOption(KCache c) {
    switch (c) {
    case KCache::Uncached: return kIOMapInhibitCache;
    case KCache::WriteCombined: return kIOMapWriteCombineCache;
    case KCache::WriteThrough: return kIOMapWriteThruCache;
    default: return kIOMapDefaultCache;
    }
}

}  // namespace

void clflushRange(const volatile void *va, size_t len) {
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~(kLine - 1);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + len;
    for (; p < end; p += kLine)
        __asm__ volatile("clflush (%0)" : : "r"(p) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

void wcPublish() { __asm__ volatile("sfence" ::: "memory"); }

void *kmapPhys(uint64_t pa, size_t size, KCache cache, bool readOnly, IOMemoryMap **map) {
    *map = nullptr;
    if (size == 0 || pa + size < pa) return nullptr;
    if (bsxe_map_phys_check(pa, size) != 0) return nullptr;   // never BAR2 (#36)
    uint64_t base = pa & ~(kPage - 1);
    uint64_t len = ((pa + size + kPage - 1) & ~(kPage - 1)) - base;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(base), static_cast<IOByteCount>(len),
        readOnly ? kIODirectionOut : kIODirectionInOut);
    if (md == nullptr) return nullptr;
    IOOptionBits opts = kIOMapAnywhere | cacheOption(cache) | (readOnly ? kIOMapReadOnly : 0);
    IOMemoryMap *m = md->createMappingInTask(kernel_task, 0, opts);   // never kIOMapOverwrite (N-221)
    md->release();   // the map keeps the descriptor
    if (m == nullptr) return nullptr;
    *map = m;
    return reinterpret_cast<void *>(static_cast<uintptr_t>(m->getVirtualAddress()) + (pa - base));
}

void kunmapPhys(IOMemoryMap *map) {
    if (map) map->release();
}

void *kmapRamWc(uint64_t pa, size_t size, IOMemoryMap **map) {
    void *va = kmapPhys(pa, size, KCache::WriteCombined, false, map);
    if (va) clflushRange(va, size);
    return va;
}

bool readPhys32Uc(uint64_t pa, uint32_t *value) {
    *value = 0;
    if (pa & 3) return false;
    IOMemoryMap *map = nullptr;
    const volatile uint32_t *r =
        static_cast<const volatile uint32_t *>(kmapPhys(pa, 4, KCache::Uncached, true, &map));
    if (r == nullptr) return false;
    *value = *r;
    kunmapPhys(map);
    return true;
}

}  // namespace bsxe
