// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "DirectTouch.hpp"
#include "TouchOutput.hpp"
#include "PenPointer.hpp"
#include "TouchPlacement.hpp"
#include <IOKit/hid/IOHIDEventService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>

class BigSurfPointerChannel;
class BigSurfNativeTouch : public IOHIDEventService {
    OSDeclareDefaultStructors(BigSurfNativeTouch);
    IOWorkLoop *ownedWorkLoop=nullptr;
    IORecursiveLock *eventLock=nullptr;
    IOLock *stateLock=nullptr;
    void (*stateKick)(OSObject *)=nullptr;OSObject *stateTarget=nullptr;
    bool closing=false,teardown=false,stateDirty=false;
    BigSurfTouchOutput::Ledger output;
    BigSurfTouch::PenPointer pen;
    // #688/#814 the pointer bridge channel, when bigsurf-pen-session posts the touch
    // pointer; set by the owning service, cleared before the bridge terminates.
    BigSurfPointerChannel *bridge=nullptr;
    UInt32 boundDisplayID=0,lastRouteGen=0;
    BigSurfTouchPlacement::PointerHandoff handoff{};
    BigSurfTouchPlacement::PointerHandoff::State publishedHandoff{};
    bool handoffPublished=false;
    void publishHandoff(); // caller holds eventLock, including timer-only completion
    void notifyStateChanged(); // caller does NOT hold eventLock
    UInt32 helperPointerEvents=0,lastAckSeen=0;
    // Acknowledgements, bridge close and the 100 ms acknowledgement deadline.
    IOTimerEventSource *handoffTimer=nullptr;
    static void handoffFired(OSObject *,IOTimerEventSource *);
    static void ackKick(OSObject *);
    void serviceHandoff(AbsoluteTime);
    void armHandoff();
    void dispatchPen(const BigSurfTouch::PenDispatch &,AbsoluteTime);
    void dispatchBatch(const BigSurfTouchOutput::Batch &,AbsoluteTime);

protected:
    IOWorkLoop *getWorkLoop() const override;
    bool handleStart(IOService *) override;
    void handleStop(IOService *) override;
    OSArray *getDeviceUsagePairs() override;
    UInt32 getPrimaryUsagePage() override;
    UInt32 getPrimaryUsage() override;
    UInt32 getVendorID() override;
    UInt32 getProductID() override;
    OSString *getTransport() override;
    OSString *getManufacturer() override;
    OSString *getProduct() override;

public:
    bool start(IOService *) override;
    void free() override;
    void emit(const BigSurfTouch::PointerUpdate &,AbsoluteTime);
    // Kernel-internal controlled sink. A future broker must validate authority in
    // the same serialization domain before calling; this is not a user endpoint.
    bool emitOutput(const BigSurfTouchOutput::Event &,AbsoluteTime);
    bool cancelOutput(AbsoluteTime);
    // Kernel-native pen pointer; the adapter has already cancelled touch output.
    void emitPen(const BigSurfTouch::Pen &,AbsoluteTime);
    void closePointer(AbsoluteTime);
    void setBridge(BigSurfPointerChannel *);
    void setRequireHelper(bool);
    void setBoundDisplay(UInt32);
    void setStateTarget(OSObject *,void (*)(OSObject *));
    UInt32 pointerEventsViaHelper() const {return helperPointerEvents;}
    bool pointerRouteHelper() const {return handoff.helper;}
    UInt32 pointerRouteFallbacks() const {return handoff.fallbacks;}
    UInt32 pointerEventsDropped() const {return handoff.dropped;}
    bool outputNeutral() const;
};
