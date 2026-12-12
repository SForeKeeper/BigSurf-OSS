// SPDX-License-Identifier: MIT
#include "InheritedResources.hpp"

namespace BigSurfDisplay {
namespace {
unsigned population(uint8_t bits) {
    unsigned count=0;for(;bits;bits>>=1)count+=bits&1;return count;
}
uint32_t maximum(uint32_t a,uint32_t b) {return a>b?a:b;}
uint32_t ceilDiv(uint64_t n,uint32_t d) {return uint32_t(n/d+(n%d!=0));}
bool same(const GlobalDdb &a,const GlobalDdb &b) {
    if(a.presentPipes!=b.presentPipes || a.poweredPipes!=b.poweredPipes || a.activePipes!=b.activePipes ||
       a.poweredSlices!=b.poweredSlices || a.usedSlices!=b.usedSlices ||
       a.mbusControl!=b.mbusControl || a.joined!=b.joined) return false;
    for(unsigned pipe=0;pipe<4;++pipe)for(unsigned plane=0;plane<6;++plane) {
        const auto &x=a.allocations[pipe][plane],&y=b.allocations[pipe][plane];
        if(x.relativeStart!=y.relativeStart || x.relativeEnd!=y.relativeEnd ||
           x.physicalStart!=y.physicalStart || x.physicalEnd!=y.physicalEnd || x.enabled!=y.enabled) return false;
    }
    return true;
}
bool same(const LunarLatencies &a,const LunarLatencies &b) {
    if(a.sagvBlockUs!=b.sagvBlockUs)return false;
    for(unsigned i=0;i<6;++i)if(a.microseconds[i]!=b.microseconds[i])return false;
    return true;
}
bool same(const LunarMemoryInfo &a,const LunarMemoryInfo &b) {
    if(a.channels!=b.channels || a.count!=b.count)return false;
    for(unsigned i=0;i<8;++i) {
        const auto &x=a.points[i],&y=b.points[i];
        if(x.dclkMHz!=y.dclkMHz || x.peakMBps!=y.peakMBps || x.availableMBps!=y.availableMBps ||
           x.trp!=y.trp || x.trcd!=y.trcd || x.trdpre!=y.trdpre || x.tras!=y.tras)return false;
    }
    return true;
}
bool same(const InheritedTiming &a,const InheritedTiming &b) {
    const auto &x=a.mode,&y=b.mode;
    return x.width==y.width && x.height==y.height && x.hTotal==y.hTotal && x.vTotal==y.vTotal &&
        x.hSyncStart==y.hSyncStart && x.hSyncEnd==y.hSyncEnd && x.vSyncStart==y.vSyncStart && x.vSyncEnd==y.vSyncEnd &&
        x.pixelClockHz==y.pixelClockHz && x.hPositive==y.hPositive && x.vPositive==y.vPositive &&
        a.dataM==b.dataM && a.dataN==b.dataN && a.linkM==b.linkM && a.linkN==b.linkN &&
        a.setContextLatency==b.setContextLatency && a.transferUnit==b.transferUnit && a.frameStartDelay==b.frameStartDelay &&
        a.sourceWidth==b.sourceWidth && a.sourceHeight==b.sourceHeight && a.scaled==b.scaled &&
        a.vrr.enabled==b.vrr.enabled && a.vrr.vmin==b.vrr.vmin && a.vrr.vmax==b.vrr.vmax &&
        a.vrr.flipline==b.vrr.flipline && a.vrr.guardband==b.vrr.guardband;
}
bool same(const LinearWatermark &a,const LinearWatermark &b) {
    return a.enabled==b.enabled && a.blocks==b.blocks && a.lines==b.lines && a.minDdbBlocks==b.minDdbBlocks;
}
bool same(const InheritedWatermarks &a,const InheritedWatermarks &b) {
    if(a.ddbStart!=b.ddbStart || a.ddbEnd!=b.ddbEnd || a.enabledLevels!=b.enabledLevels ||
       a.ipcEnabled!=b.ipcEnabled || a.sagvQualified!=b.sagvQualified || !same(a.sagv,b.sagv) ||
       !same(a.transition,b.transition) || !same(a.sagvTransition,b.sagvTransition))return false;
    for(unsigned i=0;i<6;++i)if(!same(a.levels[i],b.levels[i]))return false;
    // required is derived from the same checked timing/clock/latency and WM0;
    // it contains no additional programmed hardware state.
    return true;
}
bool sameGlobals(const InheritedResources &a,const InheritedResources &b) {
    return same(a.ddb,b.ddb) && sameLunarClocks(a.clocks,b.clocks) && same(a.latencies,b.latencies) && same(a.memory,b.memory);
}
Status ownersReady(DisplayCoreOwner &core,InheritedC10Owner *const links[2],uint8_t active) {
    if(!links)return Status::Invalid;
    auto status=core.displayReady();
    if(status!=Status::Ok)return status;
    if(!active || (active&~3U))return Status::Unsupported;
    for(uint8_t pipe=0;pipe<2;++pipe)if(active&(1U<<pipe)) {
        if(!links[pipe])return Status::NotReady;
        status=links[pipe]->readyFor(core,pipe);
        if(status!=Status::Ok)return status;
    }
    return Status::Ok;
}
Status globals(DisplayCoreOwner &core,InheritedResources &out) {
    auto &r=core.registers();const auto &power=core.power();
    auto status=readGlobalDdb(r,power,out.ddb);
    if(status==Status::Ok)status=readLunarClocks(r,power,out.clocks);
    if(status==Status::Ok)status=readLunarLatencies(r,power,out.latencies);
    if(status==Status::Ok)status=readLunarMemoryInfo(r,power,out.memory);
    return status;
}
}
Status qualifyLunarRamResources(const InheritedResources &observed,bool vtdActive,LunarRamDemand &out,
                                PolicyChecks *checks) {
    const auto &ddb=observed.ddb;const auto &clocks=observed.clocks;
    // PreservedFlip: rows marked Observe in flipPolicyTable are recorded, not
    // refused (the flip programs none of this); Formula refuses on all.
    const PolicyJudge judge{checks,observed.use,0};
    Status status=Status::Ok;
    if(!ddb.activePipes || (ddb.activePipes&~3U))
        return hardRefusal(checks,Status::Unsupported,"active-pipes","%pipes",0,1,ddb.activePipes);
    if((ddb.activePipes&~ddb.poweredPipes) || (ddb.poweredPipes&~ddb.presentPipes))
        return hardRefusal(checks,Status::Ownership,"pipe-power","%pipes,%powered-pipes,%present-pipes",0,3,
                           ddb.activePipes,ddb.poweredPipes,ddb.presentPipes);
    bool topology=true;
    if((ddb.usedSlices&~ddb.poweredSlices) || (ddb.poweredSlices&~15U) || !ddb.poweredSlices ||
       ddb.poweredSlices!=clocks.dbufSliceMask || ddb.joined!=clocks.joinedMbus) {
        topology=false;
        status=judge.hard(Status::Ownership,"dbuf-topology","%pipes,%powered-pipes,%used-slices,%powered-slices,%clock-slices,joined",
                          6,ddb.activePipes,ddb.poweredPipes,ddb.usedSlices,ddb.poweredSlices,clocks.dbufSliceMask,
                          uint32_t(ddb.joined)|uint32_t(clocks.joinedMbus)<<1);
        if(status!=Status::Ok)return status;
    }
    if(ddb.joined && ddb.activePipes==3 &&
       (status=judge.hard(Status::Unsupported,"joined-mbus","%pipes",1,ddb.activePipes))!=Status::Ok)return status;
    LunarRamDemand result{};
    status=qualifyLunarClockVoltage(clocks,result.minimum.voltageIndex);
    if(status!=Status::Ok) {
        const char *labels="cdclk-khz,vco-khz,ratio,mdclk-ratio";
        if(status!=Status::Unqualified) {
            const auto hard=judge.hard(status,"cdclk-voltage",labels,4,
                clocks.cdclkKHz,clocks.vcoKHz,clocks.pllRatio,clocks.mdclkCdclkRatio);
            if(hard!=Status::Ok)return hard;
        } else if(judge.soft(status,"cdclk-voltage",labels,4,clocks.cdclkKHz,clocks.vcoKHz,clocks.pllRatio,
                             clocks.mdclkCdclkRatio))return status;
    }
    uint32_t pixels[4]{},sliceRate[4]{},slicePlanes[4]{};uint8_t ports=0;
    bool sagv=true;
    for(unsigned pipe=0;pipe<2;++pipe)if(ddb.activePipes&(1U<<pipe)) {
        const auto j=judge.at(uint8_t(pipe));
        const auto &timing=observed.timings[pipe];const auto &link=observed.links[pipe];
        const auto &wm=observed.watermarks[pipe];const auto &allocation=ddb.allocations[pipe][0];
        status=validateMode(timing.mode);
        if(status==Status::Ok && (timing.mode.pixelClockHz%1000 || timing.mode.pixelClockHz>2000000000ULL))
            status=Status::Invalid;
        if(status!=Status::Ok)return hardRefusal(checks,status,"timing","width,height,pixel-khz",uint8_t(pipe),3,
            timing.mode.width,timing.mode.height,uint32_t(timing.mode.pixelClockHz/1000));
        const uint32_t pixelKHz=uint32_t(timing.mode.pixelClockHz/1000);
        // Link facts: the flip-only path records them and never programs a link.
        uint32_t rate=0;bool spread=false;
        status=Status::Ok;
        if(link.port!=C10Port::A && link.port!=C10Port::B)status=Status::Invalid;
        else if(link.lanes!=1 && link.lanes!=2 && link.lanes!=4)status=Status::Invalid;
        else if(ports&(1U<<uint8_t(link.port)))status=Status::Ownership;
        if(status==Status::Ok) {
            ports|=uint8_t(1U<<uint8_t(link.port));
            status=decodeC10DpPll(link.pll,rate,spread);
            if(status==Status::Ok && (rate!=link.pll.rateKHz || spread!=link.pll.ssc))status=Status::Ownership;
        }
        bool linkKnown=status==Status::Ok;
        if(!linkKnown) {
            const auto hard=j.hard(status,"link-decode","port,lanes,rate-khz,pll-rate-khz,ssc",5,uint32_t(link.port),
                                   link.lanes,rate,link.pll.rateKHz,uint32_t(link.pll.ssc));
            if(hard!=Status::Ok)return hard;
        }
        if(observed.use==InheritedWatermarkUse::PreservedFlip)
            inheritedValue(checks,"link-inherited","rate-khz,lanes,pixel-khz,ssc,cdclk-khz",uint8_t(pipe),5,
                           link.pll.rateKHz,link.lanes,pixelKHz,uint32_t(link.pll.ssc),clocks.cdclkKHz);
        // Same 3% transport headroom as the fixed-mode link chooser. The
        // watermark reader separately rejects upspread and inadequate prefill.
        if(linkKnown && uint64_t(rate)*1000*link.lanes*8*100<timing.mode.pixelClockHz*24*103 &&
           j.soft(Status::Unqualified,"link-rate","rate-khz,lanes,pixel-khz",3,rate,link.lanes,pixelKHz))
            return Status::Unqualified;
        bool allocated=true;
        if(!allocation.enabled || allocation.relativeStart!=wm.ddbStart || allocation.relativeEnd!=wm.ddbEnd ||
           allocation.physicalStart>=allocation.physicalEnd || allocation.physicalEnd>4096 ||
           allocation.physicalEnd-allocation.physicalStart!=wm.ddbEnd-wm.ddbStart) {
            allocated=false;
            status=j.hard(Status::Ownership,"ddb-allocation","enabled,start,end,wm-start,wm-end,%physical",
                          6,allocation.enabled,allocation.relativeStart,allocation.relativeEnd,
                          wm.ddbStart,wm.ddbEnd,uint32_t(allocation.physicalStart)<<16|allocation.physicalEnd);
            if(status!=Status::Ok)return status;
        }
        for(unsigned plane=1;plane<6;++plane)if(ddb.allocations[pipe][plane].enabled &&
            (status=j.hard(Status::Unsupported,"ddb-other-plane","plane",1,plane+1))!=Status::Ok)return status;
        if((!(wm.enabledLevels&1) || !wm.levels[0].enabled) &&
           (status=j.hard(Status::NotReady,"wm0-disabled","%enabled-levels",1,wm.enabledLevels))!=Status::Ok)
            return status;
        sagv&=wm.sagvQualified;
        pixels[pipe]=pixelKHz;
        // Full-mode, unscaled RGB8: both pipe and plane process two pixels/clk.
        result.minimumCdclkKHz=maximum(result.minimumCdclkKHz,ceilDiv(pixels[pipe],2));
        // Pipe/DBUF service uses the raw plane rate. The VT-d allowance belongs
        // to external memory bandwidth (qualifyLinearRamBandwidth), not CDCLK.
        const uint32_t dataRate=pixels[pipe]*4;
        result.minimumCdclkKHz=maximum(result.minimumCdclkKHz,ceilDiv(uint64_t(dataRate)*10,512));
        if(allocated && topology)
            for(unsigned slice=allocation.physicalStart/1024;slice<=(allocation.physicalEnd-1U)/1024;++slice) {
                if(!(ddb.poweredSlices&(1U<<slice)))
                    return hardRefusal(checks,Status::NotReady,"dbuf-slice-power","slice,%powered-slices",uint8_t(pipe),2,
                                       slice,ddb.poweredSlices);
                sliceRate[slice]=maximum(sliceRate[slice],dataRate);++slicePlanes[slice];
            }
    }
    for(unsigned slice=0;slice<4;++slice)
        result.minimumCdclkKHz=maximum(result.minimumCdclkKHz,ceilDiv(uint64_t(sliceRate[slice])*slicePlanes[slice],64));
    if(clocks.cdclkKHz<result.minimumCdclkKHz &&
       judge.soft(Status::Unqualified,"cdclk","cdclk-khz,minimum-khz",2,clocks.cdclkKHz,result.minimumCdclkKHz))
        return Status::Unqualified;
    status=qualifyLinearRamBandwidth(observed.memory,ddb.activePipes,pixels,vtdActive,sagv,result.bandwidth);
    if(status!=Status::Ok) {
        uint32_t best=0;for(unsigned i=0;i<observed.memory.count && i<8;++i)
            if(observed.memory.points[i].availableMBps>best)best=observed.memory.points[i].availableMBps;
        const char *labels="%pipes,pixel-khz-a,pixel-khz-b,vtd,sagv,best-available-mbps";
        if(status!=Status::Unqualified) {
            const auto hard=judge.hard(status,"bandwidth",labels,6,ddb.activePipes,pixels[0],pixels[1],vtdActive,sagv,best);
            if(hard!=Status::Ok)return hard;
        } else if(judge.soft(status,"bandwidth",labels,6,ddb.activePipes,pixels[0],pixels[1],vtdActive,sagv,best))
            return status;
    }
    auto &p=result.minimum;
    p.qclkBandwidth=result.bandwidth.pmDemandBandwidth;p.qclkIndex=0;
    p.pipes=population(ddb.activePipes);p.dbufs=population(ddb.poweredSlices);if(p.dbufs>3)p.dbufs=3;
    p.phys=population(ports);p.plls=p.phys+1;p.scalers=7;
    p.cdclkMHz=ceilDiv(clocks.cdclkKHz,1000);
    for(unsigned pipe=0;pipe<2;++pipe)if(ddb.activePipes&(1U<<pipe))
        p.ddiMHz=maximum(p.ddiMHz,ceilDiv(observed.links[pipe].pll.rateKHz,1000));
    uint32_t unused0=0,unused1=0;
    status=encodePmDemand(p,unused0,unused1);
    if(status!=Status::Ok) {
        const auto hard=judge.hard(status,"pmdemand-encode","qclk-bandwidth,cdclk-mhz,ddi-mhz,voltage",4,
                                   p.qclkBandwidth,p.cdclkMHz,p.ddiMHz,p.voltageIndex);
        if(hard!=Status::Ok)return hard;
    }
    out=result;return Status::Ok;
}
Status captureInheritedResources(DisplayCoreOwner &core,InheritedC10Owner *const links[2],
                                  bool vtdActive,InheritedResources &out,InheritedWatermarkUse use,
                                  PolicyChecks *checks) {
    if(!links)return Status::Invalid;
    auto status=core.displayReady();
    if(status!=Status::Ok)return status;
    InheritedResources result{},after{};
    result.use=use;
    // Discovery is read-only. Prove concrete firmware/port ownership before
    // any message transaction or treating these observations as a resource set.
    status=globals(core,result);
    if(status==Status::Ok)status=ownersReady(core,links,result.ddb.activePipes);
    for(unsigned pipe=0;pipe<2 && status==Status::Ok;++pipe)if(result.ddb.activePipes&(1U<<pipe)) {
        status=links[pipe]->readLink(result.links[pipe],result.timings[pipe]);
        if(status!=Status::Ok)hardRefusal(checks,status,"c10-link-timing","",uint8_t(pipe));
        if(status==Status::Ok)status=readInheritedWatermarks(core.registers(),core.power(),uint8_t(pipe),
            result.timings[pipe],result.clocks,result.latencies,result.watermarks[pipe],use,checks);
        if(status==Status::Ok)status=ownersReady(core,links,result.ddb.activePipes);
    }
    if(status==Status::Ok)status=globals(core,after);
    if(status!=Status::Ok)return status;
    if(!sameGlobals(result,after))return hardRefusal(checks,Status::Busy,"globals-changed","",0);
    status=qualifyLunarRamResources(result,vtdActive,result.required,checks);
    if(status==Status::Ok)status=ownersReady(core,links,result.ddb.activePipes);
    if(status!=Status::Ok)return status;
    out=result;return Status::Ok;
}
Status verifyInheritedResources(DisplayCoreOwner &core,InheritedC10Owner *const links[2],
                                 const InheritedResources &expected) {
    auto status=ownersReady(core,links,expected.ddb.activePipes);
    if(status!=Status::Ok)return status;
    InheritedResources current{};
    status=globals(core,current);
    if(status!=Status::Ok)return status;
    if(!sameGlobals(current,expected))return Status::Ownership;
    for(unsigned pipe=0;pipe<2;++pipe)if(expected.ddb.activePipes&(1U<<pipe)) {
        status=readInheritedTiming(core.registers(),core.power(),uint8_t(pipe),expected.links[pipe],current.timings[pipe]);
        if(status==Status::Ok)status=readInheritedWatermarks(core.registers(),core.power(),uint8_t(pipe),
            current.timings[pipe],current.clocks,current.latencies,current.watermarks[pipe],expected.use);
        if(status!=Status::Ok)return status;
        if(!same(current.timings[pipe],expected.timings[pipe]) ||
           !same(current.watermarks[pipe],expected.watermarks[pipe]))return Status::Ownership;
    }
    status=globals(core,current);
    if(status!=Status::Ok)return status;
    if(!sameGlobals(current,expected))return Status::Ownership;
    return ownersReady(core,links,expected.ddb.activePipes);
}
}
