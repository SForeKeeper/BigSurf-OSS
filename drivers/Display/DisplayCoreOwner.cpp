// SPDX-License-Identifier: MIT
#include "DisplayCoreOwner.hpp"

namespace BigSurfDisplay {
Status DisplayCoreOwner::open() {return openWith(false);}
Status DisplayCoreOwner::observe() {return openWith(true);}
Status DisplayCoreOwner::openWith(bool observeOnly) {
    if(state_!=DisplayCoreOwnerState::Empty) return Status::Busy;
    if(nextGeneration_==UINT64_MAX) return Status::Overflow;
    auto status=io_.open();
    if(status!=Status::Ok) return status;
    state_=DisplayCoreOwnerState::Faulted;
    generation_=nextGeneration_++;
    status=readPoweredPipes(io_,pipes_);
    if(status!=Status::Ok) return status;
    if(!pipes_.powered) return Status::NotReady;
    status=observeOnly?power_.observe(pipes_.powered):power_.acquire(pipes_.powered);
    if(status!=Status::Ok) return status;
    // A pipe appearing after discovery cannot be treated as an unused DBUF
    // consumer. All retained requests and the original pipe set must agree.
    state_=DisplayCoreOwnerState::Held;
    status=displayReady();
    if(status!=Status::Ok) state_=DisplayCoreOwnerState::Faulted;
    return status;
}
Status DisplayCoreOwner::displayReady() const {
    if(state_!=DisplayCoreOwnerState::Held || !io_.isOpen()) return Status::NotReady;
    auto status=power_.ready();
    if(status!=Status::Ok) return status;
    PoweredPipes current{};
    status=readPoweredPipes(io_,current);
    if(status!=Status::Ok) return status;
    // power_.ready() above proved our DRIVER requests; discovery accepts any requester.
    return current.present==pipes_.present && current.powered==pipes_.powered?Status::Ok:Status::Ownership;
}
unsigned DisplayCoreOwner::retainedUses() const {
    unsigned count=0;for(auto use:uses_)count+=use!=0;return count;
}
Status DisplayCoreOwner::retainUse(DisplayCoreUse &out) {
    return retain(0,out);
}
Status DisplayCoreOwner::retainPort(C10Port port,DisplayCoreUse &out) {
    if(port!=C10Port::A && port!=C10Port::B) return Status::Invalid;
    return retain(uint8_t(port)+1,out);
}
Status DisplayCoreOwner::portReady(C10Port port,DisplayCoreUse token) const {
    if(port!=C10Port::A && port!=C10Port::B) return Status::Invalid;
    return useReady(uint8_t(port)+1,token);
}
Status DisplayCoreOwner::useReady(uint8_t kind,DisplayCoreUse token) const {
    if(!token.id || !token.generation || token.generation!=generation_) return Status::Invalid;
    // Software bookkeeping only; the holder's operation performs the live check.
    if(state_!=DisplayCoreOwnerState::Held) return Status::NotReady;
    for(unsigned i=0;i<16;++i) if(uses_[i]==token.id && ports_[i]==kind) return Status::Ok;
    return Status::Ownership;
}
Status DisplayCoreOwner::retain(uint8_t port,DisplayCoreUse &out) {
    if(out.id || out.generation) return Status::Busy;
    auto status=displayReady();
    if(status!=Status::Ok) return status;
    if(port) for(unsigned i=0;i<16;++i) if(uses_[i] && ports_[i]==port) return Status::Busy;
    if(nextUse_==UINT64_MAX) return Status::Overflow;
    for(unsigned i=0;i<16;++i) if(!uses_[i]) {
        uses_[i]=nextUse_++;ports_[i]=port;out={uses_[i],generation_};return Status::Ok;
    }
    return Status::Busy;
}
Status DisplayCoreOwner::releaseUse(DisplayCoreUse token) {
    if(!token.id || !token.generation || token.generation!=generation_ ||
       state_==DisplayCoreOwnerState::Empty) return Status::Invalid;
    for(unsigned i=0;i<16;++i) if(uses_[i]==token.id) {uses_[i]=0;ports_[i]=0;return Status::Ok;}
    return Status::Invalid;
}
Status DisplayCoreOwner::close() {
    if(retainedUses()) return Status::Busy;
    if(state_==DisplayCoreOwnerState::Empty) return Status::Ok;
    // Never report usable core power after attempting restoration, even when
    // a register or mapping release fails and cleanup must be retried.
    state_=DisplayCoreOwnerState::Faulted;
    auto status=power_.restore();
    if(status!=Status::Ok) return status;
    status=io_.close();
    if(status!=Status::Ok) return status;
    state_=DisplayCoreOwnerState::Empty;pipes_={};generation_=0;
    return Status::Ok;
}
}
