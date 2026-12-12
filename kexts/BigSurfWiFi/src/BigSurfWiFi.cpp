// SPDX-License-Identifier: BSD-3-Clause
#include "BigSurfWiFi.hpp"
#include "StackRuntime.hpp"
#include "TopResetControl.hpp"
#include <IOKit/IOLocks.h>
#include <IOKit/network/IOOutputQueue.h>
#include <kern/sched_prim.h>
#include <libkern/c++/OSDictionary.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
OSDefineMetaClassAndStructors(BigSurfWiFi,IOEthernetController)

namespace {
struct IOLockSysctlOps {
    using Lock=IOLock;
    static void lock(IOLock *l){IOLockLock(l);}
    static void unlock(IOLock *l){IOLockUnlock(l);}
    static void sleep(IOLock *l,void *event){IOLockSleep(l,event,THREAD_UNINT);}
    static void wakeup(IOLock *l,void *event){IOLockWakeup(l,event,false);}
};
bigsurf::TopResetSysctlGate<BigSurfWiFi,IOLockSysctlOps> topResetSysctlGate;

// Privileged BSD sysctl handler (CTLFLAG_RW without CTLFLAG_ANYBODY requires
// superuser in XNU sysctl_root, matching mode 0200 on Linux iwl_dbgfs_reset_write,
// pcie/gen1_2/trans.c:3222-3264). Serializes execution onto the controller
// IOCommandGate and may sleep; stop() marks shuttingDown and drains in-flight
// calls under topResetSysctlGate before detaching.
int sysctlTopReset(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req) {
    int value=topResetSysctlGate.readCompleted();
    const int error=sysctl_handle_int(oidp,&value,0,req);
    if(error || !req->newptr)return error;
    const int valid=bigsurf::topResetSysctlWriteErrno(value);
    if(valid)return valid;
    BigSurfWiFi *self=nullptr;
    if(!topResetSysctlGate.beginWrite(self))return ENXIO;

    const bigsurf::Error result=self->requestTopReset();

    topResetSysctlGate.endWrite(result);
    return bigsurf::topResetErrorErrno(result);
}
SYSCTL_PROC(_debug,OID_AUTO,bigsurfwifi_top_reset,CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,
            nullptr,0,sysctlTopReset,"I",
            "BigSurfWiFi: completed driver-requested CNVi TOP resets; write 1 to execute one coordinated Wi-Fi/Bluetooth TOP reset");
}

bool BigSurfWiFi::moduleStart() {
    if(!topResetSysctlGate.lock())topResetSysctlGate.init(IOLockAlloc());
    return topResetSysctlGate.lock()!=nullptr;
}
void BigSurfWiFi::moduleStop() {
    if(IOLock *lock=topResetSysctlGate.lock()) {
        if(topResetSysctlGate.teardownModule())sysctl_unregister_oid(&sysctl__debug_bigsurfwifi_top_reset);
        topResetSysctlGate=bigsurf::TopResetSysctlGate<BigSurfWiFi,IOLockSysctlOps>{};
        IOLockFree(lock);
    }
}
bool bigsurfWifiModuleStart() {return BigSurfWiFi::moduleStart();}
void bigsurfWifiModuleStop() {BigSurfWiFi::moduleStop();}

