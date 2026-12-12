// SPDX-License-Identifier: GPL-3.0-or-later
#include "NativePen.hpp"
#include "Compatibility/IOHITabletPointer.h"
#include <IOKit/IOBufferMemoryDescriptor.h>

OSDefineMetaClassAndStructors(BigSurfNativePen,IOHIDDevice);
OSDefineMetaClassAndStructors(BigSurfVirtualPointerBridge,IOHIDDevice);

// A user client is the session helper: the system's own HID clients are kernel
// IOHIDInterface objects, and the vendor usage keeps generic drivers away.
static bool isHelper(const IOService *client){return client&&client->metaCast("IOHIDLibUserClient");}

bool BigSurfPointerChannel::init(IOHIDDevice *device) {
    owner=device;
    ackLock=IOLockAlloc();
    return ackLock!=nullptr;
}

void BigSurfPointerChannel::free() {
    if(ackLock){IOLockFree(ackLock);ackLock=nullptr;}
    owner=nullptr;
}

void BigSurfPointerChannel::kickAck() {
    if(!ackLock)return;
    IOLockLock(ackLock);
    if(ackKick&&ackTarget)ackKick(ackTarget);
    IOLockUnlock(ackLock);
}

void BigSurfPointerChannel::helperOpened(const IOService *client) {
    if(isHelper(client)){
        __atomic_add_fetch(&helpers,1,__ATOMIC_RELEASE);
        if(owner)owner->setProperty("PenHelperOpen",true);
    }
}

void BigSurfPointerChannel::helperClosed(const IOService *client) {
    // IOService::close calls handleClose only for a client handleIsOpen accepted.
    if(isHelper(client)&&__atomic_load_n(&helpers,__ATOMIC_ACQUIRE)&&!__atomic_sub_fetch(&helpers,1,__ATOMIC_RELEASE)) {
        __atomic_store_n(&pointerRoute,0,__ATOMIC_RELEASE);
        __atomic_add_fetch(&routeGen,1,__ATOMIC_ACQ_REL);
        if(owner){owner->setProperty("PenHelperOpen",false);owner->setProperty("TouchPointerHelperRoute",false);}
        // Wake the touch endpoint immediately so held presses release or drop without waiting for a timeout.
        kickAck();
    }
}

void BigSurfPointerChannel::emitPointer(const BigSurfPen::TouchPointer &pointer,UInt32 number) {
    if(!owner)return;
    UInt8 bytes[BigSurfPen::reportSize];BigSurfPen::encodePointer(bytes,pointer,number);
    auto report=IOBufferMemoryDescriptor::withBytes(bytes,sizeof(bytes),kIODirectionNone);
    if(report){owner->handleReport(report,kIOHIDReportTypeInput);report->release();}
}

IOReturn BigSurfPointerChannel::setRouteReport(IOMemoryDescriptor *in,IOHIDReportType type,IOOptionBits options) {
    UInt8 bytes[BigSurfPen::reportSize];bool helper=false;UInt32 ack=0;
    if(!in||!ackLock||type!=kIOHIDReportTypeOutput||(options&255)!=BigSurfPen::routeReport||in->getLength()!=sizeof(bytes)||
       in->readBytes(0,bytes,sizeof(bytes))!=sizeof(bytes)||!BigSurfPen::decodeRoute(bytes,sizeof(bytes),helper,ack))
        return kIOReturnBadArgument;
    const bool was=__atomic_exchange_n(&pointerRoute,helper?1u:0u,__ATOMIC_ACQ_REL)!=0;
    if(was!=helper) {
        __atomic_add_fetch(&routeGen,1,__ATOMIC_ACQ_REL);
        if(owner)owner->setProperty("TouchPointerHelperRoute",helper);
    }
    if(ack)__atomic_store_n(&pointerAcked,ack,__ATOMIC_RELEASE);
    // The touch endpoint takes the route change or acknowledgement on its own work loop.
    kickAck();
    return kIOReturnSuccess;
}

void BigSurfPointerChannel::setAckTarget(OSObject *target,void (*kick)(OSObject *)) {
    if(!ackLock)return;
    IOLockLock(ackLock);ackTarget=target;ackKick=kick;IOLockUnlock(ackLock);
}

// ---- BigSurfNativePen ---------------------------------------------------------------

bool BigSurfNativePen::handleStart(IOService *provider) {
    if(!IOHIDDevice::handleStart(provider))return false;
    lock=IOLockAlloc();
    if(!lock||!channel.init(this))return false;
    deviceID=IOHITabletPointer::generateDeviceID();tabletID=IOHITablet::generateTabletID();
    BigSurfPen::encode(latest,BigSurfTouch::Pen{},0,deviceID,tabletID);
    setProperty("BigSurfPenBridge",true);setProperty("HIDDefaultBehavior",false);
    setProperty("TouchPointerHelperRoute",false);return true;
}

bool BigSurfNativePen::handleOpen(IOService *client,IOOptionBits options,void *argument) {
    if(!IOHIDDevice::handleOpen(client,options,argument))return false;
    channel.helperOpened(client);
    return true;
}

void BigSurfNativePen::handleClose(IOService *client,IOOptionBits options) {
    channel.helperClosed(client);
    IOHIDDevice::handleClose(client,options);
}

void BigSurfNativePen::emit(BigSurfTouch::Pen pen,AbsoluteTime time) {
    if(!lock)return;UInt8 bytes[BigSurfPen::reportSize];
    IOLockLock(lock);BigSurfPen::encode(latest,pen,++sequence,deviceID,tabletID);bcopy(latest,bytes,sizeof(bytes));IOLockUnlock(lock);
    auto report=IOBufferMemoryDescriptor::withBytes(bytes,sizeof(bytes),kIODirectionNone);
    if(report){handleReportWithTime(time,report,kIOHIDReportTypeInput);report->release();}
}

