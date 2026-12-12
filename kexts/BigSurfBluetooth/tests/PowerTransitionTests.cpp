// SPDX-License-Identifier: GPL-2.0-or-later
// Literal Linux register traces exercise the production transition/ledger helpers.
// No reference source, IOKit runtime, or hardware is executed.
#include "PowerTransition.hpp"
#include "RuntimeCore.hpp"
#include "../CNViTopReset.hpp"
#include "../BigSurfPower/StandbyPeer.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>
using namespace be201bt;
static unsigned checks;
static void check(bool ok,const char *name) { ++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",name);std::exit(1);} }
static void transitions() {
    check(SleepControl==0x114 && static_cast<uint32_t>(DxState::D0)==0 &&
        static_cast<uint32_t>(DxState::D3Hot)==2 && static_cast<uint32_t>(DxState::D3Cold)==3,"literal IPC sleep register encoding");
    check(DxTimeoutMilliseconds==200 && DxMaxAttempts==3,"Linux bounded wait and retry count");
    check(FirmwareStartTries==2,"Linux btintel_pcie_setup: one firmware retry after reset");
    PowerTransition p;p.begin(DxState::D3Hot);
    check(p.observe(0x01000004)==DxResult::Pending,"stale GP0 before issuing request cannot complete transition");
    check(p.nextAttempt() && p.attempts==1,"first D3 request");
    check(p.observe(4)==DxResult::Pending && !p.takeRingRestart(),"D0 does not acknowledge D3");
    check(p.observe(0x01000004)==DxResult::Reached && !p.takeRingRestart(),"D3 ready retains rings without reset");
    check(!p.nextAttempt(),"no repeat write after D3 acknowledgement");
    p.begin(DxState::D0);check(p.nextAttempt(),"first D0 request");
    check(p.observe(0x01000004)==DxResult::Pending,"stale D3 GP0 cannot acknowledge D0");
    check(p.observe(4)==DxResult::Reached && p.takeRingRestart(),"D0 acknowledgement resets ownership once");
    check(p.observe(4)==DxResult::Reached && !p.takeRingRestart(),"duplicate alive cannot reset newly posted RX");
    check(p.observe(0x01000004)==DxResult::Fault,"unexpected return to D3 faults a completed D0 handshake");
    check(p.observe(4)==DxResult::Fault && !p.takeRingRestart(),"fault cannot be overwritten by a late success");
    for(auto target:{DxState::D0,DxState::D3Hot,DxState::D3Cold}) {
        const uint32_t waiting=target==DxState::D0?0x01000004:4;
        const uint32_t ready=target==DxState::D0?4:0x01000004;
        p.begin(target);check(p.nextAttempt(),"missed interrupt request");
        check(p.timeout(ready)==DxResult::Reached,"fresh boot register recovers lost GP0");
        p.begin(target);
        for(unsigned attempt=1;attempt<=3;++attempt) {
            check(p.nextAttempt() && p.attempts==attempt,"bounded retry issued");
            check(p.timeout(waiting)==(attempt==3?DxResult::TimedOut:DxResult::Pending),"only third unconfirmed deadline exhausts budget");
        }
        check(!p.nextAttempt() && p.observe(ready)==DxResult::TimedOut,"no fourth attempt or late success after exhaustion");
    }
    for(uint32_t boot:{0u,1u,2u}) {
        p.begin(DxState::D0);p.nextAttempt();
        check(p.observe(boot)==DxResult::ColdBoot && !p.takeRingRestart(),"lost operational firmware requires cold bootstrap");
        check(p.observe(4)==DxResult::ColdBoot,"cold failure remains latched until a new transaction");
    }
    for(uint32_t boot:{0xffffffffu,0x404u,0x804u,0x2004u,0x4004u}) {
        p.begin(DxState::D0);p.nextAttempt();
        check(p.observe(boot)==DxResult::Fault && !p.takeRingRestart(),"inaccessible, lockdown, abort and halt cannot claim D0");
    }
    p.begin(DxState::D0);p.nextAttempt();
    check(p.observe(0x1004)==DxResult::Reached,"diagnostic warning alone is not a firmware halt");
}
static void ownership() {
    bigsurfbt::Ledger ledger;bigsurfbt::CommandLedger commands;uint64_t generation=9;uint16_t slot=0;bigsurfbt::Pending completion;
    check(ledger.allocate(bigsurfbt::PacketType::Command,9,11,100,slot),"outstanding pre-suspend HCI command");
    check(commands.add(0x0c03),"track command independently of DMA ownership");
    check(!bigsurfbt::restartAfterD0(ledger,commands,generation) && generation==9 && ledger.count==1,"D0 cannot erase device-owned TX");
    check(ledger.complete(0,9,completion) && !bigsurfbt::restartAfterD0(ledger,commands,generation),"DMA consumption cannot invent command credit");
    const uint8_t event[]={0x0e,4,3,3,0x0c,0};ledger.observeEvent(event,sizeof(event));commands.observeEvent(event,sizeof(event));
    check(bigsurfbt::restartAfterD0(ledger,commands,generation) && generation==10 && ledger.commandCredits==3 &&
        ledger.count==0 && ledger.next==0 && ledger.lastToken==0,"new generation retains only actual controller credits");
    check(ledger.allocate(bigsurfbt::PacketType::ACL,10,1,200,slot) && slot==0,"first new descriptor after D0 starts at zero");
    check(!ledger.complete(0,9,completion) && ledger.count==1,"old-generation completion cannot reclaim new descriptor");
    ledger.clear();ledger.slots[8].active=true;
    check(!bigsurfbt::restartAfterD0(ledger,commands,generation),"inconsistent ledger ownership cannot be discarded");
    ledger.clear();ledger.commandCredits=0;
    check(bigsurfbt::restartAfterD0(ledger,commands,generation) && !ledger.commandCredits,"quiescent zero-credit controller remains zero-credit after D0");
    ledger.clear();generation=UINT64_MAX;
    check(!bigsurfbt::restartAfterD0(ledger,commands,generation) && generation==UINT64_MAX,"generation exhaustion cannot wrap on wake");
    std::vector<uint8_t> bytes(4096,0xa5);
    check(!resetPowerIndices(nullptr,bytes.size()) && !resetPowerIndices(bytes.data(),2307),"ring reset requires all index storage");
    check(bytes[1920]==0xa5 && bytes[2304]==0xa5,"rejected reset cannot partially alter indices");
    check(resetPowerIndices(bytes.data(),bytes.size()),"reset four two-queue Linux index arrays");
    bool exact=true;
    for(size_t i=0;i<bytes.size();++i) {
        const bool index=(i>=1920 && i<1924)||(i>=2048 && i<2052)||(i>=2176 && i<2180)||(i>=2304 && i<2308);
        if(bytes[i]!=(index?0:0xa5))exact=false;
    }
    check(exact,"context, descriptors, completion storage and padding remain untouched");
}
static void commandResponses() {
    bigsurfbt::CommandLedger commands;bigsurfbt::Ledger dma;uint64_t generation=3;
    dma.commandCredits=3;
    check(commands.add(0x1001) && commands.add(0x1009),"multiple outstanding commands with spare controller credits");
    check(!bigsurfbt::restartAfterD0(dma,commands,generation) && generation==3,"positive credits cannot hide unanswered commands at sleep boundary");
    const uint8_t unrelated[]={0x0e,4,3,3,0x0c,0};commands.observeEvent(unrelated,sizeof(unrelated));
    check(commands.count==2,"unrelated completion cannot retire pending opcode");
    const uint8_t first[]={0x0e,4,3,1,0x10,0};commands.observeEvent(first,sizeof(first)-1);
    check(commands.count==2,"truncated command complete ignored");
    commands.observeEvent(first,sizeof(first));
    check(commands.count==1 && !bigsurfbt::restartAfterD0(dma,commands,generation),"one command completion leaves the other pending");
    commands.observeEvent(first,sizeof(first));check(commands.count==1,"duplicate completion cannot underflow count");
    const uint8_t status[]={0x0f,4,0x0c,3,9,0x10};commands.observeEvent(status,sizeof(status));
    check(!commands.count && bigsurfbt::restartAfterD0(dma,commands,generation),"real command status, including rejection, settles the matching command");
    check(commands.add(0x1234) && commands.add(0x1234) && commands.remove(0x1234) && commands.count==1,"duplicate opcodes retire one request at a time");
    commands.clear();check(!commands.count && !commands.remove(0x1234),"reset discards tracker without fake HCI events");
    bool filled=true;for(unsigned i=0;i<256;++i)filled=commands.add(static_cast<uint16_t>(i)) && filled;
    check(filled && commands.count==256 && !commands.add(0xabcd),"unanswered-command storage is bounded, including opcode zero");
    check(commands.remove(0) && commands.add(0xabcd) && commands.count==256,"retired slot may be reused without growing storage");
}
static void dispatch() {
    using bigsurfbt::State;
    check(choosePowerWork(false,false,true,false,false,false,State::Online)==PowerWork::Suspend,"system sleep requests D3 with live firmware");
    check(choosePowerWork(false,false,true,true,false,false,State::Suspended)==PowerWork::Defer,"repeated asleep requests cannot access BAR");
    check(choosePowerWork(false,false,false,true,false,false,State::Suspended)==PowerWork::Defer,"user-off during sleep defers reset until PCI D0");
    check(choosePowerWork(false,false,true,true,true,false,State::Failed)==PowerWork::Defer,"consumer exit while asleep latches fault without MMIO");
    check(choosePowerWork(true,false,false,true,false,false,State::Suspended)==PowerWork::Resume,"wake device before honoring deferred user-off");
    check(choosePowerWork(true,false,true,true,true,false,State::Failed)==PowerWork::Resume,"wake device before fault teardown");
    check(choosePowerWork(true,true,true,true,false,false,State::Suspended)==PowerWork::Resume,"ordinary wake retains firmware");
    check(choosePowerWork(true,false,false,false,false,false,State::Online)==PowerWork::Stop,"user-off while awake is full teardown");
    check(choosePowerWork(true,true,true,false,true,false,State::Online)==PowerWork::Fail,"runtime fault is not an automatic start");
    check(choosePowerWork(true,true,true,false,false,true,State::Recovering)==PowerWork::Reset,"HCI reset keeps separate request path");
    check(choosePowerWork(true,true,true,false,false,false,State::Stopped)==PowerWork::Start,"initial cold start bootstraps firmware");
    check(choosePowerWork(true,true,true,false,false,false,State::Online)==PowerWork::None,"redundant on request cannot reset rings");
    check(runtimeD0(4) && runtimeD0(0x1004),"duplicate operational D0 alive does not invalidate ownership");
    for(uint32_t boot:{0u,1u,2u,0xffffffffu,0x01000004u,0x2004u,0x4004u})
        check(!runtimeD0(boot),"unsolicited power/image/fault transition is not a duplicate D0 alive");
    check(mayReleaseDma(false,false,true),"unpublished allocation can be released without a device reset");
    check(mayReleaseDma(true,true,true),"published DMA release requires both verified reset and disabled bus mastering");
    check(!mayReleaseDma(true,false,true),"bus mastering disabled alone does not free firmware-visible DMA");
    check(!mayReleaseDma(true,true,false),"failed bus-master disable quarantines DMA even after reset");
    check(!mayReleaseDma(true,false,false),"teardown while parent is inaccessible retains published mappings");
}
static void hibernation() {
    // XNU kIOPMSleepType values the root domain publishes before power-down.
    check(suspendTarget(4)==DxState::D3Cold,"hibernate (mode 25) signals D3cold as Linux PMSG_HIBERNATE");
    check(suspendTarget(5)==DxState::D3Cold && suspendTarget(6)==DxState::D3Cold,"standby and power-off remove power");
    check(suspendTarget(2)==DxState::D3Hot && suspendTarget(3)==DxState::D3Hot,"normal and safe sleep keep D3hot");
    check(suspendTarget(0)==DxState::D3Hot,"no published sleep type keeps today's D3hot");
    check(!resumeRequestsD0(DxState::D3Cold) && resumeRequestsD0(DxState::D3Hot),"D3cold resume reloads firmware without D0");
    PowerTransition p;p.begin(suspendTarget(4));
    check(p.nextAttempt() && p.observe(4)==DxResult::Pending,"D0 boot stage does not acknowledge D3cold");
    check(p.observe(0x01000004)==DxResult::Reached && !p.takeRingRestart(),"D3 ready bit acknowledges D3cold as D3hot");
}
static void runtimeStandbyWorker() {
    struct TrackedLock {
        bool held=false;
    };
    struct CheckedLockOps {
        static void lock(TrackedLock *l){check(l && !l->held,"workLock non-reentrant");l->held=true;}
        static void unlock(TrackedLock *l){check(l && l->held,"workLock balanced unlock");l->held=false;}
    };
    struct StandbyPciDouble {
        uint8_t cfg[256] {};
        bool locked=false,readable=true,restoreFail=false;
        unsigned saves=0,restores=0;
        StandbyPciDouble(){
            cfg[0x00]=0x86;cfg[0x01]=0x80;cfg[0x02]=0x76;cfg[0x03]=0xa8;
            cfg[0x04]=0x02;cfg[0x06]=0x10;cfg[0x10]=0x04;cfg[0x13]=0x80;
            cfg[0x34]=0xc8;cfg[0xc8]=0x01;cfg[0xcc]=0x08;
        }
        bool lockForArbitration(){check(!locked,"BT PCI lock non-reentrant");locked=true;return true;}
        void unlockForArbitration(){check(locked,"BT PCI unlock balanced");locked=false;}
        uint8_t configRead8(uint8_t off){return readable?cfg[off]:0xffU;}
        uint16_t configRead16(uint8_t off){
            if(!readable)return 0xffffU;
            return uint16_t(cfg[off])|(uint16_t(cfg[uint8_t(off+1U)])<<8);
        }
        uint32_t configRead32(uint8_t off){
            if(!readable)return 0xffffffffU;
            return uint32_t(configRead16(off))|(uint32_t(configRead16(uint8_t(off+2U)))<<16);
        }
        void configWrite8(uint8_t off,uint8_t v){if(readable)cfg[off]=v;}
        void configWrite16(uint8_t off,uint16_t v){
            if(!readable)return;
            if(off==0xcc) {
                const uint16_t preserved=uint16_t(cfg[0xcc]|(uint16_t(cfg[0xcd])<<8))&0x0008U;
                const uint16_t next=preserved|(v&3U);
                cfg[0xcc]=uint8_t(next&0xffU);cfg[0xcd]=uint8_t(next>>8);
                return;
            }
            cfg[off]=uint8_t(v&0xffU);cfg[uint8_t(off+1U)]=uint8_t(v>>8);
        }
        int saveDeviceState(uint32_t=0){++saves;return readable?0:-1;}
        int restoreDeviceState(uint32_t=0){++restores;return (!readable || restoreFail)?-1:0;}
        void setMemoryEnable(bool on){if(!readable)return;if(on)cfg[0x04]|=0x02;else cfg[0x04]&=uint8_t(~0x02U);}
    };
    struct StandbyTransportDouble {
        StandbyPciDouble *pci {};
        bigsurfbt::State state=bigsurfbt::State::Online;
        bool retained=false,coldResume=false,suspendOk=true,quarantined=false;
        unsigned suspends=0,resumes=0,starts=0,stops=0,resets=0;
        void (*duringSuspend)(void *)=nullptr;
        void *duringSuspendArg=nullptr;
        void requireD0(const char *op) {
            check((pci->configRead16(0xcc)&3U)==0,op);
        }
        bool hasRetainedPower(){return retained;}
        bool hasQuarantinedDma() const{return quarantined;}
        bigsurfbt::Status status(){bigsurfbt::Status s;s.state=state;return s;}
        bool suspendHardware(DxState target){
            requireD0("suspendHardware requires D0");
            check(target==DxState::D3Hot,"standby suspends BT to D3Hot");
            ++suspends;
            if(duringSuspend)duringSuspend(duringSuspendArg);
            if(!suspendOk)return false;
            retained=true;state=bigsurfbt::State::Suspended;return true;
        }
        ResumeResult resumeHardware(bool activate){
            requireD0("resumeHardware requires D0");
            ++resumes;
            if(coldResume){coldResume=false;retained=false;state=bigsurfbt::State::Recovering;return ResumeResult::ColdBoot;}
            retained=false;state=activate?bigsurfbt::State::Online:bigsurfbt::State::Recovering;
            return ResumeResult::Resumed;
        }
        void stopHardware(bigsurfbt::State next,IOReturn){
            requireD0("stopHardware requires D0");
            ++stops;retained=false;
            if(!suspendOk)quarantined=true;
            state=next;
        }
        bool startHardware(){
            requireD0("startHardware requires D0");
            ++starts;state=bigsurfbt::State::Online;return true;
        }
        bool performHCIReset(){requireD0("performHCIReset requires D0");++resets;return true;}
    };
    struct OwnerDouble {
        TrackedLock lockObj {},*workLock=&lockObj;
        StandbyPciDouble pci;
        StandbyTransportDouble transportImpl {&pci};
        StandbyTransportDouble *transport=&transportImpl;
        bsp::StandbyPciState standbyPci {};
        bigsurf::cnvi::SharedResetGate topResetGate {};
        bool stopping=false,workerRunning=false,pending=false,desiredOn=true,pmAck=false,resetPending=false;
        bool systemOn=true,userOn=true,standbyOn=false,standbyPciHeld=false,standbySuspendFailed=false,coldReloaded=false;
        bool injectResetDuringRestore=false,injectFaultDuringRestore=false;
        uint64_t powerRequestEpoch=0;
        IOReturn fault=kIOReturnSuccess;
        DxState suspendTarget=DxState::D3Hot;
        unsigned idleWakeups=0,pmAcks=0,registrations=0,d3Attempts=0;
        void setProperty(const char *,bool v){coldReloaded=v;}
        void registerService(){++registrations;}
        void acknowledgeSetPowerState(){++pmAcks;}
        void startTransportBounded(){transport->stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted);transport->startHardware();}
    };
    struct TestStandbyOps {
        static bool active(const OwnerDouble &s){check(s.workLock->held,"active() under workLock");return s.standbyOn;}
        static bool pciHeld(const OwnerDouble &s){check(s.workLock->held,"pciHeld() under workLock");return s.standbyPciHeld;}
        static void noteSuspendResult(OwnerDouble &s,bool ok){check(s.workLock->held,"noteSuspendResult() under workLock");s.standbySuspendFailed=!ok;}
        static bool enterPciD3(OwnerDouble &s){
            check(!s.workLock->held,"enterPciD3() outside workLock");
            ++s.d3Attempts;
            const bool ok=s.standbyPci.enter(s.pci);
            CheckedLockOps::lock(s.workLock);
            s.standbyPciHeld=s.standbyPci.restoreDue;
            CheckedLockOps::unlock(s.workLock);
            return ok;
        }
        static bool restorePciD0(OwnerDouble &s){
            check(!s.workLock->held,"restorePciD0() outside workLock");
            const bool ok=s.standbyPci.restore(s.pci,false);
            if(s.injectResetDuringRestore) {
                s.injectResetDuringRestore=false;
                CheckedLockOps::lock(s.workLock);
                s.resetPending=true;s.pending=true;++s.powerRequestEpoch;
                CheckedLockOps::unlock(s.workLock);
            }
            if(s.injectFaultDuringRestore) {
                s.injectFaultDuringRestore=false;
                CheckedLockOps::lock(s.workLock);
                s.fault=kIOReturnIOError;s.desiredOn=false;s.pending=true;++s.powerRequestEpoch;
                CheckedLockOps::unlock(s.workLock);
            }
            CheckedLockOps::lock(s.workLock);
            s.standbyPciHeld=s.standbyPci.restoreDue;
            CheckedLockOps::unlock(s.workLock);
            return ok;
        }
        static void notifyIdle(OwnerDouble &s){check(s.workLock->held,"notifyIdle() under workLock");++s.idleWakeups;}
    };
    OwnerDouble o;
    // Enter standby while Online -> suspendHardware(D3Hot) then PCI D3hot.
    o.standbyOn=true;o.desiredOn=false;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(!o.workerRunning && o.idleWakeups==1 && o.transportImpl.suspends==1 && o.standbyPciHeld &&
          o.standbyPci.restoreDue && o.standbyPci.pmcsr==0x000b && !o.standbySuspendFailed,
          "standby suspends firmware and enters PCI D3hot");
    // User request during standby defers without BAR0 MMIO while 00:14.7 is in D3hot.
    o.userOn=false;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(o.standbyPciHeld && o.transportImpl.stops==0 && o.transportImpl.resumes==0,
          "user toggle during standby leaves 00:14.7 in D3hot without MMIO");
    // Failed PCI D0 restore on standby exit skips resumeHardware until D0 is restored.
    o.userOn=true;o.standbyOn=false;o.desiredOn=true;o.pci.restoreFail=true;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(o.standbyPciHeld && o.transportImpl.resumes==0,"failed PCI D0 restore prevents MMIO resume");
    // Retry with working PCI restore + CNVi cold-boot firmware loss reloads firmware cleanly in D0.
    o.pci.restoreFail=false;o.transportImpl.coldResume=true;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(!o.standbyPciHeld && o.transportImpl.resumes==1 && o.transportImpl.starts==1 &&
          o.transportImpl.state==bigsurfbt::State::Online && o.coldReloaded,
          "D0 restored before cold-resume firmware reload");
    // Concurrent fault queued while workLock is dropped for restorePciD0 must NOT be erased.
    o.standbyOn=true;o.desiredOn=false;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(o.standbyPciHeld,"re-entered standby before restore race check");
    o.standbyOn=false;o.desiredOn=true;o.injectFaultDuringRestore=true;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(!o.standbyPciHeld && o.transportImpl.state==bigsurfbt::State::Failed && o.fault==kIOReturnSuccess && !o.pending,
          "fault arriving during restorePciD0 is preserved and handled");
    // Park with userOn=false (non-retained), then verify HCI reset arriving during restorePciD0 is preserved and runs.
    o.transportImpl.quarantined=false;o.transportImpl.state=bigsurfbt::State::Stopped;o.userOn=false;o.desiredOn=false;
    o.standbyOn=true;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(o.standbyPciHeld,"parked Stopped controller before reset-during-restore check");
    o.userOn=true;o.standbyOn=false;o.desiredOn=true;o.injectResetDuringRestore=true;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(!o.standbyPciHeld && o.transportImpl.resets==1 && !o.resetPending,
          "HCI reset arriving during restorePciD0 is preserved and executed");
    o.transportImpl.state=bigsurfbt::State::Online;
    // Failed firmware DX suspend + quarantined DMA must NEVER enter PCI D3hot.
    {
        OwnerDouble failBt;
        failBt.transportImpl.suspendOk=false;
        failBt.standbyOn=true;failBt.desiredOn=false;failBt.pending=true;failBt.workerRunning=true;
        runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(failBt);
        check(failBt.transportImpl.suspends==1 && failBt.transportImpl.quarantined &&
              failBt.d3Attempts==0 && !failBt.standbyPciHeld && failBt.standbySuspendFailed,
              "failed firmware suspend and quarantined DMA refuse PCI D3hot");
    }
    // Caller timeout rolling back standbyOn during suspendHardware prevents late PCI D3hot entry and wakes back Online.
    {
        OwnerDouble raceBt;
        raceBt.transportImpl.duringSuspend=[](void *arg) {
            auto &bt=*static_cast<OwnerDouble *>(arg);
            CheckedLockOps::lock(bt.workLock);
            bt.standbyOn=false;bt.desiredOn=true;bt.pending=true;++bt.powerRequestEpoch;
            CheckedLockOps::unlock(bt.workLock);
        };
        raceBt.transportImpl.duringSuspendArg=&raceBt;
        raceBt.standbyOn=true;raceBt.desiredOn=false;raceBt.pending=true;raceBt.workerRunning=true;
        runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(raceBt);
        check(raceBt.d3Attempts==0 && !raceBt.standbyPciHeld && raceBt.transportImpl.state==bigsurfbt::State::Online,
              "standby rollback during suspend prevents late PCI D3hot and resumes Online");
    }
    // System sleep arriving during runtime standby reclaims PCI D0 for IOPCIFamily without waking BT firmware.
    o.standbyOn=true;o.desiredOn=false;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(o.standbyPciHeld,"entered final standby");
    o.systemOn=false;o.pmAck=true;o.pending=true;o.workerRunning=true;
    runPowerWorker<OwnerDouble,CheckedLockOps,TestStandbyOps>(o);
    check(!o.standbyPciHeld && o.pmAcks==1 && o.transportImpl.state==bigsurfbt::State::Suspended,
          "system sleep restores D0 and acknowledges PM while keeping BT suspended");
}
int main() { transitions();ownership();commandResponses();dispatch();hibernation();runtimeStandbyWorker();std::printf("PASS PowerTransitionTests checks=%u\n",checks); }
