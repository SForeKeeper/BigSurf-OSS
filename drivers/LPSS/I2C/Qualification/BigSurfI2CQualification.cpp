// SPDX-License-Identifier: BSD-3-Clause
#include "../VoodooI2C/VoodooI2CDevice/VoodooI2CDeviceNub.hpp"
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOUserClient.h>
#include "HIDProtocol.hpp"

// An explicitly enabled, exclusive diagnostic consumer. It never publishes HID.
class BigSurfI2CQualification : public IOService {
    typedef IOService super;
    OSDeclareDefaultStructors(BigSurfI2CQualification)
    VoodooI2CDeviceNub* nub=nullptr;
    IOInterruptEventSource* irq=nullptr;
    IOTimerEventSource* timer=nullptr;
    IOWorkLoop* loop=nullptr;
    IOCommandGate* gate=nullptr;
    uint8_t descriptor[30] {};
    unsigned stage=0, interrupts=0, reads=0, completions=0;
    bool opened=false;
    bool cycling=false, automaticCycleRequested=false, pmStarted=false, awake=true;
    unsigned cycles=0, sleeps=0, resumes=0, generation=0, descriptorReads=0;
    bool newer=false;
    bool gpioRoute=false;
    void status(const char* s, IOReturn r=kIOReturnSuccess) {
        setProperty("QualificationStage",s);
        setProperty("LastIOReturn",uint64_t(uint32_t(r)),32);
    }
    bool send(uint8_t opcode, uint8_t argument=0) {
        uint8_t b[4]; BigSurfHID::command(b,BigSurfHID::word(descriptor+16),opcode,argument);
        IOReturn r=nub->writeI2C(b,4);setProperty("LastCommandIOReturn",uint64_t(uint32_t(r)),32);
        return r==kIOReturnSuccess;
    }
    static void timeout(OSObject* owner,IOTimerEventSource*) {
        auto self=static_cast<BigSurfI2CQualification*>(owner);
        self->advance();
    }
    bool beginCycle() {
        if(!awake||stage!=3||cycling)return false;
        cycling=true;unsigned token=generation;bool sent=send(8,1);
        if(token!=generation)return false;
        if(!sent){cycling=false;status("sleep-command-failed",kIOReturnIOError);return false;}
        stage=5;status("local-sleep-settle");timer->setTimeoutMS(100);return true;
    }
    void advance() {
        if(!awake)return;
        unsigned token=generation;
        if(stage==0) {
            OSObject* result=nullptr;
            IOReturn r=nub->evaluateDSM(I2C_DSM_HIDG,HIDG_DESC_INDEX,&result);
            auto n=OSDynamicCast(OSNumber,result);
            if(r!=kIOReturnSuccess||!n||n->unsigned64BitValue()>0xffff) {
                if(result)result->release();status("descriptor-dsm-failed",r);return;
            }
            uint16_t reg=n->unsigned16BitValue();result->release();
            setProperty("DescriptorRegister",reg,16);
            r=BigSurfHID::fetchDescriptor(*nub,reg,descriptor);
            if(token!=generation)return;
            setProperty("DescriptorTransactionCount",++descriptorReads,32);
            if(r!=kIOReturnSuccess){status("descriptor-transfer-failed",r);return;}
            setProperty("HIDDescriptor",descriptor,sizeof(descriptor));
            if(!BigSurfHID::valid(descriptor,sizeof(descriptor))){status("descriptor-invalid",kIOReturnBadArgument);return;}
            setProperty("VendorID",BigSurfHID::word(descriptor+20),16);
            setProperty("ProductID",BigSurfHID::word(descriptor+22),16);
            if(!BigSurfHID::knownIdentity(descriptor,newer)){status("descriptor-identity-mismatch",kIOReturnUnsupported);return;}
            bool sent=send(8);if(token!=generation)return;
            if(!sent){status("power-on-failed",kIOReturnIOError);return;}
            stage=1;status("power-on-settle");timer->setTimeoutMS(60);return;
        }
        if(stage==5) {
            bool sent=send(8);if(token!=generation)return;
            if(!sent){stage=4;status("cycle-power-on-failed",kIOReturnIOError);return;}
            stage=1;status("cycle-power-on-settle");timer->setTimeoutMS(60);return;
        }
        if(stage==1) {
            stage=2; irq->enable();
            bool sent=send(1);if(token!=generation)return;
            if(!sent){irq->disable();stage=4;status("reset-write-failed",kIOReturnIOError);return;}
            status("await-reset-irq");timer->setTimeoutMS(1000);return;
        }
        if(stage==2){irq->disable();stage=4;status("reset-irq-timeout",kIOReturnTimeout);}
    }
    static void interrupt(OSObject* owner,IOInterruptEventSource*,int count) {
        auto self=static_cast<BigSurfI2CQualification*>(owner);
        self->interrupts+=unsigned(count);self->setProperty("DeviceInterruptCount",self->interrupts,32);
        self->setProperty(self->gpioRoute ? "GPIOInterruptCount" : "APICInterruptCount",self->interrupts,32);
        if(self->stage!=2)return;
        // Read only the two-byte length; RESET completion is the standard zero length packet.
        unsigned token=self->generation;uint8_t length[2];IOReturn r=self->nub->readI2C(length,2);
        if(token!=self->generation)return;
        self->setProperty("IRQReadCount",++self->reads,32);
        if(r!=kIOReturnSuccess){self->irq->disable();self->stage=4;self->timer->cancelTimeout();self->status("irq-read-failed",r);return;}
        self->setProperty("IRQPacketLength",BigSurfHID::word(length),16);
        if(BigSurfHID::word(length)==0){
            self->irq->disable();self->timer->cancelTimeout();self->stage=3;
            self->setProperty("ResetCompletionCount",++self->completions,32);self->status(self->cycling ? "cycle-reset-complete" : "reset-complete");
            if(self->cycling) {
                self->cycling=false;self->setProperty("LocalPowerCycleCount",++self->cycles,32);
            } else if(!self->automaticCycleRequested&&self->getProperty("EnableLocalPowerCycle")==kOSBooleanTrue) {
                self->automaticCycleRequested=true;self->beginCycle();
            }
        } else {
            // Do not repeatedly service an undrained unknown input packet.
            self->irq->disable();self->timer->cancelTimeout();self->stage=4;self->status("unexpected-input-packet",kIOReturnError);
        }
    }
public:
    // Reusable opt-in local HID command cycle; serialize with timer/IRQ callbacks.
    IOReturn setProperties(OSObject *properties) override {
        if(IOUserClient::clientHasPrivilege(current_task(),kIOClientPrivilegeAdministrator)!=kIOReturnSuccess)return kIOReturnNotPrivileged;
        auto dict=OSDynamicCast(OSDictionary,properties);
        if(!dict||dict->getObject("RunLocalPowerCycle")!=kOSBooleanTrue)return kIOReturnBadArgument;
        if(!gate)return kIOReturnNotReady;
        return gate->runAction([](OSObject *owner,void *,void *,void *,void *) -> IOReturn {
            return static_cast<BigSurfI2CQualification *>(owner)->beginCycle() ? kIOReturnSuccess : kIOReturnNotReady;
        });
    }
    IOReturn setPowerState(unsigned long state,IOService *device) override {
        if(device!=this||!gate)return kIOPMAckImplied;
        gate->runAction([](OSObject *owner,void *argument,void *,void *,void *) -> IOReturn {
            return static_cast<BigSurfI2CQualification *>(owner)->powerTransition(argument!=nullptr);
        },state ? this : nullptr);
        return kIOPMAckImplied;
    }
    IOReturn powerTransition(bool state) {
        if(!state&&awake) {
            awake=false;++generation;++sleeps;timer->cancelTimeout();irq->disable();
            // Diagnostic PM quiesces observations only; explicit local-cycle commands
            // run while awake. Never start a nested bus transaction from PM.
            stage=0;cycling=false;status("system-suspended");
        } else if(state&&!awake) {
            awake=true;++generation;++resumes;stage=0;status("system-resume-scheduled");timer->setTimeoutMS(100);
        }
        setProperty("SystemSleepCount",sleeps,32);setProperty("SystemResumeCount",resumes,32);
        return kIOReturnSuccess;
    }
    IOService* probe(IOService* provider,SInt32* score) override {
        if(getProperty("EnableQualification")!=kOSBooleanTrue)return nullptr;
        auto device=OSDynamicCast(VoodooI2CDeviceNub,provider);
        auto identity=OSDynamicCast(OSString,provider->getProperty("IOName"));
        if(!device||!identity||(!identity->isEqualTo("MSHW0584")&&!identity->isEqualTo("MSHW0585")))return nullptr;
        auto mode=OSDynamicCast(OSString,provider->getProperty("Interrupt Mode"));
        if(!mode)return nullptr;
        gpioRoute=mode->isEqualTo("GPIO");
        if(gpioRoute) {if(provider->getProperty("BigSurfGPIOReady")!=kOSBooleanTrue)return nullptr;}
        else if(!mode->isEqualTo("APIC"))return nullptr;
        newer=identity->isEqualTo("MSHW0585");
        return super::probe(provider,score);
    }
    bool start(IOService* provider) override {
        if(!super::start(provider))return false;
        provider->setProperty("BigSurfQualificationAttachStage","exclusive-open");
        nub=OSDynamicCast(VoodooI2CDeviceNub,provider);
        if(!nub||!nub->open(this)){stop(provider);return false;}opened=true;
        provider->setProperty("BigSurfQualificationAttachStage","register-event-sources");
        loop=nub->getWorkLoop();if(loop)loop->retain();
        irq=IOInterruptEventSource::interruptEventSource(this,interrupt,nub,0);
        timer=IOTimerEventSource::timerEventSource(this,timeout);
        gate=IOCommandGate::commandGate(this);
        if(!loop||!irq||!timer||!gate||loop->addEventSource(gate)!=kIOReturnSuccess||loop->addEventSource(irq)!=kIOReturnSuccess||loop->addEventSource(timer)!=kIOReturnSuccess){stop(provider);return false;}
        provider->setProperty("BigSurfQualificationAttachStage","active");
        status("scheduled");setProperty("DiagnosticOnly",kOSBooleanTrue);
        setProperty("InterruptRoute",gpioRoute ? "GPIO" : "APIC");
        setProperty("DeviceInterruptCount",uint64_t(0),32);
        setProperty("APICInterruptCount",uint64_t(0),32);
        setProperty("GPIOInterruptCount",uint64_t(0),32);setProperty("ResetCompletionCount",uint64_t(0),32);
        setProperty("IRQReadCount",uint64_t(0),32);setProperty("DescriptorTransactionCount",uint64_t(0),32);
        setProperty("LocalPowerCycleCount",uint64_t(0),32);setProperty("SystemSleepCount",uint64_t(0),32);
        setProperty("SystemResumeCount",uint64_t(0),32);
        PMinit();pmStarted=true;provider->joinPMtree(this);
        static IOPMPowerState states[2]={{1,0,0,0,0,0,0,0,0,0,0,0},
            {1,kIOPMPowerOn,kIOPMPowerOn,kIOPMPowerOn,0,0,0,0,0,0,0,0}};
        registerPowerDriver(this,states,2);
        registerService();timer->setTimeoutMS(100);return true;
    }
    void stop(IOService* provider) override {
        if(pmStarted){PMstop();pmStarted=false;}
        if(gate&&loop)gate->runAction([](OSObject *owner,void *,void *,void *,void *) -> IOReturn {
            auto self=static_cast<BigSurfI2CQualification *>(owner);
            self->awake=false;++self->generation;self->stage=0;return kIOReturnSuccess;
        });
        if(timer){timer->cancelTimeout();if(loop)loop->removeEventSource(timer);timer->release();timer=nullptr;}
        if(irq){irq->disable();if(loop)loop->removeEventSource(irq);irq->release();irq=nullptr;}

        if(opened){nub->close(this);opened=false;}nub=nullptr;
        super::stop(provider);
    }
    void free() override {
        // Retained callers may reach setProperties after stop. Keep their gate
        // and workloop alive until the service's final reference disappears.
        if(gate){if(loop)loop->removeEventSource(gate);gate->release();gate=nullptr;}
        if(loop){loop->release();loop=nullptr;}
        super::free();
    }
};
OSDefineMetaClassAndStructors(BigSurfI2CQualification,IOService)
