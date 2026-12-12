// SPDX-License-Identifier: GPL-2.0-or-later
#include "BigSurfBluetooth.hpp"
#include "UserClient.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <pexpert/pexpert.h>
#include <kern/sched_prim.h>
OSDefineMetaClassAndStructors(BigSurfBluetooth,IOService)
bool BigSurfBluetooth::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    int enabled=0; PE_parse_boot_argn("bigsurfbt",&enabled,sizeof(enabled));
    if (enabled!=1) { IOLog("BigSurfBluetooth: disabled; enable with bigsurfbt=1\n"); return false; }
    pci=OSDynamicCast(IOPCIDevice,provider);
    if (!pci || !be201bt::identity(pci->configRead16(kIOPCIConfigVendorID),pci->configRead16(kIOPCIConfigDeviceID))) return false;
    if (!pci->open(this)) return false;
    opened=true;
    memoryWasEnabled=(pci->configRead16(kIOPCIConfigCommand)&2)!=0;
    if (!memoryWasEnabled) { pci->setMemoryEnable(true); memoryChanged=true; }
    if (!(pci->configRead16(kIOPCIConfigCommand)&2)) { releaseResources(); return false; }
    bar=pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!bar || bar->getLength()<0x28a4) { releaseResources(); return false; }
    workLock=IOLockAlloc();
    transport=new BigSurfBTController;
    if (!workLock || !transport || !transport->initialize(this,pci,bar)) { releaseResources(); return false; }
    work=thread_call_allocate(workerEntry,this);
    if (!work) { releaseResources(); return false; }
    setProperty("NativeAdapterBound",false);
    setProperty("NativeAdapterStatus","unbound: optional BigSurfBluetoothNative kext");
    setProperty("DesktopBluetoothReady",false);
    setProperty("PacketABIVersion",bigsurfbt::ABIVersion,32);
    char standbyOff[4]={};
    standbyAllowed=!PE_parse_boot_argn("-bsbt-standby-off",standbyOff,sizeof(standbyOff));
    setProperty("StandbyAllowed",standbyAllowed);
    publishStandbyProperties();
    static IOPMPowerState powerStates[2]={
        {1,0,0,0,0,0,0,0,0,0,0,0},
        {1,IOPMPowerOn,IOPMPowerOn,IOPMPowerOn,0,0,0,0,0,0,0,0}
    };
    PMinit(); registerPowerDriver(this,powerStates,2); provider->joinPMtree(this); makeUsable();
    registerService(); requestPower(true); return true;
}
void BigSurfBluetooth::publishStandbyProperties() {
    bool held=false;uint16_t pmcsr=0xffff;uint32_t rel=0,res=0,fail=0;
    if(workLock)IOLockLock(workLock);
    held=standbyPciHeld;pmcsr=standbyPmcsr;rel=standbyReleases;res=standbyRestores;fail=standbyFailures;
    if(workLock)IOLockUnlock(workLock);
    setProperty("StandbyHeld",held);
    setProperty("StandbyPMCSR",pmcsr,16);
    setProperty("StandbyReleases",rel,32);
    setProperty("StandbyRestores",res,32);
    setProperty("StandbyFailures",fail,32);
}
IOReturn BigSurfBluetooth::requestPower(bool on) {
    if (!workLock || !work) return kIOReturnNotReady;
    bool schedule=false;
    IOLockLock(workLock);
    if (stopping) { IOLockUnlock(workLock); return kIOReturnOffline; }
    userOn=on; desiredOn=systemOn && !standbyOn && userOn; pending=true;
    if(powerRequestEpoch!=UINT64_MAX)++powerRequestEpoch;
    // An explicit power request re-arms firmware start after exhausted retries.
    if (on) { startExhausted=false; ++startRearms; }
    if (!workerRunning && topResetGate.allowsLocalRecovery()) { workerRunning=true; schedule=true; }
    if (schedule) thread_call_enter(work);
    IOLockUnlock(workLock);
    return kIOReturnSuccess;
}
IOReturn BigSurfBluetooth::setPowerState(unsigned long ordinal,IOService *) {
    if (!workLock || !work || ordinal>1) return kIOPMAckImplied;
    // Read before the lock: the root domain set it before this power-down.
    uint32_t sleepType=0;
    if (ordinal==0) if (auto root=getPMRootDomain()) {
        auto number=OSDynamicCast(OSNumber,root->getProperty("IOPMSystemSleepType"));
        if (number) sleepType=number->unsigned32BitValue();
    }
    IOLockLock(workLock);
    if (stopping) { IOLockUnlock(workLock); return kIOPMAckImplied; }
    systemOn=ordinal!=0; desiredOn=systemOn && !standbyOn && userOn; pending=true; pmAck=true;
    if(powerRequestEpoch!=UINT64_MAX)++powerRequestEpoch;
    if (!systemOn) suspendTarget=be201bt::suspendTarget(sleepType);
    if (!workerRunning && topResetGate.allowsLocalRecovery()) { workerRunning=true; thread_call_enter(work); }
    IOLockUnlock(workLock);
    return 150000000; // asynchronous acknowledgement after bounded firmware init
}
// Called on BigSurfPower's standbyGate thread at each standby interval edge (StandbyPeer.hpp, #1052).
// Suspends 00:14.7 firmware to D3Hot (matching Linux btintel_pcie_suspend) and saves PCI state into D3hot
// on entry, then restores PCI D0 and resumes firmware on exit. Waits up to 3 s on workLock for the bounded
// power worker; if an in-flight firmware download or failed DX transition prevents D3hot entry within the
// deadline, reverts standbyOn under workLock so 00:14.7 never parks asynchronously after returning an error.
IOReturn BigSurfBluetooth::callPlatformFunction(const OSSymbol *functionName,bool waitForFunction,
                                                void *param1,void *param2,void *param3,void *param4) {
    if(!functionName || !functionName->isEqualTo(bsp::StandbyPeerFunction))
        return IOService::callPlatformFunction(functionName,waitForFunction,param1,param2,param3,param4);
    if(!standbyAllowed)return kIOReturnUnsupported;
    if(!workLock || !work)return kIOReturnNotReady;
    const bool active=param1!=nullptr;
    IOLockLock(workLock);
    if(stopping){IOLockUnlock(workLock);return kIOReturnOffline;}
    bool schedule=false;
    const bool needWork=standbyOn!=active || (active && systemOn && !standbyPciHeld) || (!active && standbyPciHeld);
    if(needWork) {
        standbyOn=active;
        desiredOn=systemOn && !standbyOn && userOn;
        if(active && systemOn){suspendTarget=be201bt::DxState::D3Hot;standbySuspendFailed=false;}
        pending=true;
        if(powerRequestEpoch!=UINT64_MAX)++powerRequestEpoch;
        if(!workerRunning && topResetGate.allowsLocalRecovery()){workerRunning=true;schedule=true;}
    }
    if(schedule)thread_call_enter(work);
    if(waitForFunction) {
        ++standbyWaiters;
        uint64_t deadline=0;
        clock_interval_to_deadline(3000,kMillisecondScale,&deadline);
        while(!stopping && (pending || workerRunning) && topResetGate.allowsLocalRecovery()) {
            if(IOLockSleepDeadline(workLock,&standbyOn,deadline,THREAD_UNINT)==THREAD_TIMED_OUT)break;
        }
        --standbyWaiters;
        if(!standbyWaiters && stopping)IOLockWakeup(workLock,&operations,false);
    }
    const bool settled=!stopping && !pending && !workerRunning && topResetGate.allowsLocalRecovery();
    const bool ok=active?(settled && !standbySuspendFailed && (standbyPciHeld || !systemOn)):
                         (settled && !standbyPciHeld);
    bool rollbackSchedule=false;
    if(active && !ok && standbyOn) {
        standbyOn=false;
        desiredOn=systemOn && userOn;
        pending=true;
        if(powerRequestEpoch!=UINT64_MAX)++powerRequestEpoch;
        if(!workerRunning && topResetGate.allowsLocalRecovery()){workerRunning=true;rollbackSchedule=true;}
    }
    IOLockUnlock(workLock);
    if(rollbackSchedule)thread_call_enter(work);
    return ok?kIOReturnSuccess:(!settled?kIOReturnTimeout:kIOReturnIOError);
}
IOReturn BigSurfBluetooth::message(UInt32 type,IOService *provider,void *argument) {
    if(type!=bigsurf::cnvi::MessageType)return IOService::message(type,provider,argument);
    auto *request=static_cast<bigsurf::cnvi::Message *>(argument);
    auto *wifiPci=request?reinterpret_cast<IOPCIDevice *>(request->wifiPci):nullptr;
    auto *retainedPci=provider?OSDynamicCast(IOPCIDevice,provider->getProperty("CNViPCIProvider")):nullptr;
    if(!provider || !provider->metaCast("MldTransport") || retainedPci!=wifiPci ||
       !bigsurf::cnvi::sameCnviPackage(wifiPci,pci))return kIOReturnNotPrivileged;
    if(!request || request->version!=bigsurf::cnvi::MessageVersion || !request->generation || !request->token)
        return kIOReturnBadArgument;
    const uintptr_t authority=reinterpret_cast<uintptr_t>(provider);
    if(request->operation==bigsurf::cnvi::Operation::Prepare) {
        if(!beginOperation())return kIOReturnOffline;
        IOLockLock(workLock);
        if(topResetAdmissionPending || topResetOperationHeld) {
            IOLockUnlock(workLock);endOperation();return kIOReturnBusy;
        }
        // Close admission and wake any in-flight 120 s firmware download before
        // waiting for the bounded worker and active transport operations to unwind.
        topResetAdmissionPending=true;
        IOLockUnlock(workLock);
        transport->abortStartForTopReset();
        bool ownerBusy=true;
        for(unsigned waited=0;waited<6000 && ownerBusy;++waited) {
            IOLockLock(workLock);
            ownerBusy=workerRunning || operations>1;
            IOLockUnlock(workLock);
            if(ownerBusy)IOSleep(1);
        }
        const auto status=transport->status();
        bool admitted=false;
        IOLockLock(workLock);
        const bool effectiveSystemOn=systemOn && !standbyOn;
        const bool restartAfterReset=be201bt::sharedResetRestartEligible(
            startExhausted,desiredOn,effectiveSystemOn,userOn,status.state);
        if(!stopping && !ownerBusy && !workerRunning && operations==1 && !pending && !resetPending &&
           effectiveSystemOn && !standbyPciHeld && !topResetOperationHeld &&
           topResetGate.begin(request->generation,request->token,restartAfterReset,authority)) {
            provider->retain();topResetAuthority=provider;topResetOperationHeld=true;admitted=true;
        }
        topResetAdmissionPending=false;
        IOLockUnlock(workLock);
        if(!admitted){endOperation();return kIOReturnBusy;}
        if(!transport->prepareTopReset()) {
            IOLockLock(workLock);
            topResetGate.finish(request->generation,request->token,authority);
            auto *held=topResetAuthority;topResetAuthority=nullptr;topResetOperationHeld=false;
            IOLockUnlock(workLock);
            if(held)held->release();endOperation();return kIOReturnIOError;
        }
        setProperty("TopResetGeneration",request->generation,64);
        setProperty("TopResetToken",request->token,64);
        setProperty("TopResetState","quiesced-by-wifi");
        return kIOReturnSuccess; // operation ownership stays held until Complete or Abort
    }
    if(request->operation!=bigsurf::cnvi::Operation::Complete &&
       request->operation!=bigsurf::cnvi::Operation::Abort)return kIOReturnBadArgument;
    bool restartWasRequired=false;uint64_t completionEpoch=0;
    IOLockLock(workLock);
    const bool matches=topResetOperationHeld && topResetAuthority==provider &&
        topResetGate.matches(request->generation,request->token,authority);
    if(matches){restartWasRequired=topResetGate.restartRequired();completionEpoch=powerRequestEpoch;}
    IOLockUnlock(workLock);
    if(!matches)return kIOReturnAborted;

    const bool isComplete=request->operation==bigsurf::cnvi::Operation::Complete;
    const bool productComplete=isComplete && request->productResetComplete;
    const bool released=productComplete?transport->completeTopReset():transport->abortTopReset();
    bool restartNeeded=false;
    IOLockLock(workLock);
    const bool awakeForRestart=systemOn && !standbyOn && !standbyPciHeld;
    // Both a completed CNVi reset and a pre-kick Abort must restore a peer that
    // Prepare stopped while power remained requested; otherwise an aborted Wi-Fi
    // attempt leaves Bluetooth halted in Recovering with desiredOn still true.
    restartNeeded=!stopping && (productComplete ?
        bigsurf::cnvi::bluetoothRestartRequired(released,productComplete,restartWasRequired,awakeForRestart,userOn) :
        (released && restartWasRequired && awakeForRestart && userOn));
    IOLockUnlock(workLock);
    const bool restarted=restartNeeded && startTransportBounded();

    bool schedule=false,acknowledge=false,bluetoothReady=false,powerChanged=false;
    IOService *held=nullptr;
    IOLockLock(workLock);
    const bool finalAwake=systemOn && !standbyOn && !standbyPciHeld;
    powerChanged=powerRequestEpoch!=completionEpoch;
    if(restarted && !powerChanged)desiredOn=finalAwake && userOn;
    const bool finalOn=finalAwake && userOn;
    bluetoothReady=productComplete && released && (!finalOn || (restartNeeded && restarted));
    request->bluetoothReady=bluetoothReady;
    const bool finished=topResetGate.finish(request->generation,request->token,authority);
    topResetOperationHeld=false;held=topResetAuthority;topResetAuthority=nullptr;
    if(!released || (finalOn && restartNeeded && !restarted))fault=kIOReturnIOError;
    else if(!pending)fault=kIOReturnSuccess;
    // Requests made while the gate was held remain pending. Ordinary power work
    // starts only after shared-reset ownership is released and the held
    // operation has unwound.
    if(pending && !workerRunning && topResetGate.allowsLocalRecovery()){workerRunning=true;schedule=true;}
    acknowledge=pmAck && !pending;if(acknowledge)pmAck=false;
    const bool awaitingPowerWork=pending && finalOn;
    IOLockUnlock(workLock);
    endOperation();
    if(held)held->release();
    if(schedule)thread_call_enter(work);
    if(acknowledge)acknowledgeSetPowerState();
    setProperty("TopResetBluetoothWasOnline",restartWasRequired);
    setProperty("TopResetPowerRequestChanged",powerChanged);
    setProperty("TopResetState",!released?"failed":restartNeeded&&restarted?
                (productComplete?"restarted-after-wifi":"restarted-after-abort"):
                awaitingPowerWork?"awaiting-ordinary-power-work":"completed-stopped");
    return finished && released?kIOReturnSuccess:kIOReturnIOError;
}
namespace {
struct BluetoothWorkLockOps {
    static void lock(IOLock *l){IOLockLock(l);}
    static void unlock(IOLock *l){IOLockUnlock(l);}
};
}
struct BluetoothStandbyOps {
    // Caller holds s.workLock for active, pciHeld, noteSuspendResult and notifyIdle.
    static bool active(const BigSurfBluetooth &s){return s.standbyOn;}
    static bool pciHeld(const BigSurfBluetooth &s){return s.standbyPciHeld;}
    static void noteSuspendResult(BigSurfBluetooth &s,bool ok){s.standbySuspendFailed=!ok;}
    static bool enterPciD3(BigSurfBluetooth &s) {
        const bool ok=s.pci && s.standbyPci.enter(*s.pci,[](unsigned ms){IOSleep(ms);});
        IOLockLock(s.workLock);
        s.standbyPciHeld=s.standbyPci.restoreDue;
        s.standbyPmcsr=s.standbyPci.pmcsr;
        if(ok)++s.standbyReleases;
        else ++s.standbyFailures;
        const uint16_t pmcsr=s.standbyPmcsr;
        const uint32_t rel=s.standbyReleases,fail=s.standbyFailures;
        IOLockUnlock(s.workLock);
        s.publishStandbyProperties();
        IOLog("BigSurfBluetooth: standby enter PCI D3hot: ok=%d pmcsr=0x%04x releases=%u failures=%u\n",
              ok,pmcsr,rel,fail);
        return ok;
    }
    static bool restorePciD0(BigSurfBluetooth &s) {
        const bool ok=s.pci && s.standbyPci.restore(*s.pci,false,[](unsigned ms){IOSleep(ms);});
        IOLockLock(s.workLock);
        s.standbyPciHeld=s.standbyPci.restoreDue;
        s.standbyPmcsr=s.standbyPci.pmcsr;
        if(ok)++s.standbyRestores;
        else ++s.standbyFailures;
        const uint16_t pmcsr=s.standbyPmcsr;
        const uint32_t res=s.standbyRestores,fail=s.standbyFailures;
        IOLockUnlock(s.workLock);
        s.publishStandbyProperties();
        IOLog("BigSurfBluetooth: standby restore PCI D0: ok=%d pmcsr=0x%04x restores=%u failures=%u\n",
              ok,pmcsr,res,fail);
        return ok;
    }
    static void notifyIdle(BigSurfBluetooth &s){IOLockWakeup(s.workLock,&s.standbyOn,false);}
};
void BigSurfBluetooth::workerEntry(thread_call_param_t parameter,thread_call_param_t) {
    static_cast<BigSurfBluetooth *>(parameter)->worker();
}
bool BigSurfBluetooth::startTransportBounded() {
    return be201bt::runBoundedFirmwareStart<BigSurfBluetooth,BluetoothWorkLockOps>(*this);
}
void BigSurfBluetooth::worker() {
    be201bt::runPowerWorker<BigSurfBluetooth,BluetoothWorkLockOps,BluetoothStandbyOps>(*this);
}
void BigSurfBluetooth::transportFailed(IOReturn error) {
    if (!workLock || !work) return;
    bool schedule=false;
    IOLockLock(workLock);
    // A Wi-Fi-owned TOP reset supersedes local FLR/PLDR/HCI recovery for the
    // dying pre-reset epoch: Prepare stops it, Complete product-resets and
    // restarts it, and Abort local-resets it. Leaving pending/fault set across
    // the gate would make the post-Complete worker tear down the restarted radio.
    if(!stopping && topResetGate.allowsLocalRecovery()) {
        fault=error;pending=true;desiredOn=false;
        if(powerRequestEpoch!=UINT64_MAX)++powerRequestEpoch;
        if(!workerRunning){workerRunning=true;schedule=true;}
    }
    if (schedule) thread_call_enter(work);
    IOLockUnlock(workLock);
}
void BigSurfBluetooth::transportInterrupt() { if (transport) transport->handle(); }
void BigSurfBluetooth::transportTick() { if (transport) transport->tick(); }
IOReturn BigSurfBluetooth::newUserClient(task_t task,void *security,UInt32 type,OSDictionary *properties,IOUserClient **out) {
    if (!out || type!=bigsurfbt::ABIVersion || !transport || isInactive()) return kIOReturnBadArgument;
    *out=nullptr;
    auto *client=new BigSurfBTUserClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task,security,type,properties) || !client->attach(this)) { client->release(); return kIOReturnNotPrivileged; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
    *out=client; return kIOReturnSuccess;
}
void BigSurfBluetooth::releaseResources() {
    bool hardwareAccessible=systemOn;
    if (workLock) {
        IOLockLock(workLock); stopping=true;
        IOLockWakeup(workLock,&standbyOn,false);
        while (operations || standbyWaiters) IOLockSleep(workLock,&operations,THREAD_UNINT);
        hardwareAccessible=systemOn;
        IOLockUnlock(workLock);
    }
    if (work) { thread_call_cancel_wait(work); thread_call_free(work); work=nullptr; }
    if (pci && standbyPci.restoreDue) {
        standbyPci.restore(*pci,false,[](unsigned ms){IOSleep(ms);});
        if (workLock) {
            IOLockLock(workLock);
            standbyPciHeld=standbyPci.restoreDue;
            standbyPmcsr=standbyPci.pmcsr;
            IOLockUnlock(workLock);
        }
        publishStandbyProperties();
    }
    if (standbyPci.restoreDue) hardwareAccessible=false;
    if (transport) { transport->destroy(hardwareAccessible); delete transport; transport=nullptr; }
    if (bar) { bar->release(); bar=nullptr; }
    if (pci && memoryChanged) { if(hardwareAccessible)pci->setMemoryEnable(memoryWasEnabled);memoryChanged=false; }
    if (pci && opened) { pci->close(this); opened=false; }
}
void BigSurfBluetooth::stop(IOService *provider) { PMstop(); releaseResources(); IOService::stop(provider); }
void BigSurfBluetooth::free() { releaseResources(); if (workLock) { IOLockFree(workLock); workLock=nullptr; } IOService::free(); }

