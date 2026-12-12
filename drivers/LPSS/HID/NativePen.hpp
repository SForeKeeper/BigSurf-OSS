// SPDX-License-Identifier: GPL-3.0-or-later
// Private vendor-usage IOHIDDevice bridges consumed by bigsurf-pen-session.
//
// BigSurfNativePen serves the built-in panel's pen stream (report 1) and panel touch
// pointer handoff (reports 2 and 3). BigSurfVirtualPointerBridge serves the second
// report-2/report-3 channel for BigSurfVirtualTouch without publishing BigSurfNativePen's
// OSMetaClass or BigSurfPenBridge property (#688, #814).
#pragma once
#include "PenWire.hpp"
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLocks.h>

// Shared report-2 output and report-3 route/acknowledgement state for one bridge
// channel. Open/close counts are updated under IOService's open lock; ackLock orders
// acknowledgement/route kicks and is never acquired under BigSurfNativeTouch::eventLock.
class BigSurfPointerChannel {
    IOHIDDevice *owner=nullptr;
    UInt32 helpers=0,pointerRoute=0,pointerAcked=0,routeGen=0;
    IOLock *ackLock=nullptr;
    void (*ackKick)(OSObject *)=nullptr;
    OSObject *ackTarget=nullptr;
    void kickAck();
public:
    bool init(IOHIDDevice *device);
    void free();
    void helperOpened(const IOService *client);
    void helperClosed(const IOService *client);
    bool helperOpen() const {return __atomic_load_n(&helpers,__ATOMIC_ACQUIRE)!=0;}
    bool pointerViaHelper() const {return helperOpen()&&__atomic_load_n(&pointerRoute,__ATOMIC_ACQUIRE)!=0;}
    UInt32 lastPointerAck() const {return __atomic_load_n(&pointerAcked,__ATOMIC_ACQUIRE);}
    UInt32 routeGeneration() const {return __atomic_load_n(&routeGen,__ATOMIC_ACQUIRE);}
    void emitPointer(const BigSurfPen::TouchPointer &,UInt32 number);
    IOReturn setRouteReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits);
    void setAckTarget(OSObject *,void (*)(OSObject *));
};

class BigSurfNativePen : public IOHIDDevice {
    OSDeclareDefaultStructors(BigSurfNativePen);
    IOLock *lock=nullptr;
    UInt8 latest[BigSurfPen::reportSize]{};
    UInt32 sequence=0;UInt16 deviceID=0,tabletID=0;
    BigSurfPointerChannel channel{};
public:
    BigSurfPointerChannel *pointerChannel() {return &channel;}
    bool handleOpen(IOService *,IOOptionBits,void *) override;
    void handleClose(IOService *,IOOptionBits) override;
    bool helperOpen() const {return channel.helperOpen();}
    bool pointerViaHelper() const {return channel.pointerViaHelper();}
    void emitPointer(const BigSurfPen::TouchPointer &p,UInt32 number) {channel.emitPointer(p,number);}
    UInt32 lastPointerAck() const {return channel.lastPointerAck();}
    void setAckTarget(OSObject *target,void (*kick)(OSObject *)) {channel.setAckTarget(target,kick);}
    IOReturn setReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override;
    bool handleStart(IOService *) override;
    void free() override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **) const override;
    IOReturn getReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override;
    OSString *newTransportString() const override;
    OSString *newProductString() const override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
    void emit(BigSurfTouch::Pen,AbsoluteTime);
};

// Dedicated report-2/report-3 HID bridge under BigSurfVirtualTouch (#814). Kept as a
// sibling IOHIDDevice subclass rather than a BigSurfNativePen subclass so Ace's physical
// pen-bridge lookup (IOServiceMatching("BigSurfNativePen")) never matches the virtual
// touch channel.
class BigSurfVirtualPointerBridge : public IOHIDDevice {
    OSDeclareDefaultStructors(BigSurfVirtualPointerBridge);
    BigSurfPointerChannel channel{};
public:
    BigSurfPointerChannel *pointerChannel() {return &channel;}
    bool handleOpen(IOService *,IOOptionBits,void *) override;
    void handleClose(IOService *,IOOptionBits) override;
    IOReturn setReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override;
    bool handleStart(IOService *) override;
    void free() override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **) const override;
    IOReturn getReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override;
    OSString *newTransportString() const override;
    OSString *newProductString() const override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
};
