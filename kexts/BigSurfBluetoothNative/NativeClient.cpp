// SPDX-License-Identifier: GPL-2.0-or-later
#include "NativeClient.hpp"
#include "NativeInterface.hpp"
#include "NativeAdapter.hpp"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/libkern.h>
OSDefineMetaClassAndStructors(BigSurfBTNativeIO,OSObject)
OSDefineMetaClassAndStructors(BigSurfBTNativeClient,IOUserClient)
bool BigSurfBTNativeIO::configure(BigSurfBTNativeClient *owner,IOExternalMethodArguments *arguments,bool write) {
    if (!OSObject::init() || !owner || !arguments) return false;
    client=owner; client->retain(); lock=IOLockAlloc(); if (!lock) return false;
    asynchronous=arguments->asyncWakePort!=MACH_PORT_NULL;
    if (asynchronous) {
        if (!arguments->asyncReference || arguments->asyncReferenceCount!=3 || arguments->scalarInputCount!=2 ||
            arguments->scalarInput[1]==0 || arguments->scalarInput[1]>(write?bigsurfbt::MaxPacket:65536)) return false;
        memcpy(reference,arguments->asyncReference,3*sizeof(reference[0])); ownsPort=true;
        capacity=static_cast<uint32_t>(arguments->scalarInput[1]);
        const uint64_t address=arguments->scalarInput[0];
        if (!address || address>UINT64_MAX-capacity) return false;
        memory=IOMemoryDescriptor::withAddressRange(address,capacity,write?kIODirectionOut:kIODirectionIn,client->owningTask());
        if (!memory || memory->prepare()!=kIOReturnSuccess) return false;
        prepared=true;
        if (write) {
            if (memory->readBytes(0,bytes,capacity)!=capacity) return false;
            length=capacity;
        }
    } else {
        if (arguments->asyncReferenceCount || arguments->scalarInput[0] || arguments->scalarInput[1]) return false;
        const size_t size=write?arguments->structureInputSize:arguments->structureOutputSize;
        if (!size || size>(write?bigsurfbt::MaxPacket:65536)) return false;
        capacity=static_cast<uint32_t>(size);
        if (write) {
            if (!arguments->structureInput) return false;
            memcpy(bytes,arguments->structureInput,size); length=capacity;
        }
    }
    return true;
}
void BigSurfBTNativeIO::finish(IOReturn status,uint64_t count,const uint8_t *data) {
    OSAsyncReference64 notification {}; bool send=false;
    IOLockLock(lock);
    if (done) { IOLockUnlock(lock); return; }
    if (client->closing()) { status=kIOReturnAborted; count=0; }
    if (status==kIOReturnSuccess && data) {
        if (count>capacity || count>bigsurfbt::MaxPacket) { status=kIOReturnNoSpace; count=0; }
        else if (asynchronous) {
            if (!memory || memory->writeBytes(0,data,count)!=count) { status=kIOReturnVMError; count=0; }
        } else if (data!=bytes) memcpy(bytes,data,static_cast<size_t>(count));
    }
    result=status; length=status==kIOReturnSuccess?static_cast<uint32_t>(count):0; done=true;
    if (asynchronous && ownsPort) { memcpy(notification,reference,sizeof(reference)); ownsPort=false; send=true; }
    IOLockWakeup(lock,&done,false); IOLockUnlock(lock);
    if (send) client->notify(notification,status,status==kIOReturnSuccess?count:0);
}
IOReturn BigSurfBTNativeIO::wait() {
    uint64_t deadline=0; clock_interval_to_deadline(5000,kMillisecondScale,&deadline);
    IOLockLock(lock);
    while (!done) {
        const auto reason=IOLockSleepDeadline(lock,&done,deadline,THREAD_ABORTSAFE);
        if (reason==THREAD_TIMED_OUT || reason==THREAD_INTERRUPTED) {
            if (!done) { done=true; result=reason==THREAD_TIMED_OUT?kIOReturnTimeout:kIOReturnAborted; length=0; }
        }
    }
    const auto status=result; IOLockUnlock(lock); return status;
}
void BigSurfBTNativeIO::reject() { ownsPort=false; }
void BigSurfBTNativeIO::free() {
    if (memory) { if (prepared) memory->complete(); memory->release(); memory=nullptr; }
    if (ownsPort) IOUserClient::releaseAsyncReference64(reference);
    if (lock) { IOLockFree(lock); lock=nullptr; }
    if (client) { client->release(); client=nullptr; }
    OSObject::free();
}
bool BigSurfBTNativeClient::initWithTask(task_t owner,void *security,UInt32 type,OSDictionary *properties) {
    if (type || !BigSurfBTNativeAdapter::targetBuild()) return false;
    OSObject *entitlement=copyClientEntitlement(owner,"com.apple.driver.AppleConvergedIPC.user-access");
    const bool allowed=entitlement==kOSBooleanTrue;
    if (entitlement) entitlement->release();
    if (!allowed || !IOUserClient::initWithTask(owner,security,type,properties)) return false;
    task=owner; lock=IOLockAlloc(); transitionLock=IOLockAlloc();
    return lock!=nullptr && transitionLock!=nullptr;
}
bool BigSurfBTNativeClient::start(IOService *provider) {
    interface=OSDynamicCast(BigSurfBTNativeInterface,provider);
    if (!interface || !IOUserClient::start(provider)) return false;
    adapter=interface->adapter();
    if (!adapter) return false;
    adapter->retain(); interface->retain(); return true;
}
bool BigSurfBTNativeClient::closing() {
    if (!lock) return true;
    IOLockLock(lock); const bool result=closed || !opened; IOLockUnlock(lock); return result;
}
void BigSurfBTNativeClient::closePipe(bool terminal) {
    if (!lock || !transitionLock) return;
    IOLockLock(transitionLock);
    IOLockLock(lock); if (terminal) closed=true; const bool wasOpen=opened; opened=false; IOLockUnlock(lock);
    if (wasOpen && adapter && interface) adapter->closeProtocol(interface->protocol(),this);
    IOLockUnlock(transitionLock);
}
IOReturn BigSurfBTNativeClient::clientClose() { closePipe(true); terminate(); return kIOReturnSuccess; }
void BigSurfBTNativeClient::stop(IOService *provider) { closePipe(true); IOUserClient::stop(provider); }
void BigSurfBTNativeClient::free() { if (adapter) { adapter->release(); adapter=nullptr; if (interface) interface->release(); interface=nullptr; } if (transitionLock) { IOLockFree(transitionLock); transitionLock=nullptr; } if (lock) { IOLockFree(lock); lock=nullptr; } IOUserClient::free(); }
void BigSurfBTNativeClient::notify(OSAsyncReference64 reference,IOReturn status,uint64_t count) {
    io_user_reference_t value=count;
    const auto result=sendAsyncResult64WithOptions(reference,status,&value,1,kIOUserNotifyOptionCanDrop);
    releaseAsyncReference64(reference);
    if (result!=kIOReturnSuccess) {
        const bool closingPort=closing();
        setProperty(closingPort?"NativeCompletionPortClosed":"NativeCompletionDeliveryFailed",true);
        // Closing a SCO/ACL pipe may intentionally destroy its notification
        // port before cancellation delivery. That must not reset other pipes.
        if (!closingPort && adapter) adapter->fault(result);
    }
}
IOReturn BigSurfBTNativeClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,IOExternalMethodDispatch *,OSObject *,void *) {
    if (!arguments || !adapter || !interface || interface->isInactive() || selector>=8 ||
        arguments->structureInputDescriptor || arguments->structureOutputDescriptor) return kIOReturnBadArgument;
    static const unsigned scalarInputs[]={1,0,2,2,2,1,1,1};
    static const unsigned scalarOutputs[]={0,0,0,0,2,0,0,0};
    if (arguments->scalarInputCount!=scalarInputs[selector] ||
        arguments->scalarOutputCount!=scalarOutputs[selector] ||
        (scalarInputs[selector] && !arguments->scalarInput) ||
        ((selector!=2 && selector!=4) && arguments->structureInputSize) ||
        ((selector!=3 && selector!=5) && arguments->structureOutputSize)) return kIOReturnBadArgument;
    IOLockLock(lock); const bool unavailable=closed; const bool isOpen=opened; IOLockUnlock(lock);
    if (unavailable) return kIOReturnOffline;
    const bool asynchronous=arguments->asyncWakePort!=MACH_PORT_NULL;
    if (selector==0) {
        if (arguments->scalarInputCount!=1 || !arguments->scalarInput || arguments->scalarInput[0] ||
            arguments->scalarOutputCount || arguments->structureInputSize || arguments->structureOutputSize || asynchronous) return kIOReturnBadArgument;
        IOLockLock(transitionLock);
        IOLockLock(lock); const bool alreadyOpen=opened; const bool nowClosed=closed; IOLockUnlock(lock);
        if (nowClosed) { IOLockUnlock(transitionLock); return kIOReturnOffline; }
        if (alreadyOpen) { IOLockUnlock(transitionLock); return kIOReturnSuccess; }
        const auto result=adapter->openProtocol(interface->protocol(),this);
        IOLockLock(lock); if (result==kIOReturnSuccess) opened=true; IOLockUnlock(lock);
        IOLockUnlock(transitionLock);
        return result;
    }
    if (selector==1) {
        if (arguments->scalarInputCount || arguments->scalarOutputCount || arguments->structureInputSize || arguments->structureOutputSize || asynchronous) return kIOReturnBadArgument;
        closePipe(false); return kIOReturnSuccess;
    }
    if (!isOpen) return kIOReturnNotOpen;
    if (selector==4) { setProperty("ForeignFirmwareRejected",true); return kIOReturnUnsupported; }
    if (selector==5) return kIOReturnUnsupported; // no invented Broadcom register contents
    if (selector==6 || selector==7) {
        if (arguments->scalarInputCount!=1 || !arguments->scalarInput || arguments->scalarInput[0]>1 ||
            arguments->scalarOutputCount || arguments->structureInputSize || arguments->structureOutputSize ||
            (asynchronous && (!arguments->asyncReference || arguments->asyncReferenceCount!=3))) return kIOReturnBadArgument;
        const auto result=adapter->channel(interface->protocol(),this,selector==7,static_cast<unsigned>(arguments->scalarInput[0]));
        if (asynchronous && result==kIOReturnSuccess) {
            OSAsyncReference64 reference {}; memcpy(reference,arguments->asyncReference,3*sizeof(reference[0])); notify(reference,result,0);
        }
        return result;
    }
    if (arguments->scalarInputCount!=2 || !arguments->scalarInput || arguments->scalarOutputCount ||
        (selector==2 && arguments->structureOutputSize) || (selector==3 && arguments->structureInputSize) ||
        (!asynchronous && selector==3 && !arguments->structureOutput) ||
        (asynchronous && (arguments->structureInputSize || arguments->structureOutputSize))) return kIOReturnBadArgument;
    auto *request=new BigSurfBTNativeIO;
    if (!request) return kIOReturnNoMemory;
    if (!request->configure(this,arguments,selector==2)) { request->reject(); request->release(); return kIOReturnBadArgument; }
    auto result=selector==2 ? adapter->writePacket(interface->protocol(),this,request->bytes,request->length,request) :
        adapter->readPacket(interface->protocol(),this,request);
    if (result!=kIOReturnSuccess) { request->reject(); request->release(); return result; }
    if (!asynchronous) {
        result=request->wait();
        if (result!=kIOReturnSuccess) adapter->cancelRequest(request);
        else if (selector==3) { memcpy(arguments->structureOutput,request->bytes,request->length); arguments->structureOutputSize=request->length; }
    }
    request->release(); return result;
}
