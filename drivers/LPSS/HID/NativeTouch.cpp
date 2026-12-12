// SPDX-License-Identifier: GPL-3.0-or-later
#include "NativeTouch.hpp"
#include "NativePen.hpp"
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <IOKit/hid/IOHIDDeviceKeys.h>
#include <kern/clock.h>

OSDefineMetaClassAndStructors(BigSurfNativeTouch,IOHIDEventService);
static_assert(BigSurfTouchOutput::noAcceleration==kHIDDispatchOptionScrollNoAcceleration &&
    BigSurfTouchOutput::momentumContinue==kHIDDispatchOptionScrollMomentumContinue &&
    BigSurfTouchOutput::momentumStart==kHIDDispatchOptionScrollMomentumStart &&
    BigSurfTouchOutput::momentumEnd==kHIDDispatchOptionScrollMomentumEnd &&
    BigSurfTouchOutput::phaseBegan==kHIDDispatchOptionPhaseBegan &&
    BigSurfTouchOutput::phaseChanged==kHIDDispatchOptionPhaseChanged &&
    BigSurfTouchOutput::phaseEnded==kHIDDispatchOptionPhaseEnded &&
    BigSurfTouchOutput::phaseCancelled==kHIDDispatchOptionPhaseCanceled,
    "Portable scroll mapping must match the verified target HID dispatch API");

IOWorkLoop *BigSurfNativeTouch::getWorkLoop() const { return ownedWorkLoop; }

bool BigSurfNativeTouch::start(IOService *provider) {
    if(IOHIDEventService::start(provider))return true;
    // IOHIDEventService::start can fail after adding its timer/gate sources.
    // Its stop path is null-safe for partial starts once init() has succeeded.
    IOHIDEventService::stop(provider);
    return false;
}

bool BigSurfNativeTouch::handleStart(IOService *provider) {
    setProperty(kIOHIDBuiltInKey,kOSBooleanTrue);
    if(!IOHIDEventService::handleStart(provider))return false;
    ownedWorkLoop=IOWorkLoop::workLoop();
    eventLock=IORecursiveLockAlloc();
    stateLock=IOLockAlloc();
    if(!ownedWorkLoop||!eventLock||!stateLock)return false;
    handoffTimer=IOTimerEventSource::timerEventSource(this,handoffFired);
    if(!handoffTimer||ownedWorkLoop->addEventSource(handoffTimer)!=kIOReturnSuccess)return false;

    setProperty("BigSurfDirectTouch",true);
    IORecursiveLockLock(eventLock);publishHandoff();stateDirty=false;IORecursiveLockUnlock(eventLock);
    return true;
}

void BigSurfNativeTouch::publishHandoff() {
    const auto state=handoff.state(output);
    if(handoffPublished&&state==publishedHandoff)return;
    auto dict=OSDictionary::withCapacity(8);if(!dict)return;
    const char *keys[]={"Buttons","Pending","Queued","Fallbacks","Dropped","Draining","OutputNeutral","Helper"};
    const UInt32 values[]={state.buttons,state.pending,state.queued,state.fallbacks,state.dropped,
        UInt32(state.draining),UInt32(state.outputNeutral),UInt32(state.helper)};
    for(unsigned i=0;i<8;i++) {
        auto number=OSNumber::withNumber(values[i],32);
        if(!number){dict->release();return;}
        const bool added=dict->setObject(keys[i],number);number->release();
        if(!added){dict->release();return;}
    }
    // A single replacement keeps the readout coherent, even on timer-only fallback.
    if(setProperty("TouchHandoffState",dict)){publishedHandoff=state;handoffPublished=true;stateDirty=true;}
    dict->release();
}

void BigSurfNativeTouch::notifyStateChanged() {
    if(!stateLock)return;
    IOLockLock(stateLock);
    if(stateKick&&stateTarget)stateKick(stateTarget);
    IOLockUnlock(stateLock);
}

