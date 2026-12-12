// SPDX-License-Identifier: MIT
#include "InheritedPower.hpp"

namespace BigSurfDisplay {
namespace {
constexpr uint32_t driverRegister=0x45404;
constexpr uint32_t request(unsigned index) { return 2U<<(2*index); }
constexpr uint32_t fuse(unsigned index) { return 1U<<(26-index); }
// Power-gate order, not numeric pipe order. Xe2-LPD B still depends on PG2;
// the newer Xe3 sibling relationship must not be applied to Lunar Lake.
constexpr unsigned order[]={0,1,5,6,7,8};
}
Status readPoweredPipes(Registers &registers,PoweredPipes &out) {
    constexpr uint32_t addresses[]={0x510a0,0x51000,0x45504,0x45400,0x45404,0x45408,0x4540c,0x42000};
    uint32_t words[2][8]{};
    for(unsigned pass=0;pass<2;++pass) for(unsigned i=0;i<8;++i) {
        auto status=registers.read32(addresses[i],words[pass][i]);
        if(status!=Status::Ok) return status;
        if(words[pass][i]==0xffffffffU) return Status::IO;
        if(i==0 && (words[pass][0]>>14)!=(20U<<8)) return Status::Unsupported;
    }
    for(unsigned i=0;i<8;++i) if(words[0][i]!=words[1][i]) return busyCheck("power-unstable");
    const auto *w=words[0];
    if(w[2]&0x2000000bU) return Status::Unqualified;
    const auto requests=w[3]|w[4]|w[5]|w[6];
    constexpr uint32_t disabled[]={1U<<30,1U<<21,1U<<28,1U<<22};
    PoweredPipes result{};
    uint32_t parents=0;
    for(unsigned pipe=0;pipe<4;++pipe) {
        if(w[1]&disabled[pipe]) continue;
        result.present|=uint8_t(1U<<pipe);
        const auto req=request(5+pipe);
        const bool on=(w[4]&(req>>1))!=0,wanted=(requests&req)!=0;
        if(on!=wanted) return busyCheck("power-well-transition"); // not a stable off/on observation
        if(!on) continue;
        if(!(w[7]&fuse(5+pipe))) return Status::NotReady;
        result.powered|=uint8_t(1U<<pipe);
        parents|=request(0)|(pipe?request(1):0);
    }
    if(parents && ((w[4]&(parents>>1))!=(parents>>1) || (requests&parents)!=parents ||
       !(w[7]&(1U<<27)) || !(w[7]&fuse(0)) || ((parents&request(1)) && !(w[7]&fuse(1)))))
        return Status::NotReady;
    out=result;return Status::Ok;
}
Status InheritedPower::dcOff() const {
    uint32_t value=0;
    auto result=registers_.read32(0x45504,value);
    if(result!=Status::Ok) return result;
    // DC3CO status plus all LNL DC enable fields. Preserve CMTG/PHY policy;
    // none of these fields is rewritten merely to adopt the live scanout.
    return value&0x2000000bU ? Status::Unqualified : Status::Ok;
}
Status InheritedPower::inspect(uint32_t &driver,uint32_t &external) const {
    auto result=dcOff();
    if(result!=Status::Ok) return result;
    uint32_t bios=0,kvm=0,debug=0,status=0;
    if((result=registers_.read32(0x45400,bios))!=Status::Ok ||
       (result=registers_.read32(driverRegister,driver))!=Status::Ok ||
       (result=registers_.read32(0x45408,kvm))!=Status::Ok ||
       (result=registers_.read32(0x4540c,debug))!=Status::Ok ||
       (result=registers_.read32(0x42000,status))!=Status::Ok) return result;
    if(bios==0xffffffffU || driver==0xffffffffU || kvm==0xffffffffU ||
       debug==0xffffffffU || status==0xffffffffU) return Status::IO;
    external=bios|kvm|debug;
    if((driver&(required_>>1))!=(required_>>1) || (status&fuses_)!=fuses_)
        return Status::NotReady;
    if(((driver|external)&required_)!=required_) return Status::Ownership;
    return Status::Ok;
}
Status InheritedPower::wait(uint32_t mask,uint32_t expected) const {
    // intel_de.c:intel_de_wait_for_register() uses wall time, not sleep totals.
    const auto start=delay_.nowUs();auto previous=start;uint32_t slept=0;
    for(;;) {
        uint32_t value=0;
        auto result=registers_.read32(driverRegister,value);
        if(result!=Status::Ok) return result;
        if(value==0xffffffffU) return Status::IO;
        if((value&mask)==expected) return Status::Ok;
        result=pollDelay(delay_,start,previous,slept,1000,10);
        if(result!=Status::Ok) return result;
    }
}
Status InheritedPower::fail(Status error) {
    state_=added_ ? InheritedPowerState::Faulted : InheritedPowerState::Empty;
    if(!added_) { required_=inherited_=fuses_=0; pipes_=0; observing_=false; }
    return error;
}
Status InheritedPower::plan(uint8_t pipeMask) {
    if(state_!=InheritedPowerState::Empty) return Status::Busy;
    if(!pipeMask || (pipeMask&~15U)) return Status::Invalid;
    pipes_=pipeMask;
    required_=request(0);
    if(pipeMask&14) required_|=request(1);
    for(unsigned pipe=0;pipe<4;++pipe) if(pipeMask&(1U<<pipe)) required_|=request(5+pipe);
    fuses_=1U<<27; // PG0 has no software request, but its fuse must be ready.
    for(auto index:order) if(required_&request(index)) fuses_|=fuse(index);
    return Status::Ok;
}
Status InheritedPower::observe(uint8_t pipeMask) {
    auto result=plan(pipeMask);
    if(result!=Status::Ok) return result;
    uint32_t driver=0,external=0;
    result=inspect(driver,external); // status bits on, some requester holds each well
    if(result!=Status::Ok) return fail(result);
    inherited_=driver&required_;observing_=true;
    state_=InheritedPowerState::Held;
    return Status::Ok;
}
Status InheritedPower::acquire(uint8_t pipeMask) {
    auto result=plan(pipeMask);
    if(result!=Status::Ok) return result;
    uint32_t driver=0,external=0;
    result=inspect(driver,external);
    if(result!=Status::Ok) return fail(result);
    inherited_=driver&required_;
    for(auto index:order) {
        const auto bit=request(index);
        if(!(required_&bit) || (inherited_&bit)) continue;
        // Recheck the complete inherited chain before every mutation. Never
        // turn on a well that went off between the initial capture and write.
        result=inspect(driver,external);
        if(result!=Status::Ok) return fail(result);
        if((driver&required_)!=(inherited_|added_)) return fail(Status::Ownership);
        added_|=bit; // a failed MMIO write may still have landed
        result=registers_.write32(driverRegister,driver|bit);
        if(result==Status::Ok) result=wait(bit|(bit>>1),bit|(bit>>1));
        if(result!=Status::Ok) return fail(result);
    }
    state_=InheritedPowerState::Held;
    result=ready();
    if(result!=Status::Ok) return fail(result);
    return Status::Ok;
}
Status InheritedPower::ready() const {
    if(state_!=InheritedPowerState::Held) return Status::NotReady;
    uint32_t driver=0,external=0;
    auto result=inspect(driver,external);
    if(result!=Status::Ok) return result;
    if(observing_) return Status::Ok; // inspect() proved status bits and a requester
    return (driver&required_)==required_ ? Status::Ok : Status::Ownership;
}
Status InheritedPower::restore() {
    if(state_==InheritedPowerState::Empty) return Status::Ok;
    // A failed restore must never leave ready() reporting a usable power lease.
    state_=InheritedPowerState::Faulted;
    for(unsigned i=sizeof(order)/sizeof(order[0]);i>0;--i) {
        const auto bit=request(order[i-1]);
        if(!(added_&bit)) continue;
        uint32_t driver=0,external=0;
        auto result=inspect(driver,external);
        if(result!=Status::Ok) return result;
        if((driver&inherited_)!=inherited_) return Status::Ownership;
        // Check all still-owned requests, not just the child being restored.
        // Otherwise we could partly withdraw a chain before finding a missing
        // firmware parent request. Later changes still require fail-retention.
        if((external&added_)!=added_) return Status::Busy;
        if(driver&bit) {
            result=registers_.write32(driverRegister,driver&~bit);
            if(result!=Status::Ok) return result;
        }
        result=wait(bit,0);
        if(result!=Status::Ok) return result;
        added_&=~bit;
    }
    state_=InheritedPowerState::Empty;
    required_=inherited_=fuses_=0; pipes_=0; observing_=false;
    return Status::Ok;
}
}
