// SPDX-License-Identifier: GPL-2.0-or-later
// Linux v7.3 btintel_pcie_set_dxstate and GP0/D0 ring restart contract.
#pragma once
#include <IOKit/IOReturn.h>
#include "ProbeCore.hpp"
#include "TransportLayout.hpp"
#include "RuntimeCore.hpp"
namespace be201bt {
constexpr size_t SleepControl=0x114;
constexpr unsigned DxTimeoutMilliseconds=200, DxMaxAttempts=3;
// Linux btintel_pcie_setup: setup_internal, then at most one retry after reset.
constexpr unsigned FirmwareStartTries=2;
enum class DxState : uint32_t { D0=0, D3Hot=2, D3Cold=3 };
enum class DxResult { Pending, Reached, ColdBoot, Fault, TimedOut };
enum class ResumeResult { Resumed, ColdBoot, Failed };
// XNU IOPMPrivate.h: the root domain publishes IOPMSystemSleepType in
// evaluateSystemSleepPolicyEarly, before any driver gets setPowerState(0).
constexpr uint32_t SleepTypeHibernate=4, SleepTypeStandby=5, SleepTypePowerOff=6;
// Linux btintel_pcie_suspend_late: D3hot for PM_EVENT_SUSPEND, D3cold for
// hibernate, freeze and poweroff. Hibernate (mode 25), standby and power-off
// write the image and remove power; normal and safe sleep keep RAM powered.
inline DxState suspendTarget(uint32_t systemSleepType) {
    return systemSleepType==SleepTypeHibernate || systemSleepType==SleepTypeStandby ||
        systemSleepType==SleepTypePowerOff ? DxState::D3Cold : DxState::D3Hot;
}
// Linux btintel_pcie_resume: after a D3cold entry the firmware is gone, so
// resume goes straight to function reset and firmware download, with no D0
// request. After D3hot it requests D0 first.
inline bool resumeRequestsD0(DxState suspended) { return suspended!=DxState::D3Cold; }
enum class PowerWork { Defer, Resume, Fail, Suspend, Stop, Reset, Start, None };
inline PowerWork choosePowerWork(bool awake,bool requestedOn,bool userEnabled,bool retained,
                                bool fault,bool reset,bigsurfbt::State current) {
    if(!awake && retained)return PowerWork::Defer;
    if(retained)return PowerWork::Resume;
    if(fault)return PowerWork::Fail;
    if(!awake && userEnabled && current==bigsurfbt::State::Online)return PowerWork::Suspend;
    if(!requestedOn)return PowerWork::Stop;
    if(reset)return PowerWork::Reset;
    return current==bigsurfbt::State::Online?PowerWork::None:PowerWork::Start;
}
inline bool runtimeD0(uint32_t boot) { return expectedBoot(boot,4) && !(boot&(1u<<24)); }
inline bool mayReleaseDma(bool published,bool resetComplete,bool masterDisabled) {
    return (!published || resetComplete) && masterDisabled;
}

// Determines whether Prepare must mark Bluetooth for restart after Wi-Fi's
// shared CNVi reset (#528). Covers Online, boot-time Stopped, post-power-off
// Suspended where a subsequent Start consumed pending and yielded before
// leaving Suspended, Recovering left by a prior Abort or pre-start stop, and
// Failed from a simultaneous CNVi crash while user and system power remain on.
inline bool sharedResetRestartEligible(bool startExhausted,bool desiredOn,
                                       bool systemOn,bool userOn,bigsurfbt::State state) {
    if(startExhausted)return false;
    if(desiredOn && (state==bigsurfbt::State::Online ||
                     state==bigsurfbt::State::Stopped ||
                     state==bigsurfbt::State::Suspended ||
                     state==bigsurfbt::State::Recovering))return true;
    return systemOn && userOn && state==bigsurfbt::State::Failed;
}

// Production bounded firmware-start loop shared by BigSurfBluetooth and host
// sanitizer tests (Linux btintel_pcie_setup, drivers/bluetooth/btintel_pcie.c:2418-2447).
// Yields before or after an interrupted start when Prepare closes admission, and
// never marks startExhausted when an attempt was pre-empted by a Wi-Fi TOP reset.
template<class Owner,class LockOps> bool runBoundedFirmwareStart(Owner &self) {
    LockOps::lock(self.workLock);
    const bool exhausted=self.startExhausted;
    const unsigned rearms=self.startRearms;
    LockOps::unlock(self.workLock);

    bool started=false,yieldedToTopReset=false;
    unsigned tries=0;
    while(!exhausted && !started && tries<FirmwareStartTries) {
        LockOps::lock(self.workLock);
        const bool quit=self.stopping || self.topResetAdmissionPending;
        if(self.topResetAdmissionPending)yieldedToTopReset=true;
        LockOps::unlock(self.workLock);
        if(quit)break;
        ++tries;
        self.transport->stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted);
        started=self.transport->startHardware();
        if(!started) {
            LockOps::lock(self.workLock);
            const bool preEmpted=self.topResetAdmissionPending || self.transport->wasStartAbortedForTopReset();
            LockOps::unlock(self.workLock);
            if(preEmpted) {
                yieldedToTopReset=true;
                self.transport->stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted);
                break;
            }
            self.transport->stopHardware(bigsurfbt::State::Failed,kIOReturnIOError);
        }
    }
    if(exhausted) {
        self.setProperty("FirmwareStartSuppressed",true);
    } else if(!started) {
        LockOps::lock(self.workLock);
        if(!yieldedToTopReset && rearms==self.startRearms)
            self.startExhausted=tries>=FirmwareStartTries;
        LockOps::unlock(self.workLock);
        self.setProperty("FirmwareStartSuppressed",false);
    } else {
        self.setProperty("FirmwareStartSuppressed",false);
        self.registerService();
    }
    return started;
}