bool BigSurfBluetooth::beginOperation() {
    if (!workLock) return false;
    IOLockLock(workLock);
    const bool allowed=!stopping && transport && !topResetAdmissionPending;
    if (allowed) ++operations;
    IOLockUnlock(workLock); return allowed;
}
void BigSurfBluetooth::endOperation() {
    IOLockLock(workLock); --operations;
    if (!operations && !standbyWaiters) IOLockWakeup(workLock,&operations,false);
    IOLockUnlock(workLock);
}
IOReturn BigSurfBluetooth::readStatus(bigsurfbt::Status &result) {
    if (!beginOperation()) return kIOReturnOffline;
    result=transport->status(); endOperation(); return kIOReturnSuccess;
}
IOReturn BigSurfBluetooth::bindConsumer(const bigsurfbt::Consumer &binding) {
    if (!beginOperation()) return kIOReturnOffline;
    const auto result=transport->bind(binding); endOperation(); return result;
}
void BigSurfBluetooth::unbindConsumer(OSObject *target) {
    if (!beginOperation()) return;
    transport->unbind(target); endOperation();
}
IOReturn BigSurfBluetooth::submitPacket(OSObject *target,const bigsurfbt::SubmitHeader &header,const uint8_t *data) {
    // Prepare closes submission before it can publish the new generation.
    // Classify that window under the same lock that pins the transport for TX.
    if (!workLock) return kIOReturnOffline;
    IOLockLock(workLock);
    if (stopping || !transport) { IOLockUnlock(workLock); return kIOReturnOffline; }
    if (topResetAdmissionPending || topResetGate.active()) {
        IOLockUnlock(workLock); return kIOReturnNotReady;
    }
    ++operations;
    IOLockUnlock(workLock);
    IOReturn result=kIOReturnBadArgument;
    if (header.type==bigsurfbt::PacketType::Command && header.length==3 && data &&
        data[0]==3 && data[1]==0x0c && data[2]==0) {
        result=transport->prepareHCIReset(target,header);
        if (result==kIOReturnSuccess) {
            IOLockLock(workLock);
            if (!stopping) {
                resetPending=true; pending=true; desiredOn=systemOn && !standbyOn && userOn;
                if (powerRequestEpoch!=UINT64_MAX) ++powerRequestEpoch;
                if (!workerRunning) { workerRunning=true; thread_call_enter(work); }
            }
            IOLockUnlock(workLock);
        }
    } else result=transport->submit(target,header,data);
    endOperation(); return result;
}

void BigSurfBluetooth::setNativeAdapterBound(bool bound) {
    if (beginOperation()) { transport->setNativeBound(bound); endOperation(); }
    setProperty("NativeAdapterBound",bound);
}
