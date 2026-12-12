// SPDX-License-Identifier: BSD-3-Clause
#include "BigSurfGPIO.hpp"
#include "SurfaceWakeRoute.hpp"
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
OSDefineMetaClassAndStructors(BigSurfGPIO,VoodooGPIO);
namespace {
class IrqGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
public:
    explicit IrqGuard(IOSimpleLock *l) : lock(l), state(IOSimpleLockLockDisableInterrupt(l)) {}
    ~IrqGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
};
OSObject *property(OSArray *root,const char *name,unsigned section=1) {
    auto list=root ? OSDynamicCast(OSArray,root->getObject(section)) : nullptr;
    OSObject *result=nullptr;
    if(!list) return nullptr;
    for(unsigned i=0;i<list->getCount();i++) {
        auto pair=OSDynamicCast(OSArray,list->getObject(i));
        auto key=pair ? OSDynamicCast(OSString,pair->getObject(0)) : nullptr;
        if(!pair||pair->getCount()!=2||!key) return nullptr;
        if(key->isEqualTo(name)) { if(result) return nullptr; result=pair->getObject(1); }
    }
    return result;
}
bool number(OSArray *root,const char *name,uint32_t &value) {
    auto n=OSDynamicCast(OSNumber,property(root,name));
    if(!n||n->unsigned64BitValue()>0xffffffffULL) return false;
    value=n->unsigned32BitValue(); return true;
}
bool uuid(OSArray *root,unsigned index,const unsigned char *expected) {
    auto data=root ? OSDynamicCast(OSData,root->getObject(index)) : nullptr;
    return data&&data->getLength()==16&&!memcmp(data->getBytesNoCopy(),expected,16);
}
const unsigned char deviceUUID[]={0x14,0xd8,0xff,0xda,0xba,0x6e,0x8c,0x4d,0x8a,0x91,0xbc,0x9b,0xbf,0x4a,0xa3,0x01};
const unsigned char hierarchyUUID[]={0xe6,0xe3,0xb8,0xdb,0x86,0x58,0xa6,0x4b,0x87,0x95,0x13,0x19,0xf5,0x2a,0x96,0x6b};
}
bool BigSurfGPIO::firmware(IOACPIPlatformDevice *device) {
    OSObject *object=nullptr;
    if(device->evaluateObject("_DSD",&object)!=kIOReturnSuccess) return false;
    auto root=OSDynamicCast(OSArray,object); uint32_t version=0;
    bool ok=root&&root->getCount()==4&&uuid(root,0,deviceUUID)&&uuid(root,2,hierarchyUUID)&&
        number(root,"intc-gpio-sw-revision",version)&&version==0x10000&&
        number(root,"intc-gpio-group-stride",topology.stride)&&
        number(root,"intc-gpio-group-count",topology.count)&&topology.count&&topology.count<=8&&
        number(root,"intc-gpio-pad-ownership-offset",topology.own)&&
        number(root,"intc-gpio-pad-configuration-lock-offset",topology.lock)&&
        number(root,"intc-gpio-host-software-pad-ownership-offset",topology.host)&&
        number(root,"intc-gpio-gpi-interrupt-status-offset",topology.status)&&
        number(root,"intc-gpio-gpi-interrupt-enable-offset",topology.enable);
    for(unsigned i=0;ok&&i<topology.count;i++) {
        char key[64]; snprintf(key,sizeof(key),"intc-gpio-group-%u-subproperties",i);
        auto ref=OSDynamicCast(OSString,property(root,key,3)); OSObject *child=nullptr;
        // Only a local named package, never an arbitrary method/path from firmware.
        if(!ref||ref->getLength()!=4) {ok=false; break;}
        const char *name=ref->getCStringNoCopy();
        for(unsigned j=0;j<4;j++) if(!((name[j]>='A'&&name[j]<='Z')||name[j]=='_'||(j&&name[j]>='0'&&name[j]<='9'))) ok=false;
        if(!ok||device->evaluateObject(name,&child)!=kIOReturnSuccess) {ok=false; break;}
        auto list=OSDynamicCast(OSArray,child);
        ok=list&&list->getCount()==2&&uuid(list,0,deviceUUID)&&
           number(list,"intc-gpio-pad-count",topology.groups[i].count)&&
           number(list,"intc-gpio-group-offset",topology.groups[i].offset);
        if(child) child->release();
    }
    if(object) object->release(); return ok;
}
bool BigSurfGPIO::init(OSDictionary *properties) {
    if(!super::init(properties)) return false;
    // API callers retain this service: both locks survive stop() until free().
    lock=IORecursiveLockAlloc();
    irqLock=IOSimpleLockAlloc();
    return lock!=nullptr && irqLock!=nullptr;
}
void BigSurfGPIO::free() {
    // Last retained caller has gone; stop already drained and removed the event.
    if(workLoop) {workLoop->release();workLoop=nullptr;}
    if(irqLock) {IOSimpleLockFree(irqLock);irqLock=nullptr;}
    if(lock) {IORecursiveLockFree(lock);lock=nullptr;}
    super::free();
}
bool BigSurfGPIO::start(IOService *provider) {
    if(!super::start(provider)) return false;
    auto device=OSDynamicCast(IOACPIPlatformDevice,provider);
    provider->setProperty("BigSurfGPIOProbeStage","firmware-dsd");
    if(!device||!firmware(device)) {stop(provider); return false;}
    provider->setProperty("BigSurfGPIOProbeStage","map-registers");
    mapping=device->mapDeviceMemoryWithIndex(0);
    if(!mapping||mapping->getLength()>0xffffffffULL||mapping->getLength()<16) {stop(provider); return false;}
    provider->setProperty("BigSurfGPIOMapLength",mapping->getLength(),64);
    provider->setProperty("BigSurfGPIOProbeStage","validate-revid-padbar-topology");
    mmio.base=(volatile UInt32 *)mapping->getVirtualAddress();
    revision=mmio.read(0)>>16;
    provider->setProperty("BigSurfGPIOREVID",revision,32);
    provider->setProperty("BigSurfGPIOPADBAR",mmio.read(0xc),32);
    if(!topology.valid((uint32_t)mapping->getLength(),revision,mmio.read(0xc))) {stop(provider); return false;}
    // The ACPI plane's absolute namespace path is the identity, not _UID.
    provider->setProperty("BigSurfGPIOProbeStage","canonical-acpi-path");
    char path[512]; int length=sizeof(path);
    if(!device->getPath(path,&length,gIOACPIPlane)) {stop(provider); return false;}
    const char *part=strchr(path,':'); part=part ? part+1 : path;
    char canonical[256]; unsigned out=0; canonical[out++]='\\';
    while(*part=='/') part++;
    while(*part&&out<sizeof(canonical)-6) {
        const char *end=strchr(part,'/'); unsigned n=end ? unsigned(end-part) : unsigned(strlen(part));
        if(!n||n>4) {stop(provider); return false;}
        while(n>1&&part[n-1]=='_') n--;
        if(out>1) canonical[out++]='.';
        for(unsigned j=0;j<n;j++) canonical[out++]=part[j];
        if(!end) {part+=strlen(part);break;} part=end+1;
    }
    canonical[out]=0;
    if(strncmp(canonical,"\\_SB.",5)||*part!=0) {stop(provider); return false;}
    provider->setProperty("BigSurfGPIOProbeStage","register-parent-interrupt");
    workLoop=IOWorkLoop::workLoop();
    // GPI0, GPI1, GPI3, GPI4 and GPI5 share level-low IO-APIC GSI 14 on Surface
    // Lunar Lake (#1026). Filter in primary interrupt context like intel_gpio_irq
    // (pinctrl-intel.c:1284-1318) and keep the shared vector enabled from start
    // to stop so an idle or sleeping community never masks GSI 14 for its peers.
    event=IOFilterInterruptEventSource::filterInterruptEventSource(this,interrupt,filterInterrupt,provider,0);
    if(!lock||!irqLock||!workLoop||!event||workLoop->addEventSource(event)!=kIOReturnSuccess) {stop(provider); return false;}
    setProperty("BigSurfACPIResourceSource",canonical);
    wakeCapable=!strcmp(canonical,SurfacePowerWake::source);
    int s0ix=0;
    if(wakeCapable&&PE_parse_boot_argn("bigsurf-s0ix",&s0ix,sizeof(s0ix))&&s0ix==1) {
        auto controllers=OSDynamicCast(OSArray,device->getProperty("IOInterruptControllers"));
        auto specifiers=OSDynamicCast(OSArray,device->getProperty("IOInterruptSpecifiers"));
        auto controller=controllers ? OSDynamicCast(OSString,controllers->getObject(0)) : nullptr;
        auto specifier=specifiers ? OSDynamicCast(OSData,specifiers->getObject(0)) : nullptr;
        powerButtonWakeCapable=controller&&specifier&&SurfacePowerWake::parentInterrupt(
            controller->getCStringNoCopy(),specifier->getBytesNoCopy(),specifier->getLength());
        setProperty("BigSurfGPIOPowerButtonWakeCapable",powerButtonWakeCapable);
    }
    setProperty("BigSurfGPIOWakeCapable",wakeCapable);
    setProperty("BigSurfGPIOPlatformWakeQualified",false);
    stopped=false;
    controllerIsAwake=true;diagnostics();
    PMinit(); pmStarted=true;
    provider->joinPMtree(this);
    static IOPMPowerState states[2]={{1,0,0,0,0,0,0,0,0,0,0,0},
        {1,kIOPMPowerOn,kIOPMPowerOn,kIOPMPowerOn,0,0,0,0,0,0,0,0}};
    registerPowerDriver(this,states,2);
    {
        IORecursiveLockLock(lock); Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
        for(unsigned g=0;g<topology.count;g++) regs.quiesce(g);
        // Read-only legacy diagnostic: bit20 and PADCFG1's low-byte selector.
        // This potentially truncated string is NEVER a registration/matching
        // input. Only the explicitly authorized tuple is checked live below.
        char routes[512]; size_t used=0; routes[0]=0; unsigned pin=0; bool complete=true;
        for(unsigned g=0;g<topology.count;g++) {
            for(unsigned b=0;b<topology.groups[g].count;b++,pin++) {
                uint32_t offset=topology.groups[g].offset+b*topology.stride;
                uint32_t cfg0=mmio.read(offset), cfg1=mmio.read(offset+4);
                if(!(cfg0&(1u<<20))) continue;
                if(used+24>=sizeof(routes)) {complete=false;continue;}
                int n=snprintf(routes+used,sizeof(routes)-used,"%s%u:gsi%u:host%u",used?" ":"",pin,cfg1&0xff,
                    unsigned((mmio.read(topology.host+g*4)>>b)&1));
                if(n>0) used+=size_t(n);
            }
        }
        setProperty("BigSurfGPIOAPICRoutes",routes);
        setProperty("BigSurfGPIOAPICRoutesComplete",complete);
        {
            IrqGuard guard(irqLock);
            sharedIrq.start();
        }
        IORecursiveLockUnlock(lock);
    }
    event->enable(); provider->setProperty("BigSurfGPIOProbeStage","ready"); registerService(); return true;
}
void BigSurfGPIO::stop(IOService *provider) {
    if(pmStarted) {PMstop();pmStarted=false;}
    bool accessible=false;
    if(lock) {
        IORecursiveLockLock(lock);
        accessible=controllerIsAwake;stopped=true;controllerIsAwake=false;
        if(irqLock) {IrqGuard guard(irqLock);sharedIrq.stop();}
        IORecursiveLockUnlock(lock);
    } else controllerIsAwake=false;
    if(event) {event->disable(); if(workLoop) workLoop->removeEventSource(event); event->release(); event=nullptr;}
    if(lock&&mapping) {
        IORecursiveLockLock(lock); Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
        const bool restoringDirect=direct.pending;
        if(direct.pending) {
            direct.released=true;
            if(accessible) restoreSurfaceTouch();
            else {
                // PMstop means no later resume callback is guaranteed. Preserve
                // an explicit unresolved result; never touch suspended MMIO.
                ++restoreFailures;
                setProperty("BigSurfGPIOOriginalRestoreStatus",UInt32(kIOReturnNotReady),32);
                provider->setProperty("BigSurfGPIOOriginalRestoreUnresolved",true);
            }
            if(direct.pending) {
                provider->setProperty("BigSurfGPIOOriginalRestoreUnresolved",true);
                if(auto status=getProperty("BigSurfGPIOOriginalRestoreStatus")) provider->setProperty("BigSurfGPIOOriginalRestoreStatus",status);
                provider->setProperty("BigSurfGPIORestoreFailureCount",restoreFailures,32);
            }
        }
        for(unsigned p=0;p<256;p++) if(clients[p].target) {
            // Do not mask after handing the original direct route back.
            if(!(restoringDirect&&p==SurfaceTouchRoute::pin)&&accessible&&clients[p].type) regs.mask(int(p),false);
            auto target=clients[p].target;clients[p]={};target->release();
        }
        diagnostics(); IORecursiveLockUnlock(lock);
    }
    if(mapping) {mapping->release();mapping=nullptr;mmio.base=nullptr;}
    super::stop(provider);
}
void BigSurfGPIO::diagnostics() {
    setProperty("BigSurfGPIOSleepCount",sleeps,32);
    setProperty("BigSurfGPIOResumeCount",resumes,32);
    setProperty("BigSurfGPIORestoredPinCount",restored,32);
    setProperty("BigSurfGPIORestoreFailureCount",restoreFailures,32);
    setProperty("BigSurfGPIOWakeObservationCount",wakeObservations,32);
    setProperty("BigSurfGPIOCallbackCount",callbacks,32);
    setProperty("BigSurfGPIOStrayMaskedCount",strayMasked,32);
    setProperty("BigSurfGPIOParentInterruptCount",parentInterrupts,32);
    unsigned armed=0;for(unsigned p=0;p<256;p++) if(clients[p].wake&&!stopped) ++armed;
    setProperty("BigSurfGPIOWakeArmedCount",armed,32);
    if(powerButtonWakeCapable) {
        setProperty("BigSurfGPIOPowerButtonWakeRetained",powerButtonWakeRetained);
        setProperty("BigSurfGPIOPowerButtonWakeCount",powerButtonWakeCount,32);
        setProperty("BigSurfGPIOPowerButtonWakeStatus",powerButtonWakeStatus,32);
    }
    setProperty("BigSurfGPIOAwake",controllerIsAwake);
    setProperty("BigSurfGPIOOriginalRestoreCount",originalRestores,32);
    setProperty("BigSurfGPIODirectRetakeCount",directRetakes,32);
    setProperty("BigSurfGPIOOriginalRestorePending",direct.pending);
    setProperty("BigSurfGPIOOriginalRestoreUnresolved",direct.pending&&direct.released);
}
IOReturn BigSurfGPIO::readInputForPin(int pin, bool *high) {
    if (!high || pin < 0 || pin >= 256) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    IOReturn result = kIOReturnNotReady;
    if (!stopped && controllerIsAwake && mapping && clients[pin].target && clients[pin].type) {
        IrqGuard guard(irqLock);
        Lunar::Registers<LunarMMIO> regs(topology, mmio, revision);
        if (regs.input(pin, *high)) result = kIOReturnSuccess;
    }
    IORecursiveLockUnlock(lock);
    return result;
}
IOReturn BigSurfGPIO::setWakeEnabledForPin(int pin,bool enabled) {
    const bool powerButton=pin==SurfacePowerWake::pin&&powerButtonWakeCapable;
    if(!powerButton&&(pin!=40||!wakeCapable)) return kIOReturnUnsupported;
    IORecursiveLockLock(lock);
    auto &c=clients[pin];
    IOReturn result=kIOReturnNotReady;
    if(!stopped&&c.target&&c.type&&(!enabled||(controllerIsAwake&&(!powerButton||c.enabled)))) {
        // No MMIO after the GPIO PM-off transition. Resume masks every pad
        // before delivery, completing a disarm; sleep_hw_mask keeps filtering
        // any wake pad still enabled in hardware until capture() or quiesce().
        c.wake=enabled;
        result=kIOReturnSuccess;diagnostics();
    }
    IORecursiveLockUnlock(lock);return result;
}
IOReturn BigSurfGPIO::setPowerState(unsigned long state,IOService *device) {
    if(device!=this||!lock) return kIOPMAckImplied;
    IORecursiveLockLock(lock);
    if(stopped||!mapping) {IORecursiveLockUnlock(lock);return kIOPMAckImplied;}
    Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
    if(!state&&controllerIsAwake) {
        // Drain already-captured callbacks before masking, then snapshot/mask
        // pads and enter sleep atomically under irqLock like
        // intel_pinctrl_suspend_noirq so no edge is lost and no pad stays
        // unmasked after the filter switches to sleep mode. Leave shared GSI 14
        // enabled (IRQCHIP_MASK_ON_SUSPEND, pinctrl-intel.c:1280).
        if(regs.accessible()) dispatchPending(regs,64,false);
        powerButtonWakeRetained=false;
        powerButtonWakeStatus=0;
        {
            IrqGuard guard(irqLock);
            uint32_t hwWakeMask[8]{};
            for(unsigned p=0;p<256;p++) {
                auto &c=clients[p];if(!c.target||!c.type) continue;
                if(!regs.capture(int(p),c.saved)) {++restoreFailures;c.enabled=false;continue;}
                const bool masked=regs.mask(int(p),false);
                unsigned g,b;
                if(!topology.locate(int(p),g,b)) continue;
                if(c.wake&&p==SurfacePowerWake::pin) {
                    // A press may initiate sleep. Its release must not wake the system.
                    // Restore the captured edge-both configuration on resume.
                    if(masked&&regs.configure(int(p),SurfacePowerWake::fallingEdge)) {
                        regs.acknowledge(g,1u<<b);
                        powerButtonWakeRetained=regs.mask(int(p),true);
                    }
                    if(powerButtonWakeRetained) hwWakeMask[g]|=1u<<b;
                    else ++restoreFailures;
                } else {
                    regs.acknowledge(g,1u<<b);
                    if(c.wake&&regs.mask(int(p),true)) hwWakeMask[g]|=1u<<b;
                }
            }
            sharedIrq.enterSleep(hwWakeMask);
        }
        controllerIsAwake=false;faultedAwake=false;++sleeps;
        dispatchPending(regs,64,false);
        {IrqGuard guard(irqLock);sharedIrq.clearActiveState();}
    } else if(state&&!controllerIsAwake) {
        ++resumes;
        {
            uint32_t claims=0,wake=0,stray=0;
            IrqGuard guard(irqLock);
            sharedIrq.drainCounters(claims,wake,stray);
            parentInterrupts+=claims;wakeObservations+=wake;strayMasked+=stray;
        }
        if(!regs.accessible()) {
            // Do not follow a failed restore/readback with MMIO delivery that
            // would acknowledge inaccessible status registers. A later PM-on may retry.
            ++restoreFailures;diagnostics();IORecursiveLockUnlock(lock);
            return kIOPMAckImplied;
        }
        {
            IrqGuard guard(irqLock);
            sharedIrq.beginResume();
            // The primary filter masks only the firing wake bit in GPI_IE while
            // asleep, leaving GPI_IS latched. Snapshot each retained wake pin
            // before quiesce clears W1C status.
            if(powerButtonWakeRetained) {
                if(regs.wakePending(SurfacePowerWake::pin,powerButtonWakeStatus)) {
                    ++powerButtonWakeCount;
                    ++wakeObservations;
                }
                powerButtonWakeRetained=false;
            }
            uint32_t samWakeStatus;
            if(clients[40].saved.valid&&clients[40].wake&&regs.wakePending(40,samWakeStatus)) ++wakeObservations;
            // Linux intel_pinctrl_resume_noirq: mask and clear every group first
            // (intel_gpio_irq_init), as start() does; after hibernation the
            // firmware's enables are back. This also completes masks requested asleep.
            for(unsigned g=0;g<topology.count;g++) regs.quiesce(g);
        }
        // An unregistered direct pin has no Client/PM image any more. Its
        // immutable original survives separately and is returned before delivery.
        if(direct.pending&&direct.released) restoreSurfaceTouch();
        {
            IrqGuard guard(irqLock);
            for(unsigned p=0;p<256;p++) {
                auto &c=clients[p];if(!c.target) continue;
                if(!c.saved.valid&&faultedAwake&&c.configured.valid) c.saved=c.configured;
                if(!c.saved.valid) {c.enabled=false;continue;}
                unsigned g,b;
                if(!topology.locate(int(p),g,b)) {c.enabled=false;c.saved.valid=false;continue;}
                bool retaken=false;
                if(p==SurfaceTouchRoute::pin&&direct.pending&&!direct.released&&!regs.resumeDirect(int(p),direct,retaken)) {
                    ++restoreFailures;c.enabled=false;c.saved.valid=false;continue;
                }
                if(retaken) ++directRetakes;
                if(!regs.restore(int(p),c.saved)) {++restoreFailures;c.enabled=false;c.saved.valid=false;continue;}
                ++restored;regs.acknowledge(g,1u<<b);
                if(c.enabled&&!regs.mask(int(p),true)) {++restoreFailures;c.enabled=false;}
                c.saved.valid=false;
                sharedIrq.configurePin(topology,int(p),c.type);
                if(c.enabled) sharedIrq.setPinEnabled(g,b,true);
            }
            controllerIsAwake=regs.accessible();
            if(controllerIsAwake) faultedAwake=false;
            else {
                ++restoreFailures;
                for(unsigned g=0;g<topology.count;g++) regs.quiesce(g);
            }
            sharedIrq.finishResume(controllerIsAwake);
        }
    }
    diagnostics();IORecursiveLockUnlock(lock);
    return kIOPMAckImplied;
}
IOReturn BigSurfGPIO::restoreSurfaceTouch() {
    if(!direct.pending) return kIOReturnSuccess;
    Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
    bool ok=false;
    {
        IrqGuard guard(irqLock);
        ok=regs.restoreDirect(int(SurfaceTouchRoute::pin),direct);
    }
    if(ok) ++originalRestores; else ++restoreFailures;
    const IOReturn status=ok?kIOReturnSuccess:kIOReturnError;
    setProperty("BigSurfGPIOOriginalRestoreStatus",UInt32(status),32);
    return status;
}
IOReturn BigSurfGPIO::registerSurfaceTouchInterrupt(IOService *consumer,UInt32 gsi,bool level,
    OSObject *target,IOInterruptAction action,void *ref) {
    if(!consumer||!target||!action) return kIOReturnBadArgument;
    auto hid=OSDynamicCast(OSString,consumer->getProperty("IOName"));
    auto source=OSDynamicCast(OSString,getProperty("BigSurfACPIResourceSource"));
    auto apic=OSDynamicCast(OSString,consumer->getProperty("BigSurfAPICController"));
    auto interrupt=OSDynamicCast(OSNumber,consumer->getProperty("BigSurfAPICGSI"));
    auto flags=OSDynamicCast(OSNumber,consumer->getProperty("BigSurfAPICFlags"));
    auto crsFlags=OSDynamicCast(OSNumber,consumer->getProperty("BigSurfACPIExtendedInterruptFlags"));
    const bool authorized=hid&&source&&apic&&interrupt&&flags&&crsFlags&&
        consumer->getProperty("BigSurfTouchCRSValid")==kOSBooleanTrue&&
        SurfaceTouchRoute::interruptFlags(crsFlags->unsigned32BitValue())&&interrupt->unsigned64BitValue()==gsi&&
        bool(flags->unsigned32BitValue()&1)==level&&
        SurfaceTouchRoute::apic(consumer->getName(),hid->getCStringNoCopy(),apic->getCStringNoCopy(),gsi,flags->unsigned32BitValue())&&
        SurfaceTouchRoute::matches(consumer->getName(),hid->getCStringNoCopy(),source->getCStringNoCopy(),SurfaceTouchRoute::pin,gsi);
    IORecursiveLockLock(lock);
    IOReturn result=kIOReturnUnsupported;
    if(authorized) {
        if(stopped||!controllerIsAwake||!mapping) result=kIOReturnNotReady;
        else if(clients[SurfaceTouchRoute::pin].target||direct.pending) result=kIOReturnExclusiveAccess;
        else result=kIOReturnSuccess;
    }
    consumer->setProperty("BigSurfGPIOInterruptRegisterStatus",UInt32(result),32);
    setProperty("BigSurfGPIOInterruptRegisterStatus",UInt32(result),32);
    consumer->setProperty("BigSurfGPIOInterruptConfigureAttempted",result==kIOReturnSuccess);
    setProperty("BigSurfGPIOInterruptConfigureAttempted",result==kIOReturnSuccess);
    if(result==kIOReturnSuccess) {
        Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
        unsigned type=0; Lunar::SavedInterrupt observed;
        Lunar::DirectResult phase;
        {
            IrqGuard guard(irqLock);
            phase=regs.takeDirect(int(SurfaceTouchRoute::pin),gsi,level,direct,type,observed);
        }
        result=phase==Lunar::DirectResult::success?kIOReturnSuccess:
            phase==Lunar::DirectResult::invalid?kIOReturnUnsupported:
            phase==Lunar::DirectResult::capture?kIOReturnNotReady:kIOReturnError;
        // Both services retain the exact pre-write evidence and result even if
        // IOInterruptEventSource's factory fails and releases its temporary object.
        IOService *destinations[]={this,consumer};
        for(auto destination:destinations) {
            destination->setProperty("BigSurfGPIOOriginalSnapshotValid",observed.valid);
            destination->setProperty("BigSurfGPIOOriginalPADCFG0",observed.rawPad0,32);
            destination->setProperty("BigSurfGPIOOriginalPADCFG1",observed.pad[1],32);
            destination->setProperty("BigSurfGPIOOriginalPADCFG2",observed.pad[2],32);
            destination->setProperty("BigSurfGPIOOriginalHOSTSWOWN",observed.rawHost,32);
            destination->setProperty("BigSurfGPIOOriginalPADOWN",observed.rawOwn,32);
            destination->setProperty("BigSurfGPIOOriginalPADCFGLOCK",observed.rawLock,32);
            destination->setProperty("BigSurfGPIOConfiguredIRQType",type,32);
            destination->setProperty("BigSurfGPIOOriginalRXINV",bool(observed.rawPad0&(1u<<23)));
            destination->setProperty("BigSurfACPIExtendedInterruptFlags",crsFlags);
            if(result==kIOReturnSuccess)destination->setProperty("BigSurfGPIOInstalledPADCFG0",direct.installed.pad[0],32);
            destination->setProperty("BigSurfGPIOInterruptConfigurePhase",UInt32(phase),32);
            destination->setProperty("BigSurfGPIOInterruptConfigureStatus",UInt32(result),32);
            if(phase!=Lunar::DirectResult::success&&phase!=Lunar::DirectResult::invalid&&phase!=Lunar::DirectResult::capture)
                destination->setProperty("BigSurfGPIOOriginalRestoreStatus",UInt32(direct.pending?kIOReturnError:kIOReturnSuccess),32);
        }
        if(result==kIOReturnSuccess) {
            auto &c=clients[SurfaceTouchRoute::pin];target->retain();
            c.target=target;c.action=action;c.ref=ref;c.type=type;c.configured=direct.installed;
            {IrqGuard guard(irqLock);sharedIrq.configurePin(topology,int(SurfaceTouchRoute::pin),type);}
            consumer->setProperty("gpioIRQ",type,16);
        } else if(direct.pending) ++restoreFailures;
    }
    diagnostics(); IORecursiveLockUnlock(lock); return result;
}
IOReturn BigSurfGPIO::registerInterrupt(int pin,OSObject *target,IOInterruptAction action,void *ref) {
    if(pin<0||pin>=256||!target||!action) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    if(!controllerIsAwake) {IORecursiveLockUnlock(lock);return kIOReturnNotReady;}
    auto &c=clients[pin]; Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
    IOReturn result=kIOReturnExclusiveAccess;
    bool ok=false;
    {IrqGuard guard(irqLock);ok=!c.target&&!(pin==int(SurfaceTouchRoute::pin)&&direct.pending)&&regs.usable(pin);}
    if(ok) {target->retain();c.target=target;c.action=action;c.ref=ref; result=kIOReturnSuccess;}
    IORecursiveLockUnlock(lock); return result;
}
IOReturn BigSurfGPIO::unregisterInterrupt(int pin) {
    if(pin<0||pin>=256) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    IOReturn result=kIOReturnSuccess;
    // Drop the callback/PM image now, but retain an original direct-IRQ image
    // until accessible restoration succeeds. A pending original blocks reuse.
    if(pin==int(SurfaceTouchRoute::pin)&&direct.pending) {
        direct.released=true;
        {IrqGuard guard(irqLock);sharedIrq.clearPin(topology,pin);}
        if(!stopped&&controllerIsAwake&&mapping) {
            result=restoreSurfaceTouch();
        } else {
            result=kIOReturnNotReady;
            setProperty("BigSurfGPIOOriginalRestoreStatus",UInt32(result),32);
        }
    } else if(!stopped&&clients[pin].target&&clients[pin].type) {
        // Asleep: resume masks every pad before delivery, and sleep_hw_mask
        // keeps filtering any wake pad still enabled in hardware until then.
        IrqGuard guard(irqLock);
        sharedIrq.clearPin(topology,pin);
        if(controllerIsAwake&&mapping) {Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);if(!regs.mask(pin,false))result=kIOReturnError;}
    } else {
        IrqGuard guard(irqLock);
        sharedIrq.clearPin(topology,pin);
    }
    auto target=clients[pin].target; clients[pin]={};
    diagnostics();IORecursiveLockUnlock(lock);
    if(target) target->release(); return result;
}
IOReturn BigSurfGPIO::setInterruptTypeForPin(int pin,int type) {
    if(pin<0||pin>=256) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    if(!controllerIsAwake) {IORecursiveLockUnlock(lock);return kIOReturnNotReady;}
    Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
    bool ok=false;
    {
        IrqGuard guard(irqLock);
        ok=clients[pin].target&&!clients[pin].enabled&&
            !(pin==int(SurfaceTouchRoute::pin)&&direct.pending)&&regs.configure(pin,unsigned(type));
        if(ok) ok=regs.capture(pin,clients[pin].configured);
        if(ok) {
            clients[pin].type=unsigned(type);
            sharedIrq.configurePin(topology,pin,unsigned(type));
        }
    }
    IORecursiveLockUnlock(lock); return ok ? kIOReturnSuccess : kIOReturnUnsupported;
}
IOReturn BigSurfGPIO::getInterruptType(int pin,int *type) {
    if(pin<0||pin>=256||!type) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    if(!controllerIsAwake) {IORecursiveLockUnlock(lock);return kIOReturnNotReady;} unsigned g,b; if(!topology.locate(pin,g,b)) {IORecursiveLockUnlock(lock);return kIOReturnBadArgument;}
    *type=(clients[pin].type&3) ? kIOInterruptTypeEdge : kIOInterruptTypeLevel; IORecursiveLockUnlock(lock); return kIOReturnSuccess;
}
IOReturn BigSurfGPIO::enableInterrupt(int pin) {
    if(pin<0||pin>=256) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    if(!controllerIsAwake) {
        // A client resuming before this controller records the enable; the
        // resume restore unmasks it. Refusing it left touch masked after wake.
        bool known=Lunar::recordWhileAsleep(clients[pin],stopped,true,faultedAwake&&clients[pin].configured.valid);
        IORecursiveLockUnlock(lock);return known ? kIOReturnSuccess : kIOReturnNotReady;
    }
    Lunar::Registers<LunarMMIO> regs(topology,mmio,revision); auto &c=clients[pin]; unsigned g=0,b=0;
    bool ok=false;
    {
        IrqGuard guard(irqLock);
        if(c.target&&c.type&&topology.locate(pin,g,b)) {
            ok=regs.driverOwned(pin);
            if(ok&&pin==int(SurfaceTouchRoute::pin)&&direct.pending) ok=regs.installedDirect(pin,direct);
            if(ok) {regs.acknowledge(g,1u<<b);ok=regs.mask(pin,true);}
            c.enabled=ok;
            sharedIrq.setPinEnabled(g,b,ok);
        }
    }
    IORecursiveLockUnlock(lock); return ok ? kIOReturnSuccess : kIOReturnNotReady;
}
IOReturn BigSurfGPIO::disableInterrupt(int pin) {
    if(pin<0||pin>=256) return kIOReturnBadArgument;
    IORecursiveLockLock(lock);
    if(!controllerIsAwake) {
        // Asleep: record the disable so resume (which re-enables only enabled
        // clients) leaves the pad masked; Linux disable_irq always takes effect.
        bool known=Lunar::recordWhileAsleep(clients[pin],stopped,false,faultedAwake&&clients[pin].configured.valid);
        if(known) {
            unsigned g=0,b=0;
            IrqGuard guard(irqLock);
            if(topology.locate(pin,g,b)) sharedIrq.setPinEnabled(g,b,false);
        }
        IORecursiveLockUnlock(lock);return known ? kIOReturnSuccess : kIOReturnNotReady;
    }
    Lunar::Registers<LunarMMIO> regs(topology,mmio,revision);
    bool ok=false;
    {
        IrqGuard guard(irqLock);
        unsigned g=0,b=0;
        if(clients[pin].target&&clients[pin].type&&topology.locate(pin,g,b)) {
            ok=regs.mask(pin,false);
            clients[pin].enabled=false;
            sharedIrq.setPinEnabled(g,b,false);
        }
    }
    IORecursiveLockUnlock(lock); return ok ? kIOReturnSuccess : kIOReturnBadArgument;
}
// Runs in primary interrupt context on shared IO-APIC GSI 14 under irqLock;
// never sleeps or allocates. Can arrive before start() finishes or during
// stop(); sharedIrq.stopped rejects both without touching MMIO (#1026).
bool BigSurfGPIO::filterInterrupt(OSObject *owner,IOFilterInterruptEventSource *source) {
    auto self=static_cast<BigSurfGPIO *>(owner);
    if(!self||!self->irqLock) return false;
    bool claimed=false;
    {
        IrqGuard guard(self->irqLock);
        Lunar::Registers<LunarMMIO> regs(self->topology,self->mmio,self->revision);
        claimed=self->sharedIrq.capture(regs);
    }
    if(claimed) source->signalInterrupt();
    return false;
}
// Runs on BigSurfGPIO's workLoop after filterInterrupt signals an owned cause.
// Serializes client reference lifetime and reentrant disable/unregister under
// lock for a bounded batch so competing threads are never starved.
void BigSurfGPIO::interrupt(OSObject *owner,IOInterruptEventSource *,int count) {
    auto self=OSDynamicCast(BigSurfGPIO,owner); if(!self) return;
    IORecursiveLockLock(self->lock);
    {
        uint32_t claims=0,wake=0,stray=0;
        IrqGuard guard(self->irqLock);
        self->sharedIrq.drainCounters(claims,wake,stray);
        self->parentInterrupts+=claims;
        self->wakeObservations+=wake;
        self->strayMasked+=stray;
    }
    if(!self->controllerIsAwake||self->stopped) {
        self->diagnostics();
        IORecursiveLockUnlock(self->lock);return;
    }
    Lunar::Registers<LunarMMIO> access(self->topology,self->mmio,self->revision);
    if(!access.accessible()) {
        {IrqGuard guard(self->irqLock);self->sharedIrq.enterFault();}
        self->controllerIsAwake=false;self->faultedAwake=true;++self->restoreFailures;self->diagnostics();
        IORecursiveLockUnlock(self->lock);return;
    }
    const unsigned budget=count>0?(unsigned(count)<8u?unsigned(count):8u):1u;
    self->dispatchPending(access,budget,true);
    self->diagnostics();
    IORecursiveLockUnlock(self->lock);
}
// Caller holds lock. Drains up to budget finite pad-group passes of captured
// callbacks; when allowLevelRearm is true and queued edges remain after budget,
// re-signals event so IOWorkLoop schedules another turn after releasing lock.
void BigSurfGPIO::dispatchPending(Lunar::Registers<LunarMMIO> &access,unsigned budget,bool allowLevelRearm) {
    for(unsigned pass=0;pass<budget&&!stopped&&(controllerIsAwake||!allowLevelRearm);++pass) {
        uint32_t pending[8]{};
        bool any=false;
        {
            IrqGuard guard(irqLock);
            uint32_t claims=0,wake=0,stray=0;
            sharedIrq.drainCounters(claims,wake,stray);
            parentInterrupts+=claims;
            wakeObservations+=wake;
            strayMasked+=stray;
            any=sharedIrq.takePending(topology.count,pending);
        }
        if(!any) return;
        unsigned base=0;
        for(unsigned g=0;g<topology.count;g++) {
            for(unsigned b=0;b<topology.groups[g].count;b++) if(pending[g]&(1u<<b)) {
                const unsigned pin=base+b;
                IORecursiveLockLock(lock); auto c=clients[pin]; if(!c.enabled) c.target=nullptr; if(c.target) c.target->retain(); IORecursiveLockUnlock(lock);
                if(c.target) {++callbacks;diagnostics();c.action(c.target,c.ref,this,int(pin));c.target->release();}
                {
                    IrqGuard guard(irqLock);
                    if(allowLevelRearm&&controllerIsAwake&&!stopped&&clients[pin].enabled)
                        sharedIrq.finishLevelPin(access,g,b);
                    else
                        sharedIrq.clearServiceMask(g,b);
                }
            }
            base+=topology.groups[g].count;
        }
    }
    if(allowLevelRearm&&controllerIsAwake&&!stopped&&event) {
        bool more=false;
        {IrqGuard guard(irqLock);more=sharedIrq.hasPending(topology.count);}
        if(more) event->signalInterrupt();
    }
}
