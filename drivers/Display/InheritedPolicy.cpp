// SPDX-License-Identifier: MIT
#include "InheritedPolicy.hpp"

namespace BigSurfDisplay {
namespace {
uint32_t maximum(uint32_t a,uint32_t b) {return a>b?a:b;}
PmDemandParams preserve(const PmDemandParams &old,const PmDemandParams &needed) {
    PmDemandParams target{};
#define MAX_FIELD(field) target.field=maximum(old.field,needed.field)
    MAX_FIELD(qclkBandwidth);MAX_FIELD(voltageIndex);MAX_FIELD(pipes);MAX_FIELD(dbufs);
    MAX_FIELD(phys);MAX_FIELD(plls);MAX_FIELD(cdclkMHz);MAX_FIELD(ddiMHz);MAX_FIELD(scalers);
#undef MAX_FIELD
    target.qclkIndex=0;return target;
}
bool sameRequest(PmDemandParams a,PmDemandParams b) {
    // Punit is allowed to select a different QGV index after acknowledgment.
    // All actual resource-request fields must still match our owned request.
    a.qclkIndex=b.qclkIndex=0;
    uint32_t a0=0,a1=0,b0=0,b1=0;
    return encodePmDemand(a,a0,a1)==Status::Ok && encodePmDemand(b,b0,b1)==Status::Ok && a0==b0 && a1==b1;
}
}
Status InheritedPolicy::displayReady() const {
    if(state_==InheritedPolicyState::Empty || !resourcesKnown_)return Status::NotReady;
    auto status=core_.policyReady(coreUse_);
    if(status!=Status::Ok)return status;
    return verifyInheritedResources(core_,links_,resources_);
}
Status InheritedPolicy::open() {
    auto status=preview();
    return status==Status::Ok?negotiate():status;
}
Status InheritedPolicy::preview() {
    if(state_!=InheritedPolicyState::Empty)return Status::Busy;
    if(nextGeneration_==UINT64_MAX)return Status::Overflow;
    auto status=core_.retainPolicy(coreUse_);
    if(status!=Status::Ok)return status;
    generation_=nextGeneration_++;state_=InheritedPolicyState::Faulted;
    checks_=PolicyChecks{};
    status=readGlobalDdb(core_.registers(),core_.power(),resources_.ddb);
    if(status!=Status::Ok)return hardRefusal(&checks_,status,"global-ddb","",0);
    const auto active=resources_.ddb.activePipes;
    if(!active || (active&~3U))return hardRefusal(&checks_,Status::Unsupported,"active-pipes","%pipes",0,1,active);
    for(unsigned pipe=0;pipe<2;++pipe)if(active&(1U<<pipe)) {
        status=links_[pipe]->open();
        if(status!=Status::Ok)return hardRefusal(&checks_,status,"c10-open","",uint8_t(pipe));
    }
    status=captureInheritedResources(core_,links_,vtdActive_,resources_,use_,&checks_);
    if(status!=Status::Ok) {
        // Name a stop the capture itself did not record (power, C10 guard, I/O).
        const auto *last=checks_.count?&checks_.entries[checks_.count-1]:nullptr;
        if(!last || last->kind!=PolicyCheckKind::Failed || last->status!=status)
            hardRefusal(&checks_,status,"capture","",0);
        return checks_.first;
    }
    // Every check evaluated; any collected refusal refuses the preview.
    if(checks_.failed)return checks_.first;
    resourcesKnown_=true;
    status=demand_.read(original_);
    if(status!=Status::Ok)return hardRefusal(&checks_,status,"pmdemand-read","",0);
    originalKnown_=true;
    target_=preserve(original_,resources_.required.minimum);
    return Status::Ok;
}
Status InheritedPolicy::verifyRequest(const PmDemandParams &expected) {
    PmDemandParams current{};
    auto status=demand_.read(current);
    if(status!=Status::Ok)return status;
    return sameRequest(current,expected)?Status::Ok:Status::Ownership;
}
Status InheritedPolicy::negotiate() {
    if(state_==InheritedPolicyState::Empty || !resourcesKnown_ || !originalKnown_)return Status::NotReady;
    if(restoring_)return Status::Busy;
    state_=InheritedPolicyState::Faulted;
    auto status=displayReady();
    if(status!=Status::Ok)return status;
    if(use_==InheritedWatermarkUse::PreservedFlip) {
        // #36 flip-only: PMDemand is inherited, observed state (flipPolicyTable).
        // Nothing is posted; the policy holds the firmware's own request, and
        // ready() verifies it stays exactly that. close() restores nothing.
        status=verifyRequest(original_);
        if(status!=Status::Ok)return status;
        held_=original_;state_=InheritedPolicyState::Held;return Status::Ok;
    }
    // The entire target is >= inherited except QCLK index (firmware-owned), so
    // one full request obtains the pre-plane maximum without a reducing phase.
    // Mark before calling: a failed write or ACK may have reached hardware.
    requestAttempted_=true;
    status=demand_.post(target_,true);
    if(status==Status::Ok)status=verifyRequest(target_);
    if(status!=Status::Ok)return status;
    held_=target_;state_=InheritedPolicyState::Held;return Status::Ok;
}
Status InheritedPolicy::ready() {
    if(state_!=InheritedPolicyState::Held || restoring_)return Status::NotReady;
    auto status=displayReady();
    if(status==Status::Ok)status=verifyRequest(held_);
    // #44: Busy (two reads differ, a firmware busy bit: busyCheck) is a
    // transient observation, not lost ownership. It fails this call only;
    // the held request and every consumer stay as they were.
    if(status!=Status::Ok && status!=Status::Busy)state_=InheritedPolicyState::Faulted;
    return status;
}
unsigned InheritedPolicy::retainedUses() const {
    unsigned count=0;for(auto use:uses_)count+=use!=0;return count;
}
Status InheritedPolicy::retainUse(InheritedPolicyUse &out) {
    return retain(0,out);
}
Status InheritedPolicy::retainPlaneUse(uint8_t pipe,InheritedPolicyUse &out) {
    return pipe>1?Status::Unsupported:retain(uint8_t(pipe+1),out);
}
Status InheritedPolicy::planeReady(const DisplayCoreOwner &core,uint8_t pipe,InheritedPolicyUse token) {
    if(&core!=&core_ || pipe>1)return Status::Ownership;
    if(!token.id || !token.generation || token.generation!=generation_)return Status::Invalid;
    for(unsigned i=0;i<8;++i)if(uses_[i]==token.id && usePipes_[i]==pipe+1)return ready();
    return Status::Ownership;
}
Status InheritedPolicy::retain(uint8_t role,InheritedPolicyUse &out) {
    if(out.id || out.generation)return Status::Busy;
    auto status=ready();
    if(status!=Status::Ok)return status;
    if(role) {
        if(!(resources_.ddb.activePipes&(1U<<(role-1))))return Status::NotReady;
        for(unsigned i=0;i<8;++i)if(uses_[i] && usePipes_[i]==role)return Status::Busy;
    }
    if(nextUse_==UINT64_MAX)return Status::Overflow;
    for(unsigned i=0;i<8;++i)if(!uses_[i]) {
        uses_[i]=nextUse_++;usePipes_[i]=role;out={uses_[i],generation_};return Status::Ok;
    }
    return Status::Busy;
}
Status InheritedPolicy::releaseUse(InheritedPolicyUse token) {
    if(!token.id || !token.generation || token.generation!=generation_ || state_==InheritedPolicyState::Empty)
        return Status::Invalid;
    for(unsigned i=0;i<8;++i)if(uses_[i]==token.id){uses_[i]=0;usePipes_[i]=0;return Status::Ok;}
    return Status::Invalid;
}
Status InheritedPolicy::recoverMessages() {
    if(state_==InheritedPolicyState::Empty)return Status::NotReady;
    // This never certifies the policy or drops consumers. A subsequent explicit
    // negotiate() or close() must handle the retained PMDemand transaction.
    for(auto link:links_)if(link->state()==InheritedC10State::Faulted) {
        auto status=link->recover();
        if(status!=Status::Ok)return status;
    }
    return Status::Ok;
}
Status InheritedPolicy::close() {
    if(retainedUses())return Status::Busy;
    if(state_==InheritedPolicyState::Empty)return Status::Ok;
    state_=InheritedPolicyState::Faulted;restoring_=true;
    if(requestAttempted_ && !restored_) {
        auto restore=original_;restore.qclkIndex=0;
        auto status=displayReady();
        if(status==Status::Ok)status=demand_.post(restore,true);
        if(status==Status::Ok)status=verifyRequest(restore);
        if(status!=Status::Ok)return status;
        restored_=true;
    }
    // Once restoration is acknowledged, retries must not request again after
    // a port was already released. The remaining port/core lifetimes stay held.
    for(unsigned index=2;index;--index) {
        auto status=links_[index-1]->close();
        if(status!=Status::Ok)return status;
    }
    auto status=core_.releaseUse(coreUse_);
    if(status!=Status::Ok)return status;
    coreUse_={};resources_={};original_={};target_={};held_={};generation_=0;
    resourcesKnown_=originalKnown_=requestAttempted_=restoring_=restored_=false;
    state_=InheritedPolicyState::Empty;return Status::Ok;
}
}
