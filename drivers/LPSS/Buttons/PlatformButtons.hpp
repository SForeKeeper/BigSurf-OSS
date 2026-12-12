// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "ButtonCore.hpp"
#include "ButtonReports.hpp"
#include "../GPIO/VoodooGPIO.hpp"
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <kern/thread_call.h>

class PlatformButtonHID : public IOHIDDevice {
    OSDeclareDefaultStructors(PlatformButtonHID);
public:
    bool handleStart(IOService *) override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **) const override;
    OSString *newProductString() const override;
    OSString *newTransportString() const override;
    IOReturn report(const BigSurfButtons::Reports &);
};

class PlatformButtons : public IOService {
    OSDeclareDefaultStructors(PlatformButtons);
    using super = IOService;
    IOWorkLoop *loop = nullptr;
    IOCommandGate *gate = nullptr;
    IOTimerEventSource *timer = nullptr;
    thread_call_t kick = nullptr; // GPIO edge -> workloop sample, outside the GPIO lock
    PlatformButtonHID *hid = nullptr;
    bool hidAttached = false, hidStarted = false;
    VoodooGPIO *gpio[3] {};
    bool claimed[3] {};
    BigSurfButtons::Resource resources[3] {};
    BigSurfButtons::Debounce debounce[3] {};
    volatile UInt32 irqCount[3] {};
    UInt32 samples = 0, failures = 0, transitions = 0;
    UInt8 state = 0;
    UInt8 published = 0;
    BigSurfButtons::ButtonPolicy policy; // PowerKeyAction, VolumeChordAction; work loop only
    BigSurfButtons::WakePress wakePress;
    bool s0ixEnabled = false, powerWakeArmed = false, resumePending = false;
    bool awake = true, stopping = false, pmStarted = false, inputEnabled = false, bound = false, fast = false;
    static void tick(OSObject *, IOTimerEventSource *);
    static void interrupt(OSObject *, void *, IOService *, int);
    static void kicked(thread_call_param_t, thread_call_param_t);
    static IOReturn wake(OSObject *, void *, void *, void *, void *);
    static IOReturn power(OSObject *, void *, void *, void *, void *);
    static IOReturn shutdown(OSObject *, void *, void *, void *, void *);
    bool firmware(IOACPIPlatformDevice *);
    bool bind();
    bool publishInput();
    void releaseInput();
    void disconnect();
    void poll();
    void cleanup();
    void diagnostics(const char *);
    void publishSettings();
    static BigSurfButtons::HibernateArm readHibernateArm(void *);
public:
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn setPowerState(unsigned long, IOService *) override;
    IOReturn setProperties(OSObject *) override;
};
