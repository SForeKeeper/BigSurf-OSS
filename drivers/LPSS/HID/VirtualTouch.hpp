// SPDX-License-Identifier: GPL-3.0-or-later
// Virtual touch IOService and IOUserClient in BigSurfI2CHID.kext (#813).
//
// BigSurfVirtualTouch matches on IOResources under its own IOMatchCategory and owns a
// private IOWorkLoop, IOCommandGate, Gestures recognizer, BigSurfNativeTouch pointer
// endpoint, and BigSurfTouchBridge trackpad bridge. BigSurfVirtualTouchUserClient admits
// root or the console user, one open client at a time, and forwards selector 0
// ({displayID, width, height} plus a ContactWire v1 frame) into the command gate.
#pragma once
#include "VirtualTouchCore.hpp"
#include "NativePen.hpp"
#include "NativeTouch.hpp"
#include "TrackpadTouch.hpp"
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>

class BigSurfVirtualTouchUserClient;

class BigSurfVirtualTouch : public IOService {
    OSDeclareDefaultStructors(BigSurfVirtualTouch);
    using super = IOService;

    IOWorkLoop *loop = nullptr;
    IOCommandGate *gate = nullptr;
    IOTimerEventSource *gestureTimer = nullptr;
    IOInterruptEventSource *stateSignal = nullptr;
    BigSurfNativeTouch *touch = nullptr;
    BigSurfVirtualPointerBridge *pointerBridge = nullptr;
    BigSurfTouchBridge *bridge = nullptr;
    bool touchStarted = false, pointerBridgeStarted = false, bridgeStarted = false, running = false;

    // Kept on the heap-allocated service object rather than any thread stack so all
    // entry points stay well under the kext's 4096-byte stack frame limit (#972).
    BigSurfVirtualTouchCore::Core core{};
    BigSurfTouch::BindingRow bindingScratch[BigSurfTouch::maxBindingRows]{};

    static void gestureExpired(OSObject *, IOTimerEventSource *);
    static void publishSignal(OSObject *, IOInterruptEventSource *, int);
    static void touchStateChanged(OSObject *);
    void publishTouch();
    void cleanup();
    IOReturn setBindings(OSDictionary *);

public:
    IOWorkLoop *getWorkLoop() const override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn setProperties(OSObject *) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;

    IOReturn openClient(BigSurfVirtualTouchUserClient *);
    void closeClient(BigSurfVirtualTouchUserClient *);
    IOReturn submitClientFrame(BigSurfVirtualTouchUserClient *, uint64_t displayID,
                               uint64_t width, uint64_t height, const void *bytes, size_t byteLen);
};

class BigSurfVirtualTouchUserClient : public IOUserClient {
    OSDeclareDefaultStructors(BigSurfVirtualTouchUserClient);
    using super = IOUserClient;

    BigSurfVirtualTouch *owner = nullptr;
    IOReturn openResult_ = kIOReturnNotReady;
    bool closed = false;

    void closeSession();

public:
    bool initWithTask(task_t, void *, UInt32, OSDictionary *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn clientClose() override;
    IOReturn clientDied() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments,
                            IOExternalMethodDispatch *dispatch = nullptr,
                            OSObject *target = nullptr, void *reference = nullptr) override;
    IOReturn openResult() const { return openResult_; }
};
