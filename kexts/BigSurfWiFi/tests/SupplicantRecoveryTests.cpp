// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantRecovery.hpp"
#include "DmaStop.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <initializer_list>
#include <utility>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
struct IO {
    bool ack=true,gone=false,pciGone=false,stuckMaster=false,disabled=false;
    unsigned reads=0,delays=0;bool reset=false,readback=false;
    std::vector<unsigned> writes;
    uint32_t read(uint32_t reg){check(reg==0x24,"only BZ GP control is polled");++reads;return gone?UINT32_MAX:(ack?1U<<28:0)|(1U<<21)|64;}
    void write(uint32_t reg,uint32_t value){writes.push_back(reg);if(value&(1U<<31) && reg==0x24){check(disabled && readback,"reset follows PCI disable/readback");reset=true;}}
    void disablePciMaster(){disabled=true;}
    uint16_t pciCommand(){check(disabled,"PCI command read after disable");readback=true;return pciGone?UINT16_MAX:stuckMaster?6:2;}
    void delay(unsigned us){check(us==10 || us==10000,"bounded BZ timing");delays+=us;}
};
// Register model for the Linux gen2 reset handshake (trans-gen2.c:99-174):
// RESET_DONE appears `after` polls once 0x130 is rung, in CSR_INT (8) and/or
// the MSI-X HW cause register (0x2808).
// Mock-internal protocol assertions; not counted as test checks.
static void require(bool ok,const char *why){if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
struct HandshakeIO {
    int after=-1;bool viaInt=true,viaHw=true,gone=false;uint32_t error=0,stale=0,lateError=0;
    unsigned delayed=0,rung=0,polls=0;std::vector<std::pair<uint32_t,uint32_t>> writes;
    uint32_t read(uint32_t reg){
        require(reg==8 || reg==0x2808,"handshake polls only interrupt causes");
        if(gone)return UINT32_MAX;
        if(reg==8 && rung)++polls;
        uint32_t value=error|stale|(rung?lateError:0);
        if(rung && after>=0 && polls>unsigned(after) && (reg==8?viaInt:viaHw))value|=1U<<2;
        return value;
    }
    void write(uint32_t reg,uint32_t value){
        writes.push_back({reg,value});
        if(reg==0x130){require(value==3,"BZ doorbell is UREG_DOORBELL_TO_ISR6_RESET_HANDSHAKE");++rung;}
        else {require((reg==8 || reg==0x2808) && value==(1U<<2),"only RESET_DONE is acknowledged");if(!rung)stale=0;}
    }
    void delay(unsigned us){require(us==1000,"1 ms handshake poll");delayed+=us;}
    bool observeFatal(uint32_t,uint32_t hw){return (hw&(1U<<3))!=0;}
};
static void resetHandshake() {
    for(bool viaInt:{false,true})for(bool viaHw:{false,true}) {
        if(!viaInt && !viaHw)continue;
        HandshakeIO io;io.after=3;io.viaInt=viaInt;io.viaHw=viaHw;
        check(requestResetHandshake(io)==ResetHandshake::Acknowledged && io.rung==1 && io.delayed==3000,
              "live firmware acknowledges the reset request through either cause register");
        check(io.writes.front().first==0x130 && io.writes.size()==1+unsigned(viaInt)+unsigned(viaHw),"doorbell then RESET_DONE acknowledgement");
    }
    HandshakeIO silent;
    check(requestResetHandshake(silent)==ResetHandshake::Timeout && silent.rung==1 && silent.delayed==200000,
          "missing acknowledgement ends after Linux FW_RESET_TIMEOUT (200 ms)");
    HandshakeIO stale;stale.stale=1U<<2;stale.after=-1;
    check(requestResetHandshake(stale)==ResetHandshake::Timeout && stale.writes.size()==3 && stale.writes[0].first==8 &&
          stale.writes[1].first==0x2808 && stale.writes[2].first==0x130,"a stale RESET_DONE is cleared first and never counts");
    for(uint32_t error:{1U<<5,1U<<29}) {
        HandshakeIO dead;dead.error=error;
        check(requestResetHandshake(dead)==ResetHandshake::FirmwareError && !dead.rung,"asserted firmware is not asked to reset");
    }
    HandshakeIO asserting;asserting.lateError=1U<<5;
    check(requestResetHandshake(asserting)==ResetHandshake::FirmwareError && asserting.rung==1 && !asserting.delayed,
          "a SW error during the wait ends it (Linux FW_RESET_ERROR); the stop proceeds");
    HandshakeIO topFatal;topFatal.error=1U<<3;topFatal.viaInt=false;
    check(requestResetHandshake(topFatal)==ResetHandshake::FirmwareError && !topFatal.rung,
          "TOP fatal is observed before the ordinary reset doorbell or W1C handling");
    HandshakeIO gone;gone.gone=true;
    check(requestResetHandshake(gone)==ResetHandshake::Inaccessible && !gone.rung && gone.writes.empty(),"inaccessible BAR is never rung");
}
int main() {
    resetHandshake();
    for(bool ack:{false,true})for(bool gone:{false,true})for(bool pciGone:{false,true})for(bool stuck:{false,true}) {
        IO io;io.ack=ack;io.gone=gone;io.pciGone=pciGone;io.stuckMaster=stuck;
        const auto stopped=stopBzDma(io,true,true);
        check(stopped.safe()==(ack&&!gone&&!pciGone&&!stuck),"DMA release requires independent device and PCI evidence");
        check(io.disabled && io.readback && io.delays<=20100,"failure still disables PCI with bounded wait");
        check(stopped.resetIssued==!gone,"inaccessible BAR is not reset via all-ones value");
    }
    IO untouched;auto safe=stopBzDma(untouched,false,false);
    check(safe.safe() && untouched.writes.empty() && !untouched.reads && !untouched.disabled,"unpublished untouched allocations need no hardware access");
    DmaStopObservability observations;
    observations.record(safe);
    check(observations.reason==DmaStopReason::NoHardwareRequired && !observations.hasHardwareStopEvidence && !observations.lastHardwareStopAcknowledged && !observations.lastHardwarePciDisabled,"no prior hardware stop is reported distinctly from stop evidence");
    observations.beginFirmwareEpoch();
    IO successfulIo;const auto successful=stopBzDma(successfulIo,true,true);observations.record(successful);
    check(observations.firmwareEpoch==1 && observations.lastHardwareStopEpoch==1 && observations.reason==DmaStopReason::HardwareStopSucceeded && observations.lastHardwareStopAcknowledged && observations.lastHardwarePciDisabled,"successful real stop records evidence for current firmware epoch");
    observations.record(stopBzDma(untouched,false,false));
    check(observations.reason==DmaStopReason::NoHardwareRequired && observations.hasHardwareStopEvidence && observations.lastHardwareStopEpoch==1 && observations.lastHardwareStopAcknowledged && observations.lastHardwarePciDisabled,"repeated no-op preserves last successful hardware-stop evidence");
    observations.beginFirmwareEpoch();
    check(observations.firmwareEpoch==2 && observations.reason==DmaStopReason::NoneForEpoch && observations.lastHardwareStopEpoch==1,"new firmware epoch is distinct without erasing prior hardware evidence");
    IO failedIo;failedIo.ack=false;const auto failed=stopBzDma(failedIo,true,true);observations.record(failed);
    check(!failed.safe() && observations.reason==DmaStopReason::HardwareStopFailed && observations.lastHardwareStopEpoch==2 && !observations.lastHardwareStopAcknowledged && observations.lastHardwarePciDisabled,"failed real stop retains failure evidence and remains unsafe");
    // Production retains dma.exposed after failure, so a retry must again
    // request hardware stop rather than taking the untouched-allocation path.
    IO retryIo;retryIo.ack=false;const auto retried=stopBzDma(retryIo,true,false);observations.record(retried);
    check(retried.requested && !retried.safe() && retryIo.disabled && retryIo.readback && observations.reason==DmaStopReason::HardwareStopFailed && observations.lastHardwareStopEpoch==2 && !observations.lastHardwareStopAcknowledged && observations.lastHardwarePciDisabled,"quarantined retry again requests hardware stop and remains unsafe without acknowledgement");
    observations.record(stopBzDma(untouched,false,false));
    check(observations.reason==DmaStopReason::NoHardwareRequired && observations.lastHardwareStopEpoch==2 && !observations.lastHardwareStopAcknowledged && observations.lastHardwarePciDisabled,"observability-only no-op preserves failed hardware-stop evidence");
    IO touched;touched.stuckMaster=true;check(!stopBzDma(touched,false,true).safe(),"touched failed boot cannot claim a reusable radio without PCI proof");
    // #676: XNU can hand out a contiguous region anywhere in 64 bits; only one
    // that spans a 4 GiB boundary is the case the hardware mishandles.
    DmaSpan span;span.add(0x100000000ULL-0x200000,0x200000);span.add(0,4096);span.add(0x7da5fb000ULL,0);
    check(span.regions==1 && !span.crossing4G && span.lowest==0xffe00000ULL && span.end==0x100000000ULL,"a region ending at 4 GiB does not cross it and unallocated regions are skipped");
    span.add(0x13ffff000ULL,0x2000);span.add(0xfffff000ULL,0x2000);
    check(span.regions==3 && span.crossing4G==1 && span.end==0x140001000ULL,"only a region spanning a 4 GiB boundary is counted");
    RecoveryBudget budget;BSSupplicantRecovery event={};
    for(auto error:{Error::None,Error::Invalid,Error::Unsupported,Error::NoMemory,Error::NotReady,Error::Busy,Error::DeviceGone,Error::Cancelled})
        check(!budget.begin(error,7,100,event),"non-recoverable failure is not retried");
    check(!budget.begin(Error::Firmware,0,100,event) && !budget.begin(Error::Firmware,UINT64_MAX,100,event),"invalid/exhausted epoch rejected");
    for(unsigned i=1;i<=3;++i)check(budget.begin(i==2?Error::Timeout:Error::Firmware,6+i,100+i,event) && event.attempt==i && event.previousGeneration==6+i,"bounded recovery attempt preserves old epoch");
    check(!budget.begin(Error::Firmware,10,104,event) && budget.exhausted(),"fourth failure exhausts lease budget");
    check(!budget.begin(Error::Firmware,11,999999,event),"exhausted budget cannot silently revive later");
    budget.reset();check(budget.begin(Error::Timeout,12,0,event) && event.attempt==1 && event.reason==BS_SUPPLICANT_RECOVERY_TIMEOUT,"explicit new lease clears budget");
    check(budget.begin(Error::Firmware,13,60000,event) && event.attempt==1,"stable minute opens new failure window");
    check(!budget.begin(Error::Firmware,14,59999,event) && budget.exhausted(),"backwards monotonic clock fails closed");
    SupplicantChannel channel;int owner=0;check(channel.bind(&owner),"test lease bound");
    event={channel.generation(),BS_SUPPLICANT_RECOVERY_FIRMWARE,1};
    check(!publishRecoveryEpoch(channel,event,true),"same epoch cannot publish recovery");
    check(channel.advance() && channel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0),"stop creates closed replacement epoch");
    check(!publishRecoveryEpoch(channel,event,false) && channel.front()->kind==BS_SUPPLICANT_EVENT_STATE,"failed DMA stop leaves fatal state marker");
    auto invalid=event;invalid.previousGeneration--;check(!publishRecoveryEpoch(channel,invalid,true),"stale recovery cannot adopt a later epoch");
    invalid=event;invalid.reason=4;check(!publishRecoveryEpoch(channel,invalid,true),"unknown recovery reason refused");
    invalid=event;invalid.attempt=4;check(!publishRecoveryEpoch(channel,invalid,true),"out of budget event refused");
    check(publishRecoveryEpoch(channel,event,true) && channel.front()->kind==BS_SUPPLICANT_EVENT_RECOVERY && channel.front()->length==16,"only verified reset exposes recovery event");
    check(!publishRecoveryEpoch(channel,event,true),"transition emitted once");
    BSSupplicantRequest stale={1,sizeof(stale),event.previousGeneration};
    check(!channel.accepts(&owner,stale),"pre-reset mutations remain rejected");
    std::printf("PASS SupplicantRecoveryTests checks=%u\n",checks);
}
