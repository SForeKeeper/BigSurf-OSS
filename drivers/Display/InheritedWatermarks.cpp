// SPDX-License-Identifier: MIT
#include "InheritedWatermarks.hpp"

namespace BigSurfDisplay {
namespace {
struct Judge : PolicyJudge {
    bool preserved;
    Judge(PolicyChecks *c,InheritedWatermarkUse use,uint8_t pipe)
        :PolicyJudge{c,use,pipe},preserved(use==InheritedWatermarkUse::PreservedFlip) {}
    // A watermark/DDB value check (Observe rows): Inherited on the flip-only
    // path, otherwise a refusal. True means stop (refuse now).
    bool shortfall(const char *name,const char *labels,uint8_t n,uint32_t a=0,uint32_t b=0,
                   uint32_t c=0,uint32_t d=0,uint32_t e=0,uint32_t f=0) const {
        return soft(Status::Unqualified,name,labels,n,a,b,c,d,e,f);
    }
};
Status decode(uint32_t raw,uint32_t address,bool transition,uint16_t allocation,const Judge &j,LinearWatermark &out) {
    if(!(raw&0x80000000U)) { out={};return Status::Ok; }
    // LNL: eight line bits and 13 block bits. No ignore-lines or Xe3 automatic
    // minimum allocation semantics. Transition watermarks use blocks only.
    if(raw&~0x803fdfffU) {
        const auto status=j.hard(Status::Unsupported,"wm-encoding","%register,%raw",2,address,raw);
        if(status!=Status::Ok) return status;
    }
    LinearWatermark result{};
    result.enabled=true;result.blocks=uint16_t(raw&8191);result.lines=uint8_t((raw>>14)&255);
    if((!result.blocks || (transition?result.lines!=0:result.lines==0)) &&
       j.soft(Status::Unqualified,"wm-encoding","%register,%raw",2,address,raw))
        return Status::Unqualified;
    const uint32_t margin=transition?1:(result.blocks+9)/10+1;
    result.minDdbBlocks=uint16_t(result.blocks+margin);
    if(result.minDdbBlocks>allocation &&
       j.shortfall("wm-ddb-margin","%register,blocks,min-ddb,allocation",4,address,result.blocks,result.minDdbBlocks,allocation))
        return Status::Unqualified;
    out=result;return Status::Ok;
}
bool sufficient(const LinearWatermark &actual,const LinearWatermark &needed) {
    return needed.enabled && actual.blocks>=needed.blocks && actual.lines>=needed.lines;
}
bool transitionOk(const LinearWatermark &actual,const LinearWatermark &wm0,bool ipc) {
    return !actual.enabled || (ipc && wm0.enabled && uint32_t(actual.blocks)>=uint32_t(wm0.blocks)+14);
}
}
Status readInheritedWatermarks(Registers &registers,const InheritedPower &power,uint8_t pipe,
                               const InheritedTiming &timing,const LunarClocks &clocks,
                               const LunarLatencies &latencies,InheritedWatermarks &out,
                               InheritedWatermarkUse use,PolicyChecks *checks) {
    if(pipe>1) return Status::Unsupported;
    auto status=validateMode(timing.mode);
    if(status!=Status::Ok) return status;
    InheritedLinkRoute before{},after{};
    status=checkInheritedFeatures(registers,power,pipe,before);
    if(status!=Status::Ok) return status;
    const auto step=uint32_t(pipe)*0x1000;
    const uint32_t addresses[]={
        0x70180+step,0x70280+step,0x70380+step,0x70480+step,0x70580+step,
        0x70080+step,0x70190+step,0x7018c+step,0x701a4+step,0x7027c+step,
        0x70240+step,0x70244+step,0x70248+step,0x7024c+step,0x70250+step,0x70254+step,
        0x70258+step,0x70268+step,0x7025c+step,0x45004};
    constexpr unsigned count=sizeof(addresses)/sizeof(addresses[0]);
    uint32_t words[2][count]{};
    for(unsigned pass=0;pass<2;++pass) {
        status=power.ready();
        if(status!=Status::Ok) return status;
        for(unsigned i=0;i<count;++i) {
            status=registers.read32(addresses[i],words[pass][i]);
            if(status!=Status::Ok) return status;
            if(words[pass][i]==0xffffffffU) return Status::IO;
        }
    }
    for(unsigned i=0;i<count;++i) if(words[0][i]!=words[1][i]) {
        busyCheck("wm-capture-changed");
        return hardRefusal(checks,Status::Busy,"wm-capture-changed","%register,%first,%second",pipe,3,
                           addresses[i],words[0][i],words[1][i]);
    }
    status=checkInheritedFeatures(registers,power,pipe,after);
    if(status!=Status::Ok) return status;
    if(!sameInheritedState(before,after) || before.scaled()!=timing.scaled ||
       before.vrr()!=timing.vrr.enabled) return Status::Ownership;
    const auto *w=words[0];
    // Bit 3 is the Surface GOP's observed, preserved PLANE_CTL bit (K1, see
    // validateInheritedPlaneSnapshot); it is never written.
    constexpr uint32_t linear=0x80000000U|0x70000000U|(4U<<24)|(1U<<14)|(1U<<13)|(1U<<3);
    if((w[0]&~linear) || (w[0]&0x8f800000U)!=0x84000000U || (w[5]&0x27) || w[7] || w[8])
        return hardRefusal(checks,Status::Unsupported,"wm-plane","%ctl,%cursor,%offset,%pos",pipe,4,w[0],w[5],w[7],w[8]);
    for(unsigned plane=1;plane<5;++plane) if(w[plane]&0x80000000U)
        return hardRefusal(checks,Status::Unsupported,"wm-other-plane","plane,%ctl",pipe,2,plane+1,w[plane]);
    // The plane covers the pipe source: the full mode, or the inherited
    // pipe scaler's input (PIPESRC).
    if((w[6]&0xffff)+1!=timing.planeWidth() || (w[6]>>16)+1!=timing.planeHeight())
        return hardRefusal(checks,Status::Ownership,"wm-plane-size","%size,source-width,source-height",pipe,3,
                           w[6],timing.planeWidth(),timing.planeHeight());
    // End zero is the disabled interval encoding, not a one-block allocation
    // at address zero. LNL implements 12-bit addresses; bit 12/28 is Xe3p.
    const Judge j(checks,use,pipe);
    if(w[9]&~0x0fff0fffU) {
        status=j.hard(Status::Unsupported,"ddb-encoding","%ddb",1,w[9]);
        if(status!=Status::Ok) return status;
    }
    InheritedWatermarks result{};
    result.ddbStart=uint16_t(w[9]&4095);
    result.ddbEnd=uint16_t((w[9]>>16)&4095);
    if(!result.ddbEnd) return hardRefusal(checks,Status::NotReady,"ddb-disabled","%ddb",pipe,1,w[9]);
    ++result.ddbEnd;
    if(result.ddbStart>=result.ddbEnd) return hardRefusal(checks,Status::Unqualified,"ddb-interval","%ddb",pipe,1,w[9]);
    const auto allocation=uint16_t(result.ddbEnd-result.ddbStart);
    if(j.preserved) {
        // #36: the values the flip-only path inherits and never reprograms.
        inheritedValue(checks,"wm-preserved","%wm0,%sagv,%trans,%sagv-trans,%ddb,%0x45004",pipe,6,
                       w[10],w[16],w[17],w[18],w[9],w[19]);
        inheritedValue(checks,"wm-preserved-levels","%wm1,%wm2,%wm3,%wm4,%wm5",pipe,5,w[11],w[12],w[13],w[14],w[15]);
    }
    for(unsigned level=0;level<6;++level) {
        status=decode(w[10+level],0x70240+step+4*level,false,allocation,j,result.levels[level]);
        if(status!=Status::Ok) return status;
    }
    if(!result.levels[0].enabled && (status=j.hard(Status::NotReady,"wm0-disabled","%wm0",1,w[10]))!=Status::Ok)
        return status;
    if((status=decode(w[16],0x70258+step,false,allocation,j,result.sagv))!=Status::Ok ||
       (status=decode(w[17],0x70268+step,true,allocation,j,result.transition))!=Status::Ok ||
       (status=decode(w[18],0x7025c+step,true,allocation,j,result.sagvTransition))!=Status::Ok) return status;
    status=computeLinearPrefill(timing,clocks.cdclkKHz,latencies,allocation,result.required,result.levels[0].lines);
    const bool formula=status==Status::Ok;
    if(!formula) {
        const auto &m=timing.mode;
        const uint32_t available=timing.vrr.enabled?timing.vrr.guardband:
            uint32_t(m.vTotal-m.height-timing.setContextLatency);
        const char *labels="wm0-lines,vblank-lines,cdclk-khz,pixel-khz,plane-width,scaled";
        const uint32_t pixel=uint32_t(m.pixelClockHz/1000);
        if(status!=Status::Unqualified) {
            const auto hard=j.hard(status,"prefill",labels,6,result.levels[0].lines,available,
                                   clocks.cdclkKHz,pixel,timing.planeWidth(),timing.scaled);
            if(hard!=Status::Ok) return hard;
        } else if(j.soft(status,"prefill",labels,6,result.levels[0].lines,available,
                         clocks.cdclkKHz,pixel,timing.planeWidth(),timing.scaled)) return status;
    }
    bool disabled=false;
    for(unsigned level=0;level<6;++level) {
        const auto &actual=result.levels[level];
        if(!actual.enabled) { disabled=true;continue; }
        if(disabled && j.shortfall("wm-level-order","level,%raw",2,level,w[10+level])) return Status::Unqualified;
        if(formula) {
            const auto &need=result.required.watermarks.levels[level];
            if(!sufficient(actual,need) &&
               j.shortfall("wm-level","level,blocks,lines,need-enabled,need-blocks,need-lines",6,
                           level,actual.blocks,actual.lines,need.enabled,need.blocks,need.lines))
                return Status::Unqualified;
        }
        const auto &lower=result.levels[level?level-1:0];
        if(level && (actual.blocks<lower.blocks || actual.lines<lower.lines) &&
           j.shortfall("wm-level-monotonic","level,blocks,lines,lower-blocks,lower-lines",5,
                       level,actual.blocks,actual.lines,lower.blocks,lower.lines))
            return Status::Unqualified;
        result.enabledLevels|=uint8_t(1U<<level);
    }
    if(result.sagv.enabled) {
        const auto &need=result.required.watermarks.sagv;
        const bool enough=formula && sufficient(result.sagv,need);
        if(formula && !enough &&
           j.shortfall("wm-sagv","blocks,lines,need-enabled,need-blocks,need-lines,need-prefill-lines",6,
                       result.sagv.blocks,result.sagv.lines,need.enabled,need.blocks,need.lines,
                       result.required.sagvRequiredLines))
            return Status::Unqualified;
        // Preserved: the firmware already runs SAGV with this watermark.
        result.sagvQualified=enough || j.preserved;
    }
    result.ipcEnabled=(w[19]&8)!=0;
    if(!transitionOk(result.transition,result.levels[0],result.ipcEnabled) &&
       j.shortfall("wm-transition","%register,blocks,wm0-blocks,ipc",4,0x70268+step,
                   result.transition.blocks,result.levels[0].blocks,result.ipcEnabled))
        return Status::Unqualified;
    if(!transitionOk(result.sagvTransition,result.sagv,result.ipcEnabled) &&
       j.shortfall("wm-transition","%register,blocks,wm0-blocks,ipc",4,0x7025c+step,
                   result.sagvTransition.blocks,result.sagv.blocks,result.ipcEnabled))
        return Status::Unqualified;
    out=result;return Status::Ok;
}
}
