// SPDX-License-Identifier: MIT
// LNL LPDDR bandwidth rules: Intel's MIT-licensed intel_bw.c/intel_dram.c.
#include "LunarBandwidth.hpp"

namespace BigSurfDisplay {
namespace {
Status read(Registers &registers,uint32_t address,uint32_t &out) {
    auto status=registers.read32(address,out);
    return status==Status::Ok && out==0xffffffffU?Status::IO:status;
}
bool channelsValid(unsigned channels) {
    return channels==1 || channels==2 || channels==4 || channels==8;
}
uint32_t minimum(uint32_t a,uint32_t b) { return a<b?a:b; }
uint32_t maximum(uint32_t a,uint32_t b) { return a>b?a:b; }
Status calculate(LunarMemoryInfo &info) {
    if(!channelsValid(info.channels) || !info.count || info.count>8) return Status::Unsupported;
    uint32_t peak=0;
    for(unsigned i=0;i<info.count;++i) {
        auto &p=info.points[i];
        if(!p.dclkMHz || p.dclkMHz>65535 || !p.trp || !p.trcd || !p.trdpre || !p.tras ||
           p.trp>255 || p.trcd>255 || p.trdpre>255 || p.tras>511) return Status::Unqualified;
        p.peakMBps=info.channels*2U*p.dclkMHz; // LPDDR5: 16 bits per channel
        peak=maximum(peak,p.peakMBps);
    }
    const auto cap=minimum(38000,peak*60/100);
    const unsigned deinterleave=info.channels<8?2:4;
    const unsigned cachelines=32*deinterleave/info.channels;
    // Display20's burst=32, RTIDs=256. For supported channel counts the
    // next plane-group threshold is zero (cachelines == clperchgroup), so
    // every positive plane count uses group 0. Do not use Xe3's parameters.
    for(unsigned i=0;i<info.count;++i) {
        auto &p=info.points[i];
        const auto cycles=maximum(p.trp+p.tras,p.trp+p.trcd+(cachelines-1)*16+p.trdpre);
        const auto raw=uint64_t(p.dclkMHz)*cachelines*32*info.channels/cycles;
        p.availableMBps=minimum(cap,uint32_t(raw*90/100));
        if(!p.availableMBps) return Status::Unqualified;
    }
    return Status::Ok;
}
}
Status readLunarMemoryInfo(Registers &registers,const InheritedPower &power,LunarMemoryInfo &out) {
    uint32_t words[2][18]{};
    for(unsigned pass=0;pass<2;++pass) {
        auto status=power.ready();
        if(status!=Status::Ok) return status;
        auto *w=words[pass];
        if((status=read(registers,0x510a0,w[0]))!=Status::Ok) return status;
        if((w[0]>>14)!=(20U<<8)) return Status::Unsupported;
        if((status=read(registers,0x45700,w[1]))!=Status::Ok) return status;
        // Encoding 2 is LPDDR5 (including LPDDR5X). Reject saturated Xe3p
        // channel counts and its ECC flag; no fallback to guessed channels.
        const auto channels=(w[1]>>4)&15,count=(w[1]>>8)&15;
        if((w[1]&15)!=2 || (w[1]&~0xfffU) || !channelsValid(channels) || !count || count>8)
            return Status::Unsupported;
        // Reject an altered count before accessing its newly described table.
        if(pass && (w[0]!=words[0][0] || w[1]!=words[0][1])) return busyCheck("memory-info-unstable");
        for(unsigned i=0;i<2*count;++i)
            if((status=read(registers,0x45710+4*i,w[2+i]))!=Status::Ok) return status;
    }
    for(unsigned i=0;i<18;++i) if(words[0][i]!=words[1][i]) return busyCheck("memory-info-unstable");
    auto status=power.ready();
    if(status!=Status::Ok) return status;
    LunarMemoryInfo result{};
    result.channels=uint8_t((words[0][1]>>4)&15);result.count=uint8_t((words[0][1]>>8)&15);
    for(unsigned i=0;i<result.count;++i) {
        const auto low=words[0][2+2*i],high=words[0][3+2*i];
        if(high&~0x1ffffU) return Status::Unsupported;
        auto &p=result.points[i];
        p.dclkMHz=((low&65535)*100+3)/6;
        p.trp=uint16_t((low>>16)&255);p.trcd=uint16_t(low>>24);
        p.trdpre=uint16_t(high&255);p.tras=uint16_t((high>>8)&511);
    }
    status=calculate(result);
    if(status!=Status::Ok) return status;
    out=result;return Status::Ok;
}
Status qualifyLinearRamBandwidth(const LunarMemoryInfo &observed,uint8_t activePipes,
                                  const uint32_t pixelClockKHz[4],bool vtdActive,
                                  bool sagvAllowed,LinearBandwidthDemand &out) {
    if(!activePipes || (activePipes&~15U) || !pixelClockKHz) return Status::Invalid;
    // Recompute derived fields, rather than trusting stale or supplied capacities.
    auto info=observed;
    auto status=calculate(info);
    if(status!=Status::Ok) return status;
    uint64_t rate=0;
    for(unsigned pipe=0;pipe<4;++pipe) {
        const auto clock=pixelClockKHz[pipe];
        if(activePipes&(1U<<pipe)) {
            if(!clock || clock>2000000) return Status::Unqualified;
            rate+=uint64_t(clock)*4;
        } else if(clock) return Status::Invalid;
    }
    // kB/s first, matching Linux's rounding order before converting to MB/s.
    if(vtdActive) rate=(rate*105+99)/100;
    LinearBandwidthDemand result{};
    result.requiredMBps=uint32_t((rate+999)/1000);result.sagvAllowed=sagvAllowed;
    uint32_t best=sagvAllowed?0xffffffffU:0;
    bool found=false;
    for(unsigned i=0;i<info.count;++i) {
        const auto available=info.points[i].availableMBps;
        if(available<result.requiredMBps) continue;
        if(!found || (sagvAllowed?available<best:available>best)) {
            found=true;best=available;result.point=uint8_t(i);
        }
    }
    if(!found) return Status::Unqualified;
    result.availableMBps=best;
    const auto encoded=info.points[result.point].peakMBps/100;
    if(sagvAllowed && (!encoded || encoded>=65535)) return Status::Unqualified;
    result.pmDemandBandwidth=sagvAllowed?uint16_t(encoded):65535;
    out=result;return Status::Ok;
}
}
