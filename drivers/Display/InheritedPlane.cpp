// SPDX-License-Identifier: MIT
#include "InheritedPlane.hpp"
#include "../GPU/GpuMemory.hpp"

namespace BigSurfDisplay {
bool samePlaneConfiguration(const PlaneSnapshot &a,const PlaneSnapshot &b) {
    return a.control==b.control && a.stride==b.stride && a.position==b.position &&
        a.size==b.size && a.offset==b.offset && a.color==b.color &&
        a.chicken==b.chicken && a.pipeSource==b.pipeSource &&
        a.transcoder==b.transcoder && a.htotal==b.htotal && a.vtotal==b.vtotal &&
        a.scaler==b.scaler && a.scalerPosition==b.scalerPosition && a.scalerSize==b.scalerSize;
}
namespace {
bool same(const PlaneSnapshot &a,const PlaneSnapshot &b) {
    return samePlaneConfiguration(a,b) && a.surface==b.surface && a.live==b.live;
}
}
Status validateInheritedPlaneSnapshot(const PlaneSnapshot &s,const Scanout &expected,uint64_t gpuAddress,bool requireLive,
                                      const char **check) {
    const char *ignored=nullptr;auto &why=check?*check:ignored;why=nullptr;
    auto result=validateScanoutGeometry(expected);
    if(result!=Status::Ok) {why="geometry";return result;}
    // PLANE_CTL: preserve arbitration/trickle/clear-color policy, reject every
    // other optional mode. Linear surfaces use GGTT directly even when the
    // global DPT facility is enabled; PLANE_CHICKEN is preserved, not changed.
    // Bit 3 is an observed firmware value: the Surface's GOP leaves
    // PLANE_CTL=0x84000008. No pinned Linux/xe/drm-kmod header defines it
    // (they name 31..8, 4 and 1:0) and no local reference documents it. It is
    // preserved, never written, like the rest of PLANE_CTL.
    constexpr uint32_t allowed=0x80000000U|0x70000000U|(4U<<24)|(1U<<14)|(1U<<13)|(1U<<3);
    if((s.control&~allowed) || (s.control&0x8f800000U)!=0x84000000U ||
       (s.color&0x30) || s.position || s.offset || (s.stride&~0xfffU) ||
       (s.transcoder&0xc0000000U)!=0xc0000000U || (s.transcoder&(3U<<21)))
        {why="plane-ctl";return Status::Unsupported;}
    const auto width=(s.size&0xffff)+1;
    const auto height=(s.size>>16)+1;
    const auto activeWidth=(s.htotal&0xffff)+1,activeHeight=(s.vtotal&0xffff)+1;
    if(width!=expected.width || height!=expected.height) {why="plane-size";return Status::Unsupported;}
    if(uint64_t(s.stride)*64!=expected.rowBytes) {why="plane-stride";return Status::Unsupported;}
    if((s.pipeSource>>16)+1!=width || (s.pipeSource&0xffff)+1!=height) {why="pipesrc";return Status::Unsupported;}
    if((s.htotal>>16)+1<=activeWidth || (s.vtotal>>16)+1<=activeHeight) {why="timing";return Status::Unsupported;}
    if(s.scaled()) {
        // skl_scaler_get_config: pipe-bound (PS_BINDING_PIPE) scaler, window
        // PS_WIN_POS/PS_WIN_SZ inside the active area. Upscale or 1:1 only.
        const uint32_t x=s.scalerPosition>>16,y=s.scalerPosition&0xffff;
        const uint32_t w=s.scalerSize>>16,h=s.scalerSize&0xffff;
        if(s.scaler&0x0e000000U) {why="scaler";return Status::Unsupported;}
        if(w<width || h<height || x+w>activeWidth || y+h>activeHeight) {why="scaler-window";return Status::Unsupported;}
    } else if(activeWidth!=width || activeHeight!=height) {why="active-area";return Status::Unsupported;}
    // The firmware's surface: anywhere in the GGTT VA the GSM maps, also above
    // GUC_GGTT_TOP (#46); it is only read and flipped away from.
    if(gpuAddress<BigSurfGpu::lnlGgttStart || gpuAddress>=BigSurfGpu::lnlGgttVaEnd ||
       expected.rowBytes*expected.height>BigSurfGpu::lnlGgttVaEnd-gpuAddress || (gpuAddress&4095))
        {why="surface-range";return Status::Ownership;}
    if(s.surface!=gpuAddress) {why="surface";return Status::Ownership;}
    if(requireLive && s.live!=gpuAddress) {why="live";return Status::Ownership;}
    return Status::Ok;
}
Status readInheritedPlaneSnapshot(Registers &registers,uint8_t pipe,PlaneSnapshot &out) {
    if(pipe>1) return Status::Unsupported;
    PlaneSnapshot s{};
    const uint32_t step=uint32_t(pipe)*0x1000;
    // skl_universal_plane_regs.h and intel_display_regs.h, pinned c03c1a14507d.
    // Scaler 1 of the pipe (0x68180/0x68170/0x68174, +0x800 per pipe) is
    // always present; the second, possibly fused-off scaler is never read.
    const uint32_t offsets[]={0x70180,0x70188,0x7018c,0x70190,0x7019c,0x701a4,
        0x701ac,0x701cc,0x7026c,0x6001c,0x70008,0x60000,0x6000c,
        0x68180,0x68170,0x68174};
    const uint32_t steps[]={step,step,step,step,step,step,step,step,step,step,step,step,step,
        uint32_t(pipe)*0x800,uint32_t(pipe)*0x800,uint32_t(pipe)*0x800};
    uint32_t *fields[]={&s.control,&s.stride,&s.position,&s.size,&s.surface,&s.offset,
        &s.live,&s.color,&s.chicken,&s.pipeSource,&s.transcoder,&s.htotal,&s.vtotal,
        &s.scaler,&s.scalerPosition,&s.scalerSize};
    static_assert(sizeof(offsets)==sizeof(steps) && sizeof(offsets)/sizeof(offsets[0])==sizeof(fields)/sizeof(fields[0]),
                  "snapshot fields");
    for(unsigned i=0;i<sizeof(offsets)/sizeof(offsets[0]);++i) {
        auto result=registers.read32(offsets[i]+steps[i],*fields[i]);
        if(result!=Status::Ok) return result;
        if(*fields[i]==0xffffffffU)return Status::IO;
    }
    out=s;
    return Status::Ok;
}
Status InheritedPlane::leaseReady(bool &busy) {
    clearBusyCheck();
    auto result=lease_.ready(pipe_);
    if(result==Status::Busy) {
        busy=true;++busyCount_;
        busyName_=lastBusyCheck()?lastBusyCheck():"unnamed";
    }
    return result;
}
Status InheritedPlane::read(PlaneSnapshot &out,bool *busy) {
    if(pipe_>1)return Status::Unsupported;
    bool leaseBusy=false;
    auto result=leaseReady(leaseBusy);
    if(busy)*busy=leaseBusy;
    return result==Status::Ok?readInheritedPlaneSnapshot(registers_,pipe_,out):result;
}
Status InheritedPlane::capture(const Scanout &expected,uint64_t gpuAddress) {
    if(state_!=RelocationState::Empty && state_!=RelocationState::Retired) return Status::Busy;
    PlaneSnapshot first{},second{};
    auto result=read(first);
    if(result==Status::Ok) result=read(second);
    if(result!=Status::Ok) return result;
    if(!same(first,second)) return Status::Busy;
    result=validateInheritedPlaneSnapshot(first,expected,gpuAddress);
    if(result!=Status::Ok) return result;
    captured_=first;
    requiredBytes_=expected.rowBytes*expected.height; // geometry validation checked overflow
    attemptedWrite_=false;
    state_=RelocationState::Captured;
    return Status::Ok;
}
Status InheritedPlane::relocate(uint64_t gpuAddress,uint64_t bytes,uint32_t timeoutUs,
                                PlaneRetirement &out) {
    if(state_!=RelocationState::Captured) return Status::NotReady;
    if(!timeoutUs || timeoutUs>maxRetirementUs || (gpuAddress&4095) || (bytes&4095) ||
       bytes<requiredBytes_ || gpuAddress<BigSurfGpu::lnlGgttStart ||
       gpuAddress>=BigSurfGpu::lnlGgttEnd || bytes>BigSurfGpu::lnlGgttEnd-gpuAddress ||
       overlaps({gpuAddress,bytes},{captured_.surface,requiredBytes_}))
        return Status::Invalid;
    const auto started=delay_.nowUs();
    busyCount_=0;busyName_=nullptr;latchedBusy_=false;
    PlaneSnapshot current{};
    auto result=read(current); // strict: a Busy before the write refuses
    if(result!=Status::Ok) return fail(result);
    if(!same(current,captured_)) return fail(Status::Ownership);
    const auto now=delay_.nowUs();
    if(now<started)return fail(Status::IO);
    if(now-started>=timeoutUs)return fail(Status::Timeout);
    const uint32_t step=uint32_t(pipe_)*0x1000;
    state_=RelocationState::Armed;
    target_=gpuAddress;
    attemptedWrite_=true; // even a failed MMIO write may have reached the plane
    result=registers_.write32(0x7019c+step,uint32_t(gpuAddress));
    if(result!=Status::Ok) return fail(result);
    uint32_t posted=0;
    result=registers_.read32(0x7019c+step,posted);
    if(result!=Status::Ok) return fail(result);
    if(posted!=gpuAddress) return fail(Status::Ownership);
    return retire(uint32_t(gpuAddress),captured_.surface,started,now,timeoutUs,out);
}
Status InheritedPlane::revert(uint32_t timeoutUs,PlaneRetirement &out) {
    if(state_!=RelocationState::Faulted || !attemptedWrite_ || !target_) return Status::NotReady;
    if(!timeoutUs || timeoutUs>maxRetirementUs) return Status::Invalid;
    const uint32_t original=captured_.surface,failed=uint32_t(target_);
    const auto started=delay_.nowUs();
    auto previous=started;uint32_t slept=0;
    busyCount_=0;busyName_=nullptr;latchedBusy_=false;
    PlaneSnapshot current{};
    for(;;) {
        bool busy=false;
        auto result=read(current,&busy);
        if(result==Status::Ok) break;
        if(!busy) return result;
        result=pollDelay(delay_,started,previous,slept,timeoutUs,50);
        if(result!=Status::Ok) return result==Status::Timeout?Status::Busy:result;
    }
    // Only the configuration captured before the flip, with one of this
    // transaction's two addresses in PLANE_SURF and in the live latch.
    if(!samePlaneConfiguration(current,captured_) ||
       (current.surface!=failed && current.surface!=original) ||
       (current.live!=failed && current.live!=original)) return Status::Ownership;
    const auto now=delay_.nowUs();
    if(now<started)return Status::IO;
    if(now-started>=timeoutUs)return Status::Timeout;
    const uint32_t step=uint32_t(pipe_)*0x1000;
    state_=RelocationState::Armed;
    auto result=registers_.write32(0x7019c+step,original);
    if(result!=Status::Ok) return fail(result);
    uint32_t posted=0;
    result=registers_.read32(0x7019c+step,posted);
    if(result!=Status::Ok) return fail(result);
    if(posted!=original) return fail(Status::Ownership);
    result=retire(original,failed,started,now,timeoutUs,out);
    if(result==Status::Ok) target_=0;
    return result;
}
Status readScalerPhases(Registers &registers,uint8_t pipe,uint32_t &vertical,uint32_t &horizontal) {
    if(pipe>1) return Status::Unsupported;
    const uint32_t step=uint32_t(pipe)*0x800;
    // PS_VPHASE/PS_HPHASE of scaler 1 (intel_display_regs.h _PS_VPHASE_1A 0x68188, _PS_HPHASE_1A 0x68194).
    auto result=registers.read32(0x68188+step,vertical);
    if(result==Status::Ok) result=registers.read32(0x68194+step,horizontal);
    if(result!=Status::Ok) return result;
    return vertical==0xffffffffU || horizontal==0xffffffffU ? Status::IO : Status::Ok;
}
namespace {
PlaneSnapshot withGeometry(PlaneSnapshot s,const PlaneGeometry &g,uint32_t surface) {
    s.pipeSource=g.pipeSource;s.size=g.size;s.stride=g.stride;s.surface=s.live=surface;
    return s;
}
// Every field a reconfigure changes holds one of the two transaction values,
// and nothing else of the configuration moved (a torn or pending update).
bool betweenGeometries(const PlaneSnapshot &current,const PlaneSnapshot &a,const PlaneSnapshot &b) {
    auto probe=current;
    if(probe.pipeSource!=a.pipeSource && probe.pipeSource!=b.pipeSource) return false;
    if(probe.size!=a.size && probe.size!=b.size) return false;
    if(probe.stride!=a.stride && probe.stride!=b.stride) return false;
    probe.pipeSource=a.pipeSource;probe.size=a.size;probe.stride=a.stride;
    return samePlaneConfiguration(probe,a);
}
uint32_t quietUs(uint32_t frameUs) {
    // Clear of the delayed vblank and its set-context-latency lines: 1/16 of
    // a frame (about 1 ms at 60 Hz), at least 50 us.
    const uint32_t quiet=frameUs/16;
    return quiet<50?50:quiet;
}
}
Status InheritedPlane::evade(uint32_t frameUs,uint64_t started,uint64_t &previous,uint32_t timeoutUs,uint32_t &frame) {
    // intel_vblank_evade: no writes close to the vblank that latches them.
    // Wait for a frame counter edge, then a quiet interval into the frame.
    const uint32_t frameAddress=0x70040+uint32_t(pipe_)*0x1000;
    uint32_t first=0,now=0,slept=0;
    auto result=registers_.read32(frameAddress,first);
    if(result!=Status::Ok) return result;
    for(;;) {
        result=registers_.read32(frameAddress,now);
        if(result!=Status::Ok) return result;
        if(now!=first) break;
        result=pollDelay(delay_,started,previous,slept,timeoutUs,50);
        if(result!=Status::Ok) return result;
    }
    delay_.sleepUs(quietUs(frameUs));
    result=registers_.read32(frameAddress,frame);
    if(result!=Status::Ok) return result;
    // The quiet interval must not have reached the next edge.
    return frame==now ? Status::Ok : Status::Busy;
}
Status InheritedPlane::writeGeometry(const PlaneSnapshot &config,const PlaneGeometry &g,uint32_t surface,uint32_t frame,
                                     uint32_t) {
    const uint32_t step=uint32_t(pipe_)*0x1000,scaler=uint32_t(pipe_)*0x800;
    // skl_pfit_enable order (WIN_SZ last arms the scaler), then
    // intel_set_pipe_src_size, then the plane (noarm stride/size, arm SURF).
    const uint32_t writes[][2]={
        {0x68180+scaler,config.scaler},{0x68188+scaler,g.verticalPhase},{0x68194+scaler,g.horizontalPhase},
        {0x68170+scaler,config.scalerPosition},{0x68174+scaler,config.scalerSize},
        {0x6001c+step,g.pipeSource},{0x70188+step,g.stride},{0x70190+step,g.size},{0x7019c+step,surface}};
    state_=RelocationState::Armed;
    attemptedWrite_=true; // even a failed MMIO write may have reached the pipe
    written_=g;
    for(const auto &w:writes) {
        auto result=registers_.write32(w[0],w[1]);
        if(result!=Status::Ok) return fail(result);
    }
    uint32_t after=0;
    auto result=registers_.read32(0x70040+step,after);
    if(result!=Status::Ok) return fail(result);
    torn_=after!=frame;
    return Status::Ok;
}
Status InheritedPlane::awaitLatch(uint32_t surface,uint64_t started,uint64_t &previous,uint32_t timeoutUs) {
    // Raw reads only: until the latch, a double-buffered register may read
    // its pending value, which no lease check could match. One more frame
    // edge after SURFLIVE shows the target puts every armed value live.
    const uint32_t step=uint32_t(pipe_)*0x1000;
    uint32_t slept=0,live=0,frame=0,seen=0;bool observed=false;
    for(;;) {
        auto result=registers_.read32(0x701ac+step,live);
        if(result==Status::Ok) result=registers_.read32(0x70040+step,frame);
        if(result!=Status::Ok) return fail(result);
        if(live==surface) {
            if(!observed) {observed=true;seen=frame;}
            else if(frame!=seen) return Status::Ok;
        }
        result=pollDelay(delay_,started,previous,slept,timeoutUs,50);
        if(result!=Status::Ok) return fail(result);
    }
}
Status InheritedPlane::readBack(const PlaneGeometry &g,uint32_t surface) {
    const uint32_t step=uint32_t(pipe_)*0x1000;
    uint32_t source=0,stride=0,size=0,posted=0,vertical=0,horizontal=0;
    auto result=registers_.read32(0x6001c+step,source);
    if(result==Status::Ok) result=registers_.read32(0x70188+step,stride);
    if(result==Status::Ok) result=registers_.read32(0x70190+step,size);
    if(result==Status::Ok) result=registers_.read32(0x7019c+step,posted);
    if(result==Status::Ok) result=readScalerPhases(registers_,pipe_,vertical,horizontal);
    if(result!=Status::Ok) return fail(result);
    if(source!=g.pipeSource || stride!=g.stride || size!=g.size || posted!=surface ||
       vertical!=g.verticalPhase || horizontal!=g.horizontalPhase) return fail(Status::Ownership);
    return Status::Ok;
}
Status InheritedPlane::flip(uint32_t address) {
    return registers_.write32(0x7019c+uint32_t(pipe_)*0x1000,address);
}
Status InheritedPlane::live(uint32_t &address) {
    return registers_.read32(0x701ac+uint32_t(pipe_)*0x1000,address);
}
Status InheritedPlane::reconfigure(const PlaneGeometry &target,uint64_t gpuAddress,uint32_t frameUs,uint32_t timeoutUs,
                                   PlaneRetirement &out) {
    if(state_!=RelocationState::Retired || !captured_.scaled()) return Status::NotReady;
    if(!timeoutUs || timeoutUs>maxRetirementUs || !frameUs || frameUs>timeoutUs || (gpuAddress&4095) ||
       gpuAddress<BigSurfGpu::lnlGgttStart || gpuAddress>=BigSurfGpu::lnlGgttEnd ||
       gpuAddress==captured_.surface || !target.pipeSource || !target.size || !target.stride)
        return Status::Invalid;
    busyCount_=0;busyName_=nullptr;latchedBusy_=false;torn_=false;
    // Strict and raw before the write: the configuration retired last, its
    // surface live, and the phases as they are now (kept for the revert).
    PlaneSnapshot current{};uint32_t vertical=0,horizontal=0;
    auto result=readInheritedPlaneSnapshot(registers_,pipe_,current);
    if(result==Status::Ok) result=readScalerPhases(registers_,pipe_,vertical,horizontal);
    if(result!=Status::Ok) return result;
    if(!same(current,captured_) || current.live!=captured_.surface) return Status::Ownership;
    const auto started=delay_.nowUs();auto previous=started;
    uint32_t frame=0;
    result=evade(frameUs,started,previous,timeoutUs,frame);
    if(result!=Status::Ok) return result; // nothing written: still Retired
    before_=captured_;previous_=PlaneGeometry{captured_.pipeSource,captured_.size,captured_.stride,vertical,horizontal};
    reconfigureFrom_=captured_.surface;reconfiguring_=true;
    target_=gpuAddress;
    result=writeGeometry(captured_,target,uint32_t(gpuAddress),frame,frameUs);
    if(result!=Status::Ok) return result;
    const auto written=delay_.nowUs();auto since=written;
    result=awaitLatch(uint32_t(gpuAddress),written,since,timeoutUs);
    if(result!=Status::Ok) return result;
    result=readBack(target,uint32_t(gpuAddress));
    if(result!=Status::Ok) return result;
    captured_=withGeometry(before_,target,uint32_t(gpuAddress));
    result=retire(uint32_t(gpuAddress),reconfigureFrom_,written,since,timeoutUs,out);
    if(result==Status::Ok) reconfiguring_=false;
    return result;
}
Status InheritedPlane::revertGeometry(uint32_t frameUs,uint32_t timeoutUs,PlaneRetirement &out) {
    if(state_!=RelocationState::Faulted || !attemptedWrite_ || !reconfiguring_ || !target_) return Status::NotReady;
    if(!timeoutUs || timeoutUs>maxRetirementUs || !frameUs || frameUs>timeoutUs) return Status::Invalid;
    const uint32_t original=reconfigureFrom_,failed=uint32_t(target_);
    const auto targetConfig=withGeometry(before_,written_,failed);
    const auto started=delay_.nowUs();
    auto previous=started;
    busyCount_=0;busyName_=nullptr;latchedBusy_=false;torn_=false;
    // Raw: the lease (already retargeted back) cannot match a latched target
    // geometry; it checks the restored one in the retirement.
    PlaneSnapshot current{};
    auto result=readInheritedPlaneSnapshot(registers_,pipe_,current);
    if(result!=Status::Ok) return result;
    if(!betweenGeometries(current,before_,targetConfig) ||
       (current.surface!=failed && current.surface!=original) ||
       (current.live!=failed && current.live!=original)) return Status::Ownership;
    uint32_t frame=0;
    result=evade(frameUs,started,previous,timeoutUs,frame);
    if(result!=Status::Ok) return result;
    result=writeGeometry(before_,previous_,original,frame,frameUs);
    if(result!=Status::Ok) return result;
    const auto written=delay_.nowUs();auto since=written;
    result=awaitLatch(original,written,since,timeoutUs);
    if(result!=Status::Ok) return result;
    result=readBack(previous_,original);
    if(result!=Status::Ok) return result;
    captured_=before_;
    result=retire(original,failed,written,since,timeoutUs,out);
    if(result==Status::Ok) {target_=0;reconfiguring_=false;}
    return result;
}
Status InheritedPlane::retire(uint32_t target,uint32_t from,uint64_t started,uint64_t previous,
                              uint32_t timeoutUs,PlaneRetirement &out) {
    const uint32_t step=uint32_t(pipe_)*0x1000;
    PlaneSnapshot current{},latchedSnapshot{};
    bool observed=false,latched=false;
    uint32_t firstFrame=0,latchedFrame=0,slept=0;
    for(;;) {
        uint32_t before=0,after=0;bool busy=false;
        auto result=leaseReady(busy);
        if(result==Status::Ok) result=registers_.read32(0x70040+step,before);
        if(result==Status::Ok) result=read(current,&busy);
        if(result==Status::Ok) result=registers_.read32(0x70040+step,after);
        // #44: a Busy lease (busyCheck: two reads differ, a DMC/DSB/C10/CDCLK/
        // power-well busy bit) is transient firmware activity, not a refusal.
        // Poll on to the same deadline; every other result still fails at once.
        if(result!=Status::Ok && !busy) return fail(result);
        if(result==Status::Ok) {
            if(!samePlaneConfiguration(current,captured_) || current.surface!=target)
                return fail(Status::Ownership);
            if(current.live!=from && current.live!=target)
                return fail(Status::Ownership);
            if(observed && current.live!=target) return fail(Status::Ownership);
            if(before==after && current.live==target) {
                if(!observed) { firstFrame=after; observed=true; }
                const auto frames=uint32_t(after-firstFrame); // includes natural 32-bit wrap
                if(frames>1024) return fail(Status::Ownership); // counter reset/backward jump
                // A live address alone is not retirement. Require two complete
                // frame advances after a stable observation of the new address.
                // Lease excludes resets, low-power scanout and concurrent modesets.
                if(frames>=2) {
                    if(!latched){latched=true;latchedSnapshot=current;latchedFrame=after;}
                    result=leaseReady(busy);
                    if(result==Status::Ok) {
                        out={from,target,firstFrame,after};
                        captured_=current;
                        state_=RelocationState::Retired;
                        return Status::Ok;
                    }
                    if(!busy)return fail(result);
                }
            }
        }
        result=pollDelay(delay_,started,previous,slept,timeoutUs,50);
        if(result==Status::Timeout && busy) {
            // The latch was verified under a ready lease (two frames on the
            // target, configuration unchanged); only the closing re-check
            // stayed Busy. The plane scans the target: retire, flagged.
            if(latched) {
                latchedBusy_=true;
                out={from,target,firstFrame,latchedFrame};
                captured_=latchedSnapshot;
                state_=RelocationState::Retired;
                return Status::Ok;
            }
            return fail(Status::Busy);
        }
        if(result!=Status::Ok) return fail(result);
    }
}
}
