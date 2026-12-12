// SPDX-License-Identifier: GPL-3.0-or-later
// Kernel IOKit wiring for BigSurfVirtualTouch and BigSurfVirtualTouchUserClient (#813).
//
// Serialization: all mutable Core, Gestures, and client-binding state is touched only
// inside BigSurfVirtualTouch::gate on BigSurfVirtualTouch::loop. IOKit's default user
// client RWLock orders externalMethod against clientClose/clientDied above the gate,
// and BigSurfNativeTouch::eventLock / BigSurfTouchBridge::clientLock sit strictly below
// the gate with no callback edges upward.
//
// Deliberately does not subscribe to IODisplayWrangler power notifications: a remote
// tablet display (Hecate) remains interactive and an unattended ssh probe counts taps,
// drags, and gestures even when the built-in panel is dimmed or asleep.
#include "VirtualTouch.hpp"
#include "TouchBindingsRegistry.hpp"
#include <IOKit/IOMessage.h>
#include <kern/clock.h>

OSDefineMetaClassAndStructors(BigSurfVirtualTouch, IOService);
OSDefineMetaClassAndStructors(BigSurfVirtualTouchUserClient, IOUserClient);

namespace {

constexpr UInt32 shellMessage = iokit_vendor_specific_msg(0x585);
constexpr UInt32 bindingMessage = iokit_vendor_specific_msg(0x586);

const char *const settingKeys[] = {
    "TouchOneFingerDrag", "TouchMode", "TouchEdgeSwipes",
    "TouchTrackpadGestures", "TouchShellGestures", "TouchProfile", "TouchRotation"
};

uint64_t nanoseconds(AbsoluteTime time) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(time, &ns);
    return ns;
}

IOReturn toIOReturn(BigSurfVirtualTouchCore::CallStatus s) {
    using BigSurfVirtualTouchCore::CallStatus;
    switch (s) {
    case CallStatus::Ok: return kIOReturnSuccess;
    case CallStatus::Unsupported: return kIOReturnUnsupported;
    case CallStatus::NotPrivileged: return kIOReturnNotPrivileged;
    case CallStatus::ExclusiveAccess: return kIOReturnExclusiveAccess;
    case CallStatus::NotOpen: return kIOReturnNotOpen;
    case CallStatus::BadArgument: return kIOReturnBadArgument;
    }
    return kIOReturnError;
}

bool callerPermitted(task_t task) {
    return task &&
        (IOUserClient::clientHasPrivilege(task, kIOClientPrivilegeAdministrator) == kIOReturnSuccess ||
         IOUserClient::clientHasPrivilege(task, "console") == kIOReturnSuccess);
}

// Output adapter used inside BigSurfVirtualTouch::gate. Forwards pointer events and
// cancellations to BigSurfNativeTouch and trackpad frames to BigSurfTouchBridge using
// XNU uptime timestamps so VoodooInputSimulatorDevice's start_timestamp subtraction
// never underflows.
struct KernelOutputSink {
    BigSurfVirtualTouch *service;
    BigSurfNativeTouch *touch;
    BigSurfTouchBridge *bridge;
    IOTimerEventSource *gestureTimer;
    AbsoluteTime now;

    bool hasTouchEndpoint() const { return touch != nullptr; }
    bool outputNeutral() const { return !touch || touch->outputNeutral(); }
    void setBoundDisplay(uint32_t displayID) {
        if (touch) touch->setBoundDisplay(displayID);
    }
    void emitPointer(const BigSurfTouchOutput::Event &e) {
        if (touch) touch->emitOutput(e, now);
    }
    void emitTrackpad(const BigSurfTouch::Frame &frame, bool tap) {
        if (bridge) bridge->emit(frame, now, tap);
    }
    void emitShell(BigSurfTouch::ShellAction action) {
        service->messageClients(shellMessage, reinterpret_cast<void *>(uintptr_t(action)));
    }
    void emitBinding(uint64_t word) {
        service->messageClients(bindingMessage, reinterpret_cast<void *>(uintptr_t(word)));
    }
    void cancelOutput() {
        if (touch) touch->cancelOutput(now);
    }
    void cancelTimer() {
        if (gestureTimer) gestureTimer->cancelTimeout();
    }
    void armTimerNs(uint64_t waitNs) {
        if (!gestureTimer) return;
        AbsoluteTime delta, deadline = now;
        nanoseconds_to_absolutetime(waitNs, &delta);
        ADD_ABSOLUTETIME(&deadline, &delta);
        gestureTimer->wakeAtTime(deadline);
    }
};

