// SPDX-License-Identifier: GPL-3.0-or-later
// Based on VoodooI2CHID, Copyright (c) 2017 Alexandre Daoud.
// BigSurf bounded transport port: separate class names avoid TypeCover collisions.
#pragma once
#include "I2CHIDProtocol.hpp"
#include "../I2C/VoodooI2C/VoodooI2CDevice/VoodooI2CDeviceNub.hpp"
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <kern/thread_call.h>
constexpr UInt32 kBigSurfHIDAvailability = iokit_vendor_specific_msg(0x584);
class BigSurfI2CHIDDevice : public IOHIDDevice {
    OSDeclareDefaultStructors(BigSurfI2CHIDDevice);
    using super=IOHIDDevice;
    VoodooI2CDeviceNub *nub=nullptr;
    IOWorkLoop *loop=nullptr;
    IOCommandGate *gate=nullptr;
    IOInterruptEventSource *irq=nullptr;
    IOTimerEventSource *timer=nullptr;
    // Restarts sleep on the reset ack, which only the workloop thread delivers;
    // run them from a thread call, never from a workloop action.
    thread_call_t restartCall=nullptr;
    IOBufferMemoryDescriptor *reportDescriptor=nullptr;
    BigSurfI2CHID::ReportLengths reportLengths{}; // GET_REPORT sizes, from reportDescriptor
    UInt8 descriptor[30]{};
    UInt8 *input=nullptr;
    UInt16 inputLength=0,descriptorRegister=0;
    UInt32 activeRestarts=0;
    IOLock *peerLock=nullptr; // Keeps gate and IRQ alive across a synchronous standby edge.
    bool peerAvailable=false, standbyHeld=false, pmOn=true;
    bool hidStarted=false;
    UInt32 generation=0, irqCount=0, packets=0, errors=0, resets=0, resetAckTimeouts=0;
    bool opened=false, pmStarted=false, awake=true, ready=false, stopping=false;
    bool resetPending=false, resetDone=false;
    IOReturn resetStatus=kIOReturnNotReady;
    static void interrupted(OSObject *,IOInterruptEventSource *,int);
    static void retry(OSObject *,IOTimerEventSource *);
    static void restartThread(thread_call_param_t,thread_call_param_t);
    static IOReturn retryGated(OSObject *,void *,void *,void *,void *);
    void sleepCommand();
    static IOReturn initialize(OSObject *,void *,void *,void *,void *);
    static IOReturn standbyPower(OSObject *,void *,void *,void *,void *);
    static IOReturn power(OSObject *,void *,void *,void *,void *);
    static IOReturn exchange(OSObject *,void *,void *,void *,void *);
    static IOReturn shutdown(OSObject *,void *,void *,void *,void *);
    IOReturn restart();
    IOReturn restartImpl();
    void receive();
    void publish(const char *,IOReturn=kIOReturnSuccess);
    void closeInput();
    void cleanup();
public:
    bool handleStart(IOService *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **) const override;
    IOReturn getReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override;
    IOReturn setReport(IOMemoryDescriptor *,IOHIDReportType,IOOptionBits) override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOReturn setPowerState(unsigned long,IOService *) override;
    OSNumber *newVendorIDNumber() const override;
    OSNumber *newProductIDNumber() const override;
    OSNumber *newVersionNumber() const override;
    OSString *newTransportString() const override;
    OSString *newProductString() const override;
};
