// SPDX-License-Identifier: GPL-3.0-or-later
// Based on VoodooI2CHID, Copyright (c) 2017 Alexandre Daoud.
#include "VoodooI2CHIDDevice.hpp"
#include "../../../kexts/BigSurfPower/StandbyPeer.hpp"
#include <kern/clock.h>
OSDefineMetaClassAndStructors(BigSurfI2CHIDDevice,IOHIDDevice);
void BigSurfI2CHIDDevice::publish(const char *stage,IOReturn result) {
    setProperty("I2CHIDStage",stage);setProperty("I2CHIDLastResult",UInt32(result),32);
    setProperty("I2CHIDGeneration",generation,32);setProperty("I2CHIDInterruptCount",irqCount,32);
    setProperty("I2CHIDReportCount",packets,32);setProperty("I2CHIDErrorCount",errors,32);
    setProperty("I2CHIDResetCount",resets,32);setProperty("I2CHIDResetAckTimeouts",resetAckTimeouts,32);
    setProperty("BigSurfInputAvailable",ready);
}
void BigSurfI2CHIDDevice::closeInput() {
    ready=false;++generation;
    setProperty("BigSurfInputAvailable",false);
    // Consumers must enqueue invalidation, never synchronously call this provider.
    messageClients(kBigSurfHIDAvailability);
}
IOReturn BigSurfI2CHIDDevice::restart() {
    if(activeRestarts)return kIOReturnBusy;
    ++activeRestarts;
    IOReturn result=restartImpl();
    --activeRestarts;gate->commandWakeup(&activeRestarts);
    return result;
}
IOReturn BigSurfI2CHIDDevice::restartImpl() {
    if(stopping||!awake)return kIOReturnNotReady;
    closeInput();const UInt32 token=generation;
    UInt8 command[4];BigSurfHID::command(command,BigSurfHID::word(descriptor+16),8,0);
    IOReturn r=nub->writeI2C(command,4);
    if(r!=kIOReturnSuccess||token!=generation)return r==kIOReturnSuccess?kIOReturnAborted:r;
    // Standard power-on settling precedes reset. No firmware-specific delay quirk.
    IOSleep(60);
    if(stopping||!awake||token!=generation)return kIOReturnAborted;
    UInt8 current[30];
    r=BigSurfHID::fetchDescriptor(*nub,descriptorRegister,current);
    if(r!=kIOReturnSuccess||memcmp(current,descriptor,sizeof(descriptor))) {
        irq->disable();++errors;publish("descriptor-changed",r);return r==kIOReturnSuccess?kIOReturnUnsupported:r;
    }
    resetDone=false;resetPending=true;resetStatus=kIOReturnNotReady;
    irq->enable();
    BigSurfHID::command(command,BigSurfHID::word(descriptor+16),1);
    r=nub->writeI2C(command,4);
    if(r==kIOReturnSuccess&&token==generation) {
        // Linux i2c_hid_hwreset: wait up to 1 s for the reset ack, then warn
        // and continue; the descriptor re-reads below still verify the device.
        AbsoluteTime interval,deadline;
        nanoseconds_to_absolutetime(1000000000ULL,&interval);
        clock_absolutetime_interval_to_deadline(interval,&deadline);
        bool timedOut=false;
        while(!resetDone && awake && !stopping && token==generation) {
            IOReturn sleep=gate->commandSleep(&resetDone,deadline,THREAD_UNINT);
            if(sleep!=THREAD_AWAKENED){timedOut=true;break;}
        }
        if(token!=generation||!awake||stopping)r=kIOReturnAborted;
        else if(timedOut){++resetAckTimeouts;r=kIOReturnSuccess;}
        else r=resetStatus;
    } else if(token!=generation) r=kIOReturnAborted;
    resetPending=false;
    if(r!=kIOReturnSuccess){irq->disable();++errors;publish("reset-failed",r);return r;}
    if(reportDescriptor) {
        const UInt16 length=BigSurfHID::word(descriptor+4);
        auto bytes=static_cast<UInt8 *>(IOMalloc(length));
        if(!bytes){irq->disable();return kIOReturnNoMemory;}
        UInt8 address[2];BigSurfI2CHID::put16(address,BigSurfHID::word(descriptor+6));
        r=nub->writeReadI2C(address,2,bytes,length);
        bool same=r==kIOReturnSuccess&&!memcmp(bytes,reportDescriptor->getBytesNoCopy(),length);
        IOFree(bytes,length);
        if(!same||token!=generation||!awake||stopping){irq->disable();++errors;publish("report-descriptor-changed",r);return r==kIOReturnSuccess?kIOReturnUnsupported:r;}
    }
    ++resets;publish("reset-complete");return kIOReturnSuccess;
}
IOReturn BigSurfI2CHIDDevice::initialize(OSObject *owner,void *,void *,void *,void *) {
    return static_cast<BigSurfI2CHIDDevice *>(owner)->restart();
}
void BigSurfI2CHIDDevice::receive() {
    if(!awake||stopping)return;
    ++irqCount;UInt32 token=generation;
    IOReturn r=nub->readI2C(input,inputLength);
    if(token!=generation||!awake||stopping)return;
    if(r!=kIOReturnSuccess) {
        ++errors;
        if(resetPending){resetStatus=r;resetDone=true;gate->commandWakeup(&resetDone);}
        else {closeInput();irq->disable();publish("input-read-failed",r);timer->setTimeoutMS(1000);}
        return;
    }
    size_t size=0;auto packet=BigSurfI2CHID::input(input,inputLength,size,BigSurfHID::word(descriptor+20)==0x04f3);
    if(packet==BigSurfI2CHID::Packet::Empty)return;
    if(packet==BigSurfI2CHID::Packet::Reset) {
        if(resetPending){resetStatus=kIOReturnSuccess;resetDone=true;gate->commandWakeup(&resetDone);}
        else {closeInput();irq->disable();publish("unsolicited-reset");timer->setTimeoutMS(1);}
        return;
    }
    if(packet==BigSurfI2CHID::Packet::Invalid){
        ++errors;
        if(resetPending){resetStatus=kIOReturnBadArgument;resetDone=true;gate->commandWakeup(&resetDone);}
        else {closeInput();irq->disable();timer->setTimeoutMS(1000);}
        publish("invalid-packet",kIOReturnBadArgument);return;
    }
    if(!ready||resetPending||getProperty("BigSurfAdapterReady")!=kOSBooleanTrue)return;
    auto report=IOBufferMemoryDescriptor::withBytes(input+2,size,kIODirectionNone);
    r=report?handleReport(report,kIOHIDReportTypeInput):kIOReturnNoMemory;
    if(report)report->release();
    if(r==kIOReturnSuccess)++packets;else ++errors;
    if(packets<=1 || r!=kIOReturnSuccess || (packets%128)==0)publish("ready",r);
}
void BigSurfI2CHIDDevice::interrupted(OSObject *owner,IOInterruptEventSource *,int) {
    static_cast<BigSurfI2CHIDDevice *>(owner)->receive();
}
void BigSurfI2CHIDDevice::retry(OSObject *owner,IOTimerEventSource *) {
    auto self=static_cast<BigSurfI2CHIDDevice *>(owner);
    if(self->awake&&!self->stopping&&self->restartCall)thread_call_enter(self->restartCall);
}
void BigSurfI2CHIDDevice::restartThread(thread_call_param_t owner,thread_call_param_t) {
    auto self=static_cast<BigSurfI2CHIDDevice *>(owner);
    if(self->gate)self->gate->runAction(retryGated);
}
IOReturn BigSurfI2CHIDDevice::retryGated(OSObject *owner,void *,void *,void *,void *) {
    auto self=static_cast<BigSurfI2CHIDDevice *>(owner);
    if(!self->awake||self->stopping||self->standbyHeld||self->ready)return kIOReturnNotReady;
    if(self->restart()==kIOReturnSuccess) {
        self->ready=self->hidStarted;self->publish("ready");self->messageClients(kBigSurfHIDAvailability);
    } else if(self->awake&&!self->stopping)self->timer->setTimeoutMS(1000);
    return kIOReturnSuccess;
}
// Linux i2c_hid_suspend / i2c_hid_shutdown: SET_POWER SLEEP. Best effort.
void BigSurfI2CHIDDevice::sleepCommand() {
    if(!nub||!awake)return;
    UInt8 command[4];BigSurfHID::command(command,BigSurfHID::word(descriptor+16),8,1);
    nub->writeI2C(command,4);
}
bool BigSurfI2CHIDDevice::handleStart(IOService *provider) {
    if(!super::handleStart(provider))return false;
    nub=OSDynamicCast(VoodooI2CDeviceNub,provider);
    if(!nub)return false;
    nub->retain();
    auto name=OSDynamicCast(OSString,nub->getProperty("IOName"));
    // Production matching is intentionally restricted to the identified Elan unit.
    // Start diagnostics go on the nub: this object is freed when start fails.
    auto fail=[&](const char *stage){nub->setProperty("BigSurfI2CHIDStartFailure",stage);cleanup();return false;};
    nub->removeProperty("BigSurfI2CHIDStartFailure");
    nub->removeProperty("BigSurfI2CHIDResourceStatus");
    if(!name||!name->isEqualTo("MSHW0584"))return fail("name");
    if(!nub->open(this))return fail("open");
    opened=true;
    auto mode=OSDynamicCast(OSString,nub->getProperty("Interrupt Mode"));
    if(!mode||(!mode->isEqualTo("APIC")&&!mode->isEqualTo("GPIO"))||
       (mode->isEqualTo("GPIO")&&nub->getProperty("BigSurfGPIOReady")!=kOSBooleanTrue))return fail("interrupt-mode");
    setProperty("InterruptRoute",mode);
    OSObject *object=nullptr;UInt16 reg=0;
    IOReturn r=nub->evaluateDSM(I2C_DSM_HIDG,HIDG_DESC_INDEX,&object);
    auto number=OSDynamicCast(OSNumber,object);
    bool valid=r==kIOReturnSuccess&&number&&number->unsigned64BitValue()<=0xffff;
    if(valid)reg=number->unsigned16BitValue();if(object)object->release();
    IOReturn fetched=valid?BigSurfHID::fetchDescriptor(*nub,reg,descriptor):kIOReturnUnsupported;
    // Evidence before validation, so a rejected descriptor can be diagnosed.
    nub->setProperty("HIDDescriptorDSMValid",valid);nub->setProperty("HIDDescriptorRegister",UInt32(reg),16);
    nub->setProperty("HIDDescriptorFetchStatus",UInt32(fetched),32);
    if(fetched==kIOReturnSuccess)nub->setProperty("HIDDescriptorRaw",descriptor,sizeof(descriptor));
    const bool shape=fetched==kIOReturnSuccess&&BigSurfHID::valid(descriptor,sizeof(descriptor));
    const bool identity=shape&&(BigSurfHID::knownIdentity(descriptor,false)||BigSurfHID::knownIdentity(descriptor,true));
    nub->setProperty("HIDDescriptorValid",shape);nub->setProperty("HIDDescriptorKnownIdentity",identity);
    if(!identity)return fail(!valid?"dsm":fetched!=kIOReturnSuccess?"descriptor-fetch":!shape?"descriptor-shape":"identity");
    descriptorRegister=reg;
    setProperty("HIDDescriptor",descriptor,sizeof(descriptor));
    inputLength=BigSurfHID::word(descriptor+10);input=static_cast<UInt8 *>(IOMalloc(inputLength));
    if(!input)return fail("input-buffer-allocate");
    loop=IOWorkLoop::workLoop();if(!loop)return fail("workloop-create");
    gate=IOCommandGate::commandGate(this);if(!gate)return fail("command-gate-create");
    timer=IOTimerEventSource::timerEventSource(this,retry);
    if(!timer)return fail("retry-timer-create");
    restartCall=thread_call_allocate(restartThread,this);
    if(!restartCall)return fail("restart-call-allocate");
    // Preserve the exact addEventSource result on the persistent nub. Construct
    // the hardware IRQ last: its factory registers the interrupt with the nub.
    auto addSource=[&](IOEventSource *source,const char *stage) {
        IOReturn result=loop->addEventSource(source);
        nub->setProperty("BigSurfI2CHIDResourceStatus",UInt32(result),32);
        if(result!=kIOReturnSuccess)return fail(stage);
        return true;
    };
    if(!addSource(gate,"command-gate-add"))return false;
    if(!addSource(timer,"retry-timer-add"))return false;
    irq=IOInterruptEventSource::interruptEventSource(this,interrupted,nub,0);
    if(!irq)return fail("interrupt-source-create");
    if(!addSource(irq,"interrupt-source-add"))return false;
    {IOReturn init=gate->runAction(initialize);nub->setProperty("BigSurfI2CHIDInitializeStatus",UInt32(init),32);
     if(init!=kIOReturnSuccess){if(auto st=OSDynamicCast(OSString,getProperty("I2CHIDStage")))nub->setProperty("BigSurfI2CHIDLastStage",st);return fail("initialize");}}
    UInt16 length=BigSurfHID::word(descriptor+4);UInt8 address[2];BigSurfI2CHID::put16(address,BigSurfHID::word(descriptor+6));
    reportDescriptor=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,0,length);
    if(!reportDescriptor||nub->writeReadI2C(address,2,static_cast<UInt8 *>(reportDescriptor->getBytesNoCopy()),length)!=kIOReturnSuccess)return fail("report-descriptor");
    setProperty("CapturedReportDescriptor",reportDescriptor->getBytesNoCopy(),length);
    // An unparsable descriptor leaves the table empty: every GET_REPORT then uses the caller's size.
    BigSurfI2CHID::reportLengths(static_cast<const UInt8 *>(reportDescriptor->getBytesNoCopy()),length,reportLengths);
    setProperty("BigSurfTouchTransport",true);
    setProperty("BigSurfAdapterReady",false);
    setProperty("HIDDefaultBehavior",false);
    return true;
}
bool BigSurfI2CHIDDevice::start(IOService *provider) {
    peerLock = IOLockAlloc();
    if (!peerLock || !super::start(provider)) { cleanup(); return false; }
    gate->runAction([](OSObject *owner,void *,void *,void *,void *) -> IOReturn {
        auto self=static_cast<BigSurfI2CHIDDevice *>(owner);self->hidStarted=true;
        self->ready=self->awake&&!self->resetPending&&!self->stopping;
        self->publish("ready");self->messageClients(kBigSurfHIDAvailability);return kIOReturnSuccess;
    });
    PMinit();pmStarted=true;nub->joinPMtree(this);
    static IOPMPowerState states[2]={{1,0,0,0,0,0,0,0,0,0,0,0},
        {1,kIOPMPowerOn,kIOPMPowerOn,kIOPMPowerOn,0,0,0,0,0,0,0,0}};
    registerPowerDriver(this,states,2);
    IOLockLock(peerLock);
    peerAvailable = true;
    IOLockUnlock(peerLock);
    return true;
}
IOReturn BigSurfI2CHIDDevice::newReportDescriptor(IOMemoryDescriptor **out) const {
    if(!out)return kIOReturnBadArgument;
    if(!reportDescriptor)return kIOReturnNotReady;
    reportDescriptor->retain();*out=reportDescriptor;return kIOReturnSuccess;
}
struct ReportRequest {IOMemoryDescriptor *report;IOHIDReportType type;UInt8 id;bool write;};
IOReturn BigSurfI2CHIDDevice::exchange(OSObject *owner,void *argument,void *,void *,void *) {
    auto self=static_cast<BigSurfI2CHIDDevice *>(owner);auto q=static_cast<ReportRequest *>(argument);
    if(!self->awake||self->stopping||self->resetPending||
       (self->hidStarted&&(!self->ready||self->getProperty("BigSurfAdapterReady")!=kOSBooleanTrue)))return kIOReturnNotReady;
    size_t size=q->report?q->report->getLength():0;
    if(!size||size>BigSurfI2CHID::maxReport)return kIOReturnBadArgument;
    UInt32 token=self->generation;UInt16 command=BigSurfHID::word(self->descriptor+16),data=BigSurfHID::word(self->descriptor+18);
    auto bytes=static_cast<UInt8 *>(IOMalloc(size+16));if(!bytes)return kIOReturnNoMemory;
    IOReturn r=kIOReturnBadArgument;
    if(q->write) {
        UInt8 *payload=static_cast<UInt8 *>(IOMalloc(size));
        if(!payload){IOFree(bytes,size+16);return kIOReturnNoMemory;}
        if(q->report->readBytes(0,payload,size)==size) {
            size_t length=BigSurfI2CHID::setCommand(bytes,size+16,command,data,q->id,
                q->type==kIOHIDReportTypeFeature?3:2,payload,size);
            if(length)r=self->nub->writeI2C(bytes,UInt16(length));
        }
        IOFree(payload,size);
    } else {
        // Read only the requested report, as Linux hid-core does (hid_report_len).
        const size_t want=BigSurfI2CHID::requestLength(self->reportLengths,unsigned(q->type),q->id,size);
        UInt8 cmd[7];size_t length=BigSurfI2CHID::getCommand(cmd,command,data,q->id,q->type==kIOHIDReportTypeFeature?3:1);
        r=want?self->nub->writeReadI2C(cmd,UInt16(length),bytes,UInt16(want+2)):kIOReturnBadArgument;
        if(r==kIOReturnSuccess) {
            // Empty response: Linux returns 0 bytes; IOHIDDevice would parse a
            // zero-length report and hand back the element's stale value.
            size_t payload=BigSurfI2CHID::response(bytes,want+2,want);
            if(!payload)r=kIOReturnUnderrun;
            else if(q->id&&bytes[2]!=q->id)r=kIOReturnBadArgument;
            else if(token==self->generation&&self->awake&&!self->stopping) {
                // The bytes after the device's length are not report data.
                memset(bytes+2+payload,0,size-payload);
                if(q->report->writeBytes(0,bytes+2,size)!=size)r=kIOReturnNoSpace;
                // Report the device's length as IOHIDLibUserClient::getReport reads it back.
                else if(auto buffer=OSDynamicCast(IOBufferMemoryDescriptor,q->report))buffer->setLength(payload);
            }
        }
    }
    IOFree(bytes,size+16);
    return token==self->generation&&self->awake&&!self->stopping?r:kIOReturnAborted;
}
IOReturn BigSurfI2CHIDDevice::getReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits options) {
    if(type!=kIOHIDReportTypeFeature&&type!=kIOHIDReportTypeInput)return kIOReturnBadArgument;
    ReportRequest q{report,type,UInt8(options&255),false};return gate?gate->runAction(exchange,&q):kIOReturnNotReady;
}
IOReturn BigSurfI2CHIDDevice::setReport(IOMemoryDescriptor *report,IOHIDReportType type,IOOptionBits options) {
    if(type!=kIOHIDReportTypeFeature&&type!=kIOHIDReportTypeOutput)return kIOReturnBadArgument;
    ReportRequest q{report,type,UInt8(options&255),true};return gate?gate->runAction(exchange,&q):kIOReturnNotReady;
}
IOReturn BigSurfI2CHIDDevice::power(OSObject *owner,void *arg,void *,void *,void *) {
    auto self=static_cast<BigSurfI2CHIDDevice *>(owner);bool on=arg!=nullptr;
    if(self->stopping)return kIOReturnNotReady;
    if(!on && self->awake){self->sleepCommand();self->awake=false;self->closeInput();self->irq->disable();self->timer->cancelTimeout();self->gate->commandWakeup(&self->resetDone);self->publish("suspended");}
    else if(on && !self->awake){self->awake=true;self->timer->setTimeoutMS(1);}
    return kIOReturnSuccess;
}
IOReturn BigSurfI2CHIDDevice::setPowerState(unsigned long whichState,IOService *device) {
    if (device == this && gate) gate->runAction([](OSObject *owner, void *on, void *, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfI2CHIDDevice *>(owner);
        self->pmOn = on != nullptr;
        return self->standbyHeld ? kIOReturnSuccess : power(owner, on, nullptr, nullptr, nullptr);
    }, reinterpret_cast<void *>(uintptr_t(whichState != 0)));
    return kIOPMAckImplied;
}
// BigSurfPower calls from a sleeping thread. stop closes admission before
// releasing the workloop. The gate serializes native power changes with SET_POWER.
IOReturn BigSurfI2CHIDDevice::callPlatformFunction(const OSSymbol *name, bool wait,
        void *edge, void *b, void *c, void *d) {
    if (!name || !name->isEqualTo(bsp::StandbyPeerFunction))
        return super::callPlatformFunction(name, wait, edge, b, c, d);
    if (!peerLock) return kIOReturnNotReady;
    IOLockLock(peerLock);
    IOReturn result = peerAvailable ? gate->runAction(standbyPower, edge) : (edge ? kIOReturnNotReady : kIOReturnSuccess);
    IOLockUnlock(peerLock);
    return result == kIOReturnUnsupported ? kIOReturnDeviceError : result;
}