void BigSurfNativeTouch::handleStop(IOService *provider) {
    AbsoluteTime now;clock_get_uptime(&now);closePointer(now);
    if(handoffTimer){handoffTimer->cancelTimeout();if(ownedWorkLoop)ownedWorkLoop->removeEventSource(handoffTimer);}
    IOHIDEventService::handleStop(provider);
}

OSArray *BigSurfNativeTouch::getDeviceUsagePairs() {
    OSArray *pairs=OSArray::withCapacity(1);
    OSDictionary *pair=OSDictionary::withCapacity(2);
    OSNumber *page=OSNumber::withNumber(1,32);
    OSNumber *usage=OSNumber::withNumber(2,32);
    if(!pairs||!pair||!page||!usage) {
        if(pairs)pairs->release();if(pair)pair->release();
        if(page)page->release();if(usage)usage->release();return nullptr;
    }
    pair->setObject(kIOHIDDeviceUsagePageKey,page);pair->setObject(kIOHIDDeviceUsageKey,usage);
    pairs->setObject(pair);
    page->release();usage->release();pair->release();
    return pairs;
}

UInt32 BigSurfNativeTouch::getPrimaryUsagePage(){return 1;}
UInt32 BigSurfNativeTouch::getPrimaryUsage(){return 2;}
UInt32 BigSurfNativeTouch::getVendorID(){return 0xffff;}
UInt32 BigSurfNativeTouch::getProductID(){return 0x0001;}
OSString *BigSurfNativeTouch::getTransport(){return OSString::withCString("BigSurf");}
OSString *BigSurfNativeTouch::getManufacturer(){return OSString::withCString("BigSurf Project");}
OSString *BigSurfNativeTouch::getProduct(){return OSString::withCString("BigSurf Direct Touch Pointer");}

namespace {
// #688/#814 where the hand-off sends each event. Caller holds eventLock.
struct HandoffSink {
    BigSurfNativeTouch *self;BigSurfPointerChannel *bridge;UInt32 displayID;AbsoluteTime time;UInt32 *helperEvents;
    void (*pointer)(BigSurfNativeTouch *,const BigSurfTouchOutput::Event &,AbsoluteTime);
    void (*other)(BigSurfNativeTouch *,const BigSurfTouchOutput::Event &,AbsoluteTime);
    void (*release)(BigSurfNativeTouch *,uint32_t,AbsoluteTime);
    void helperPointer(const BigSurfTouchOutput::Event &e,uint32_t sequence) {
        if(bridge){
            BigSurfPen::TouchPointer t;t.x=e.x;t.y=e.y;t.buttons=e.buttons;t.displayID=displayID;
            bridge->emitPointer(t,sequence);
        }
        ++*helperEvents;
    }
    void kernelPointer(const BigSurfTouchOutput::Event &e){pointer(self,e,time);}
    void kernelOther(const BigSurfTouchOutput::Event &e){other(self,e,time);}
    void kernelRelease(uint32_t buttons){release(self,buttons,time);}
};
}

