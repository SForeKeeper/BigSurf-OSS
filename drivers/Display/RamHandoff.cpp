// SPDX-License-Identifier: MIT
#include "RamHandoff.hpp"
#ifdef BIGSURF_RAM_HANDOFF_HOST
#include "tests/HandoffPorts.hpp"
#else
#include "../GPU/GpuController.hpp"
#endif

namespace BigSurfDisplay {
Status RamHandoff::memoryStatus(BigSurfGpu::Result result) {
    memoryResult_=result;
    using R=BigSurfGpu::Result;
    switch(result) {
    case R::Ok:return Status::Ok;
    case R::Busy:return Status::Busy;
    case R::NotReady:return Status::NotReady;
    case R::Invalid:return Status::Invalid;
    default:return Status::IO;
    }
}
Status RamHandoff::prepare(const Scanout &geometry,uint64_t oldGpu,IOMemoryMap *source) {
    if(state_!=RamHandoffState::Empty) return Status::Busy;
    auto result=validateScanoutGeometry(geometry);
    if(result!=Status::Ok) return result;
    // The PE publication matcher normalizes to the visible pitch-inclusive
    // length. Allocation padding belongs in bytes_, never in that geometry.
    if(geometry.length!=geometry.rowBytes*geometry.height) return Status::Invalid;
    if(!source || geometry.length>UINT64_MAX-4095) return Status::Invalid;
    const auto rounded=(geometry.length+4095)&~uint64_t(4095);
    if(layout_.tailBytes>65536) return Status::Invalid;
    if(layout_.frameBytes>uint64_t(256)*1024*1024) return Status::Invalid;
    const auto frame=layout_.frameBytes>geometry.length?layout_.frameBytes:geometry.length;
    const auto allocation=(frame+layout_.tailBytes+4095)&~uint64_t(4095);
    if(!contains({geometry.base,rounded},{geometry.base,rounded}) ||
       (oldGpu&4095) || oldGpu<BigSurfGpu::lnlGgttStart || oldGpu>=BigSurfGpu::lnlGgttVaEnd || // inherited (#46)
       rounded>BigSurfGpu::lnlGgttVaEnd-oldGpu || source->getLength()<rounded ||
       !source->getMemoryDescriptor() || !source->getVirtualAddress() ||
       (source->getVirtualAddress()&4095) ||
       !contains({source->getVirtualAddress(),source->getLength()},{source->getVirtualAddress(),rounded}))
        return Status::Ownership;
    IOByteCount contiguous=0;
    if(source->getPhysicalSegment(0,&contiguous,kIOMemoryMapperNone)!=geometry.base || contiguous<rounded)
        return Status::Ownership;
    source->retain();source_=source;geometry_=geometry;oldGpu_=oldGpu;bytes_=rounded;allocation_=allocation;
    // Until every step succeeds this is a retained partial preparation, never
    // a usable aperture. create() may return a handle even when it fails.
    state_=RamHandoffState::Faulted;
    result=memoryStatus(controller_.allocateScanout(allocation,4096,handle_,layout_.contiguous));
    if(result!=Status::Ok) return result;
    BigSurfGpu::BufferView view{};
    result=memoryStatus(controller_.acquireBuffer(handle_,view));
    if(result!=Status::Ok) return result;
    userHeld_=true;
    gpuAddress_=view.gpuAddress;
    if(!view.memory || view.bytes!=allocation || view.memory->getLength()!=allocation || (gpuAddress_&4095) ||
       gpuAddress_<BigSurfGpu::lnlGgttStart || gpuAddress_>=BigSurfGpu::lnlGgttEnd ||
       allocation>BigSurfGpu::lnlGgttEnd-gpuAddress_ || overlaps({gpuAddress_,allocation},{oldGpu_,rounded}))
        result=Status::Ownership;
    else if(layout_.contiguous) {
        // One CPU-physical run covering the whole allocation (IONDRV range).
        IOByteCount run=0;
        const auto physical=view.memory->getPhysicalSegment(0,&run,kIOMemoryMapperNone);
        if(!physical || (physical&4095) || run<allocation || physical>UINT64_MAX-allocation)
            result=Status::Ownership;
        else { physical_=physical;result=aperture_.open(view.memory,geometry); }
    }
    else result=aperture_.open(view.memory,geometry);
    if(view.memory) view.memory->release(); // aperture owns its own reference
    if(result!=Status::Ok) return result;
    result=memoryStatus(controller_.verifyBuffer(handle_));
    if(result!=Status::Ok) return result;
    if(layout_.alias) {
        // #103: the same pages at a second, 256 KiB aligned GGTT address
        // (linear surface alignment), disjoint from the first and the GOP's.
        uint64_t alias=0;
        result=memoryStatus(controller_.aliasScanout(handle_,0x40000,alias_,alias));
        if(result!=Status::Ok) return result;
        if(!alias || (alias&0x3ffff) || alias<BigSurfGpu::lnlGgttStart || alias>=BigSurfGpu::lnlGgttEnd ||
           allocation>BigSurfGpu::lnlGgttEnd-alias || overlaps({alias,allocation},{gpuAddress_,allocation}) ||
           overlaps({alias,allocation},{oldGpu_,rounded})) return Status::Ownership;
        result=memoryStatus(controller_.verifyBuffer(alias_));
        if(result!=Status::Ok) return result;
        aliasGpu_=alias;
    }
    state_=RamHandoffState::Prepared;
    return Status::Ok;
}
Status RamHandoff::commit(InheritedPlane &plane,uint32_t timeout,PlaneRetirement &out) {
    if(state_!=RamHandoffState::Prepared) return Status::NotReady;
    if(!timeout || timeout>maxRetirementUs) return Status::Invalid;
    auto result=plane.capture(geometry_,oldGpu_);
    if(result!=Status::Ok) return fail(result);
    // #36: no copy out of BAR2. source_ identifies the inherited map for a
    // later return; its bytes are never read.
    result=aperture_.publish();
    if(result!=Status::Ok) return fail(result);
    result=plane.relocate(gpuAddress_,bytes_,timeout,out);
    hardwareMayUse_=plane.attemptedWrite();
    if(result!=Status::Ok) {revertible_=hardwareMayUse_;return fail(result);}
    hardwareMayUse_=true;
    state_=RamHandoffState::Active;
    return Status::Ok;
}
Status RamHandoff::revert(InheritedPlane &plane,uint32_t timeout,PlaneRetirement &out) {
    // Only the failed commit's own plane transaction, never a failed return.
    // The RAM was never exported (copyRange needs Active), so no console uses it.
    if(state_!=RamHandoffState::Faulted || !revertible_ || !hardwareMayUse_ || exposed_ ||
       plane.snapshot().surface!=oldGpu_) return Status::NotReady;
    if(!timeout || timeout>maxRetirementUs) return Status::Invalid;
    auto result=plane.revert(timeout,out);
    if(result!=Status::Ok) return result;
    revertible_=false;hardwareMayUse_=false;
    state_=RamHandoffState::Returned;
    return Status::Ok;
}
Status RamHandoff::clearFrame(uint64_t bytes) {
    if(state_!=RamHandoffState::Active) return Status::NotReady;
    auto base=static_cast<uint8_t *>(aperture_.bytes());
    if(!base) return Status::NotReady;
    if(!bytes || bytes>allocation_) return Status::Invalid;
    memset(base,0,size_t(bytes));
    return aperture_.publish(); // store fence
}
IODeviceMemory *RamHandoff::copyRange() {
    if(state_!=RamHandoffState::Active) return nullptr;
    auto range=aperture_.copyRange();
    if(range) exposed_=true;
    return range;
}
Status RamHandoff::observeRamConsole(const ConsoleVideo &video,IOMemoryMap *map,uintptr_t frameBuffer,uint64_t offset) {
    if(state_!=RamHandoffState::Active || !exposed_) return Status::NotReady;
    auto result=aperture_.matchConsole(video,map,frameBuffer,offset);
    if(result!=Status::Ok) return result;
    return pinConsoleMapping(map,frameBuffer,offset);
}
Status RamHandoff::pinConsoleMapping(IOMemoryMap *map,uintptr_t frameBuffer,uint64_t offset) {
    if(!exposed_ || state_==RamHandoffState::Empty) return Status::NotReady;
    auto result=aperture_.matchMapping(map,frameBuffer,offset);
    if(result!=Status::Ok) return result;
    for(auto held:consoleMaps_) if(held==map) return Status::Ok;
    for(auto &held:consoleMaps_) if(!held) { map->retain();held=map;return Status::Ok; }
    return Status::Busy;
}
Status RamHandoff::prepareConsoleMapping(IOMemoryMap *map,uintptr_t frameBuffer,uint64_t offset) {
    if(state_==RamHandoffState::Active) return pinConsoleMapping(map,frameBuffer,offset);
    if(state_!=RamHandoffState::Returned) return Status::NotReady;
    ConsoleVideo prospective{frameBuffer,geometry_.rowBytes,geometry_.width,geometry_.height,
        geometry_.depth,1,0,geometry_.length,0};
    return matchInheritedConsole(prospective,map,frameBuffer,offset);
}
void RamHandoff::releaseConsoleMaps() {
    for(auto &held:consoleMaps_) if(held) { held->release();held=nullptr; }
}
Status RamHandoff::returnToInherited(InheritedPlane &plane,uint32_t timeout,PlaneRetirement &out) {
    if(state_!=RamHandoffState::Active) return Status::NotReady;
    if(!timeout || timeout>maxRetirementUs) return Status::Invalid;
    auto result=plane.capture(geometry_,gpuAddress_);
    if(result!=Status::Ok) return fail(result);
    result=plane.relocate(oldGpu_,bytes_,timeout,out);
    // Even failure before this return write leaves RAM in active scanout.
    if(result!=Status::Ok) return fail(result);
    hardwareMayUse_=false;
    state_=RamHandoffState::Returned;
    return Status::Ok;
}
Status RamHandoff::matchInheritedConsole(const ConsoleVideo &video,IOMemoryMap *map,uintptr_t frameBuffer,uint64_t offset) const {
    if(state_!=RamHandoffState::Returned || !source_ || !map) return Status::NotReady;
    // After RAM publication, historical boot metadata cannot prove that the
    // live IOFramebuffer console detached. Require the actual republished VA.
    if(video.base!=frameBuffer || video.offset || frameBuffer==geometry_.base)
        return Status::Ownership;
    const auto qualified=source_->getMemoryDescriptor();
    if(!qualified || map->getMemoryDescriptor()!=qualified) return Status::Ownership;
    IOByteCount contiguous=0;
    const auto physical=map->getPhysicalSegment(0,&contiguous,kIOMemoryMapperNone);
    ConsoleMapping mapping{map->getVirtualAddress(),map->getLength(),physical,contiguous,
        frameBuffer,offset,reinterpret_cast<uintptr_t>(map->getMemoryDescriptor()),reinterpret_cast<uintptr_t>(qualified)};
    return matchConsoleVideo(video,geometry_,&mapping);
}
Status RamHandoff::observeInheritedConsole(const ConsoleVideo &video,IOMemoryMap *map,uintptr_t frameBuffer,uint64_t offset) {
    auto result=matchInheritedConsole(video,map,frameBuffer,offset);
    if(result!=Status::Ok) return result;
    // The caller has already switched aperture selection and paused writers
    // through publication. A successful PE/map check is the final detach gate.
    exposed_=false;
    releaseConsoleMaps();
    return Status::Ok;
}
Status RamHandoff::close() {
    if(hardwareMayUse_ || exposed_) return Status::Busy;
    if(userHeld_) {
        auto result=memoryStatus(controller_.retireBufferUse(handle_));
        if(result!=Status::Ok) return fail(result);
        userHeld_=false;
    }
    if(alias_.id) {
        auto result=memoryStatus(controller_.freeBuffer(alias_));
        if(result!=Status::Ok) return fail(result);
        alias_={};aliasGpu_=0;
    }
    if(handle_.id) {
        auto result=memoryStatus(controller_.freeBuffer(handle_));
        if(result!=Status::Ok) return fail(result);
        handle_={};
    }
    aperture_.close();
    releaseConsoleMaps();
    if(source_) { source_->release();source_=nullptr; }
    geometry_={};oldGpu_=gpuAddress_=bytes_=allocation_=physical_=0;revertible_=false;
    state_=RamHandoffState::Empty;
    return Status::Ok;
}
}
