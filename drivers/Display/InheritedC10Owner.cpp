// SPDX-License-Identifier: MIT
#include "InheritedC10Owner.hpp"

namespace BigSurfDisplay {
namespace {
Status read(Registers &r,uint32_t address,uint32_t &out) {
    auto status=r.read32(address,out);
    return status==Status::Ok && out==0xffffffffU?Status::IO:status;
}
Status unusedHandlers(Registers &r,uint32_t base) {
    // intel_dmc.c:dmc_evt_ctl_disable(): ENABLE is sticky once set. Requiring
    // it clear excludes both active and formerly enabled/neutralized handlers.
    // Do not infer retirement merely from FALSE event IDs or stable counters.
    for(unsigned handler=0;handler<8;++handler) {
        uint32_t word=0;auto status=read(r,base+0x34+handler*4,word);
        if(status!=Status::Ok) return status;
        if(word&0x80000000U) return Status::Unqualified;
    }
    return Status::Ok;
}
}
Status InheritedC10Owner::prerequisites() const {
    auto status=core_.portReady(profile_.port,use_);
    if(status==Status::Ok) status=core_.displayReady();
    if(status!=Status::Ok) return status;
    auto &r=core_.registers();uint32_t word=0;
    // The message timer and PLL decoder require the actual 38.4-MHz DSSM
    // reference; a once-discovered profile is not proof it stayed unchanged.
    if((status=read(r,0x51004,word))!=Status::Ok) return status;
    if(((word>>29)&7)!=2) return Status::Ownership;
    if((status=read(r,0x45250,word))!=Status::Ok) return status;
    if(word&0x1111) return Status::Unqualified;
    if((status=unusedHandlers(r,0x8f000))!=Status::Ok) return status;
    for(unsigned pipe=0;pipe<4;++pipe) if(core_.pipes()&(1U<<pipe)) {
        const auto dmc=0x5f000+pipe*0x400,trans=pipe*0x1000;
        if((status=unusedHandlers(r,dmc))!=Status::Ok) return status;
        if((status=read(r,dmc+0x98,word))!=Status::Ok) return status;
        if(word&0x80000000U) return busyCheck("c10-dmc-busy");
        // No already-enabled DSB on another powered pipe may later program
        // shared display state. Never touch an unpowered pipe's register bank.
        for(unsigned engine=0;engine<3;++engine) {
            if((status=read(r,0x70b08+trans+engine*0x100,word))!=Status::Ok) return status;
            if(word&0x80000001U) return busyCheck("c10-dsb-busy");
        }
        if((status=read(r,0x60400+trans,word))!=Status::Ok) return status;
        if(pipe!=pipe_ && (word&0x80000000U) &&
           ((word>>27)&15)==uint32_t(profile_.port)+1) return Status::Ownership;
    }
    InheritedLinkRoute route{};
    status=checkInheritedFeatures(r,core_.power(),pipe_,route);
    if(status!=Status::Ok) return status;
    if(route.port!=uint8_t(profile_.port) || route.lanes!=((port_.ddi>>1)&7)+1)
        return Status::Ownership;
    C10PortState current{};
    status=readActiveC10Port(r,profile_,current);
    if(status!=Status::Ok) return status;
    if(current.buffer1!=port_.buffer1 || current.buffer2!=port_.buffer2 ||
       current.clock!=port_.clock || current.ddi!=port_.ddi) return Status::Ownership;
    return Status::Ok;
}
Status InheritedC10Owner::busIdle() const {
    C10Registers map{};auto status=c10RegisterMap(profile_.port,map);
    if(status!=Status::Ok) return status;
    for(unsigned lane=0;lane<2;++lane) {
        uint32_t word=0;
        if((status=read(core_.registers(),map.message[lane],word))!=Status::Ok) return status;
        if(word&0x80008000U) return busyCheck("c10-msgbus-busy"); // pending command or bus reset
        if((status=read(core_.registers(),map.response[lane],word))!=Status::Ok) return status;
        if(word&0x80008000U) return busyCheck("c10-response-busy"); // unretired response/error
    }
    return Status::Ok;
}
Status InheritedC10Owner::open() {
    if(state_!=InheritedC10State::Empty) return Status::Busy;
    auto status=validateC10MessageProfile(profile_);
    if(status!=Status::Ok) return status;
    if(pipe_>1) return Status::Unsupported;
    if(!(core_.pipes()&(1U<<pipe_))) return Status::NotReady;
    status=core_.retainPort(profile_.port,use_);
    if(status!=Status::Ok) return status;
    status=readActiveC10Port(core_.registers(),profile_,port_);
    // Two guarded passes around idle-wire capture. There have been no writes;
    // a rejected adoption can release its bookkeeping without resetting a bus
    // that may still belong to inherited firmware or another hardware agent.
    if(status==Status::Ok) status=prerequisites();
    if(status==Status::Ok) status=busIdle();
    if(status==Status::Ok) status=prerequisites();
    if(status!=Status::Ok) {
        const auto released=core_.releaseUse(use_);
        if(released!=Status::Ok) {state_=InheritedC10State::Faulted;return released;}
        use_={};port_={};return status;
    }
    state_=InheritedC10State::Held;return Status::Ok;
}
Status InheritedC10Owner::c10MessageReady(C10Port port) const {
    if(state_!=InheritedC10State::Held && state_!=InheritedC10State::Recovering) return Status::NotReady;
    return port==profile_.port?Status::Ok:Status::Ownership;
}
Status InheritedC10Owner::readClock(C10ActiveClock &out) {
    if(state_!=InheritedC10State::Held) return Status::NotReady;
    C10ActiveClock captured{};
    auto status=prerequisites();
    if(status==Status::Ok) status=readActiveC10Clock(core_.registers(),core_.delay(),*this,profile_,captured);
    if(status==Status::Ok) status=busIdle();
    if(status==Status::Ok) status=prerequisites();
    if(status!=Status::Ok) {state_=InheritedC10State::Faulted;return status;}
    out=captured;return Status::Ok;
}
Status InheritedC10Owner::recover() {
    if(state_!=InheritedC10State::Held && state_!=InheritedC10State::Faulted) return Status::NotReady;
    state_=InheritedC10State::Faulted;
    auto status=prerequisites();
    if(status!=Status::Ok) return status;
    state_=InheritedC10State::Recovering;
    C10MessageBus bus(core_.registers(),core_.delay(),*this,profile_);
    status=bus.begin();
    for(uint8_t lane=0;lane<2 && status==Status::Ok;++lane) status=bus.reset(lane);
    if(status==Status::Ok) status=busIdle();
    if(status==Status::Ok) status=prerequisites();
    state_=status==Status::Ok?InheritedC10State::Held:InheritedC10State::Faulted;
    return status;
}
Status InheritedC10Owner::readLink(C10ActiveClock &clock,InheritedTiming &timing) {
    C10ActiveClock before{},after{};InheritedTiming captured{};
    auto status=readClock(before);
    if(status==Status::Ok) status=readInheritedTiming(core_.registers(),core_.power(),pipe_,before,captured);
    if(status==Status::Ok) status=readClock(after);
    if(status==Status::Ok) {
        if(before.port!=after.port || before.lanes!=after.lanes || before.laneReversal!=after.laneReversal ||
           before.pll.rateKHz!=after.pll.rateKHz || before.pll.ssc!=after.pll.ssc ||
           before.pll.tx!=after.pll.tx || before.pll.common!=after.pll.common) status=Status::Ownership;
        for(unsigned i=0;i<20;++i) if(before.pll.pll[i]!=after.pll.pll[i]) status=Status::Ownership;
    }
    if(status!=Status::Ok) {
        if(state_==InheritedC10State::Held) state_=InheritedC10State::Faulted;
        return status;
    }
    clock=after;timing=captured;return Status::Ok;
}
Status InheritedC10Owner::close() {
    if(state_==InheritedC10State::Empty) return Status::Ok;
    if(state_==InheritedC10State::Recovering) return Status::Busy;
    state_=InheritedC10State::Faulted;
    auto status=prerequisites();
    if(status==Status::Ok) status=busIdle();
    if(status==Status::Ok) status=prerequisites();
    if(status!=Status::Ok) return status;
    status=core_.releaseUse(use_);
    if(status!=Status::Ok) return status;
    use_={};port_={};state_=InheritedC10State::Empty;
    return Status::Ok;
}

}
