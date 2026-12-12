// SPDX-License-Identifier: MIT
#include "InitialRamScanout.hpp"

namespace BigSurfDisplay {
Status InitialRamScanout::prepare(IOMemoryMap *source) {
    if(state_!=InitialRamState::Empty)return Status::Busy;
    state_=InitialRamState::Faulted;
    auto status=core_.displayReady();
    if(status==Status::Ok)status=handoff_.prepare(geometry_,oldGpu_,source);
    if(status==Status::Ok)state_=InitialRamState::Prepared;
    return status;
}
Status InitialRamScanout::activate(uint32_t timeout,PlaneRetirement &out) {
    if(state_!=InitialRamState::Prepared || handoff_.state()!=RamHandoffState::Prepared)
        return Status::NotReady;
    if(!timeout || timeout>maxRetirementUs)return Status::Invalid;
    // A failed policy/plane transaction retains the exact objects which made
    // it. Reconstructing a fresh policy could lose a staged PMDemand request.
    state_=InitialRamState::Faulted;
    auto status=policy_.open();
    // Frames stretch to vmax under the inherited VRR timing generator.
    if(status==Status::Ok)budgetUs_=retirementBudgetUs(policy_.resources().timings[pipe_],timeout);
    if(status==Status::Ok)status=owner_.open(geometry_,oldGpu_,budgetUs_);
    if(status!=Status::Ok)return status;
    underrun_={};
    const bool before=readPipeInterrupts(underrun_.before);
    status=handoff_.commit(plane_,budgetUs_,out);
    const bool after=readPipeInterrupts(underrun_.after);
    underrun_.flags=underrunFlags(before,after,underrun_);
    if(status==Status::Ok)state_=InitialRamState::Active;
    return status;
}
bool InitialRamScanout::readPipeInterrupts(uint32_t (&out)[3]) {
    const uint32_t step=uint32_t(pipe_)*0x10;
    const uint32_t offsets[3]={UnderrunEvidence::isr,UnderrunEvidence::imr,UnderrunEvidence::iir};
    for(unsigned i=0;i<3;++i)
        if(core_.registers().read32(offsets[i]+step,out[i])!=Status::Ok)return false;
    return true;
}
uint32_t InitialRamScanout::underrunFlags(bool before,bool after,const UnderrunEvidence &u) const {
    constexpr auto bit=UnderrunEvidence::underrun;
    uint32_t flags=before && after?0:UnderrunEvidence::unread;
    if(after && (u.after[0]&bit))flags|=UnderrunEvidence::afterIsr;
    if(before && (u.before[2]&bit))flags|=UnderrunEvidence::latchedBefore;
    // "Newly" needs a successful before-read; a failed one is reported as unread only.
    else if(before && after && (u.after[2]&bit))flags|=UnderrunEvidence::newlyLatched;
    return flags;
}
uint32_t InitialRamScanout::frameUs() const {
    if(!budgetUs_)return 0;
    const auto &t=policy_.resources().timings[pipe_];const auto &m=t.mode;
    if(!m.pixelClockHz || !m.hTotal)return 0;
    return uint32_t((uint64_t(t.longestFrameLines())*m.hTotal*1000000+m.pixelClockHz-1)/m.pixelClockHz);
}
Status InitialRamScanout::ready() {
    if(state_!=InitialRamState::Active || handoff_.state()!=RamHandoffState::Active)
        return Status::NotReady;
    return owner_.ready(pipe_);
}
// D4b: pass-through to the plane while the RAM scanout is Active; the
// caller validated the retained RAM binding before entering the initial-scanout operation.
Status InitialRamScanout::flip(uint32_t address) {
    return state_==InitialRamState::Active?plane_.flip(address):Status::NotReady;
}
Status InitialRamScanout::live(uint32_t &address) {
    return state_==InitialRamState::Active?plane_.live(address):Status::NotReady;
}
Status InitialRamScanout::returnToInherited(uint32_t timeout,PlaneRetirement &out) {
    if(state_!=InitialRamState::Active)return Status::NotReady;
    if(!timeout || timeout>maxRetirementUs)return Status::Invalid;
    state_=InitialRamState::Faulted;
    auto status=handoff_.returnToInherited(plane_,wait(timeout),out);
    if(status==Status::Ok)state_=InitialRamState::Returned;
    return status;
}
Status InitialRamScanout::revertFlip(uint32_t timeout,PlaneRetirement &out) {
    if(state_!=InitialRamState::Faulted || handoff_.state()!=RamHandoffState::Faulted ||
       !handoff_.hardwareMayUseRam())return Status::NotReady;
    if(!timeout || timeout>maxRetirementUs)return Status::Invalid;
    auto status=handoff_.revert(plane_,wait(timeout),out);
    if(status==Status::Ok)state_=InitialRamState::Returned;
    return status;
}
Status InitialRamScanout::closeDisplay(uint32_t timeout) {
    if(state_==InitialRamState::Closed)return Status::Ok;
    if(handoff_.hardwareMayUseRam())return Status::Busy;
    state_=InitialRamState::Faulted;
    auto status=owner_.close(wait(timeout));
    if(status==Status::Ok)status=policy_.close();
    if(status==Status::Ok)state_=InitialRamState::Closed;
    return status;
}
}