struct FrameSubmission {
    BigSurfVirtualTouchUserClient *client;
    uint64_t displayID;
    uint64_t width;
    uint64_t height;
    const uint8_t *bytes;
    size_t byteLen;
};

} // namespace

// BigSurfVirtualTouch attaches to IOResources, whose inherited getWorkLoop() is
// IOPlatformExpertDevice's global loop. Returning our private loop isolates both this
// service's gate and VoodooInputSimulatorDevice's command gate under BigSurfTouchBridge
// from unrelated platform-loop stalls (#790, #863).
IOWorkLoop *BigSurfVirtualTouch::getWorkLoop() const {
    return loop ? loop : super::getWorkLoop();
}

// Caller holds gate. Publishes gesture settings/counters, virtual-touch counters, and
// pointer-route readouts in one pass.
void BigSurfVirtualTouch::publishTouch() {
    struct PropSink {
        BigSurfVirtualTouch *self;
        void text(const char *key, const char *value) { self->setProperty(key, value); }
        void number(const char *key, unsigned long long value, unsigned bits) { self->setProperty(key, value, bits); }
        void flag(const char *key, bool value) { self->setProperty(key, value); }
    } props{this};
    const uint64_t bridgeFrames = bridge ? bridge->framesDelivered() : 0;
    const bool neutral = !touch || touch->outputNeutral();
    core.publish(props, bridgeFrames, neutral);
    if (touch) {
        setProperty("TouchPointerHelperEvents", touch->pointerEventsViaHelper(), 32);
        setProperty("TouchPointerRoute", touch->pointerRouteHelper() ? "helper" : "none");
        setProperty("TouchPointerRouteFallbacks", touch->pointerRouteFallbacks(), 32);
        setProperty("TouchPointerDropped", touch->pointerEventsDropped(), 32);
    }
}

// Signaled from BigSurfNativeTouch outside eventLock when the helper route or
// acknowledgement state changes asynchronously; schedules publishSignal on loop.
void BigSurfVirtualTouch::touchStateChanged(OSObject *owner) {
    auto self = static_cast<BigSurfVirtualTouch *>(owner);
    if (self->stateSignal) self->stateSignal->interruptOccurred(nullptr, nullptr, 0);
}

// Runs on BigSurfVirtualTouch::loop to refresh pointer-route readouts after an
// asynchronous helper connect, disconnect, or acknowledgement timeout (#814).
void BigSurfVirtualTouch::publishSignal(OSObject *owner, IOInterruptEventSource *, int) {
    auto self = static_cast<BigSurfVirtualTouch *>(owner);
    if (self->running) self->publishTouch();
}

// Runs on BigSurfVirtualTouch::loop when a PendingOne hold or PendingChord commit
// deadline expires; does not sleep. Ignored once cleanup sets running=false.
void BigSurfVirtualTouch::gestureExpired(OSObject *owner, IOTimerEventSource *) {
    auto self = static_cast<BigSurfVirtualTouch *>(owner);
    if (!self->running) return;
    AbsoluteTime now;
    clock_get_uptime(&now);
    KernelOutputSink sink{self, self->touch, self->bridge, self->gestureTimer, now};
    self->core.handleTimeout(nanoseconds(now), sink);
    self->publishTouch();
}

