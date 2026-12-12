// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLocks.h>
#include <kern/thread_call.h>
#include "Controller.hpp"
#include "../CNViTopReset.hpp"
#include "../BigSurfPower/StandbyPeer.hpp"
struct BluetoothStandbyOps;
class BigSurfBluetooth : public IOService {
    OSDeclareDefaultStructors(BigSurfBluetooth)
    template<class Owner,class LockOps> friend bool be201bt::runBoundedFirmwareStart(Owner &);
    template<class Owner,class LockOps,class StandbyOps> friend void be201bt::runPowerWorker(Owner &);
    friend struct BluetoothStandbyOps;
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn setPowerState(unsigned long,IOService *) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *,bool,void *,void *,void *,void *) override;
    // Synchronous IOService message from the Wi-Fi client-workloop command gate.
    // It may sleep for up to 6000 ms during admission and may stop or restart
    // controller hardware before returning. A shared-reset message cannot arrive
    // before registerService() near the end of start(), but may arrive after that
    // publication and before start() returns; all message state is initialized
    // first. Prepare is rejected after stop begins, while releaseResources() still
    // accepts matching Complete or Abort from the exact retained Wi-Fi provider
    // as it waits on Prepare's held operation.
    IOReturn message(UInt32,IOService *,void *argument=0) override;
    IOReturn newUserClient(task_t,void *,UInt32,OSDictionary *,IOUserClient **) override;
    void transportInterrupt();
    void transportTick();
    void transportFailed(IOReturn);
    IOReturn requestPower(bool);
    void setNativeAdapterBound(bool);
    IOReturn readStatus(bigsurfbt::Status &);
    IOReturn bindConsumer(const bigsurfbt::Consumer &);
    void unbindConsumer(OSObject *);
    IOReturn submitPacket(OSObject *,const bigsurfbt::SubmitHeader &,const uint8_t *);
private:
    IOPCIDevice *pci=nullptr;
    IOMemoryMap *bar=nullptr;
    BigSurfBTController *transport=nullptr;
    IOLock *workLock=nullptr;
    thread_call_t work=nullptr;
    bool opened=false,memoryChanged=false,memoryWasEnabled=false;
    bool stopping=false,workerRunning=false,pending=false,desiredOn=false,pmAck=false,resetPending=false;
    bool systemOn=true,userOn=true,standbyOn=false,standbyAllowed=true,startExhausted=false;
    bool standbyPciHeld=false,standbySuspendFailed=false;
    uint16_t standbyPmcsr=0xffff;
    uint64_t powerRequestEpoch=0;
    bsp::StandbyPciState standbyPci {};
    uint32_t standbyReleases=0,standbyRestores=0,standbyFailures=0;
    bigsurf::cnvi::SharedResetGate topResetGate;
    IOService *topResetAuthority=nullptr;
    bool topResetAdmissionPending=false,topResetOperationHeld=false;
    IOReturn fault=kIOReturnSuccess;
    be201bt::DxState suspendTarget=be201bt::DxState::D3Hot;
    unsigned operations=0,standbyWaiters=0,startRearms=0;
    void publishStandbyProperties();
    bool beginOperation();
    void endOperation();
    bool startTransportBounded();
    static void workerEntry(thread_call_param_t,thread_call_param_t);
    void worker();
    void releaseResources();
};