IOReturn BigSurfI2CHIDDevice::standbyPower(OSObject *owner, void *edge, void *, void *, void *) {
    auto self = static_cast<BigSurfI2CHIDDevice *>(owner);
    if (self->stopping) return kIOReturnNotReady;
    if (edge) {
        self->standbyHeld = true;
        power(owner, nullptr, nullptr, nullptr, nullptr);
        while (self->activeRestarts)
            self->gate->commandSleep(&self->activeRestarts, THREAD_UNINT);
    } else if (self->standbyHeld) {
        if (self->pmOn) {
            // i2c_hid_core_resume enables IRQ and sends SET_POWER ON. Elan
            // lacks RESET_ON_RESUME. i2c_hid_set_power retries one wake NACK.
            UInt8 command[4];
            BigSurfHID::command(command, BigSurfHID::word(self->descriptor + 16), 8, 0);
            self->irq->enable();
            IOReturn result = self->nub->writeI2C(command, sizeof(command));
            if (result != kIOReturnSuccess) {
                IODelay(450);
                result = self->nub->writeI2C(command, sizeof(command));
            }
            if (result != kIOReturnSuccess) {
                self->irq->disable();
                return result;
            }
            IOSleep(60);
            self->awake = true;
            self->ready = self->hidStarted;
            self->publish("ready");
            self->messageClients(kBigSurfHIDAvailability);
        }
        self->standbyHeld = false;
    }
    return kIOReturnSuccess;
}
IOReturn BigSurfI2CHIDDevice::shutdown(OSObject *owner,void *,void *,void *,void *) {
    auto self=static_cast<BigSurfI2CHIDDevice *>(owner);
    if(!self->stopping)self->sleepCommand();
    self->stopping=true;self->awake=false;self->closeInput();
    if(self->irq)self->irq->disable();if(self->timer)self->timer->cancelTimeout();
    self->gate->commandWakeup(&self->resetDone);return kIOReturnSuccess;
}
void BigSurfI2CHIDDevice::cleanup() {
    if(gate&&gate->getWorkLoop()) {
        gate->runAction(shutdown);
        gate->runAction([](OSObject *owner,void *,void *,void *,void *) -> IOReturn {
            auto self=static_cast<BigSurfI2CHIDDevice *>(owner);
            while(self->activeRestarts)self->gate->commandSleep(&self->activeRestarts,THREAD_UNINT);
            return kIOReturnSuccess;
        });
    }
    // stopping is set, so a running or queued restart returns at once.
    if(restartCall){thread_call_cancel_wait(restartCall);thread_call_free(restartCall);restartCall=nullptr;}
    if(irq) {
        irq->disable();
        if(irq->getWorkLoop())loop->removeEventSource(irq);
        else if(nub) {
            // The GPIO provider retains the registered callback target. If
            // addEventSource failed, release alone cannot reach the event
            // source's free/unregister path. Break that registration first;
            // GPIO nub unregistration is idempotent when free calls it again.
            auto mode=OSDynamicCast(OSString,nub->getProperty("Interrupt Mode"));
            if(mode&&mode->isEqualTo("GPIO"))nub->unregisterInterrupt(0);
        }
        irq->release();irq=nullptr;
    }
    if(timer){timer->cancelTimeout();if(timer->getWorkLoop())loop->removeEventSource(timer);timer->release();timer=nullptr;}
    if(gate){if(gate->getWorkLoop())loop->removeEventSource(gate);gate->release();gate=nullptr;}
    if(loop){loop->release();loop=nullptr;}
    if(reportDescriptor){reportDescriptor->release();reportDescriptor=nullptr;}
    if(input){IOFree(input,inputLength);input=nullptr;}
    if(nub){if(opened)nub->close(this);nub->release();nub=nullptr;}opened=false;
}
void BigSurfI2CHIDDevice::stop(IOService *provider) {
    IOLockLock(peerLock);
    peerAvailable = false;
    IOLockUnlock(peerLock);
    if(pmStarted){PMstop();pmStarted=false;}
    if(gate)gate->runAction(shutdown);
    super::stop(provider);cleanup();
}
void BigSurfI2CHIDDevice::free(){
    cleanup();
    if (peerLock) IOLockFree(peerLock);
    super::free();
}
OSNumber *BigSurfI2CHIDDevice::newVendorIDNumber() const{return OSNumber::withNumber(BigSurfHID::word(descriptor+20),16);}
OSNumber *BigSurfI2CHIDDevice::newProductIDNumber() const{return OSNumber::withNumber(BigSurfHID::word(descriptor+22),16);}
OSNumber *BigSurfI2CHIDDevice::newVersionNumber() const{return OSNumber::withNumber(BigSurfHID::word(descriptor+24),16);}
OSString *BigSurfI2CHIDDevice::newTransportString() const{return OSString::withCString("I2C");}
OSString *BigSurfI2CHIDDevice::newProductString() const{return OSString::withCString("BigSurf Elan Touch and Pen");}