// Runs on the caller's thread via setProperties; enters gate synchronously.
IOReturn BigSurfVirtualTouch::setBindings(OSDictionary *dict) {
    auto generation = OSDynamicCast(OSNumber, dict->getObject("TouchBindingsGeneration"));
    auto overlapObject = dict->getObject("TouchBindingsOverlap");
    auto overlap = OSDynamicCast(OSNumber, overlapObject);
    if (dict->getCount() != (overlapObject ? 3u : 2u) || !generation || generation->unsigned64BitValue() > 0xffff ||
        (overlapObject && (!overlap || overlap->unsigned64BitValue() > BigSurfTouch::allEdges)))
        return kIOReturnBadArgument;
    if (!gate || !gate->getWorkLoop() || isInactive()) return kIOReturnNotReady;
    const uintptr_t word = uintptr_t(generation->unsigned64BitValue()) |
        uintptr_t(overlap ? overlap->unsigned64BitValue() : 0) << 16;
    return gate->runAction([](OSObject *owner, void *arg0, void *arg1, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfVirtualTouch *>(owner);
        if (!self->running) return kIOReturnNotReady;
        const uintptr_t packed = reinterpret_cast<uintptr_t>(arg1);
        unsigned count = 0;
        const bool ok = BigSurfTouch::parseBindings(static_cast<OSObject *>(arg0), self->bindingScratch, count) &&
            self->core.gestures.setBindings(self->bindingScratch, count, uint16_t(packed), uint8_t(packed >> 16));
        if (ok) BigSurfTouch::publishBindings(self, self->core.gestures.custom);
        else ++self->core.gestures.counters.bindingsRejected;
        self->publishTouch();
        return ok ? kIOReturnSuccess : kIOReturnBadArgument;
    }, dict->getObject("TouchBindings"), reinterpret_cast<void *>(word));
}

// Runs on the caller's thread (IORegistryEntrySetCFProperties); checks administrator
// or console privilege before entering gate, matching BigSurfTouchAdapter::setProperties.
IOReturn BigSurfVirtualTouch::setProperties(OSObject *properties) {
    auto dict = OSDynamicCast(OSDictionary, properties);
    if (dict && dict->getObject("TouchBindings")) {
        if (!callerPermitted(current_task())) return kIOReturnNotPrivileged;
        return setBindings(dict);
    }
    const char *key = nullptr;
    if (dict) for (auto k : settingKeys) if (dict->getObject(k)) { key = k; break; }
    if (!key) return super::setProperties(properties);
    if (!callerPermitted(current_task())) return kIOReturnNotPrivileged;
    auto value = OSDynamicCast(OSString, dict->getObject(key));
    if (!value || dict->getCount() != 1) return kIOReturnBadArgument;
    if (!gate || !gate->getWorkLoop() || isInactive()) return kIOReturnNotReady;
    struct Change { const char *key, *value; } change{key, value->getCStringNoCopy()};
    return gate->runAction([](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfVirtualTouch *>(owner);
        if (!self->running) return kIOReturnNotReady;
        auto c = static_cast<Change *>(arg);
        if (!self->core.applySetting(c->key, c->value))
            return kIOReturnBadArgument;
        self->publishTouch();
        return kIOReturnSuccess;
    }, &change);
}

// Runs on the IOServiceOpen caller's thread after registerService(). Admits root or
// the console user on connection type 0; start() enforces single-client exclusivity
// under gate before returning the client to IOKit.
IOReturn BigSurfVirtualTouch::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                            OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    const IOReturn admitted = toIOReturn(BigSurfVirtualTouchCore::Core::admit(type, callerPermitted(owningTask)));
    if (admitted != kIOReturnSuccess) return admitted;
    if (isInactive()) return kIOReturnNotReady;

    auto client = OSTypeAlloc(BigSurfVirtualTouchUserClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnBadArgument;
    }
    if (!client->attach(this)) {
        client->release();
        return kIOReturnUnsupported;
    }
    if (!client->start(this)) {
        const IOReturn rc = client->openResult();
        client->detach(this);
        client->release();
        return rc;
    }
    *handler = client;
    return kIOReturnSuccess;
}

