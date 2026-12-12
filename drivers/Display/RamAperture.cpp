// SPDX-License-Identifier: MIT
#include "RamAperture.hpp"

namespace BigSurfDisplay {
Status RamAperture::open(IOMemoryDescriptor *descriptor,const Scanout &geometry) {
    if(memory_ || mapping_) return Status::Busy;
    auto result=validateScanoutGeometry(geometry);
    if(result!=Status::Ok) return result;
    auto memory=OSDynamicCast(IOBufferMemoryDescriptor,descriptor);
    if(!memory || memory->getLength()<geometry.length || (memory->getLength()&4095))
        return Status::Invalid;
    // Every alias in the audited IOFramebuffer path requests 0x400 (WC).
    // Refuse a different cache policy, backing identity, or partial map here.
    auto mapping=memory->map(kIOMapAnywhere|kIOMapWriteCombineCache);
    if(!mapping) return Status::IO;
    if(mapping->getMemoryDescriptor()!=memory || mapping->getLength()!=memory->getLength() ||
       !mapping->getVirtualAddress() || (mapping->getVirtualAddress()&4095) ||
       (mapping->getMapOptions()&kIOMapCacheMask)!=kIOMapWriteCombineCache ||
       !contains({mapping->getVirtualAddress(),mapping->getLength()},
                 {mapping->getVirtualAddress(),geometry.length})) {
        mapping->release();
        return Status::Ownership;
    }
    memory->retain();
    memory_=memory; mapping_=mapping; geometry_=geometry;
    return Status::Ok;
}
IODeviceMemory *RamAperture::copyRange() const {
    if(!memory_) return nullptr;
    memory_->retain();
    // IODeviceMemory is an ABI facade on this target: Apple's own factories
    // return IOGeneralMemoryDescriptor/IOSubMemoryDescriptor through this type.
    // All audited IOFramebuffer consumers dispatch IOMemoryDescriptor slots.
    // This is target-specific; do not invent an IODeviceMemory subclass or
    // export a physical-range alias that loses the RAM allocation's lifetime.
    return reinterpret_cast<IODeviceMemory *>(static_cast<IOMemoryDescriptor *>(memory_));
}
void *RamAperture::bytes() const {
    return mapping_ ? reinterpret_cast<void *>(mapping_->getVirtualAddress()) : nullptr;
}
Status RamAperture::publish() {
    if(!mapping_) return Status::NotReady;
    // A store fence only: the zeroed RAM is shown until the console or
    // WindowServer redraws (an expected black interval).
#ifdef BIGSURF_RAM_APERTURE_HOST
    ++ApertureTest::model().published;
#elif defined(__x86_64__)
    __asm__ volatile("sfence" ::: "memory");
#else
#error RamAperture is qualified only for the x86_64 target
#endif
    return Status::Ok;
}
Status RamAperture::matchConsole(const ConsoleVideo &video,IOMemoryMap *superMap,
                               uintptr_t framebuffer,uint64_t vramOffset) const {
    if(!memory_ || !mapping_ || !superMap) return Status::NotReady;
    if((superMap->getMapOptions()&kIOMapCacheMask)!=kIOMapWriteCombineCache) return Status::Ownership;
    RamConsoleMapping map{superMap->getVirtualAddress(),superMap->getLength(),framebuffer,vramOffset,
        memory_->getLength(),reinterpret_cast<uintptr_t>(superMap->getMemoryDescriptor()),
        reinterpret_cast<uintptr_t>(memory_)};
    return matchRamConsoleVideo(video,geometry_,map);
}
Status RamAperture::matchMapping(IOMemoryMap *map,uintptr_t frameBuffer,uint64_t offset) const {
    // A prospective descriptor is used only to reuse the full mapping checks;
    // it is not passed off as an observed PE console or a detach certificate.
    ConsoleVideo prospective{frameBuffer,geometry_.rowBytes,geometry_.width,geometry_.height,
        geometry_.depth,1,0,geometry_.length,0};
    return matchConsole(prospective,map,frameBuffer,offset);
}
void RamAperture::close() {
    if(mapping_) { mapping_->release(); mapping_=nullptr; }
    if(memory_) { memory_->release(); memory_=nullptr; }
    geometry_={};
}
}
