// SPDX-License-Identifier: MIT
#include "InheritedTiming.hpp"

namespace BigSurfDisplay {
Status readInheritedTiming(Registers &registers,const InheritedPower &power,uint8_t pipe,
                           const C10ActiveClock &clock,InheritedTiming &out) {
    if(pipe>1 || (clock.port!=C10Port::A && clock.port!=C10Port::B)) return Status::Unsupported;
    if(clock.lanes!=1 && clock.lanes!=2 && clock.lanes!=4) return Status::Invalid;
    uint32_t rate=0;bool ssc=false;
    auto status=decodeC10DpPll(clock.pll,rate,ssc);
    if(status!=Status::Ok) return status;
    if(rate!=clock.pll.rateKHz || ssc!=clock.pll.ssc) return Status::Ownership;
    // Nominal rate is not an upper bound with upspread. That needs an explicit
    // spread-aware resource calculation before this initial path can use it.
    if(ssc && (clock.pll.pll[8]&0x20)) return Status::Unsupported;
    InheritedLinkRoute route{};
    status=checkInheritedFeatures(registers,power,pipe,route);
    if(status!=Status::Ok) return status;
    if(route.port!=uint8_t(clock.port) || route.lanes!=clock.lanes) return Status::Ownership;
    const uint32_t offsets[]={0x60000,0x60004,0x60008,0x6000c,0x60010,0x60014,
        0x6001c,0x70008,0x60400,0x70030,0x60410,0x6007c,
        0x60030,0x60034,0x60040,0x60044,0x604e0,
        0x60434,0x60424,0x60438}; // TRANS_VRR_VMIN/VMAX/FLIPLINE: VRR only
    constexpr unsigned count=sizeof(offsets)/sizeof(offsets[0]);
    const unsigned used=route.vrr()?count:count-3;
    uint32_t words[2][count]{};
    for(unsigned pass=0;pass<2;++pass) {
        status=power.ready();
        if(status!=Status::Ok) return status;
        for(unsigned i=0;i<used;++i) {
            status=registers.read32(offsets[i]+uint32_t(pipe)*0x1000,words[pass][i]);
            if(status!=Status::Ok) return status;
            if(words[pass][i]==0xffffffffU) return Status::IO;
        }
    }
    for(unsigned i=0;i<used;++i) if(words[0][i]!=words[1][i]) return busyCheck("timing-unstable");
    InheritedLinkRoute after{};
    status=checkInheritedFeatures(registers,power,pipe,after);
    if(status!=Status::Ok) return status;
    if(!sameInheritedState(after,route)) return Status::Ownership;
    const auto *w=words[0];
    // Require a running progressive timing generator with no DSC pixel-count
    // scaling. Pipe output, DDI and MSA must all describe RGB, eight bits/channel.
    if((w[7]&0xc0000000U)!=0xc0000000U) return Status::NotReady;
    if((w[7]&0x00600003U) || (w[9]&0x0c0008e0U) ||
       (w[10]&~0x29U) || !(w[10]&0x20)) return Status::Unsupported;
    if(!(w[8]&0x80000000U) || ((w[8]>>27)&15)!=route.port+1U ||
       ((w[8]>>24)&7)!=2 || (w[8]&0x00708000) ||
       ((w[8]>>1)&7)+1!=route.lanes) return Status::Ownership;
    InheritedTiming result{};
    auto &m=result.mode;
    m.width=(w[0]&0xffff)+1;m.hTotal=(w[0]>>16)+1;
    m.height=(w[3]&0xffff)+1;m.vTotal=(w[3]>>16)+1;
    m.hSyncStart=(w[2]&0xffff)+1;m.hSyncEnd=(w[2]>>16)+1;
    m.vSyncStart=(w[5]&0xffff)+1;m.vSyncEnd=(w[5]>>16)+1;
    m.hPositive=(w[8]&0x10000)!=0;m.vPositive=(w[8]&0x20000)!=0;
    result.setContextLatency=uint16_t(w[11]);
    result.frameStartDelay=uint8_t(((w[16]>>27)&3)+1);
    if(w[11]&0xffff0000U) return Status::Unsupported;
    // The Mode representation assumes full active width and blanking through
    // total. Preserve LNL's separate effective vertical blank-start offset.
    // PIPESRC equals the active size unless the inherited pipe scaler runs;
    // then it is its input, and only upscaling (or 1:1) is accepted: a
    // downscale would raise the pipe pixel rate (ilk_pipe_pixel_rate).
    const uint32_t sourceWidth=(w[6]>>16)+1,sourceHeight=(w[6]&0xffff)+1;
    if((route.scaled()?(sourceWidth>m.width || sourceHeight>m.height):
                       (sourceWidth!=m.width || sourceHeight!=m.height)) ||
       (w[1]&0xffff)+1!=m.width || (w[1]>>16)+1!=m.hTotal ||
       (w[4]>>16)+1!=m.vTotal || m.height+result.setContextLatency>m.vSyncStart)
        return Status::Unsupported;
    if(route.scaled()) {
        result.scaled=true;result.sourceWidth=uint16_t(sourceWidth);result.sourceHeight=uint16_t(sourceHeight);
    }
    if(route.vrr()) {
        // Display 13+: values are lines - 1 with no SCL adjustment.
        auto &v=result.vrr;
        v.enabled=true;v.guardband=route.vrrGuardband();
        v.vmin=(w[17]&0xffff)+1;v.vmax=(w[18]&0xfffff)+1;v.flipline=(w[19]&0xfffff)+1;
        // The guardband is the vblank the hardware keeps before vmin; it must
        // leave active lines (intel_vrr_vblank_start = vmin - guardband).
        if(!v.guardband || v.vmin>v.vmax || v.flipline<v.vmin || v.flipline>v.vmax ||
           uint32_t(v.guardband)+m.height>v.vmin) return Status::Unsupported;
    }
    result.dataM=w[12]&0xffffff;result.dataN=w[13]&0xffffff;
    result.linkM=w[14]&0xffffff;result.linkN=w[15]&0xffffff;
    result.transferUnit=uint8_t(((w[12]>>25)&63)+1);
    if(!result.dataM || !result.dataN || !result.linkM || !result.linkN || result.dataM>result.dataN)
        return Status::Invalid;
    const uint64_t numerator=uint64_t(rate)*result.linkM;
    const uint64_t pixelKHz=(numerator+result.linkN-1)/result.linkN;
    if(!pixelKHz || pixelKHz>2000000) return Status::Unsupported;
    m.pixelClockHz=pixelKHz*1000;
    status=validateMode(m);
    if(status!=Status::Ok) return status;
    out=result;return Status::Ok;
}
uint32_t retirementBudgetUs(const InheritedTiming &timing,uint32_t floorUs) {
    if(floorUs>maxRetirementUs) floorUs=maxRetirementUs;
    const auto &m=timing.mode;
    if(!m.pixelClockHz || !m.hTotal) return floorUs;
    const uint64_t frameUs=(uint64_t(timing.longestFrameLines())*m.hTotal*1000000+m.pixelClockHz-1)/m.pixelClockHz;
    const uint64_t budget=frameUs*3;
    if(budget<floorUs) return floorUs;
    return budget>maxRetirementUs?maxRetirementUs:uint32_t(budget);
}
}