void BigSurfNativeTouch::dispatchBatch(const BigSurfTouchOutput::Batch &batch,AbsoluteTime time) {
    using namespace BigSurfTouchOutput;
    // #688 a 0..32767 absolute pointer lands on the display the cursor is on; with
    // another display online (or on BigSurfVirtualTouch, #814) the helper posts it in
    // the target display's CGDisplayBounds, and later events wait for its acknowledgement.
    HandoffSink sink{this,bridge,boundDisplayID,time,&helperPointerEvents,
        [](BigSurfNativeTouch *self,const Event &event,AbsoluteTime t){
            IOGBounds bounds={0,coordinateMax,0,coordinateMax};
            self->dispatchAbsolutePointerEvent(t,event.x,event.y,&bounds,event.buttons,event.buttons!=0,0,0,0);
        },
        [](BigSurfNativeTouch *self,const Event &event,AbsoluteTime t){
            ScrollDispatch dispatch;
            if(!scrollDispatch(event,dispatch))return; // unreachable for a ledger batch
            // Verified IOHID API: vertical axis1, horizontal axis2. Zero-delta phase
            // events are intentionally dispatched, including termination on cleanup.
            self->dispatchScrollWheelEventWithFixed(t,dispatch.axis1,dispatch.axis2,0,dispatch.options);
        },
        // The helper pressed these and can no longer release them: the endpoint presses
        // and releases them where the cursor is, with no motion, so the system sees the up.
        [](BigSurfNativeTouch *self,uint32_t buttons,AbsoluteTime t){
            self->dispatchRelativePointerEvent(t,0,0,buttons);self->dispatchRelativePointerEvent(t,0,0,0);
        }};
    const bool ready=!teardown&&bridge&&bridge->pointerViaHelper();uint64_t ns;absolutetime_to_nanoseconds(time,&ns);
    const UInt32 gen=bridge?bridge->routeGeneration():0;
    if(gen!=lastRouteGen){lastRouteGen=gen;handoff.routeChanged(ready);}
    for(unsigned i=0;i<batch.count;i++)handoff.submit(batch.events[i],ready,ns,sink);
    // A changed acknowledgement releases what waits for it; a closed bridge or an
    // overdue one falls back to the kernel (panel) or drops (virtual touch).
    const UInt32 ack=bridge?bridge->lastPointerAck():0;
    if(ack!=lastAckSeen){lastAckSeen=ack;handoff.ack(ack,ns,sink);}
    handoff.poll(ready,ns,sink);
    publishHandoff();
    armHandoff();
}

void BigSurfNativeTouch::serviceHandoff(AbsoluteTime time) {
    BigSurfTouchOutput::Batch none;none.count=0;dispatchBatch(none,time);
}

void BigSurfNativeTouch::armHandoff() {
    if(handoffTimer&&handoff.waiting())handoffTimer->setTimeoutMS(50);
}

void BigSurfNativeTouch::ackKick(OSObject *owner) {
    auto self=static_cast<BigSurfNativeTouch *>(owner);
    if(self->handoffTimer)self->handoffTimer->setTimeoutUS(1);
}

void BigSurfNativeTouch::handoffFired(OSObject *owner,IOTimerEventSource *) {
    auto self=static_cast<BigSurfNativeTouch *>(owner);
    if(!self->eventLock)return;
    bool notify=false;
    IORecursiveLockLock(self->eventLock);
    if(!self->closing){
        AbsoluteTime now;clock_get_uptime(&now);self->serviceHandoff(now);
        notify=self->stateDirty;self->stateDirty=false;
    }
    IORecursiveLockUnlock(self->eventLock);
    if(notify)self->notifyStateChanged();
}

void BigSurfNativeTouch::emit(const BigSurfTouch::PointerUpdate &update,AbsoluteTime time) {
    if(!update.emit)return;
    BigSurfTouchOutput::Event event;
    event.x=update.x;event.y=update.y;event.buttons=update.down?1u:0u;
    emitOutput(event,time);
}

bool BigSurfNativeTouch::emitOutput(const BigSurfTouchOutput::Event &event,AbsoluteTime time) {
    if(!eventLock)return false;
    IORecursiveLockLock(eventLock);
    BigSurfTouchOutput::Batch batch;
    const bool accepted=!closing&&output.accept(event,batch);
    if(accepted)dispatchBatch(batch,time);
    const bool notify=stateDirty;stateDirty=false;
    IORecursiveLockUnlock(eventLock);
    if(notify)notifyStateChanged();
    return accepted;
}

bool BigSurfNativeTouch::cancelOutput(AbsoluteTime time) {
    if(!eventLock)return false;
    IORecursiveLockLock(eventLock);
    const bool accepted=!closing;
    if(accepted)dispatchBatch(output.cancel(),time);
    const bool notify=stateDirty;stateDirty=false;
    IORecursiveLockUnlock(eventLock);
    if(notify)notifyStateChanged();
    return accepted;
}

void BigSurfNativeTouch::dispatchPen(const BigSurfTouch::PenDispatch &d,AbsoluteTime time) {
    dispatchDigitizerEventWithTiltOrientation(time,1,kDigitizerTransducerTypeStylus,d.inRange,d.buttons,
        d.x,d.y,0,d.pressure,0,0,d.tiltX,d.tiltY,d.invert?kDigitizerInvert:0);
}