// Runs from BigSurfVirtualTouchUserClient::start on the IOServiceOpen caller's thread;
// acquires gate synchronously.
IOReturn BigSurfVirtualTouch::openClient(BigSurfVirtualTouchUserClient *client) {
    if (!client) return kIOReturnBadArgument;
    if (!gate || !gate->getWorkLoop() || isInactive()) return kIOReturnNotReady;
    return gate->runAction([](OSObject *owner, void *arg0, void *, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfVirtualTouch *>(owner);
        if (!self->running) return kIOReturnNotReady;
        const IOReturn rc = toIOReturn(self->core.openClient(reinterpret_cast<uintptr_t>(arg0)));
        if (rc == kIOReturnSuccess) self->publishTouch();
        return rc;
    }, client);
}

// Runs from clientClose(), clientDied(), or user-client stop(); acquires gate when the
// service is still active and releases any held contacts, buttons, or trackpad fingers.
void BigSurfVirtualTouch::closeClient(BigSurfVirtualTouchUserClient *client) {
    if (!client || !gate || !gate->getWorkLoop()) return;
    gate->runAction([](OSObject *owner, void *arg0, void *, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfVirtualTouch *>(owner);
        AbsoluteTime now;
        clock_get_uptime(&now);
        KernelOutputSink sink{self, self->touch, self->bridge, self->gestureTimer, now};
        if (self->core.closeClient(reinterpret_cast<uintptr_t>(arg0), nanoseconds(now), sink))
            self->publishTouch();
        return kIOReturnSuccess;
    }, client);
}

// Runs from BigSurfVirtualTouchUserClient::externalMethod under the user client's
// default lock; enters gate synchronously to decode, sequence-check, and dispatch.
IOReturn BigSurfVirtualTouch::submitClientFrame(BigSurfVirtualTouchUserClient *client,
                                                 uint64_t displayID, uint64_t width, uint64_t height,
                                                 const void *bytes, size_t byteLen) {
    if (!client) return kIOReturnBadArgument;
    if (!gate || !gate->getWorkLoop() || isInactive()) return kIOReturnNotReady;
    FrameSubmission sub{client, displayID, width, height, static_cast<const uint8_t *>(bytes), byteLen};
    return gate->runAction([](OSObject *owner, void *arg0, void *, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfVirtualTouch *>(owner);
        if (!self->running) return kIOReturnNotReady;
        auto s = static_cast<const FrameSubmission *>(arg0);
        AbsoluteTime now;
        clock_get_uptime(&now);
        KernelOutputSink sink{self, self->touch, self->bridge, self->gestureTimer, now};
        const IOReturn rc = toIOReturn(self->core.submitFrame(
            reinterpret_cast<uintptr_t>(s->client), s->displayID, s->width, s->height,
            s->bytes, s->byteLen, nanoseconds(now), sink));
        self->publishTouch();
        return rc;
    }, &sub);
}

