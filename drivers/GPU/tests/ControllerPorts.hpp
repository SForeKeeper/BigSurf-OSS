// SPDX-License-Identifier: MIT
#pragma once
#if !defined(BIGSURF_GPU_CONTROLLER_HOST) || !defined(BIGSURF_GPU_SERVICE_HOST)
#error Controller test ports must never be included in a kernel candidate
#endif
#include "ServicePorts.hpp"

#define OSDynamicCast(type, value) dynamic_cast<type *>(value)
constexpr unsigned kIOPCIConfigVendorID=0,kIOPCIConfigDeviceID=2;
constexpr unsigned kIOPCIConfigSubSystemVendorID=0x2c,kIOPCIConfigSubSystemID=0x2e;
constexpr unsigned kIOPCIConfigBaseAddress0=0x10,kIOPCIConfigBaseAddress2=0x18;
constexpr uint64_t PAGE_MASK=4095;
constexpr unsigned kIOMemoryMapperNone=0;
using IOByteCount=uint64_t;
struct IOLock {bool held=false;};
inline IOLock *IOLockAlloc() {return new IOLock;}
inline void IOLockFree(IOLock *lock) {assert(!lock->held);delete lock;}
inline void IOLockLock(IOLock *lock) {
    assert(!ServiceTest::model.inGate && !lock->held);
    lock->held=true;++ServiceTest::model.lifecycleLocks;
}
inline void IOLockUnlock(IOLock *lock) {
    assert(lock->held && ServiceTest::model.lifecycleLocks);
    lock->held=false;--ServiceTest::model.lifecycleLocks;
}
class IODeviceMemory: public IOMemoryDescriptor {
public:
    uint64_t physical=0,length=0,contiguous=0;
    IODeviceMemory(uint64_t base,uint64_t bytes):physical(base),length(bytes),contiguous(bytes) {}
    uint64_t getLength() const {return length;}
    uint64_t getPhysicalSegment(uint64_t offset,IOByteCount *bytes,unsigned) const {
        *bytes=offset<contiguous?contiguous-offset:0;return physical+offset;
    }
    static IODeviceMemory *withSubRange(IODeviceMemory *parent,uint64_t offset,uint64_t bytes) {
        if(offset>parent->length || bytes>parent->length-offset)return nullptr;
        return new IODeviceMemory(parent->physical+offset,bytes);
    }
};
