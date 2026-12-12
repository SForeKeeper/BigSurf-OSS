// SPDX-License-Identifier: MIT
// Intel MIT reference: intel_flipq.c:138-172 and intel_dmc_regs.h:277-324.
#include "FlipQueuePause.hpp"

namespace BigSurfDisplay {
namespace {
Status read(Registers &registers,uint32_t address,uint32_t &out) {
    auto status=registers.read32(address,out);
    return status==Status::Ok && out==0xffffffffU?Status::IO:status;
}
}
Status FlipQueuePause::prerequisites() const {
    if(pipe_>3) return Status::Unsupported;
    auto status=owner_.displayReady();
    if(status!=Status::Ok) return status;
    if(!(power_.pipes()&(1U<<pipe_))) return Status::NotReady;
    status=power_.ready();
    if(status!=Status::Ok) return status;
    uint32_t identity=0,fuses=0;
    if((status=read(registers_,0x510a0,identity))!=Status::Ok) return status;
    if((identity>>14)!=(20U<<8)) return Status::Unsupported;
    if((status=read(registers_,0x51000,fuses))!=Status::Ok) return status;
    constexpr uint32_t disabled[]={1U<<30,1U<<21,1U<<28,1U<<22};
    return fuses&disabled[pipe_]?Status::Unsupported:Status::Ok;
}
Status FlipQueuePause::inspect(uint32_t &control,uint32_t &statusWord) const {
    auto status=prerequisites();
    if(status!=Status::Ok) return status;
    uint32_t dmc=0;
    if((status=read(registers_,0x45250,dmc))!=Status::Ok) return status;
    if(dmc!=dmcControl_) return Status::Ownership;
    if((status=read(registers_,base()+0x78,control))!=Status::Ok) return status;
    return read(registers_,base()+0x98,statusWord);
}
Status FlipQueuePause::acquire() {
    if(state_!=FlipQueuePauseState::Empty) return Status::Busy;
    auto status=prerequisites();
    if(status!=Status::Ok) return status;
    if((status=read(registers_,0x45250,dmcControl_))!=Status::Ok) return status;
    passive_=!(dmcControl_&(1U<<(4*pipe_)));
    if(!passive_ && (!profile_.firmwareQualified || !profile_.cdclkKHz || profile_.cdclkKHz>652800))
        return Status::Unqualified;
    uint32_t word=0;
    if((status=read(registers_,base()+0x78,original_))!=Status::Ok ||
       (status=read(registers_,base()+0x98,word))!=Status::Ok) return status;
    // A disabled pipe DMC cannot service a preemption request while marked busy.
    if(passive_ && (word&0x80000000U)) return Status::NotReady;
    // Reference bound: DSB no-arm 80us + arm 20us, LNL DMC cost, SAGV;
    // round upward to milliseconds as Linux's preemption wait does.
    timeoutUs_=0;
    if(!passive_) {
        const auto duration=100+(profile_.cdclkKHz*280U+539999)/540000+profile_.sagvBlockUs;
        timeoutUs_=((duration+999)/1000)*1000;
    }
    state_=FlipQueuePauseState::Faulted;
    added_=!passive_ && !(original_&1);restoring_=confirmed_=false;
    uint32_t control=0;
    // Recheck immediately before mutation; a lost request or competing producer
    // must not be overwritten by a stale read/modify/write.
    status=inspect(control,word);
    if(status!=Status::Ok) return status;
    if(control!=original_) return Status::Ownership;
    if(added_) {
        // Marked Faulted before writing: a failing write may still have landed.
        status=registers_.write32(base()+0x78,original_|1U);
        if(status!=Status::Ok) return status;
    }
    // intel_flipq_preempt() uses intel_de's wall-clock timeout. Include all
    // readiness/register checks on failed polls; accept a final busy-clear read.
    const auto start=delay_.nowUs();auto previous=start;uint32_t slept=0;
    for(;;) {
        status=inspect(control,word);
        if(status!=Status::Ok) return status;
        if(control!=(passive_?original_:original_|1U)) return Status::Ownership;
        if(!(word&0x80000000U)) break;
        if(passive_) return Status::NotReady;
        status=pollDelay(delay_,start,previous,slept,timeoutUs_,10);
        if(status!=Status::Ok) return status;
    }
    confirmed_=true;state_=FlipQueuePauseState::Held;
    status=ready();
    if(status!=Status::Ok) state_=FlipQueuePauseState::Faulted;
    return status;
}
Status FlipQueuePause::ready() const {
    if(state_!=FlipQueuePauseState::Held) return Status::NotReady;
    uint32_t control=0,word=0;
    auto status=inspect(control,word);
    if(status!=Status::Ok) return status;
    if(control!=(passive_?original_:original_|1U)) return Status::Ownership;
    return word&0x80000000U?Status::Busy:Status::Ok;
}
Status FlipQueuePause::restore() {
    if(state_==FlipQueuePauseState::Empty) return Status::Ok;
    state_=FlipQueuePauseState::Faulted;
    uint32_t control=0,word=0;
    auto status=inspect(control,word);
    if(status!=Status::Ok) return status;
    if((control&~1U)!=(original_&~1U)) return Status::Ownership;
    if(passive_ && (control!=original_ || (word&0x80000000U)))
        return control!=original_?Status::Ownership:Status::Busy;
    if(added_ && !(control&1) && confirmed_ && !restoring_) return Status::Ownership;
    // A failed acquire write can leave the original bit clear. Before any
    // restore attempt that is ambiguous, but restoring the original state is
    // still safe after the caller has restored all inherited plane resources.
    if(added_ && (control&1)) {
        // Do not resume an execution still awaiting preemption.
        if(word&0x80000000U) return Status::Busy;
        restoring_=true;
        status=registers_.write32(base()+0x78,original_);
        if(status!=Status::Ok) return status;
    } else if(!added_ && control!=original_) return Status::Ownership;
    // Execution may now be busy again: only the control posting read matters.
    status=read(registers_,base()+0x78,control);
    if(status!=Status::Ok) return status;
    if(control!=original_) return Status::Ownership;
    status=prerequisites();
    if(status!=Status::Ok) return status;
    state_=FlipQueuePauseState::Empty;original_=dmcControl_=timeoutUs_=0;
    added_=restoring_=confirmed_=passive_=false;
    return Status::Ok;
}
}