// Runs on the IOKit matching thread once for the IOResources personality; may sleep.
bool BigSurfVirtualTouch::start(IOService *provider) {
    if (!super::start(provider)) return false;

    // TrackpadWidth and TrackpadHeight in the personality are 10-micrometre units
    // (hundredths of a millimetre), matching BigSurfTouchBridge::start.
    auto wProp = OSDynamicCast(OSNumber, getProperty("TrackpadWidth"));
    auto hProp = OSDynamicCast(OSNumber, getProperty("TrackpadHeight"));
    if (wProp && hProp) {
        const int64_t wUm = int64_t(wProp->unsigned64BitValue()) * 10;
        const int64_t hUm = int64_t(hProp->unsigned64BitValue()) * 10;
        core.gestures.config = BigSurfTouch::GestureConfig::forPanel(wUm, hUm);
    }
    for (auto k : settingKeys) {
        if (auto v = OSDynamicCast(OSString, getProperty(k)))
            core.applySetting(k, v->getCStringNoCopy());
    }

    loop = IOWorkLoop::workLoop();
    gate = IOCommandGate::commandGate(this);
    gestureTimer = IOTimerEventSource::timerEventSource(this, gestureExpired);
    stateSignal = IOInterruptEventSource::interruptEventSource(this, publishSignal);
    if (!loop || !gate || !gestureTimer || !stateSignal ||
        loop->addEventSource(gestureTimer) != kIOReturnSuccess ||
        loop->addEventSource(stateSignal) != kIOReturnSuccess ||
        loop->addEventSource(gate) != kIOReturnSuccess) {
        cleanup();
        return false;
    }
    stateSignal->enable();

    pointerBridge = OSTypeAlloc(BigSurfVirtualPointerBridge);
    if (!pointerBridge || !pointerBridge->init(nullptr) || !pointerBridge->attach(this) || !pointerBridge->start(this)) {
        cleanup();
        return false;
    }
    pointerBridgeStarted = true;

    touch = OSTypeAlloc(BigSurfNativeTouch);
    if (!touch || !touch->init() || !touch->attach(this) || !touch->start(this)) {
        cleanup();
        return false;
    }
    touchStarted = true;
    touch->setRequireHelper(true);
    touch->setStateTarget(this, touchStateChanged);
    touch->setBridge(pointerBridge->pointerChannel());

    bridge = OSTypeAlloc(BigSurfTouchBridge);
    if (!bridge || !bridge->init() || !bridge->attach(this) || !bridge->start(this)) {
        cleanup();
        return false;
    }
    bridgeStarted = true;

    gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
        auto self = static_cast<BigSurfVirtualTouch *>(owner);
        self->running = true;
        self->publishTouch();
        BigSurfTouch::publishBindings(self, self->core.gestures.custom);
        return kIOReturnSuccess;
    });
    registerService();
    return true;
}

void BigSurfVirtualTouch::cleanup() {
    if (stateSignal) stateSignal->disable();
    if (gate && gate->getWorkLoop()) {
        gate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
            auto self = static_cast<BigSurfVirtualTouch *>(owner);
            if (self->running) {
                AbsoluteTime now;
                clock_get_uptime(&now);
                KernelOutputSink sink{self, self->touch, self->bridge, self->gestureTimer, now};
                self->core.shutdown(nanoseconds(now), sink);
                self->running = false;
                self->publishTouch();
            }
            if (self->gestureTimer) self->gestureTimer->cancelTimeout();
            return kIOReturnSuccess;
        });
    }
    if (touch) {
        AbsoluteTime now;
        clock_get_uptime(&now);
        touch->setStateTarget(nullptr, nullptr);
        touch->closePointer(now);
        touch->setBridge(nullptr);
        if (touchStarted) touch->terminate(kIOServiceRequired | kIOServiceSynchronous);
        else if (touch->getProvider()) touch->detach(this);
        touch->release();
        touch = nullptr;
        touchStarted = false;
    }
    if (pointerBridge) {
        if (pointerBridgeStarted) pointerBridge->terminate(kIOServiceRequired | kIOServiceSynchronous);
        else if (pointerBridge->getProvider()) pointerBridge->detach(this);
        pointerBridge->release();
        pointerBridge = nullptr;
        pointerBridgeStarted = false;
    }
    if (bridge) {
        if (bridgeStarted) bridge->terminate(kIOServiceRequired | kIOServiceSynchronous);
        else if (bridge->getProvider()) bridge->detach(this);
        bridge->release();
        bridge = nullptr;
        bridgeStarted = false;
    }
    if (stateSignal) {
        stateSignal->disable();
        if (stateSignal->getWorkLoop() && loop) loop->removeEventSource(stateSignal);
        stateSignal->release();
        stateSignal = nullptr;
    }
    if (gestureTimer) {
        gestureTimer->cancelTimeout();
        if (gestureTimer->getWorkLoop() && loop) loop->removeEventSource(gestureTimer);
        gestureTimer->release();
        gestureTimer = nullptr;
    }
    if (gate) {
        if (gate->getWorkLoop() && loop) loop->removeEventSource(gate);
        gate->release();
        gate = nullptr;
    }
}