IOReturn BigSurfNativePen::setReport(IOMemoryDescriptor *in,IOHIDReportType type,IOOptionBits options) {
    return channel.setRouteReport(in,type,options);
}

IOReturn BigSurfNativePen::newReportDescriptor(IOMemoryDescriptor **out) const {
    static const UInt8 bytes[]={0x06,0x00,0xff,0x0a,0x84,0x05,0xa1,1,0x85,1,
        0x09,1,0x15,0,0x26,0xff,0,0x75,8,0x95,31,0x81,2,
        0x85,2,0x09,2,0x15,0,0x26,0xff,0,0x75,8,0x95,31,0x81,2,   // #688 touch pointer
        0x85,3,0x09,3,0x15,0,0x26,0xff,0,0x75,8,0x95,31,0x91,2,   // #688 helper route
        0xc0};
    if(!out)return kIOReturnBadArgument;
    *out=IOBufferMemoryDescriptor::withBytes(bytes,sizeof(bytes),kIODirectionNone);
    return *out?kIOReturnSuccess:kIOReturnNoMemory;
}

IOReturn BigSurfNativePen::getReport(IOMemoryDescriptor *out,IOHIDReportType type,IOOptionBits options) {
    if(!lock||!out||type!=kIOHIDReportTypeInput||(options&255)!=1||out->getLength()!=sizeof(latest))return kIOReturnBadArgument;
    UInt8 bytes[sizeof(latest)];IOLockLock(lock);bcopy(latest,bytes,sizeof(bytes));IOLockUnlock(lock);
    return out->writeBytes(0,bytes,sizeof(bytes))==sizeof(bytes)?kIOReturnSuccess:kIOReturnNoSpace;
}

void BigSurfNativePen::free() {
    if(lock){IOLockFree(lock);lock=nullptr;}
    channel.free();
    IOHIDDevice::free();
}

OSString *BigSurfNativePen::newTransportString() const{return OSString::withCString("BigSurf");}
OSString *BigSurfNativePen::newProductString() const{return OSString::withCString("BigSurf Pen Event Bridge");}
OSNumber *BigSurfNativePen::newVendorIDNumber() const{return OSNumber::withNumber(0x04f3,16);}
OSNumber *BigSurfNativePen::newProductIDNumber() const{return OSNumber::withNumber(0x4374,16);}

// ---- BigSurfVirtualPointerBridge ----------------------------------------------------

// Runs on BigSurfVirtualTouch::start's thread during attach/start; may sleep.
bool BigSurfVirtualPointerBridge::handleStart(IOService *provider) {
    if(!IOHIDDevice::handleStart(provider))return false;
    if(!channel.init(this))return false;
    setProperty("BigSurfVirtualTouchBridge",true);
    setProperty("HIDDefaultBehavior",false);
    setProperty("TouchPointerHelperRoute",false);
    return true;
}

// Runs under IOService's open lock when IOHIDManager / bigsurf-pen-session opens the device.
bool BigSurfVirtualPointerBridge::handleOpen(IOService *client,IOOptionBits options,void *argument) {
    if(!IOHIDDevice::handleOpen(client,options,argument))return false;
    channel.helperOpened(client);
    return true;
}

// Runs under IOService's open lock when a client closes or exits.
void BigSurfVirtualPointerBridge::handleClose(IOService *client,IOOptionBits options) {
    channel.helperClosed(client);
    IOHIDDevice::handleClose(client,options);
}

// Runs on the user-client caller's thread when bigsurf-pen-session writes report 3.
IOReturn BigSurfVirtualPointerBridge::setReport(IOMemoryDescriptor *in,IOHIDReportType type,IOOptionBits options) {
    return channel.setRouteReport(in,type,options);
}

IOReturn BigSurfVirtualPointerBridge::newReportDescriptor(IOMemoryDescriptor **out) const {
    static const UInt8 bytes[]={0x06,0x00,0xff,0x0a,0x84,0x05,0xa1,1,
        0x85,2,0x09,2,0x15,0,0x26,0xff,0,0x75,8,0x95,31,0x81,2,   // #814 bound-display touch pointer
        0x85,3,0x09,3,0x15,0,0x26,0xff,0,0x75,8,0x95,31,0x91,2,   // #814 helper route and sequence ack
        0xc0};
    if(!out)return kIOReturnBadArgument;
    *out=IOBufferMemoryDescriptor::withBytes(bytes,sizeof(bytes),kIODirectionNone);
    return *out?kIOReturnSuccess:kIOReturnNoMemory;
}

IOReturn BigSurfVirtualPointerBridge::getReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) {
    return kIOReturnUnsupported;
}

void BigSurfVirtualPointerBridge::free() {
    channel.free();
    IOHIDDevice::free();
}

OSString *BigSurfVirtualPointerBridge::newTransportString() const{return OSString::withCString("BigSurf");}
OSString *BigSurfVirtualPointerBridge::newProductString() const{return OSString::withCString("BigSurf Virtual Touch Pointer Bridge");}
OSNumber *BigSurfVirtualPointerBridge::newVendorIDNumber() const{return OSNumber::withNumber(0xffff,16);}
OSNumber *BigSurfVirtualPointerBridge::newProductIDNumber() const{return OSNumber::withNumber(0x0002,16);}
