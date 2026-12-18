#pragma once
// #107 S2 B3 host stub: an IOMemoryDescriptor of physical segments, with retain/prepare counts.
#include <IOKit/IOReturn.h>
#include <cstdint>
#include <vector>
using addr64_t = uint64_t;
using IOByteCount = uint64_t;
constexpr unsigned kIOMemoryMapperNone = 0x800;
constexpr unsigned kIOMapAnywhere = 0x1, kIOMapReadOnly = 0x1000;
// #986: the kernel mapping bsxe_kms_memory_flush makes of the whole descriptor
class IOMemoryMap {
public:
    uint64_t address = 0, length = 0;
    int *live = nullptr;
    uint64_t getVirtualAddress() const { return address; }
    uint64_t getLength() const { return length; }
    void release() { --*live; delete this; }
};
class IOMemoryDescriptor {
public:
    struct Segment { uint64_t pa, len; };
    std::vector<Segment> segments;
    int retains = 0, prepares = 0, completes = 0;
    bool failPrepare = false;
    uint64_t getLength() const { uint64_t n = 0; for (auto &s : segments) n += s.len; return n; }
    addr64_t getPhysicalSegment(uint64_t offset, IOByteCount *len, unsigned options) {
        if (options != kIOMemoryMapperNone) return 0;
        for (auto &s : segments) {
            if (offset < s.len) { *len = s.len - offset; return s.pa + offset; }
            offset -= s.len;
        }
        *len = 0;
        return 0;
    }
    IOReturn prepare() { if (failPrepare) return kIOReturnNoMemory; ++prepares; return kIOReturnSuccess; }
    IOReturn complete() { ++completes; return kIOReturnSuccess; }
    int maps = 0, mapsLive = 0; unsigned mapOptions = 0; bool failMap = false; uint64_t mapAddress = 0x7000000;
    IOMemoryMap *map(unsigned options) {
        if (failMap) return nullptr;
        ++maps; ++mapsLive; mapOptions = options;
        auto *m = new IOMemoryMap; m->address = mapAddress; m->length = getLength(); m->live = &mapsLive;
        return m;
    }
    void retain() { ++retains; }
    void release() { --retains; }
};