void BigSurfVirtualTouch::stop(IOService *provider) {
    cleanup();
    super::stop(provider);
}

void BigSurfVirtualTouch::free() {
    cleanup();
    // Keep loop alive across super::free() without reading member storage afterwards.
    auto ownedLoop = loop;
    loop = nullptr;
    super::free();
    if (ownedLoop) ownedLoop->release();
}

// ---- BigSurfVirtualTouchUserClient --------------------------------------------------

bool BigSurfVirtualTouchUserClient::initWithTask(task_t owningTask, void *securityID,
                                                 UInt32 type, OSDictionary *properties) {
    openResult_ = kIOReturnNotReady;
    closed = false;
    if (!super::initWithTask(owningTask, securityID, type, properties)) return false;
    setProperty("IOUserClientDefaultLocking", true);
    setProperty("IOUserClientDefaultLockingSetProperties", false);
    setProperty("IOUserClientDefaultLockingSingleThreadExternalMethod", true);
    return true;
}

bool BigSurfVirtualTouchUserClient::start(IOService *provider) {
    auto service = OSDynamicCast(BigSurfVirtualTouch, provider);
    if (!service || !super::start(provider)) return false;
    openResult_ = service->openClient(this);
    if (openResult_ != kIOReturnSuccess) {
        super::stop(provider);
        return false;
    }
    owner = service;
    owner->retain();
    return true;
}

void BigSurfVirtualTouchUserClient::closeSession() {
    if (closed) return;
    closed = true;
    if (owner) owner->closeClient(this);
}

void BigSurfVirtualTouchUserClient::stop(IOService *provider) {
    closeSession();
    super::stop(provider);
}

void BigSurfVirtualTouchUserClient::free() {
    closeSession();
    auto service = owner;
    owner = nullptr;
    super::free();
    if (service) service->release();
}

// Runs under the user client's exclusive write lock on IOServiceClose or after a MACF
// user-client refusal following start().
IOReturn BigSurfVirtualTouchUserClient::clientClose() {
    closeSession();
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

// Runs under the user client's exclusive write lock when the owning task's Mach port
// reports no-senders (process exit or SIGKILL).
IOReturn BigSurfVirtualTouchUserClient::clientDied() {
    closeSession();
    return super::clientDied();
}

// Runs under the user client's default lock on IOConnectCallMethod. Selector 0 takes
// three scalar inputs {displayID, width, height} and an in-band ContactWire v1 frame.
IOReturn BigSurfVirtualTouchUserClient::externalMethod(uint32_t selector,
                                                       IOExternalMethodArguments *args,
                                                       IOExternalMethodDispatch *,
                                                       OSObject *, void *) {
    if (!args) return kIOReturnBadArgument;
    if (selector != BigSurfVirtualTouchCore::selectorSubmitFrame) return kIOReturnUnsupported;
    if (args->asyncWakePort != MACH_PORT_NULL) return kIOReturnUnsupported;
    if (closed || !owner) return kIOReturnNotOpen;

    if (args->scalarInputCount != BigSurfVirtualTouchCore::scalarInputCount || !args->scalarInput ||
        args->scalarOutputCount != 0 || args->structureOutputSize != 0 ||
        args->structureOutputDescriptor != nullptr || args->structureInputDescriptor != nullptr ||
        !args->structureInput) {
        return owner->submitClientFrame(this, 0, 0, 0, nullptr, 0);
    }

    return owner->submitClientFrame(
        this,
        args->scalarInput[BigSurfVirtualTouchCore::scalarDisplayID],
        args->scalarInput[BigSurfVirtualTouchCore::scalarWidth],
        args->scalarInput[BigSurfVirtualTouchCore::scalarHeight],
        args->structureInput,
        args->structureInputSize);
}
