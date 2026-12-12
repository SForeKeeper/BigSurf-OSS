// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "MccPolicy.hpp"
#include "Protocol.hpp"
#include "SupplicantRecovery.hpp"
#include <sys/errno.h>

// Driver-requested CNVi product/TOP reset coordinator, sysctl/teardown admission
// gate, and status mapping. Fed by BigSurfWiFi's debug.bigsurfwifi_top_reset
// sysctl; drives MldTransport, ItlMld and BigSurfBluetooth through one
// coordinated CNVi reset, preserves active MCC policy and thermal holdoff, and
// reports the joint Wi-Fi + Bluetooth completion outcome (#528).
namespace bigsurf {

inline int topResetSysctlWriteErrno(int value) {
    return value==1?0:EINVAL;
}

// Matches Linux iwl_dbgfs_reset_write (pcie/gen1_2/trans.c:3239-3264), returning
// EINVAL when disabled/invalid, EBUSY when another reset or backoff is active,
// ENXIO when detached/gone, and EIO when Wi-Fi or Bluetooth recovery fails.
inline int topResetErrorErrno(Error error) {
    switch(error) {
    case Error::None:return 0;
    case Error::Busy:return EBUSY;
    case Error::Invalid:
    case Error::NotReady:return EINVAL;
    case Error::NoMemory:return ENOMEM;
    case Error::DeviceGone:return ENXIO;
    default:return EIO;
    }
}

inline bool supplicantHasUnconsumedEpochEvent(const SupplicantChannel &channel) {
    const auto *event=channel.front();
    if(!event)return false;
    return event->kind==BS_SUPPLICANT_EVENT_RECOVERY ||
           event->kind==BS_SUPPLICANT_EVENT_DISCONNECTED ||
           event->kind==BS_SUPPLICANT_EVENT_REGULATORY_LOSS ||
           event->kind==BS_SUPPLICANT_EVENT_RADIO_OFF ||
           event->kind==BS_SUPPLICANT_EVENT_STATE;
}

inline bool supplicantHasTerminalErrorEvent(const SupplicantChannel &channel) {
    for(unsigned i=0;i<channel.queued();++i) {
        const auto *front=channel.front();
        if(front && front->kind==BS_SUPPLICANT_EVENT_ERROR)return true;
        break;
    }
    return false;
}

// Synchronizes debug.bigsurfwifi_top_reset reads/writes with BigSurfWiFi::stop
// teardown (analogous to Linux cancel_delayed_work_sync in iwl_trans_op_mode_leave,
// iwl-trans.c:588-615). Both controller pointer detachment and markStopping()
// execute under the same lock before draining inFlight_, eliminating any window
// where a sysctl observes shuttingDown==false as teardown starts.
template<class Controller,class LockOps> class TopResetSysctlGate {
    typename LockOps::Lock *lock_=nullptr;
    Controller *controller_=nullptr;
    unsigned inFlight_=0;
    int completedCount_=0;
    bool registered_=false;
public:
    bool init(typename LockOps::Lock *lock) {
        if(!lock_)lock_=lock;
        return lock_!=nullptr;
    }
    typename LockOps::Lock *lock() const {return lock_;}
    int readCompleted() const {
        if(!lock_)return 0;
        LockOps::lock(lock_);
        const int v=completedCount_;
        LockOps::unlock(lock_);
        return v;
    }
    bool registerController(Controller *controller) {
        if(!lock_ || !controller)return false;
        bool shouldRegister=false;
        LockOps::lock(lock_);
        if(!controller_) {
            controller_=controller;
            if(!registered_){registered_=true;shouldRegister=true;}
        }
        LockOps::unlock(lock_);
        return shouldRegister;
    }
    bool beginWrite(Controller *&out) {
        out=nullptr;
        if(!lock_)return false;
        LockOps::lock(lock_);
        if(!controller_ || controller_->stopping()) {
            LockOps::unlock(lock_);
            return false;
        }
        out=controller_;
        ++inFlight_;
        LockOps::unlock(lock_);
        return true;
    }
    void endWrite(Error result) {
        if(!lock_)return;
        LockOps::lock(lock_);
        if(result==Error::None && completedCount_<0x7fffffff)++completedCount_;
        --inFlight_;
        if(!inFlight_)LockOps::wakeup(lock_,&inFlight_);
        LockOps::unlock(lock_);
    }
    bool beginCall(Controller *target) {
        if(!lock_ || !target)return false;
        LockOps::lock(lock_);
        if(controller_!=target || target->stopping()) {
            LockOps::unlock(lock_);
            return false;
        }
        ++inFlight_;
        LockOps::unlock(lock_);
        return true;
    }
    void endCall() {
        if(!lock_)return;
        LockOps::lock(lock_);
        --inFlight_;
        if(!inFlight_)LockOps::wakeup(lock_,&inFlight_);
        LockOps::unlock(lock_);
    }
    bool stopController(Controller *controller) {
        if(!controller)return false;
        if(!lock_) {
            controller->markStopping();
            return false;
        }
        bool shouldUnregister=false;
        LockOps::lock(lock_);
        controller->markStopping();
        if(controller_==controller) {
            controller_=nullptr;
            while(inFlight_)LockOps::sleep(lock_,&inFlight_);
            shouldUnregister=registered_;
            registered_=false;
        }
        LockOps::unlock(lock_);
        return shouldUnregister;
    }
    bool teardownModule() {
        if(!lock_)return false;
        const bool wasRegistered=registered_;
        registered_=false;
        controller_=nullptr;
        return wasRegistered;
    }
};

// Caller holds the controller IOCommandGate. Follows Linux iwl_dbgfs_reset_write
// (STATUS_DEVICE_ENABLED check, pcie/gen1_2/trans.c:3250-3251),
// iwl_trans_determine_restart_mode (iwl-trans.c:154-195), iwl_mld_init_mcc /
// iwl_mld_apply_last_mcc (mld/mcc.c:196-240), and iwl_mld_handle_ct_kill_notif
// (mld/thermal.c:89-121), adapted to run the coordinated Wi-Fi + Bluetooth CNVi
// reset synchronously and return Error::None only when both functions recover.
template<class Runtime> Error executeDriverTopReset(Runtime &rt) {
    if(!rt.attached() || !rt.hasTransport() || rt.sleeping() || rt.radioOff() || !rt.enabled())
        return Error::NotReady;
    if(rt.topResetFailed() || rt.dmaQuarantined() || rt.supplicantFaulted())
        return Error::NotReady;
    if(rt.consumeThermalFault()) {
        rt.handlePreexistingThermalFault();
        return Error::Thermal;
    }
    if(rt.lossPending() || rt.supplicantOperations() || rt.thermalBlocked() || rt.recoveryDeliveryPending())
        return Error::Busy;
    if(!rt.canBeginRecoveryBudget())
        return Error::Busy;

    const Error armed=rt.armDriverTopReset();
    if(armed!=Error::None)return armed;

    const bool bound=rt.supplicantBound();
    BSSupplicantRecovery recovery={};
    if(!rt.beginRecoveryBudget(recovery)) {
        rt.cancelDriverTopReset();
        return Error::Busy;
    }

    rt.captureMccForRestart();
    if(!rt.stopQuiet()) {
        rt.cancelDriverTopReset();
        rt.publishTerminalFailure(Error::Timeout,true);
        return Error::Timeout;
    }
    if(rt.consumeThermalFault()) {
        rt.cancelDriverTopReset();
        rt.enterThermalHoldoff();
        if(bound) {
            recovery.reason=BS_SUPPLICANT_RECOVERY_THERMAL;
            if(!rt.publishRecoveryEpochWaiting(recovery))return Error::NoMemory;
        }
        return Error::Thermal;
    }

    rt.beginActivation();
    Error result=Error::None;
    if(!rt.startFirmware()) {
        rt.finishTopReset(false);
        result=rt.firmwareStartError();
        if(rt.consumeThermalFault())result=Error::Thermal;
        rt.cancelDriverTopReset();
    } else {
        result=rt.initializeRuntime();
        if(rt.consumeThermalFault())result=Error::Thermal;
        const bool wifiReady=rt.finishTopReset(result==Error::None);
        if(result==Error::None && !wifiReady)
            result=rt.topResetFailed()?Error::NotReady:Error::Firmware;
        if(result!=Error::None) {
            if(!rt.stopQuiet())result=Error::Timeout;
            if(rt.consumeThermalFault())result=Error::Thermal;
        }
    }

    if(result!=Error::None) {
        if(result==Error::Thermal)rt.enterThermalHoldoff();
        if(bound) {
            const bool terminal=rt.dmaQuarantined() || rt.topResetFailed() ||
                (result!=Error::Firmware && result!=Error::Timeout &&
                 result!=Error::Busy && result!=Error::Thermal);
            if(terminal) {
                rt.publishTerminalFailure(result,rt.dmaQuarantined());
            } else {
                if(result==Error::Thermal)recovery.reason=BS_SUPPLICANT_RECOVERY_THERMAL;
                if(!rt.publishRecoveryEpochWaiting(recovery))return Error::NoMemory;
            }
        }
        // NotReady after an admitted reset describes a transport failure.
        // Admission has already accepted the command and device state.
        return result==Error::NotReady?Error::Firmware:result;
    }

    rt.markEnabled();
    if(bound) {
        if(!rt.publishRecoveryEpochRestarted(recovery)) {
            rt.stopQuiet();
            rt.publishTerminalFailure(Error::NoMemory,rt.dmaQuarantined());
            return Error::NoMemory;
        }
    } else {
        if(!rt.startLegacyScan()) {
            rt.stopQuiet();
            return Error::Firmware;
        }
    }
    // ACPI Abort can recover Wi-Fi by a local firmware start. Only a shared
    // reset with both peers ready increments the synchronous sysctl counter.
    if(!rt.jointResetSucceeded())return Error::Firmware;
    return Error::None;
}

template<class Mld,class NowFn> Error executeItlMldTopReset(Mld &mld,NowFn nowMs) {
    struct Runtime {
        Mld *self;
        NowFn now;
        ChubUpdate savedMcc={};
        bool hasSavedMcc=false;
        bool attached() const {return self->attached;}
        bool hasTransport() const {return self->transport!=nullptr;}
        bool sleeping() const {return self->sleeping;}
        bool radioOff() const {return self->radioPower.off();}
        bool supplicantBound() const {return self->supplicantChannel.bound();}
        bool enabled() const {return self->enabled;}
        bool topResetFailed() const {return self->transport->topResetFailed();}
        bool dmaQuarantined() const {return self->transport->dmaQuarantined();}
        bool supplicantFaulted() const {
            return self->supplicantChannel.bound() && supplicantHasTerminalErrorEvent(self->supplicantChannel);
        }
        bool lossPending() const {return self->lossPending;}
        bool supplicantOperations() const {return self->supplicantOperations!=0;}
        bool thermalBlocked() {return self->thermalHoldoff.blocked(now());}
        bool recoveryDeliveryPending() const {
            return self->supplicantChannel.bound() &&
                   (self->restartAfterFault || supplicantHasUnconsumedEpochEvent(self->supplicantChannel));
        }
        bool consumeThermalFault() {return self->transport->consumeThermalFault();}
        void handlePreexistingThermalFault() {self->fail(Error::Thermal);}
        uint64_t budgetGeneration() const {
            return self->supplicantChannel.bound()?self->supplicantChannel.generation():1ULL;
        }
        bool canBeginRecoveryBudget() {
            return self->recoveryBudget.canBegin(Error::Firmware,budgetGeneration(),now());
        }
        Error armDriverTopReset() {return self->transport->requestTopReset();}
        void cancelDriverTopReset() {self->transport->cancelDriverTopReset();}
        bool beginRecoveryBudget(BSSupplicantRecovery &out) {
            const bool ok=self->recoveryBudget.begin(Error::Firmware,budgetGeneration(),now(),out);
            self->controller->setProperty("RecoveryBudgetExhausted",self->recoveryBudget.exhausted());
            return ok;
        }
        void captureMccForRestart() {
            hasSavedMcc=self->mccWork.accepting && !self->mccWork.invalid &&
                        self->mccWork.epoch==self->transport->generation() &&
                        (self->mccWork.pending || self->mccWork.valid);
            if(hasSavedMcc)savedMcc=self->mccWork.pending?self->mccWork.latest:self->mccWork.applied;
        }
        bool stopQuiet() {return self->disable(false);}
        void enterThermalHoldoff() {
            self->thermalHoldoff.enter(now());
            self->controller->setProperty("ThermalHoldoff",true);
        }
        void beginActivation() {
            self->controller->setProperty("ThermalHoldoff",false);
            self->mccWork.reset(true);
            if(hasSavedMcc) {
                const uint64_t gen=self->supplicantChannel.bound()?self->supplicantChannel.generation():0ULL;
                self->mccRestart={savedMcc,gen,true};
            }
        }
        bool startFirmware() {return self->transport->startFirmware();}
        bool finishTopReset(bool wifiReady) {return self->transport->finishTopReset(wifiReady);}
        bool jointResetSucceeded() const {return self->transport->lastTopResetJointSucceeded();}
        Error firmwareStartError() const {return self->transport->firmwareStartError();}
        Error initializeRuntime() {
            Error r=self->initializePhy();
            if(r==Error::None)r=self->loadNvm();
            if(r==Error::None)r=self->configureRuntime();
            return r;
        }
        void markEnabled() {
            self->enabled=true;
            self->radio.ic_if.if_flags|=IFF_UP|IFF_RUNNING;
            self->watchdogTicks=0;self->watchdogIdleCadence=false;self->armWatchdog();
        }
        bool publishRecovery(const BSSupplicantRecovery &rec,bool restarted) {
            if(!self->supplicantChannel.advance() ||
               !self->supplicantChannel.push(BS_SUPPLICANT_EVENT_STATE,nullptr,0) ||
               !publishRecoveryEpoch(self->supplicantChannel,rec,true))return false;
            if(!restarted && hasSavedMcc)
                self->mccRestart={savedMcc,self->supplicantChannel.generation(),true};
            if(self->recoveryRequests!=UINT64_MAX)++self->recoveryRequests;
            self->controller->setProperty("RecoveryRequests",self->recoveryRequests,64);
            self->controller->setProperty("RecoveryWindowAttempt",rec.attempt,32);
            self->controller->setProperty("RecoveryBudgetExhausted",self->recoveryBudget.exhausted());
            self->restartAfterFault=!restarted;
            self->controller->setProperty("RecoveryState",restarted?"runtime-restarted-port-closed":"stopped-awaiting-service");
            return true;
        }
        bool publishRecoveryEpochWaiting(const BSSupplicantRecovery &rec) {return publishRecovery(rec,false);}
        bool publishRecoveryEpochRestarted(const BSSupplicantRecovery &rec) {return publishRecovery(rec,true);}
        void publishTerminalFailure(Error error,bool quarantined) {
            self->transport->abandonTopResetAttempt();
            self->controller->setProperty("RecoveryState",quarantined?"failed-dma-quarantined":"failed");
            self->controller->setProperty("RuntimeFailure",static_cast<unsigned>(error),32);
            self->controller->setProperty("LastRuntimeFault",static_cast<unsigned>(error),32);
            if(self->supplicantChannel.bound() && self->supplicantChannel.advance())
                self->supplicantChannel.push(BS_SUPPLICANT_EVENT_ERROR,nullptr,0,0,static_cast<unsigned>(error));
        }
        bool startLegacyScan() {return Mld::newState(&self->radio,IEEE80211_S_SCAN,-1)==0;}
    } runtime{&mld,nowMs};
    return executeDriverTopReset(runtime);
}

}
