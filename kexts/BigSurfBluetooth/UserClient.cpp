// SPDX-License-Identifier: GPL-2.0-or-later
#include "UserClient.hpp"
#include "BigSurfBluetooth.hpp"
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
OSDefineMetaClassAndStructors(BigSurfBTUserClient,IOUserClient)
bool BigSurfBTUserClient::initWithTask(task_t task,void *security,UInt32 type,OSDictionary *properties) {
    if (type!=bigsurfbt::ABIVersion || clientHasPrivilege(task,kIOClientPrivilegeAdministrator)!=kIOReturnSuccess) return false;
    if (!IOUserClient::initWithTask(task,security,type,properties)) return false;
    lock=IOLockAlloc(); if (!lock) return false;
    queue=IOSharedDataQueue::withCapacity(1024*1024);
    return queue!=nullptr;
}
bool BigSurfBTUserClient::start(IOService *service) {
    provider=OSDynamicCast(BigSurfBluetooth,service);
    if (!provider || !IOUserClient::start(service)) { provider=nullptr; return false; }
    provider->retain(); return true;
}
void BigSurfBTUserClient::closeBinding() {
    if (!lock) return;
    IOLockLock(lock); closed=true; const bool detach=bound; bound=false; IOLockUnlock(lock);
    if (detach && provider) provider->unbindConsumer(this);
}
IOReturn BigSurfBTUserClient::clientClose() { closeBinding(); terminate(); return kIOReturnSuccess; }
void BigSurfBTUserClient::stop(IOService *service) { closeBinding(); IOUserClient::stop(service); }
void BigSurfBTUserClient::free() {
    if (queue) { queue->release(); queue=nullptr; }
    if (provider) { provider->release(); provider=nullptr; }
    if (lock) { IOLockFree(lock); lock=nullptr; }
    IOUserClient::free();
}
bool BigSurfBTUserClient::enqueue(const bigsurfbt::RecordHeader &header,const uint8_t *data) {
    if (header.length>bigsurfbt::MaxPacket || (header.length && !data)) return false;
    // Scratch is allocated per notification instead of placing a large packet
    // on the kernel stack. The queue copies the complete record before return.
    const size_t size=sizeof(header)+header.length;
    auto *record=static_cast<uint8_t *>(IOMalloc(size));
    if(record) { memcpy(record,&header,sizeof(header));if(header.length)memcpy(record+sizeof(header),data,header.length); }
    IOLockLock(lock);
    const bool result=!closed && !overflow && record && queue->enqueue(record,static_cast<UInt32>(size));
    const bool report=!result && !closed && !overflow;
    const bool allocated=record!=nullptr;
    if(report)overflow=true;
    IOLockUnlock(lock);
    if(record)IOFree(record,size);
    // Losing a generation/state notification is as fatal as losing a packet.
    // Report once: teardown itself publishes state and must not enqueue another
    // teardown forever when the same queue is already unusable.
    if(report) {
        setProperty(allocated?"PacketQueueOverflow":"PacketQueueAllocationFailed",true);
        if(provider)provider->transportFailed(allocated?kIOReturnNoSpace:kIOReturnNoMemory);
    }
    return result;
}
bool BigSurfBTUserClient::receive(OSObject *object,uint64_t generation,bigsurfbt::PacketType type,const uint8_t *data,size_t size) {
    auto *client=OSDynamicCast(BigSurfBTUserClient,object); if (!client) return false;
    bigsurfbt::RecordHeader record; record.kind=bigsurfbt::RecordKind::Packet;
    record.generation=generation; record.type=static_cast<uint32_t>(type); record.length=static_cast<uint32_t>(size);
    if (client->enqueue(record,data)) return true;
    // closeBinding marks closed before detaching. A retained callback racing
    // that window discards its packet, rather than faulting the transport.
    IOLockLock(client->lock); const bool closed=client->closed; IOLockUnlock(client->lock);
    return closed;
}
void BigSurfBTUserClient::complete(OSObject *object,uint64_t generation,uint64_t token,IOReturn result) {
    auto *client=OSDynamicCast(BigSurfBTUserClient,object); if (!client) return;
    bigsurfbt::RecordHeader record; record.kind=bigsurfbt::RecordKind::TXComplete;
    record.generation=generation; record.token=token; record.status=static_cast<uint32_t>(result);
    client->enqueue(record,nullptr);
}
void BigSurfBTUserClient::changed(OSObject *object,const bigsurfbt::Status &status) {
    auto *client=OSDynamicCast(BigSurfBTUserClient,object); if (!client) return;
    bigsurfbt::RecordHeader record; record.kind=bigsurfbt::RecordKind::StateChanged;
    record.generation=status.generation; record.type=static_cast<uint32_t>(status.state); record.status=status.lastError;
    client->enqueue(record,nullptr);
}
IOReturn BigSurfBTUserClient::registerNotificationPort(mach_port_t port,UInt32 type,io_user_reference_t) {
    if (type || !queue) return kIOReturnBadArgument;
    IOLockLock(lock); if (closed) { IOLockUnlock(lock); return kIOReturnOffline; }
    queue->setNotificationPort(port); IOLockUnlock(lock); return kIOReturnSuccess;
}
IOReturn BigSurfBTUserClient::clientMemoryForType(UInt32 type,IOOptionBits *options,IOMemoryDescriptor **memory) {
    if (type || !options || !memory || !queue) return kIOReturnBadArgument;
    IOLockLock(lock); if (closed) { IOLockUnlock(lock); return kIOReturnOffline; }
    *options=0; *memory=queue->getMemoryDescriptor();
    if (*memory) (*memory)->retain();
    IOLockUnlock(lock); return *memory ? kIOReturnSuccess : kIOReturnNoMemory;
}
IOReturn BigSurfBTUserClient::externalMethod(uint32_t selector,IOExternalMethodArguments *arguments,IOExternalMethodDispatch *,OSObject *,void *) {
    if (!provider || !arguments) return kIOReturnBadArgument;
    IOLockLock(lock); const bool unavailable=closed || overflow; IOLockUnlock(lock);
    if (unavailable) return kIOReturnOffline;
    if (arguments->scalarInputCount || arguments->scalarOutputCount || arguments->structureInputDescriptor || arguments->structureOutputDescriptor || arguments->asyncReferenceCount) return kIOReturnBadArgument;
    if (selector==0) {
        if (arguments->structureInputSize || !arguments->structureOutput || arguments->structureOutputSize!=sizeof(bigsurfbt::Status)) return kIOReturnBadArgument;
        bigsurfbt::Status status; const auto result=provider->readStatus(status);
        if (result==kIOReturnSuccess) memcpy(arguments->structureOutput,&status,sizeof(status));
        return result;
    }
    if (arguments->structureOutputSize) return kIOReturnBadArgument;
    if (selector==1) {
        if (arguments->structureInputSize) return kIOReturnBadArgument;
        const bigsurfbt::Consumer consumer={this,receive,complete,changed};
        const auto result=provider->bindConsumer(consumer);
        IOLockLock(lock); const bool raced=closed; if (result==kIOReturnSuccess && !raced) bound=true; IOLockUnlock(lock);
        if (result==kIOReturnSuccess && raced) { provider->unbindConsumer(this); return kIOReturnOffline; }
        return result;
    }
    if (selector==2) {
        if (!arguments->structureInput || arguments->structureInputSize<sizeof(bigsurfbt::SubmitHeader)) return kIOReturnBadArgument;
        bigsurfbt::SubmitHeader header; memcpy(&header,arguments->structureInput,sizeof(header));
        if (header.length>bigsurfbt::MaxPacket || arguments->structureInputSize!=sizeof(header)+header.length) return kIOReturnBadArgument;
        return provider->submitPacket(this,header,static_cast<const uint8_t *>(arguments->structureInput)+sizeof(header));
    }
    if (selector==3) {
        if (arguments->structureInputSize!=sizeof(uint32_t) || !arguments->structureInput) return kIOReturnBadArgument;
        uint32_t on=0; memcpy(&on,arguments->structureInput,sizeof(on)); if (on>1) return kIOReturnBadArgument;
        return provider->requestPower(on!=0);
    }
    return kIOReturnUnsupported;
}
