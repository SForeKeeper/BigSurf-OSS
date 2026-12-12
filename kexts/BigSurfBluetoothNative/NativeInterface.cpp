// SPDX-License-Identifier: GPL-2.0-or-later
#include "NativeInterface.hpp"
#include "NativeAdapter.hpp"
#include "NativeClient.hpp"
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSDictionary.h>
OSDefineMetaClassAndStructors(BigSurfBTNativeInterface,AppleConvergedIPCInterface)
bool BigSurfBTNativeInterface::configure(BigSurfBTNativeAdapter *adapter,unsigned protocol) {
    if (!adapter || protocol>=bigsurfbt::NativeProtocols || !BigSurfBTNativeAdapter::targetBuild()) return false;
    parent=adapter; parent->retain(); index=protocol;
    const char *names[]={"hci","acl","sco","rom"};
    setProperty("ACIPCInterfaceProtocol",names[index]);
    setProperty("NativeABITarget","25G241 x86_64");
    setProperty("BigSurfNativePacketInterface",true);
    return true;
}
bool BigSurfBTNativeInterface::start(IOService *provider) {
    if (!parent || !IOService::start(provider)) return false;
    gate=IOCommandGate::commandGate(this);
    if (!gate || parent->getWorkLoop()->addEventSource(gate)!=kIOReturnSuccess) {
        if (gate) { gate->release(); gate=nullptr; } return false;
    }
    return true; // Parent publishes only after every pipe is prepared and bound.
}
void BigSurfBTNativeInterface::stop(IOService *provider) {
    if (gate) { parent->getWorkLoop()->removeEventSource(gate); gate->release(); gate=nullptr; }
    IOService::stop(provider);
}
void BigSurfBTNativeInterface::free() { if (parent) { parent->release(); parent=nullptr; } IOService::free(); }
IOWorkLoop *BigSurfBTNativeInterface::getWorkLoop() const { return parent ? parent->getWorkLoop() : nullptr; }
bool BigSurfBTNativeInterface::matchPropertyTable(OSDictionary *table,SInt32 *score) {
    if (!table || !IOService::matchPropertyTable(table,score)) return false;
    // Automatic Apple personalities may call opaque native control internals.
    // This adapter supports the recovered userspace pipe contract only.
    if (table->getObject("CFBundleIdentifier")) return false;
    auto *protocol=OSDynamicCast(OSString,table->getObject("ACIPCInterfaceProtocol"));
    auto *ours=OSDynamicCast(OSString,getProperty("ACIPCInterfaceProtocol"));
    if (protocol && (!ours || !protocol->isEqualTo(ours))) return false;
    if (score) *score=10000;
    return true;
}
bool BigSurfBTNativeInterface::compareProp(OSDictionary *table,const OSSymbol *key) {
    if (!table || !key) return false;
    auto *requested=table->getObject(key);
    auto *actual=getProperty(key);
    return !requested || (actual && requested->isEqualTo(actual));
}
IOReturn BigSurfBTNativeInterface::newUserClient(task_t task,void *security,UInt32 type,OSDictionary *properties,IOUserClient **out) {
    if (!out || type || !parent || isInactive()) return kIOReturnBadArgument;
    *out=nullptr;
    auto *client=new BigSurfBTNativeClient;
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(task,security,type,properties) || !client->attach(this)) { client->release(); return kIOReturnNotPrivileged; }
    if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnNotReady; }
    *out=client; return kIOReturnSuccess;
}
// The compatible project userclient handles memory and requests directly. It
// never creates Apple's opaque memory-command objects. Other kernel consumers
// get explicit errors, never calls into native PANIC/opaque-field methods.
IOReturn BigSurfBTNativeInterface::prepareImageCommand(IOMemoryDescriptor *,IODMACommand **) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::finishImageCommand(IODMACommand **) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::sendImage(IODMACommand **,unsigned,void **,IOACIPCCompletion *) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::readRegister(unsigned,unsigned char *,unsigned *) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::prepareMemoryCommand(IOMemoryDescriptor *,AppleConvergedIPCIODirection,AppleConvergedIPCMemoryCommand **,bool) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::finishMemoryCommand(AppleConvergedIPCMemoryCommand **) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::write(AppleConvergedIPCMemoryCommand **,IOACIPCCompletion *) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::read(AppleConvergedIPCMemoryCommand **,uint64_t *,void **,IOACIPCCompletion *) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::abortChannel(acipcDirection,IOACIPCCompletion *) { return kIOReturnUnsupported; }
IOReturn BigSurfBTNativeInterface::startChannel(acipcDirection,IOACIPCCompletion *) { return kIOReturnUnsupported; }
IOCommandGate *BigSurfBTNativeInterface::getCommandGate() const { return gate; }
AppleConvergedIPCIOCommand *BigSurfBTNativeInterface::getIOCommand() { return nullptr; }
uint64_t BigSurfBTNativeInterface::getMaxChunkSize() const { return bigsurfbt::MaxPacket; }
IOMapper *BigSurfBTNativeInterface::getMapper() const { return nullptr; }
bool BigSurfBTNativeInterface::isSkywalkEnabled() const { return false; }
IOReturn BigSurfBTNativeInterface::mapSharedMemory(IOMemoryDescriptor *,uint16_t,ACIPCSharedMemoryOptions *,IOACIPCCompletion *) { return kIOReturnUnsupported; }
