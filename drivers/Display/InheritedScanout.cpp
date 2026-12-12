// SPDX-License-Identifier: MIT
#include "InheritedScanout.hpp"
#include "../GPU/GpuMemory.hpp"

namespace BigSurfDisplay {
Status InheritedScanout::open(const Scanout &geometry,uint64_t gpuAddress,uint32_t timeout) {
    if(state_!=InheritedScanoutState::Empty)return Status::Busy;
    if(pipe_>1)return Status::Unsupported;
    if(!timeout || timeout>maxRetirementUs)return Status::Invalid;
    auto status=validateScanoutGeometry(geometry);
    if(status!=Status::Ok)return status;
    // The inherited (firmware) surface: bounded by the GGTT VA, not GUC_GGTT_TOP (#46).
    if((gpuAddress&4095) || gpuAddress<BigSurfGpu::lnlGgttStart || gpuAddress>=BigSurfGpu::lnlGgttVaEnd ||
       geometry.rowBytes*geometry.height>BigSurfGpu::lnlGgttVaEnd-gpuAddress)return Status::Ownership;
    const auto started=core_.delay().nowUs();
    status=policy_.readyFor(core_);
    if(status!=Status::Ok)return status;
    if(!(policy_.resources().ddb.activePipes&(1U<<pipe_)))return Status::NotReady;
    status=policy_.retainPlaneUse(pipe_,use_);
    if(status!=Status::Ok)return status;
    state_=InheritedScanoutState::Faulted;geometry_=geometry;oldGpu_=gpuAddress;
    const auto now=core_.delay().nowUs();
    if(now<started)return Status::IO;
    if(now-started>=timeout)return Status::Timeout;
    status=settle(uint32_t(timeout-(now-started)),false,original_);
    if(status!=Status::Ok)return status;
    state_=InheritedScanoutState::Held;return Status::Ok;
}
Status InheritedScanout::ready(uint8_t pipe) const {
    if(state_!=InheritedScanoutState::Held)return Status::NotReady;
    if(pipe!=pipe_)return Status::Ownership;
    auto status=policy_.planeReady(core_,pipe_,use_);
    if(status!=Status::Ok)return status;
    PlaneSnapshot current{};
    status=readInheritedPlaneSnapshot(core_.registers(),pipe_,current);
    if(status!=Status::Ok)return status;
    // Address/latch progress belongs to InheritedPlane's owned transaction;
    // every other primary-plane field remains the adopted configuration.
    return samePlaneConfiguration(current,original_)?Status::Ok:Status::Ownership;
}
Status InheritedScanout::settle(uint32_t timeout,bool returning,PlaneSnapshot &out) {
    auto &r=core_.registers();auto &delay=core_.delay();
    const auto started=delay.nowUs();const uint32_t frameAddress=0x70040+uint32_t(pipe_)*0x1000;
    PlaneSnapshot reference=original_;bool haveReference=returning,observed=false;
    uint32_t firstFrame=0,slept=0;auto previous=started;
    for(;;) {
        auto status=policy_.planeReady(core_,pipe_,use_);
        // #44: after the plane was written (returning), a Busy lease is a
        // transient firmware state: poll on to the deadline. Adoption (open,
        // before any write) stays strict.
        if(status==Status::Busy && returning) {
            status=pollDelay(delay,started,previous,slept,timeout,50);
            if(status!=Status::Ok)return status==Status::Timeout?Status::Busy:status;
            continue;
        }
        if(status!=Status::Ok)return status;
        uint32_t before=0,after=0;PlaneSnapshot current{};
        if((status=r.read32(frameAddress,before))!=Status::Ok ||
           (status=readInheritedPlaneSnapshot(r,pipe_,current))!=Status::Ok ||
           (status=r.read32(frameAddress,after))!=Status::Ok)return status;
        // Do not revoke a usable lease merely because close was attempted while
        // RAM is still programmed. Its holder needs that lease to return safely.
        if(returning && current.surface!=oldGpu_)return Status::Busy;
        status=validateInheritedPlaneSnapshot(current,geometry_,oldGpu_,false);
        if(status!=Status::Ok)return status;
        if(haveReference && !samePlaneConfiguration(reference,current))return Status::Ownership;
        if(!haveReference){reference=current;haveReference=true;}
        if(observed && current.live!=oldGpu_)return Status::Ownership;
        if(before==after && current.live==oldGpu_) {
            if(!observed){observed=true;firstFrame=after;}
            const auto frames=uint32_t(after-firstFrame);
            if(frames>1024)return Status::Ownership;
            if(frames>=2) {
                status=policy_.planeReady(core_,pipe_,use_);
                if(status==Status::Ok){out=current;return Status::Ok;}
                if(status!=Status::Busy || !returning)return status;
            }
        }
        status=pollDelay(delay,started,previous,slept,timeout,50);
        if(status!=Status::Ok)return status;
    }
}
Status InheritedScanout::close(uint32_t timeout) {
    if(state_==InheritedScanoutState::Empty)return Status::Ok;
    if(state_==InheritedScanoutState::Held) {
        if(!timeout || timeout>maxRetirementUs)return Status::Invalid;
        PlaneSnapshot retired{};
        auto status=settle(timeout,true,retired);
        if(status!=Status::Ok)return status;
    }
    // Faulted means open never published PlaneLease. All operations in that
    // path were reads; no RAM/plane consumer can have been authorized by it.
    auto status=policy_.releaseUse(use_);
    if(status!=Status::Ok)return status;
    use_={};geometry_={};oldGpu_=0;original_={};state_=InheritedScanoutState::Empty;
    return Status::Ok;
}
}
