// SPDX-License-Identifier: MIT
#pragma once
#ifndef BIGSURF_RAM_APERTURE_HOST
#error Test ports must never be included in a kernel candidate
#endif
#include <cstdint>
#include <cassert>
constexpr uint32_t kIOMapAnywhere=1,kIOMapWriteCombineCache=0x400,kIOMapCacheMask=0xf00;
constexpr uint32_t kIOMemoryMapperNone=1;
using IOByteCount=uint64_t;
namespace ApertureTest {
struct Model {
    bool failMap=false,foreignBacking=false,shortMap=false,wrongCache=false;
    uint64_t address=0xffffff8100000000;
    uint64_t physical=0,contiguous=UINT64_MAX;
    uint64_t bufferPhysical=0,bufferContiguous=0; // IOBufferMemoryDescriptor::getPhysicalSegment
    unsigned descriptorsFreed=0,mapsFreed=0,published=0;
};
inline Model &model() { static Model value;return value; }
}
class IOMemoryMap;
class IOMemoryDescriptor {
public:
    unsigned references=1;
    virtual ~IOMemoryDescriptor() { ++ApertureTest::model().descriptorsFreed; }
    void retain() { ++references; }
    void release() { assert(references);if(!--references)delete this; }
    virtual uint64_t getLength() const { return 0; }
    virtual IOMemoryMap *map(uint32_t);
    virtual uint64_t getPhysicalSegment(uint64_t,IOByteCount *length,uint32_t) {*length=0;return 0;}
    static IOMemoryDescriptor *withPhysicalAddress(uint64_t,uint64_t,unsigned);
};
class IOMemoryMap {
public:
    explicit IOMemoryMap(IOMemoryDescriptor *memory,uint32_t options):memory_(memory),options_(options),
        address_(ApertureTest::model().address),physical_(ApertureTest::model().physical),
        contiguous_(ApertureTest::model().contiguous) { memory_->retain(); }
    unsigned references=1;
    void retain() { ++references; }
    void release() { assert(references);if(--references)return;memory_->release();++ApertureTest::model().mapsFreed;delete this; }
    IOMemoryDescriptor *getMemoryDescriptor() { return ApertureTest::model().foreignBacking ? nullptr : memory_; }
    uint64_t getLength() { return memory_->getLength()-(ApertureTest::model().shortMap?4096:0); }
    uint64_t getVirtualAddress() { return address_; }
    uint64_t getPhysicalSegment(uint64_t offset,IOByteCount *length,uint32_t) {
        assert(offset==0);*length=contiguous_==UINT64_MAX?getLength():contiguous_;return physical_;
    }
    uint32_t getMapOptions() { return ApertureTest::model().wrongCache ? 0x100 : options_; }
private:
    IOMemoryDescriptor *memory_;uint32_t options_;
    uint64_t address_,physical_,contiguous_;
};
inline IOMemoryMap *IOMemoryDescriptor::map(uint32_t options) {
    return ApertureTest::model().failMap ? nullptr : new IOMemoryMap(this,options);
}
class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
public:
    explicit IOBufferMemoryDescriptor(uint64_t bytes):bytes_(bytes) {}
    uint64_t getLength() const override { return bytes_; }
    uint64_t getPhysicalSegment(uint64_t,IOByteCount *length,uint32_t) override {
        *length=ApertureTest::model().bufferContiguous;return ApertureTest::model().bufferPhysical;
    }
private:
    uint64_t bytes_;
};
class IODeviceMemory : public IOMemoryDescriptor {};
#define OSDynamicCast(type, value) dynamic_cast<type *>(value)
