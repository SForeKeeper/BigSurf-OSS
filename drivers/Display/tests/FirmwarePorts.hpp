// SPDX-License-Identifier: MIT
#pragma once
#ifndef BIGSURF_FIRMWARE_HOST
#error Test ports must never be included in a kernel candidate
#endif
#include "HandoffPorts.hpp"
#include <cstdlib>
constexpr uint32_t kIOMapReadOnly=0x1000,kIOMapDefaultCache=0,kIODirectionOut=2;
namespace FirmwareTest {
struct Region {uint64_t address;std::vector<uint8_t> bytes;};
struct Model {
    std::vector<Region> regions;
    unsigned allocations=0,frees=0,factories=0,maps=0,lastOptions=0;
    bool failAllocation=false,failFactory=false;
};
inline Model &model() {static Model value;return value;}
class Memory final : public IOBufferMemoryDescriptor {
public:
    explicit Memory(uint64_t bytes):IOBufferMemoryDescriptor(bytes) {}
    IOMemoryMap *map(uint32_t options) override {
        ++model().maps;model().lastOptions=options;
        return IOMemoryDescriptor::map(options);
    }
};
class Bar final : public IODeviceMemory {
public:
    uint64_t address=0,bytes=0,contiguous=UINT64_MAX;
    uint64_t getLength() const override {return bytes;}
    uint64_t getPhysicalSegment(uint64_t offset,IOByteCount *length,uint32_t flags) override {
        assert(!offset && flags==kIOMemoryMapperNone);
        *length=contiguous==UINT64_MAX?bytes:contiguous;return address;
    }
};
}
class IOPCIDevice {
public:
    unsigned references=1,reads=0,lookups=0;
    uint32_t asls=0x100000;
    FirmwareTest::Bar mmio,aperture;
    bool missingMmio=false,missingAperture=false;
    IOPCIDevice() {mmio.address=0x80000000;mmio.bytes=0x1000000;aperture.address=0x90000000;aperture.bytes=0x10000000;}
    void retain() {++references;}
    void release() {assert(references>1);--references;}
    uint32_t configRead32(unsigned offset) {assert(offset==0xfc);++reads;return asls;}
    IODeviceMemory *getDeviceMemoryWithRegister(unsigned reg) {
        assert(reg>=0x10 && reg<=0x24 && !(reg&3));++lookups;
        if(reg==0x10 && !missingMmio)return &mmio;
        if(reg==0x18 && !missingAperture)return &aperture;
        return nullptr;
    }
};
inline void *IOMalloc(size_t bytes) {
    assert(bytes==BigSurfDisplay::firmwareScratchBytes);
    if(FirmwareTest::model().failAllocation)return nullptr;
    ++FirmwareTest::model().allocations;return std::malloc(bytes);
}
inline void IOFree(void *ptr,size_t bytes) {
    assert(ptr && bytes==BigSurfDisplay::firmwareScratchBytes);
    ++FirmwareTest::model().frees;std::free(ptr);
}
inline IOMemoryDescriptor *IOMemoryDescriptor::withPhysicalAddress(uint64_t address,uint64_t bytes,unsigned direction) {
    auto &m=FirmwareTest::model();++m.factories;assert(direction==kIODirectionOut);
    if(m.failFactory)return nullptr;
    for(auto &region:m.regions) {
        if(address>=region.address && address-region.address<=region.bytes.size() &&
           bytes<=region.bytes.size()-(address-region.address)) {
            ApertureTest::model().address=reinterpret_cast<uintptr_t>(region.bytes.data()+address-region.address);
            ApertureTest::model().physical=address;
            return new FirmwareTest::Memory(bytes);
        }
    }
    return nullptr;
}
