// SPDX-License-Identifier: MIT
#include "LunarNative.hpp"

namespace BigSurfDisplay {
Status decodeC10DpPll(const C10PllState &state,uint32_t &rateKHz,bool &ssc) {
    if((state.pll[15]&0x38) || state.common!=0x21 || state.tx!=0x10)
        return Status::Unsupported;
    uint32_t quotient=0,remainder=0,denominator=1;
    if(state.pll[0]&0x10) {
        denominator=(uint32_t(state.pll[10])<<8)|state.pll[9];
        quotient=(uint32_t(state.pll[12])<<8)|state.pll[11];
        remainder=(uint32_t(state.pll[14])<<8)|state.pll[13];
        if(!denominator || remainder>=denominator) return Status::Invalid;
    }
    const uint32_t multiplier=(((uint32_t(state.pll[3])&15)<<8)|state.pll[2])/2+16;
    const uint64_t numerator=38400ULL*((multiplier<<16)+quotient)+
        (38400ULL*remainder+denominator/2)/denominator;
    const uint32_t divisor=10U<<((state.pll[15]&7)+16);
    const auto frequency=uint32_t((numerator+divisor/2)/divisor);
    bool spread=false;
    // C10's programmed SSC parameters, not PLL0's nominal SSC enable bit,
    // define the readout used by the reference driver.
    for(unsigned i=4;i<9;++i) spread|=state.pll[i]!=0;
    if(!frequency) return Status::Unqualified;
    rateKHz=frequency;ssc=spread;
    return Status::Ok;
}
namespace {
Status read(Registers &registers,uint32_t address,uint32_t &value) {
    auto status=registers.read32(address,value);
    return status==Status::Ok && value==0xffffffffU ? Status::IO : status;
}
}
Status readActiveC10Port(Registers &registers,const C10MessageProfile &profile,C10PortState &out) {
    auto status=validateC10MessageProfile(profile);
    if(status!=Status::Ok) return status;
    C10Registers map{};
    status=c10RegisterMap(profile.port,map);
    if(status!=Status::Ok) return status;
    C10PortState state{};
    if((status=read(registers,map.buffer1,state.buffer1))!=Status::Ok ||
       (status=read(registers,map.buffer2,state.buffer2))!=Status::Ok ||
       (status=read(registers,map.clock,state.clock))!=Status::Ok ||
       (status=read(registers,map.ddiBuffer,state.ddi))!=Status::Ok) return status;
    if(!(state.buffer1&0x01000000) || !(state.ddi&0x80000000U) || (state.buffer1&0x80))
        return Status::NotReady;
    if(bool(state.buffer1&0x10000)!=profile.laneReversal) return Status::Ownership;
    // No lane reset/state or powerdown-update transaction may be in flight.
    if(state.buffer2&0xf3000000U) return busyCheck("c10-port-busy");
    const uint32_t activeClocks=profile.laneReversal?0x0f000000:0xf0000000;
    if((state.clock&0xff000000U)!=activeClocks) return Status::NotReady;
    // MAXPCLK, forwarded clock, selected physical lane; exclude TBT and PLLA.
    const uint32_t selection=0x8400|(profile.laneReversal?0x100:0);
    if((state.clock&0x000cf502)!=selection) return Status::Unsupported;
    const auto lanes=((state.ddi>>1)&7)+1;
    if(lanes!=1 && lanes!=2 && lanes!=4) return Status::Unsupported;
    out=state;return Status::Ok;
}
namespace {
bool same(const C10PortState &a,const C10PortState &b) {
    return a.buffer1==b.buffer1 && a.buffer2==b.buffer2 && a.clock==b.clock && a.ddi==b.ddi;
}
bool same(const C10ActiveClock &a,const C10ActiveClock &b) {
    if(a.port!=b.port || a.lanes!=b.lanes || a.laneReversal!=b.laneReversal ||
       a.pll.tx!=b.pll.tx || a.pll.common!=b.pll.common) return false;
    for(unsigned i=0;i<20;++i) if(a.pll.pll[i]!=b.pll.pll[i]) return false;
    return true;
}
}
Status readActiveC10Clock(Registers &registers,Delay &delay,C10MessageLease &lease,
                          const C10MessageProfile &profile,C10ActiveClock &out) {
    auto status=validateC10MessageProfile(profile);
    if(status!=Status::Ok) return status;
    // The lease is checked at entry, by begin() and before publication.
    status=lease.c10MessageReady(profile.port);
    if(status!=Status::Ok) return status;
    C10PortState initial{};
    status=readActiveC10Port(registers,profile,initial);
    if(status!=Status::Ok) return status;
    C10MessageBus bus(registers,delay,lease,profile);
    status=bus.begin();
    if(status!=Status::Ok) return status;
    uint8_t control=0;
    status=bus.read(0,0xc70,control);
    if(status!=Status::Ok) return status;
    // Replaying UPDATE_CFG could commit staged PLL values. Refuse it instead
    // of blindly ORing the access bit into a pending configuration command.
    if(control&1) return Status::Busy;
    status=bus.write(0,0xc70,uint8_t(control|4),true);
    if(status!=Status::Ok) return status;
    C10ActiveClock captured[2]{};
    for(unsigned pass=0;pass<2;++pass) {
        C10PortState before{},after{};
        status=readActiveC10Port(registers,profile,before);
        if(status!=Status::Ok) return status;
        if(!same(initial,before)) return Status::Busy;
        auto &current=captured[pass];
        current.port=profile.port;
        current.lanes=uint8_t(((before.ddi>>1)&7)+1);
        current.laneReversal=profile.laneReversal;
        for(unsigned i=0;i<20;++i) {
            status=bus.read(0,uint16_t(0xc00+i),current.pll.pll[i]);
            if(status!=Status::Ok) return status;
        }
        if((status=bus.read(0,0xc20,current.pll.common))!=Status::Ok ||
           (status=bus.read(0,0xc30,current.pll.tx))!=Status::Ok) return status;
        // This A/B-only lease owns both PHY lanes, so it is safe to verify all
        // four TX enables, including inactive TXs. Type-C partial ownership is
        // deliberately outside this API.
        for(unsigned tx=0;tx<4;++tx) {
            uint8_t value=0;
            status=bus.read(uint8_t(tx/2),uint16_t(0x402+(tx%2)*0x200),value);
            if(status!=Status::Ok) return status;
            const bool expected=profile.laneReversal?tx>=4U-current.lanes:tx<current.lanes;
            if(bool(value&0x40)==expected) return Status::Ownership;
        }
        status=readActiveC10Port(registers,profile,after);
        if(status!=Status::Ok) return status;
        if(!same(before,after)) return Status::Busy;
        status=decodeC10DpPll(current.pll,current.pll.rateKHz,current.pll.ssc);
        if(status!=Status::Ok) return status;
        if(current.pll.ssc!=bool(after.clock&1)) return Status::Ownership;
    }
    if(!same(captured[0],captured[1])) return Status::Busy;
    status=lease.c10MessageReady(profile.port);
    if(status!=Status::Ok) return status;
    out=captured[0];return Status::Ok;
}
}