struct NoStandbyOps {
    template<class Owner> static bool active(const Owner &) { return false; }
    template<class Owner> static bool pciHeld(const Owner &) { return false; }
    template<class Owner> static void noteSuspendResult(Owner &,bool) {}
    template<class Owner> static bool enterPciD3(Owner &) { return true; }
    template<class Owner> static bool restorePciD0(Owner &) { return true; }
    template<class Owner> static void notifyIdle(Owner &) {}
};

// Serialized power/standby worker loop for 00:14.7 BTPC (#1052).
//
// Linux comparison:
//   - drivers/bluetooth/btintel_pcie.c: btintel_pcie_suspend_late propagates a failed DX handshake before
//     drivers/pci/pci-driver.c:pci_pm_suspend_noirq ever runs, and pci_pm_resume_noirq completes PCI D0 + config
//     restoration before btintel_pcie_resume runs firmware recovery.
//   - net/bluetooth/hci_sync.c:hci_suspend_sync + refs/sp12-linux 0026-bluetooth-hci-sync-keep-wake-capable-le-links-
//     over-suspend.patch: Linux pauses discovery/scanning, disconnects non-wake links while keeping wake-capable LE
//     keyboard links connected (preventing immediate-reconnect wakes), and programs controller wake filters. On macOS,
//     user-space bluetoothd owns the HCI host stack and display sleep does not run hci_suspend_sync; retained D3Hot
//     suspend (NativeLinkState.hpp) likewise keeps connected LE links intact without disconnecting them, while wireless
//     LE host-wake over BTPC PME/GPE remains unprogrammed during runtime standby (wired Type Cover wakes via SAM UART).
template<class Owner,class LockOps,class StandbyOps=NoStandbyOps> void runPowerWorker(Owner &self) {
    for(;;) {
        LockOps::lock(self.workLock);
        if(self.stopping || !self.pending || !self.topResetGate.allowsLocalRecovery()) {
            self.workerRunning=false;
            StandbyOps::notifyIdle(self);
            LockOps::unlock(self.workLock);
            return;
        }
        const bool systemAwake=self.systemOn,standby=StandbyOps::active(self);
        const bool awake=systemAwake && !standby;
        const bool pciHeld=StandbyOps::pciHeld(self);
        // Complete PCI D0 restoration as a separate phase before snapshotting or clearing resetPending/fault, matching
        // Linux pci_pm_resume_noirq -> btintel_pcie_resume and preserving any fault or HCI reset queued while workLock
        // was released for PCI arbitration and the 10 ms D3hot->D0 delay (#1052).
        const bool needPciD0=pciHeld && (awake || !systemAwake);
        if(needPciD0) {
            const uint64_t restoreEpoch=self.powerRequestEpoch;
            LockOps::unlock(self.workLock);
            if(StandbyOps::restorePciD0(self))continue;
            LockOps::lock(self.workLock);
            if(self.powerRequestEpoch==restoreEpoch)self.pending=false;
            const bool acknowledge=self.pmAck && !self.pending;
            if(acknowledge)self.pmAck=false;
            LockOps::unlock(self.workLock);
            if(acknowledge)self.acknowledgeSetPowerState();
            continue;
        }
        LockOps::unlock(self.workLock);

        const bool retained=self.transport->hasRetainedPower();
        LockOps::lock(self.workLock);
        if(self.stopping || !self.pending || !self.topResetGate.allowsLocalRecovery()) {
            self.workerRunning=false;
            StandbyOps::notifyIdle(self);
            LockOps::unlock(self.workLock);
            return;
        }
        const bool curSystemAwake=self.systemOn,curStandby=StandbyOps::active(self);
        const bool curAwake=curSystemAwake && !curStandby;
        const bool curPciHeld=StandbyOps::pciHeld(self);
        if(curPciHeld && (curAwake || !curSystemAwake)) {
            LockOps::unlock(self.workLock);
            continue;
        }
        const bool on=self.desiredOn,userEnabled=self.userOn;
        const auto target=self.suspendTarget;
        const IOReturn error=self.fault;
        const bool resetRequested=self.resetPending;
        const bool defer=!curAwake && (retained || (curPciHeld && curSystemAwake));
        self.pending=false;
        if(!defer){self.resetPending=false;self.fault=kIOReturnSuccess;}
        LockOps::unlock(self.workLock);

        const auto current=self.transport->status();
        const auto action=defer ? PowerWork::Defer : choosePowerWork(curAwake,on,userEnabled,retained,
            error!=kIOReturnSuccess,resetRequested,current.state);
        bool suspendFailed=false;
        if(action==PowerWork::Defer) {
            // No BAR or DMA access while 00:14.7 or its PCI parent is in D3.
        } else if(action==PowerWork::Resume) {
            const auto resumed=self.transport->resumeHardware(on && error==kIOReturnSuccess);
            if(resumed==ResumeResult::ColdBoot && on && error==kIOReturnSuccess) {
                self.setProperty("ColdResumeFirmwareReload",true);
                self.transport->stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted);
                if(!self.transport->startHardware())self.transport->stopHardware(bigsurfbt::State::Failed,kIOReturnIOError);
                else self.registerService();
            } else if(resumed!=ResumeResult::Resumed || error!=kIOReturnSuccess) {
                self.transport->stopHardware(bigsurfbt::State::Failed,error!=kIOReturnSuccess?error:kIOReturnIOError);
            } else if(!on) {
                self.transport->stopHardware(bigsurfbt::State::Suspended,kIOReturnAborted);
            } else {
                self.registerService();
            }
        } else if(action==PowerWork::Fail) {
            self.transport->stopHardware(bigsurfbt::State::Failed,error);
        } else if(action==PowerWork::Suspend) {
            if(!self.transport->suspendHardware(target)) {
                suspendFailed=true;
                self.transport->stopHardware(bigsurfbt::State::Failed,kIOReturnIOError);
            }
        } else if(action==PowerWork::Stop) {
            self.transport->stopHardware(bigsurfbt::State::Suspended,kIOReturnAborted);
        } else if(action==PowerWork::Reset) {
            if(!self.transport->performHCIReset())self.transport->stopHardware(bigsurfbt::State::Failed,kIOReturnIOError);
        } else if(action==PowerWork::Start) {
            self.startTransportBounded();
        }
        const auto post=self.transport->status().state;
        const bool eligibleForD3=!suspendFailed && !self.transport->hasQuarantinedDma() &&
            (post==bigsurfbt::State::Suspended || post==bigsurfbt::State::Stopped);
        LockOps::lock(self.workLock);
        StandbyOps::noteSuspendResult(self,!suspendFailed && eligibleForD3);
        const bool mayEnterD3=!self.stopping && self.systemOn && StandbyOps::active(self) &&
            !StandbyOps::pciHeld(self) && eligibleForD3;
        LockOps::unlock(self.workLock);
        if(mayEnterD3)StandbyOps::enterPciD3(self);

        LockOps::lock(self.workLock);
        const bool acknowledge=self.pmAck && !self.pending;
        if(acknowledge)self.pmAck=false;
        LockOps::unlock(self.workLock);
        if(acknowledge)self.acknowledgeSetPowerState();
    }
}
inline bool resetPowerIndices(uint8_t *bytes,size_t length) {
    if(!bytes || length<CRTail+4)return false;
    const size_t offsets[]={TRHead,TRTail,CRHead,CRTail};
    for(auto offset:offsets)for(unsigned i=0;i<4;++i)bytes[offset+i]=0;
    return true;
}
struct PowerTransition {
    DxState target=DxState::D0;
    DxResult result=DxResult::Pending;
    unsigned attempts=0;
    bool ringsRestarted=false;
    void begin(DxState state) { target=state; result=DxResult::Pending; attempts=0; ringsRestarted=false; }
    bool nextAttempt() {
        if(result!=DxResult::Pending || attempts>=DxMaxAttempts)return false;
        ++attempts;return true;
    }
    DxResult observe(uint32_t boot) {
        if(!attempts || result==DxResult::Fault || result==DxResult::ColdBoot || result==DxResult::TimedOut)return result;
        // A warning is diagnostic, unlike lockdown/abort/halt/inaccessible MMIO.
        if(boot==UINT32_MAX || (boot&((1u<<10)|(1u<<11)|(1u<<13)|(1u<<14))))
            return result=DxResult::Fault;
        if(!(boot&4))return result=DxResult::ColdBoot;
        const bool asleep=(boot&(1u<<24))!=0;
        const bool expected=asleep==(target!=DxState::D0);
        if(expected)return result=DxResult::Reached;
        // A reversal after a confirmed transition must not be silently accepted.
        if(result==DxResult::Reached)return result=DxResult::Fault;
        return result;
    }
    DxResult timeout(uint32_t boot) {
        observe(boot); // Hardware can miss GP0; inspect the actual register.
        if(result==DxResult::Pending && attempts==DxMaxAttempts)result=DxResult::TimedOut;
        return result;
    }
    bool takeRingRestart() {
        if(target!=DxState::D0 || result!=DxResult::Reached || ringsRestarted)return false;
        ringsRestarted=true;return true;
    }
};
}
