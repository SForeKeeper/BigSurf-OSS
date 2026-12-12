// SPDX-License-Identifier: GPL-2.0-or-later
#include "NativeControl.hpp"
#include "NativeAdapter.hpp"
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
class BigSurfBTNativeControlClient : public IOUserClient {
    OSDeclareDefaultStructors(BigSurfBTNativeControlClient)
public:
    bool initWithTask(task_t,void *,UInt32,OSDictionary *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *) override;
private:
    BigSurfBTNativeControl *provider=nullptr;
    IOLock *lock=nullptr;
    IOLock *transitionLock=nullptr;
    bool opened=false,closed=false;
    void closeConnection(bool);
};
OSDefineMetaClassAndStructors(BigSurfBTNativeControl,AppleConvergedIPCControl)
OSDefineMetaClassAndStructors(BigSurfBTNativeControlClient,IOUserClient)
bool BigSurfBTNativeControl::configure(BigSurfBTNativeAdapter *adapter) {
    if (!adapter || !BigSurfBTNativeAdapter::targetBuild()) return false;
    parent=adapter; parent->retain();
    setProperty("NativeABITarget","25G241 x86_64");
    setProperty("TimeSynchronizationSupported",false);
    return true;
}
bool BigSurfBTNativeControl::start(IOService *provider) {
    if (!parent || !IOService::start(provider)) return false;
    return true; // Parent publishes only after every pipe is prepared and bound.
}
void BigSurfBTNativeControl::stop(IOService *provider) { IOService::stop(provider); }
void BigSurfBTNativeControl::free() { if (parent) { parent->release(); parent=nullptr; } IOService::free(); }
void BigSurfBTNativeControl::systemWillShutdown(IOOptionBits specifier) { IOService::systemWillShutdown(specifier); }
IOReturn BigSurfBTNativeControl::configureReport(IOReportChannelList *list,IOReportConfigureAction action,void *result,void *destination) { return IOService::configureReport(list,action,result,destination); }
IOReturn BigSurfBTNativeControl::updateReport(IOReportChannelList *list,IOReportUpdateAction action,void *result,void *destination) { return IOService::updateReport(list,action,result,destination); }
void BigSurfBTNativeControl::close(IOService *client,IOOptionBits options) { IOService::close(client,options); }
IOWorkLoop *BigSurfBTNativeControl::getWorkLoop() const { return parent?parent->getWorkLoop():nullptr; }
IOReturn BigSurfBTNativeControl::setPowerState(unsigned long,IOService *) { return kIOPMAckImplied; }
IOReturn BigSurfBTNativeControl::powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) { return kIOPMAckImplied; }
IOReturn BigSurfBTNativeControl::powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) { return kIOPMAckImplied; }
IOReturn BigSurfBTNativeControl::createDeviceFunction(bool,unsigned) { return kIOReturnUnsupported; }
bool BigSurfBTNativeControl::matchPropertyTable(OSDictionary *table,SInt32 *score) {
    return table && !table->getObject("CFBundleIdentifier") && IOService::matchPropertyTable(table,score);
}
void BigSurfBTNativeControl::linkDown(uint32_t reason) {
    // Exact native IOGeneralInterest payload: only real transport state errors.
    // No timestamp correlation or controller packet is manufactured here.
    struct ErrorRecord { uint64_t type,arg0,arg1; } record={39,reason,0};
    static_assert(sizeof(record)==24,"native interest error record");
    messageClients(0xe3ff8100,&record,sizeof(record));
}
IOReturn BigSurfBTNativeControl::newUserClient(task_t task,void *security,UInt32 type,OSDictionary *properties,IOUserClient **out) {
    if (!out || type || isInactive()) return kIOReturnBadArgument;
    *out=nullptr;
    auto *client=new BigSurfBTNativeControlClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task,security,type,properties) || !client->attach(this)) { client->release(); return kIOReturnNotPrivileged; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnNotReady; }
    *out=client; return kIOReturnSuccess;
}
bool BigSurfBTNativeControlClient::initWithTask(task_t task,void *security,UInt32 type,OSDictionary *properties) {
    if (type) return false;
    // Match the control entitlement in AppleConvergedIPCControlUserClient::initWithTask on 25G241.
    // The packet-interface entitlement is a different authorization boundary.
    auto *entitlement=copyClientEntitlement(task,"com.apple.driver.AppleConvergedIPCControl.user-access");
    const bool allowed=entitlement==kOSBooleanTrue; if (entitlement) entitlement->release();
    if (!allowed || !IOUserClient::initWithTask(task,security,type,properties)) return false;
    lock=IOLockAlloc(); transitionLock=IOLockAlloc(); return lock!=nullptr && transitionLock!=nullptr;
}
bool BigSurfBTNativeControlClient::start(IOService *service) {
    provider=OSDynamicCast(BigSurfBTNativeControl,service);
    if (!provider || !IOUserClient::start(service)) { provider=nullptr; return false; }
    provider->retain(); return true;
}
void BigSurfBTNativeControlClient::closeConnection(bool terminal) {
    if (!lock) return;
    if (!transitionLock) return;
    IOLockLock(transitionLock);
    IOLockLock(lock); if (terminal) closed=true; const bool close=opened; opened=false; IOLockUnlock(lock);
    if (close && provider) provider->close(this,0);
    IOLockUnlock(transitionLock);
}
IOReturn BigSurfBTNativeControlClient::clientClose() { closeConnection(true); terminate(); return kIOReturnSuccess; }
void BigSurfBTNativeControlClient::stop(IOService *service) { closeConnection(true); IOUserClient::stop(service); }
void BigSurfBTNativeControlClient::free() {
    if (provider) { provider->release(); provider=nullptr; }
    if (transitionLock) { IOLockFree(transitionLock); transitionLock=nullptr; }
    if (lock) { IOLockFree(lock); lock=nullptr; }
    IOUserClient::free();
}
IOReturn BigSurfBTNativeControlClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,IOExternalMethodDispatch *,OSObject *,void *) {
    if (!provider || provider->isInactive() || !arguments || selector>=5 || arguments->structureInputSize ||
        arguments->structureOutputSize || arguments->structureInputDescriptor || arguments->structureOutputDescriptor ||
        arguments->scalarOutputCount || arguments->asyncWakePort || arguments->asyncReferenceCount) return kIOReturnBadArgument;
    const unsigned counts[]={1,0,3,4,0};
    if (arguments->scalarInputCount!=counts[selector] || (counts[selector] && !arguments->scalarInput)) return kIOReturnBadArgument;
    IOLockLock(lock); const bool inactive=closed,isOpen=opened; IOLockUnlock(lock);
    if (inactive) return kIOReturnOffline;
    if (selector==0) {
        if (arguments->scalarInput[0]) return kIOReturnUnsupported;
        IOLockLock(transitionLock);
        IOLockLock(lock); const bool alreadyOpen=opened; const bool nowClosed=closed; IOLockUnlock(lock);
        if (nowClosed) { IOLockUnlock(transitionLock); return kIOReturnOffline; }
        if (alreadyOpen) { IOLockUnlock(transitionLock); return kIOReturnSuccess; }
        if (!provider->open(this)) { IOLockUnlock(transitionLock); return kIOReturnExclusiveAccess; }
        IOLockLock(lock); opened=true; IOLockUnlock(lock);
        IOLockUnlock(transitionLock);
        return kIOReturnSuccess;
    }
    if (selector==1) { closeConnection(false); return kIOReturnSuccess; }
    if (!isOpen) return kIOReturnNotOpen;
    // Native log formats and doorbell-control knobs are Apple hardware APIs.
    // The Intel backend does not claim to implement them with dummy buffers.
    return kIOReturnUnsupported;
}