IOService *BigSurfWiFi::probe(IOService *provider,SInt32 *score) {
    int enabled=0;if(!PE_parse_boot_argn("bigsurfwifi",&enabled,sizeof(enabled)) || enabled!=1)return nullptr;
    auto *device=OSDynamicCast(IOPCIDevice,provider);
    const bool target=device && be201::target(device->configRead16(0),device->configRead16(2));
    IOLog("BigSurfWiFi: probe target=%d\n",target);
    return target?IOEthernetController::probe(provider,score):nullptr;
}
bool BigSurfWiFi::createWorkLoop(){workloop=IOWorkLoop::workLoop();return workloop!=nullptr;}
IOWorkLoop *BigSurfWiFi::getWorkLoop() const {return workloop;}
bool BigSurfWiFi::start(IOService *provider) {
    int enabled=0;if(!PE_parse_boot_argn("bigsurfwifi",&enabled,sizeof(enabled)) || enabled!=1)return false;
    IOLog("BigSurfWiFi: start\n");
    if(!IOEthernetController::start(provider)){IOLog("BigSurfWiFi: start failed in IOEthernetController::start\n");return false;}
    pci=OSDynamicCast(IOPCIDevice,provider);if(!pci || (!workloop && !createWorkLoop())){IOLog("BigSurfWiFi: start failed: no PCI device or work loop\n");return false;}
    gate=IOCommandGate::commandGate(this);if(!gate || workloop->addEventSource(gate)!=kIOReturnSuccess){IOLog("BigSurfWiFi: start failed: command gate\n");return false;}
    mld=new ItlMld;if(!mld)return false;
    const IOReturn attachResult=gate->runAction(attachAction);
    if(attachResult!=kIOReturnSuccess){IOLog("BigSurfWiFi: start failed: attach returned 0x%x\n",attachResult);return false;}
    auto *dictionary=OSDictionary::withCapacity(1);if(!dictionary)return false;
    auto *medium=IONetworkMedium::medium(kIOMediumEthernetAuto,54000000);
    if(!medium){dictionary->release();return false;}
    IONetworkMedium::addMedium(dictionary,medium);const bool published=publishMediumDictionary(dictionary);
    if(published)setCurrentMedium(medium);medium->release();dictionary->release();if(!published)return false;
    // IONetworkInterface sets IOBuiltin when its controller's provider has a
    // "built-in" property (presence, not value). Macs carry it as one byte
    // <00>, as AirportItlwm does; an OpenCore DeviceProperties entry wins.
    if(!pci->getProperty("built-in")){
        const UInt8 builtIn=0;auto *value=OSData::withBytes(&builtIn,sizeof(builtIn));
        if(value){pci->setProperty("built-in",value);value->release();}
    }
    if(!attachInterface(reinterpret_cast<IONetworkInterface **>(&interface),false)){IOLog("BigSurfWiFi: start failed: attachInterface\n");return false;}
    attached=true;mld->com()->ic_if.iface=interface;
    setProperty("FeatureProfile","station-legacy20-firmware-ccmp-candidate");
    // HeliPort's open_adapter enumerates IOEthernetController and whitelists
    // this registry property. Runtime metaclass remains BigSurfWiFi.
    setProperty("ImplementationClass","BigSurfWiFi");setProperty("IOClass","itlwm");
    setProperty("HardwareValidated",false);setProperty("RuntimeCommandABI","c107-MLD");
    char standbyOff[4]={};
    standbyAllowed=!PE_parse_boot_argn("-bswifi-standby-off",standbyOff,sizeof(standbyOff));
    setProperty("StandbyAllowed",standbyAllowed);
    int ml=0;
    mlAssociationEnabled=PE_parse_boot_argn("bigsurfwifimlo",&ml,sizeof(ml)) && ml==1;
    setProperty("MlAssociationEnabled",mlAssociationEnabled);
    publishStandbyProperties();
    setLinkStatus(kIONetworkLinkValid);
    if(moduleStart() && topResetSysctlGate.registerController(this))
        sysctl_register_oid(&sysctl__debug_bigsurfwifi_top_reset);
    interface->registerService();registerService();return true;
}
bool BigSurfWiFi::configureInterface(IONetworkInterface *network) {
    if(!IOEthernetController::configureInterface(network) || !mld)return false;
    auto *data=OSDynamicCast(IONetworkData,network->getParameter(kIONetworkStatsKey));
    if(!data)return false;
    // IONetworkData exposes a const view of the statistics buffer; this
    // controller owns and updates its network statistics through net80211.
    mld->com()->ic_if.netStat=const_cast<IONetworkStats *>(static_cast<const IONetworkStats *>(data->getBuffer()));
    return true;
}
IOReturn BigSurfWiFi::attachAction(OSObject *owner,void *,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    if(!self || !self->mld || !self->pci || !self->workloop || self->stopping())return kIOReturnNotReady;
    if(!self->stackBound) {
        if(!StackRuntime::bind(self,self->workloop,self->gate))return kIOReturnExclusiveAccess;
        self->stackBound=true;
    }
    if(self->mld->attach(self,self->pci,self->workloop,self->getPropertyTable()))return kIOReturnSuccess;
    StackRuntime::drain(self);self->mld->detach();StackRuntime::unbind(self);self->stackBound=false;
    return kIOReturnIOError;
}
IOReturn BigSurfWiFi::detachAction(OSObject *owner,void *,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    if(!self)return kIOReturnBadArgument;
    if(self->stackBound)StackRuntime::drain(self);
    if(self->mld)self->mld->detach();
    if(self->stackBound){StackRuntime::unbind(self);self->stackBound=false;}
    return kIOReturnSuccess;
}
IOReturn BigSurfWiFi::enableAction(OSObject *owner,void *,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    if(!self || self->stopping() || !self->mld)return kIOReturnOffline;
    return self->mld->enable()==bigsurf::Error::None?kIOReturnSuccess:kIOReturnIOError;
}
IOReturn BigSurfWiFi::disableAction(OSObject *owner,void *,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);if(!self || !self->mld)return kIOReturnOffline;
    self->mld->disable();self->setLinkStatus(kIONetworkLinkValid);return kIOReturnSuccess;
}
IOReturn BigSurfWiFi::enable(IONetworkInterface *) {return gate?gate->runAction(enableAction):kIOReturnNotReady;}
IOReturn BigSurfWiFi::disable(IONetworkInterface *) {return gate?gate->runAction(disableAction):kIOReturnNotReady;}
IOReturn BigSurfWiFi::topResetAction(OSObject *owner,void *resultOut,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    auto *out=static_cast<bigsurf::Error *>(resultOut);
    if(!out)return kIOReturnBadArgument;
    if(!self || self->stopping() || !self->mld){*out=bigsurf::Error::DeviceGone;return kIOReturnOffline;}
    *out=self->mld->requestTopReset();
    return kIOReturnSuccess;
}
bigsurf::Error BigSurfWiFi::requestTopReset() {
    if(!gate || stopping())return bigsurf::Error::DeviceGone;
    bigsurf::Error result=bigsurf::Error::DeviceGone;
    if(gate->runAction(topResetAction,&result)!=kIOReturnSuccess)return bigsurf::Error::DeviceGone;
    return result;
}
// #947: two power states, as itlwm (pm.cpp:110-127). IONetworkController
// calls registerWithPolicyMaker before the interface attaches.
IOReturn BigSurfWiFi::registerWithPolicyMaker(IOService *policyMaker) {
    static IOPMPowerState states[2]={
        {1,0,0,0,0,0,0,0,0,0,0,0},
        {1,kIOPMDeviceUsable,kIOPMPowerOn,kIOPMPowerOn,0,0,0,0,0,0,0,0}};
    return policyMaker?policyMaker->registerPowerDriver(this,states,2):kIOReturnBadArgument;
}
void BigSurfWiFi::publishStandbyProperties() {
    setProperty("StandbyHeld",standby.pciState.restoreDue);
    setProperty("StandbyPMCSR",standby.pciState.pmcsr,16);
    setProperty("StandbyReleases",standby.releases,32);
    setProperty("StandbyRestores",standby.restores,32);
    setProperty("StandbyFailures",standby.failures,32);
}
namespace {
struct WifiMldPowerOps {
    BigSurfWiFi *self;
    bool asleep() const {return self->backend()->asleep();}
    bool powerDown() {
        const bool stopped=self->backend()->powerDown();
        IOLog("BigSurfWiFi: power down: watchdog, state, tx, roam, poll and dispatch timers cancelled; firmware stopped, DMA %s\n",
              stopped?"stopped":"stop NOT acknowledged");
        return stopped;
    }
    void powerUp() {
        self->backend()->powerUp();
        IOLog("BigSurfWiFi: power up: firmware restart follows\n");
    }
    void publishLinkDown() {self->setLinkStatus(kIONetworkLinkValid);}
};
}
IOReturn BigSurfWiFi::powerAction(OSObject *owner,void *on,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    if(!self || !self->mld || !self->pci)return kIOReturnOffline;
    self->standby.systemAwake=on!=nullptr;
    WifiMldPowerOps ops{self};
    const bool ok=self->standby.reconcile(ops,*self->pci,on!=nullptr,[](unsigned ms){IOSleep(ms);});
    self->publishStandbyProperties();
    return ok?kIOReturnSuccess:kIOReturnIOError;
}
IOReturn BigSurfWiFi::standbyAction(OSObject *owner,void *active,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    if(!self || !self->mld || !self->pci || self->stopping())return kIOReturnOffline;
    self->standby.standbyActive=active!=nullptr;
    WifiMldPowerOps ops{self};
    const bool ok=self->standby.reconcile(ops,*self->pci,false,[](unsigned ms){IOSleep(ms);});
    self->publishStandbyProperties();
    IOLog("BigSurfWiFi: standby %s: ok=%d d3hot=%d pmcsr=0x%04x releases=%u restores=%u failures=%u\n",
          active?"enter":"exit",ok,self->standby.pciState.restoreDue,self->standby.pciState.pmcsr,
          self->standby.releases,self->standby.restores,self->standby.failures);
    return ok?kIOReturnSuccess:kIOReturnIOError;
}
IOReturn BigSurfWiFi::teardownStandbyAction(OSObject *owner,void *,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);
    if(!self || !self->pci)return kIOReturnOffline;
    const bool ok=self->standby.teardown(*self->pci,[](unsigned ms){IOSleep(ms);});
    self->publishStandbyProperties();
    return ok?kIOReturnSuccess:kIOReturnIOError;
}
// Called on BigSurfPower's standbyGate thread at each standby interval edge (StandbyPeer.hpp, #1052).
// Synchronizes against stop() through topResetSysctlGate and runs under gate so 00:14.3 is already in
// PCI D3hot before PEPD._DSM and entry boundary sampling, and back in D0 on exit.
IOReturn BigSurfWiFi::callPlatformFunction(const OSSymbol *functionName,bool waitForFunction,
                                           void *param1,void *param2,void *param3,void *param4) {
    if(!functionName || !functionName->isEqualTo(bsp::StandbyPeerFunction))
        return IOEthernetController::callPlatformFunction(functionName,waitForFunction,param1,param2,param3,param4);
    if(!standbyAllowed)return kIOReturnUnsupported;
    if(!gate || !topResetSysctlGate.beginCall(this))return kIOReturnNotReady;
    const IOReturn rc=gate->runAction(standbyAction,param1);
    topResetSysctlGate.endCall();
    return rc;
}
// Runs synchronously on the gate, so the firmware and DMA are stopped when
// this returns, before the root domain writes the hibernation image.
IOReturn BigSurfWiFi::setPowerState(unsigned long state,IOService *) {
    if(gate && !stopping())gate->runAction(powerAction,reinterpret_cast<void *>(static_cast<uintptr_t>(state!=0)));
    return kIOPMAckImplied;
}
IOReturn BigSurfWiFi::getHardwareAddress(IOEthernetAddress *address) {
    if(!address || !mld)return kIOReturnNotReady;memcpy(address->bytes,mld->com()->ic_myaddr,6);return kIOReturnSuccess;
}
// Without an IOOutputQueue the interface returns outputPacket's value to the
// stack as the errno: kIOReturnOutputDropped is 1 (kIOOutputStatusDropped,
// IOOutputQueue.h), i.e. EPERM, which aborts a TCP connection (kit105). Like
// mac80211, a refused packet is freed and counted and the call still
// reports acceptance, so TCP sees a loss and retransmits.
IOReturn BigSurfWiFi::outputAction(OSObject *owner,void *argument,void *,void *,void *) {
    auto *self=OSDynamicCast(BigSurfWiFi,owner);mbuf_t packet=static_cast<mbuf_t>(argument);
    if(!self || !self->mld || self->stopping())return kIOReturnNotReady;
    // ifq_enqueue reports success even when IOPacketQueue drops a packet at
    // capacity (2048, net80211 if_attach), so the bound is checked first.
    auto *queue=&self->mld->com()->ic_if.if_snd;
    if(!self->mld->acceptOutput(ifq_len(queue)))return kIOReturnNotReady;
    ifq_enqueue(queue,packet);
    self->mld->com()->ic_if.if_start(&self->mld->com()->ic_if);return kIOReturnSuccess;
}
UInt32 BigSurfWiFi::outputPacket(mbuf_t packet,void *) {
    if(!packet)return kIOReturnOutputSuccess;
    if(!gate || stopping()){freePacket(packet);return kIOReturnOutputSuccess;}
    if(gate->runAction(outputAction,packet)!=kIOReturnSuccess)freePacket(packet);
    return kIOReturnOutputSuccess;
}
// Every link report of the driver passes through here: ItlMld's association,
// roam, disconnect and firmware-restart paths call it through their
// IOEthernetController pointer, and start, disable and power-down call it
// directly. The first call comes from start, before the interface has an
// ifnet.
//
// A report without a medium gets the selected one (kIOMediumEthernetAuto,
// set in start), because the medium type is what gives en0 a link quality.
// IONetworkingFamily 25G241: IONetworkController::setLinkStatus copies
// medium->getType() into IONetworkLinkEventData.linkType, 0 without a
// medium, and IOEthernetInterface::inputEvent calls ifnet_set_link_quality
// only when that type is IFM_ETHER, with 100 (IFNET_LQM_THRESH_GOOD) on link
// up and -2 (IFNET_LQM_THRESH_OFF) on link down. Without the medium the
// quality stays at the -2 that IONetworkInterface::attachToDataLinkLayer
// sets for a valid, inactive link, and apsd does not connect to APNs over an
// interface whose quality is off (#1042). The family also takes the link
// speed from the medium (54 Mbit/s) when the caller passes 0.
//
// itlwm passes getCurrentMedium() on link up only (ieee80211_set_link_state,
// itl80211/openbsd/net80211/ieee80211_proto.c), so its quality stays good
// after the link drops. Link down carries the medium here as well, and the
// family sets the quality back to off.
bool BigSurfWiFi::setLinkStatus(UInt32 status,const IONetworkMedium *medium,UInt64 speed,OSData *data) {
    if(status&kIONetworkLinkActive) {
        if(!mld || !mld->authorized())status&=~kIONetworkLinkActive;
    }
    if(!medium)medium=getSelectedMedium();
    return IOEthernetController::setLinkStatus(status,medium,speed,data);
}
IOReturn BigSurfWiFi::setPromiscuousMode(IOEnetPromiscuousMode mode) {return mode==kIOEnetPromiscuousModeOff?kIOReturnSuccess:kIOReturnUnsupported;}
IOReturn BigSurfWiFi::setMulticastMode(IOEnetMulticastMode){return kIOReturnSuccess;} // MAC filter accepts all groups; host filters membership.
void BigSurfWiFi::stop(IOService *provider) {
    if(topResetSysctlGate.stopController(this))
        sysctl_unregister_oid(&sysctl__debug_bigsurfwifi_top_reset);
    if(gate)gate->runAction(teardownStandbyAction);
    else if(pci)standby.teardown(*pci);
    if(gate)gate->runAction(disableAction);
    // Detach stack/transport and drain every compatibility timeout while the
    // interface and gate are still alive. No callback may see a freed interface.
    if(mld){if(gate)gate->runAction(detachAction);else mld->detach();mld->release();mld=nullptr;}
    if(attached && interface){detachInterface(interface);attached=false;interface=nullptr;}
    if(gate){workloop->removeEventSource(gate);gate->release();gate=nullptr;}
    IOEthernetController::stop(provider);
}
void BigSurfWiFi::free() {
    if(mld){if(gate)gate->runAction(detachAction);else mld->detach();mld->release();mld=nullptr;}
    if(gate){if(workloop)workloop->removeEventSource(gate);gate->release();gate=nullptr;}
    if(workloop){workloop->release();workloop=nullptr;}
    IOEthernetController::free();
}