void BigSurfNativeTouch::emitPen(const BigSurfTouch::Pen &p,AbsoluteTime time) {
    if(!eventLock)return;
    IORecursiveLockLock(eventLock);
    BigSurfTouch::PenDispatch d;
    if(!closing&&pen.accept(p,d))dispatchPen(d,time);
    IORecursiveLockUnlock(eventLock);
}

void BigSurfNativeTouch::closePointer(AbsoluteTime time) {
    if(!eventLock)return;
    IORecursiveLockLock(eventLock);
    if(!closing){
        dispatchBatch(output.cancel(),time);
        // Nothing may stay waiting for the helper once the endpoint closes.
        teardown=true;serviceHandoff(time);
        BigSurfTouch::PenDispatch d;if(pen.release(d))dispatchPen(d,time);
    }
    closing=true;
    const bool notify=stateDirty;stateDirty=false;
    IORecursiveLockUnlock(eventLock);
    if(notify)notifyStateChanged();
}

// The bridge's ackLock is never taken with eventLock held: its kick target is set after
// the bridge and cleared before it.
void BigSurfNativeTouch::setBridge(BigSurfPointerChannel *channel) {
    if(!eventLock)return;
    IORecursiveLockLock(eventLock);auto old=bridge;IORecursiveLockUnlock(eventLock);
    if(old&&old!=channel)old->setAckTarget(nullptr,nullptr);
    IORecursiveLockLock(eventLock);bridge=channel;lastRouteGen=0;IORecursiveLockUnlock(eventLock);
    if(channel)channel->setAckTarget(this,ackKick);
}

// Configures helper-only routing for BigSurfVirtualTouch before frames arrive (#814).
void BigSurfNativeTouch::setRequireHelper(bool require) {
    if(!eventLock)return;
    IORecursiveLockLock(eventLock);
    handoff.requireHelper=require;
    publishHandoff();
    const bool notify=stateDirty;stateDirty=false;
    IORecursiveLockUnlock(eventLock);
    if(notify)notifyStateChanged();
}

// Sets the CGDirectDisplayID placed in bytes 12..15 of bridge report 2 (#814).
void BigSurfNativeTouch::setBoundDisplay(UInt32 displayID) {
    if(!eventLock)return;
    IORecursiveLockLock(eventLock);
    boundDisplayID=displayID;
    IORecursiveLockUnlock(eventLock);
}

// Registers a non-blocking notification callback invoked outside eventLock when
// TouchHandoffState changes asynchronously (route enablement, close, or timeout).
void BigSurfNativeTouch::setStateTarget(OSObject *target,void (*kick)(OSObject *)) {
    if(!stateLock)return;
    IOLockLock(stateLock);stateTarget=target;stateKick=kick;IOLockUnlock(stateLock);
}

// Safe from a provider's command gate or registry readout path; takes eventLock so the
// button ledger and helper handoff queue are observed atomically.
bool BigSurfNativeTouch::outputNeutral() const {
    if(!eventLock)return true;
    IORecursiveLockLock(eventLock);
    const bool neutral=handoff.state(output).outputNeutral;
    IORecursiveLockUnlock(eventLock);
    return neutral;
}

void BigSurfNativeTouch::free() {
    if(eventLock){AbsoluteTime now;clock_get_uptime(&now);closePointer(now);}
    // Keep our resources alive through base cleanup without accessing members
    // afterwards: OSObject::free() may already have destroyed this object.
    auto lock=eventLock;eventLock=nullptr;
    auto sLock=stateLock;stateLock=nullptr;
    auto workLoop=ownedWorkLoop;ownedWorkLoop=nullptr;
    if(handoffTimer){handoffTimer->release();handoffTimer=nullptr;}
    IOHIDEventService::free();
    if(sLock)IOLockFree(sLock);
    if(lock)IORecursiveLockFree(lock);
    if(workLoop)workLoop->release();
}
