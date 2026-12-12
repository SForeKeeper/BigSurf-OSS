//
//  SurfaceHIDDriver.cpp
//  SurfaceHID
//
//  Created by Xavier on 2022/5/16.
//  Copyright © 2022 Xia Shangning. All rights reserved.
//

#include "SurfaceHIDDriver.hpp"
#include "SurfaceHIDDevice.hpp"
#include "ChildLifecycle.hpp"
#include "KeyRemapRegistry.hpp"
#include "HIDEventDriver/VoodooI2CPrecisionTouchpadHIDEventDriver.hpp"

#define super IOService
OSDefineMetaClassAndStructors(SurfaceHIDDriver, IOService)

static uint64_t uptimeNs() {
    UInt64 now, ns;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now, &ns);
    return ns;
}

void SurfaceHIDDriver::eventReceived(SurfaceHIDNub *sender, SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len) {
    // Runs on the SAM receive work loop, which also completes the feature
    // requests a HID client makes while holding the device's work loop gate:
    // copy and return, never wait for our gate or IOHIDDevice's (InputQueue.hpp).
    // The copy keeps every packet in order; a zero length is the input close.
    IOLockLock(input_lock);
    if (len) input_queue->push(device, buffer, len, uptimeNs());
    else input_queue->close();
    IOLockUnlock(input_lock);
    input_source->interruptOccurred(nullptr, nullptr, 0);
}

void SurfaceHIDDriver::drainQueuedInput() {
    struct Lock {
        IOLock* mutex;
        void lock() { IOLockLock(mutex); }
        void unlock() { IOLockUnlock(mutex); }
    } lock {input_lock};
    bool delay_changed = false;
    const uint64_t call_max = report_call.max_ns;
    TypeCover::drainInput(*input_queue, lock, *input_scratch,
        [&](InputReports::Entry& e) {
            SurfaceHIDDeviceType device = static_cast<SurfaceHIDDeviceType>(e.device);
            UInt16 length = e.length;
            deliverInput(&device, e.bytes, &length, e.queued_ns);
            delay_changed |= input_delay.note(e.queued_ns, uptimeNs());
        },
        [&]() { closeInput(); });
    IOLockLock(input_lock);
    UInt64 dropped = input_queue->droppedCount();
    UInt64 high = input_queue->highWater();
    IOLockUnlock(input_lock);
    if (dropped != published_dropped || delay_changed || call_max != report_call.max_ns) {
        published_dropped = dropped;
        setProperty("HIDInputDropped", dropped, 64);
        setProperty("HIDInputQueueHigh", high, 32);
        setProperty("HIDInputDelayMaxUs", input_delay.max_ns / 1000, 64);
        setProperty("HIDInputLateReports", input_delay.late, 64);
        setProperty("HIDInputLastLateNs", input_delay.last_late_ns, 64);
        setProperty("HIDReportCallMaxUs", report_call.max_ns / 1000, 64);
        setProperty("HIDReportCallLate", report_call.late, 64);
    }
}

void SurfaceHIDDriver::inputSignalled(IOInterruptEventSource*, int) {
    drainQueuedInput();
}

IOReturn SurfaceHIDDriver::drainGated(OSObject* owner, void*, void*, void*, void*) {
    static_cast<SurfaceHIDDriver*>(owner)->drainQueuedInput();
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDDriver::deliverInput(SurfaceHIDDeviceType* device, UInt8* buffer, UInt16* length, UInt64 queued_ns) {
    if (!input_session.isOpen())
        return kIOReturnNotReady;
    // Close exactly once while children are still live. Recursive termination
    // will stop/detach them before our own stop runs; cleanup must not emit
    // another neutral report through an already stopped IOHIDDevice.
    if (!*length) return closeInput();
    SurfaceHIDDevice* child = nullptr;
    IOBufferMemoryDescriptor* report = nullptr;
    if (*device == SurfaceKeyboardDevice || *device == SurfaceLegacyKeyboardDevice) {
        child = keyboard;
        report = kbd_report;
    } else if (*device == SurfaceTouchpadDevice && !legacy) {
        child = touchpad;
        report = tpd_report;
    }
    else if (*device == SurfacePenstashDevice && !legacy) {
        child = penstash;
        report = pen_report;
    }
    else if (*device == SurfacePairingDevice && !legacy) {
        child = pairing;
        report = pairing_report;
    }
    if (!child) return kIOReturnBadArgument;
    child->noteInputReceived(buffer, *length);
    if (!report) return kIOReturnBadArgument;
    const TypeCover::InputReportLayout& layout = child->inputLayout();
    unsigned id = layout.numbered && buffer && *length ? buffer[0] : 0;
    if (!layout.reportBytes(id)) {
        setProperty("HIDInvalidReportIDs", ++invalid_report_ids, 64);
        return kIOReturnBadArgument;
    }
    if (!layout.accepts(buffer, *length)) {
        setProperty("HIDInvalidReportLengths", ++invalid_report_lengths, 64);
        // Identify what a reattached cover sends that boot-time descriptors reject.
        setProperty("HIDLastInvalidDevice", static_cast<UInt32>(*device), 8);
        setProperty("HIDLastInvalidReportID", id, 8);
        setProperty("HIDLastInvalidLength", *length, 16);
        setProperty("HIDLastInvalidExpected", static_cast<UInt32>(layout.reportBytes(id)), 16);
        return kIOReturnBadArgument;
    }
    IOReturn result = kIOReturnError;
    bool delivered = input_session.deliver(child->inputLayout(), buffer, *length,
        [&](const UInt8* bytes, size_t count) {
            // The incoming report's result is the delivery's; a remap may
            // add a report of another ID after it.
            bool first = true;
            auto emit = [&](const UInt8* out, size_t n) {
                IOReturn r = kIOReturnError;
                report->setLength(n);
                if (report->writeBytes(0, out, n) == n) {
                    const uint64_t start = uptimeNs();
                    r = child->handleReport(report, kIOHIDReportTypeInput);
                    report_call.note(start, uptimeNs());
                }
                if (first) result = r;
                first = false;
                return r == kIOReturnSuccess;
            };
            if (child != keyboard) { emit(bytes, count); return; }
            TypeCover::KeyMapping mapping;
            mapping.table = &remap_table;
            mapping.options = key_options;
            if (child->remapInput(mapping, bytes, count, emit, uptimeNs(), queued_ns) && touchpad) {
                UInt64 now, ns;
                clock_get_uptime(&now);
                absolutetime_to_nanoseconds(now, &ns);
                touchpad->noteKeyPress(ns);
            }
            // #883 the Copilot key's "action" target: the touch agent performs it.
            TypeCover::sendCopilotActions(this, child->copilotState());
        });
    if (delivered && result != kIOReturnSuccess)
        setProperty("HIDHandlerFailures", ++handler_failures, 64);
    if (delivered && result == kIOReturnSuccess) child->noteInputAccepted();
    return delivered ? result : kIOReturnBadArgument;
}

IOReturn SurfaceHIDDriver::closeInput() {
    if (touchpad && !touchpad->isInactive()) {
        IORegistryIterator* iterator = IORegistryIterator::iterateOver(touchpad, gIOServicePlane, kIORegistryIterateRecursively);
        if (iterator) {
            while (IORegistryEntry* entry = iterator->getNextObject()) {
                if (auto* driver = OSDynamicCast(VoodooI2CPrecisionTouchpadHIDEventDriver, entry))
                    driver->cancelConfiguration();
            }
            iterator->release();
        }
    }
    input_session.close([&]() {
        if (keyboard && keyboard->getProvider() == this && !keyboard->isInactive())
            keyboard->releaseInput(kbd_report);
        if (touchpad && touchpad->getProvider() == this && !touchpad->isInactive())
            touchpad->releaseInput(tpd_report);
    });
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDDriver::openInput() {
    // A close still queued belongs to the previous attach: run it first.
    drainQueuedInput();
    input_session.open();
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDDriver::message(UInt32 type, IOService *provider, void *argument) {
    // The nub closed input off the SAM work loop: finish the queued close on
    // our gate while the children are still live.
    if (type == kSurfaceHIDMessageInputDrain && provider == nub)
        return input_gate ? input_gate->runAction(&SurfaceHIDDriver::drainGated) : kIOReturnNotReady;
    if (type != kSurfaceHIDMessageInputOpen || provider != nub)
        return super::message(type, provider, argument);
    if (!input_gate) return kIOReturnNotReady;
    // Linux probes the touchpad again when the KIP hub re-adds its devices on
    // a reconnect; a reopen after a reattach is that event here. Attach runs
    // outside the input gate (it waits on SAM, which delivers into our gate).
    // #628: another cover attached since these devices were built gets its own.
    if (!legacy && keyboard_started) reconcileCoverIdentity();
    if (!legacy && !touchpad_started) {
        SurfaceHIDDevice* device = nullptr;
        IOBufferMemoryDescriptor* report = nullptr;
        bool published = attachTouchpad(device, report);
        if (published) input_gate->runAction(&SurfaceHIDDriver::publishTouchpad, device, report);
        noteTouchpadAttempt(published);
    }
    if (!legacy) publishIdentity(nullptr);
    IOReturn result = input_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceHIDDriver::openInput));
    // A reattached cover's touchpad powers up in mouse mode, as after sleep.
    // Outside the input gate: the mode write is a feature report through SAM.
    if (touchpad && !touchpad->isInactive()) {
        IORegistryIterator* iterator = IORegistryIterator::iterateOver(touchpad, gIOServicePlane, kIORegistryIterateRecursively);
        if (iterator) {
            while (IORegistryEntry* entry = iterator->getNextObject()) {
                if (auto* driver = OSDynamicCast(VoodooI2CPrecisionTouchpadHIDEventDriver, entry))
                    driver->enterPrecisionTouchpadMode("input-open");
            }
            iterator->release();
        }
    }
    return result;
}

IOService *SurfaceHIDDriver::probe(IOService *provider, SInt32 *score) {
	if (!super::probe(provider, score))
        return nullptr;

    nub = OSDynamicCast(SurfaceHIDNub, provider);
    if (!nub)
        return nullptr;
    
    OSBoolean *type = OSDynamicCast(OSBoolean, nub->getProperty(SURFACE_LEGACY_HID_STRING));
    if (!type) {
        nub->noteDriverStart("probe-legacy-property", kIOReturnBadArgument, nullptr);
        return nullptr;
    }
    legacy = type->getValue();
    
	return this;
}

bool SurfaceHIDDriver::start(IOService *provider) {
    setProperty("TypeCoverFeatureDiagnosticsVersion", 3, 32);
    const char* failure = nullptr;
    const char* detail = nullptr;
    IOReturn status = kIOReturnError;
    if (nub) nub->noteDriverStart("starting", kIOReturnSuccess, nullptr);
    // Until endDriverStart the hub will not terminate the nub, so no rollback
    // below can detach a device the terminate walk is visiting.
    if (nub && !nub->beginDriverStart()) {
        nub->noteDriverStart("removing", kIOReturnNoDevice, nullptr);
        return false;
    }
	if (!super::start(provider)) {
        if (nub) { nub->noteDriverStart("super-start", kIOReturnError, nullptr); nub->endDriverStart(); }
		return false;
    }

    setProperty("HIDInvalidReportIDs", invalid_report_ids, 64);
    setProperty("HIDInvalidReportLengths", invalid_report_lengths, 64);
    setProperty("HIDHandlerFailures", handler_failures, 64);

    work_loop = IOWorkLoop::workLoop();
    if (!work_loop) {
        LOG("Could not create work loop!");
        failure = "work-loop"; status = kIOReturnNoMemory;
        goto exit;
    }
    
    input_gate = IOCommandGate::commandGate(this);
    if (!input_gate || work_loop->addEventSource(input_gate) != kIOReturnSuccess) {
        LOG("Could not create input command gate");
        failure = "input-gate";
        goto exit;
    }
    input_queue = new InputReports;
    input_scratch = new InputReports::Entry;
    input_lock = IOLockAlloc();
    input_source = IOInterruptEventSource::interruptEventSource(this,
        OSMemberFunctionCast(IOInterruptEventAction, this, &SurfaceHIDDriver::inputSignalled));
    if (!input_queue || !input_scratch || !input_lock || !input_source ||
        work_loop->addEventSource(input_source) != kIOReturnSuccess) {
        LOG("Could not create input queue");
        failure = "input-queue"; status = kIOReturnNoMemory;
        goto exit;
    }
    input_source->enable();
    touchpad_retry_timer = IOTimerEventSource::timerEventSource(this,
        OSMemberFunctionCast(IOTimerEventSource::Action, this, &SurfaceHIDDriver::touchpadRetryFired));
    if (!touchpad_retry_timer || work_loop->addEventSource(touchpad_retry_timer) != kIOReturnSuccess) {
        OSSafeReleaseNULL(touchpad_retry_timer);
        failure = "touchpad-retry-timer"; status = kIOReturnNoMemory;
        goto exit;
    }

    // create keyboard & touchpad devices
    keyboard = OSTypeAlloc(SurfaceHIDDevice);
    if (!keyboard) {
        LOG("Could not create keyboard device");
        failure = "keyboard-alloc"; status = kIOReturnNoMemory;
        goto exit;
    }
    if (legacy) {
        keyboard->device = SurfaceLegacyKeyboardDevice;
        keyboard->device_name = "Surface Legacy Keyboard";
    } else {
        keyboard->device = SurfaceKeyboardDevice;
        keyboard->device_name = "Surface Keyboard";
    }
    if (!keyboard->init() || !keyboard->attach(this)) {
        LOG("Could not init keyboard device");
        failure = "keyboard-attach"; detail = keyboard->attach_failure; status = keyboard->attach_status;
        goto exit;
    }
    // A rollback that stops and detaches a started IOHIDDevice leaves its HID
    // event service behind (kit 37/38: seven stale "Surface Keyboard" services,
    // one per touchpad-attach rollback). Allocate before the start; after it,
    // only the keyboard's own event registration can still roll back.
    kbd_report = IOBufferMemoryDescriptor::withCapacity(keyboard->inputCapacity(), kIODirectionNone);
    if (!kbd_report) {
        failure = "keyboard-report-alloc"; status = kIOReturnNoMemory;
        goto exit;
    }
    if (!keyboard->start(this)) {
        LOG("Could not start keyboard device");
        failure = "keyboard-start";
        goto exit;
    }
    keyboard_started = true;

    if (!legacy) {
        nub->setProperty("TypeCoverTouchpadBootRetries", 0ULL, 32);
        SurfaceHIDDevice* device = nullptr;
        IOBufferMemoryDescriptor* report = nullptr;
        bool published = attachTouchpad(device, report);
        if (published) publishTouchpad(this, device, report, nullptr, nullptr);
        // The first retry fires after the start has ended (1 s): the hub
        // admits the pass only for a started driver.
        noteTouchpadAttempt(published);
    }
    if (!legacy) {
        penstash = OSTypeAlloc(SurfaceHIDDevice);
        if (penstash) {
            penstash->device = SurfacePenstashDevice;
            penstash->device_name = "Surface Pen Stash";
            if (penstash->init() && penstash->attach(this) && penstash->start(this)) {
                penstash_started = true;
                if (penstash->inputCapacity())
                    pen_report = IOBufferMemoryDescriptor::withCapacity(penstash->inputCapacity(), kIODirectionNone);
                if (penstash->inputCapacity() && !pen_report) cleanupPenstash();
            } else cleanupPenstash();
        }
        setProperty("TypeCoverPenstashPublished", penstash_started);
    }
    if (!legacy) {
        pairing = OSTypeAlloc(SurfaceHIDDevice);
        if (pairing) {
            pairing->device = SurfacePairingDevice;
            pairing->device_name = "Surface Flex Pairing";
            if (pairing->init() && pairing->attach(this) && pairing->start(this)) {
                pairing_started = true;
                if (pairing->inputCapacity())
                    pairing_report = IOBufferMemoryDescriptor::withCapacity(pairing->inputCapacity(), kIODirectionNone);
                if (pairing->inputCapacity() && !pairing_report) cleanupPairing();
            } else cleanupPairing();
        }
        setProperty("TypeCoverPairingPublished", pairing_started);
    }
    nub->setProperty("TypeCoverPairingPresent", pairing_started);
    nub->setProperty("TypeCoverPenstashPresent", penstash_started);
    input_session.open();
    // Register last: the callback may arrive as soon as registration returns.
    status = nub->registerHIDEvent(this, OSMemberFunctionCast(SurfaceHIDNub::EventHandler, this, &SurfaceHIDDriver::eventReceived));
    if (status != kIOReturnSuccess) {
        LOG("HID event registration failed!");
        failure = "event-registration";
        goto exit;
    }
    if (!legacy) publishIdentity(nullptr);
    publishRemap();
    nub->noteDriverStart(nullptr, kIOReturnSuccess, nullptr);
    nub->endDriverStart();
    // #642: aced finds the driver by matching notification and writes its
    // stored KeyRemap; a re-created nub brings a new instance.
    registerService();
    return true;
exit:
    // Roll back before ending the start: the hub may terminate the nub after.
    releaseResources();
    // Visible without logs: ioreg -l -c SurfaceHIDNub.
    nub->noteDriverStart(failure ? failure : "unknown", status, detail);
    nub->endDriverStart();
    return false;
}

void SurfaceHIDDriver::stop(IOService *provider) {
    if (nub) nub->noteDriverStopped();
    releaseResources();
    super::stop(provider);
}

void SurfaceHIDDriver::releaseResources() {
    // Do not hold the HID gate while acquiring the SAM gate. Unregister first
    // drains callbacks (SAM -> HID lock order), then close input on our gate.
    if (touchpad_retry_timer) {
        touchpad_retry_timer->cancelTimeout();
        work_loop->removeEventSource(touchpad_retry_timer);
        OSSafeReleaseNULL(touchpad_retry_timer);
    }
    nub->unregisterHIDEvent(this);
    if (input_source) {
        // No producer is left; removing the source waits out a running drain.
        input_source->disable();
        work_loop->removeEventSource(input_source);
        OSSafeReleaseNULL(input_source);
    }
    if (input_gate) {
        input_gate->runAction(OSMemberFunctionCast(IOCommandGate::Action, this, &SurfaceHIDDriver::closeInput));
        work_loop->removeEventSource(input_gate);
        OSSafeReleaseNULL(input_gate);
    }
    OSSafeReleaseNULL(work_loop);
    // Reports still queued at stop are dropped, as after a close.
    delete input_queue; input_queue = nullptr;
    delete input_scratch; input_scratch = nullptr;
    if (input_lock) { IOLockFree(input_lock); input_lock = nullptr; }

    cleanupPairing();
    cleanupPenstash();
    OSSafeReleaseNULL(kbd_report);
    
    if (keyboard) {
        TypeCover::cleanupChild(keyboard_started, keyboard->getProvider() == this,
            [&]() { keyboard->stop(this); }, [&]() { keyboard->detach(this); });
        OSSafeReleaseNULL(keyboard);
    }
    cleanupTouchpad();
    parked_covers.drain([&](CoverDevices& set) { releaseCover(set); });
}

void SurfaceHIDDriver::releaseCover(CoverDevices& set) {
    // As for the active devices: termination has already stopped and detached
    // them; only a set still attached to us is stopped here.
    OSSafeReleaseNULL(set.kbd_report);
    OSSafeReleaseNULL(set.tpd_report);
    if (set.keyboard) {
        TypeCover::cleanupChild(set.keyboard_started, set.keyboard->getProvider() == this,
            [&]() { set.keyboard->stop(this); }, [&]() { set.keyboard->detach(this); });
        OSSafeReleaseNULL(set.keyboard);
    }
    if (set.touchpad) {
        TypeCover::cleanupChild(set.touchpad_started, set.touchpad->getProvider() == this,
            [&]() { set.touchpad->stop(this); }, [&]() { set.touchpad->detach(this); });
        OSSafeReleaseNULL(set.touchpad);
    }
}

TypeCover::CoverIdentity SurfaceHIDDriver::identityOf(const CoverDevices& set) {
    TypeCover::CoverIdentity identity;
    if (set.keyboard && set.keyboard_started) identity.keyboard = set.keyboard->identity();
    if (set.touchpad && set.touchpad_started) identity.touchpad = set.touchpad->identity();
    return identity;
}

SurfaceHIDDriver::CoverDevices SurfaceHIDDriver::activeCover() const {
    CoverDevices set;
    set.keyboard = keyboard; set.kbd_report = kbd_report; set.keyboard_started = keyboard_started;
    set.touchpad = touchpad; set.tpd_report = tpd_report; set.touchpad_started = touchpad_started;
    return set;
}

void SurfaceHIDDriver::installCover(const CoverDevices& set) {
    keyboard = set.keyboard; kbd_report = set.kbd_report; keyboard_started = set.keyboard_started;
    touchpad = set.touchpad; tpd_report = set.tpd_report; touchpad_started = set.touchpad_started;
}

TypeCover::HIDIdentity SurfaceHIDDriver::readIdentity(SurfaceHIDDeviceType device) {
    // The reads SurfaceHIDDevice::attach makes, with its length checks.
    SurfaceHIDDescriptor descriptor {};
    SurfaceHIDAttributes attributes {};
    if (getHIDDescriptor(device, &descriptor) != kIOReturnSuccess || descriptor.desc_len != sizeof(SurfaceHIDDescriptor) ||
        !descriptor.report_desc_len || descriptor.report_desc_len > 16384)
        return TypeCover::HIDIdentity();
    if (getHIDAttributes(device, &attributes) != kIOReturnSuccess || attributes.length != sizeof(SurfaceHIDAttributes))
        return TypeCover::HIDIdentity();
    UInt8* bytes = new UInt8[descriptor.report_desc_len];
    if (!bytes) return TypeCover::HIDIdentity();
    TypeCover::HIDIdentity identity;
    if (getReportDescriptor(device, bytes, descriptor.report_desc_len) == kIOReturnSuccess)
        identity = TypeCover::makeIdentity(attributes.vendor, attributes.product, attributes.version,
                                           bytes, descriptor.report_desc_len);
    delete[] bytes;
    return identity;
}

bool SurfaceHIDDriver::createKeyboard(const TypeCover::HIDIdentity& expected, CoverDevices& fresh) {
    SurfaceHIDDevice* device = OSTypeAlloc(SurfaceHIDDevice);
    if (!device) return false;
    device->device = SurfaceKeyboardDevice;
    device->device_name = "Surface Keyboard";
    IOBufferMemoryDescriptor* report = nullptr;
    bool created = TypeCover::createDevice(expected,
        [&]() { return device->init() && device->attach(this); },
        [&]() { return device->identity(); },
        // Allocate before the start, as SurfaceHIDDriver::start does.
        [&]() {
            report = IOBufferMemoryDescriptor::withCapacity(device->inputCapacity(), kIODirectionNone);
            return report && device->start(this);
        },
        [&]() {
            OSSafeReleaseNULL(report);
            if (device->getProvider() == this) device->detach(this);
        });
    if (!created) {
        OSSafeReleaseNULL(device);
        return false;
    }
    fresh.keyboard = device;
    fresh.kbd_report = report;
    fresh.keyboard_started = true;
    return true;
}

IOReturn SurfaceHIDDriver::swapCoverGated(OSObject* owner, void* index, void* fresh, void*, void*) {
    SurfaceHIDDriver* self = static_cast<SurfaceHIDDriver*>(owner);
    // Release held input on the leaving cover's devices (a no-op after the
    // detach already closed the session); the reopen opens it again.
    self->closeInput();
    CoverDevices active = self->activeCover();
    TypeCover::CoverIdentity active_id = identityOf(active);
    if (active.keyboard) active.keyboard->setParked(true);
    if (active.touchpad) active.touchpad->setParked(true);
    if (index) self->parked_covers.exchange(*static_cast<unsigned*>(index), active, active_id);
    else {
        const CoverDevices& set = *static_cast<CoverDevices*>(fresh);
        // planIdentity refused a full park list before the keyboard was built.
        if (!self->parked_covers.park(active, active_id, set, identityOf(set))) return kIOReturnNoSpace;
    }
    if (active.keyboard) active.keyboard->setParked(false);
    if (active.touchpad) active.touchpad->setParked(false);
    self->installCover(active);
    return kIOReturnSuccess;
}

void SurfaceHIDDriver::reconcileCoverIdentity() {
    TypeCover::CoverIdentity read;
    read.keyboard = readIdentity(SurfaceKeyboardDevice);
    if (read.keyboard.known) read.touchpad = readIdentity(SurfaceTouchpadDevice);
    CoverDevices fresh;
    TypeCover::IdentityResult result = TypeCover::reconcileCover(identityOf(activeCover()), read,
        parked_covers.identities(), parked_covers.count(), parked_covers.kCapacity,
        [&](const TypeCover::HIDIdentity& expected) { return createKeyboard(expected, fresh); },
        [&](unsigned index) { input_gate->runAction(&SurfaceHIDDriver::swapCoverGated, &index, nullptr); },
        [&]() { return input_gate->runAction(&SurfaceHIDDriver::swapCoverGated, nullptr, &fresh) == kIOReturnSuccess; });
    if (result == TypeCover::IdentityResult::Failed && fresh.keyboard) releaseCover(fresh);
    switch (result) {
        case TypeCover::IdentityResult::Rebuilt: ++identity_rebuilds; break;
        case TypeCover::IdentityResult::Reused:  ++identity_reuses; break;
        case TypeCover::IdentityResult::Unknown: ++identity_unknown; break;
        case TypeCover::IdentityResult::Failed:  ++identity_failures; break;
        case TypeCover::IdentityResult::Refused: ++identity_refusals; break;
        case TypeCover::IdentityResult::Same:    break;
    }
    ++identity_checks;
    publishIdentity(TypeCover::identityResultName(result));
}

void SurfaceHIDDriver::publishIdentity(const char* result) {
    // Readout for the Surface run: ioreg -l -c SurfaceHIDNub.
    if (result) {
        nub->setProperty("HIDIdentityChecks", identity_checks, 32);
        nub->setProperty("HIDIdentityRebuilds", identity_rebuilds, 32);
        nub->setProperty("HIDIdentityReuses", identity_reuses, 32);
        nub->setProperty("HIDIdentityUnknown", identity_unknown, 32);
        nub->setProperty("HIDIdentityFailures", identity_failures, 32);
        nub->setProperty("HIDIdentityRefusals", identity_refusals, 32);
        nub->setProperty("HIDIdentityResult", result);
    }
    nub->setProperty("HIDIdentityParked", parked_covers.count(), 32);
    TypeCover::CoverIdentity active = identityOf(activeCover());
    nub->setProperty("HIDIdentityKeyboardProduct", active.keyboard.product, 16);
    nub->setProperty("HIDIdentityTouchpadProduct", active.touchpad.product, 16);
}

void SurfaceHIDDriver::cleanupTouchpad() {
    OSSafeReleaseNULL(tpd_report);
    if (!touchpad) return;
    TypeCover::cleanupChild(touchpad_started, touchpad->getProvider() == this,
        [&]() { touchpad->stop(this); }, [&]() { touchpad->detach(this); });
    OSSafeReleaseNULL(touchpad);
}

bool SurfaceHIDDriver::attachTouchpad(SurfaceHIDDevice*& device, IOBufferMemoryDescriptor*& report) {
    const char* failure = nullptr;
    const char* detail = nullptr;
    IOReturn status = kIOReturnError;
    device = OSTypeAlloc(SurfaceHIDDevice);
    if (!device) { failure = "touchpad-alloc"; status = kIOReturnNoMemory; }
    else {
        device->device = SurfaceTouchpadDevice;
        device->device_name = "Surface Touchpad";
        if (!device->init() || !device->attach(this)) {
            failure = "touchpad-attach"; detail = device->attach_failure; status = device->attach_status;
        } else if (!(report = IOBufferMemoryDescriptor::withCapacity(device->inputCapacity(), kIODirectionNone))) {
            failure = "touchpad-report-alloc"; status = kIOReturnNoMemory;
        } else if (!device->start(this)) {
            failure = "touchpad-start";
        }
    }
    nub->setProperty("TypeCoverTouchpadAttempts", ++touchpad_attempts, 32);
    if (!failure) {
        nub->removeProperty("TypeCoverTouchpadFailure");
        nub->removeProperty("TypeCoverTouchpadStatus");
        nub->removeProperty("TypeCoverTouchpadDetail");
        nub->setProperty("TypeCoverTouchpadPresent", true);
        return true;
    }
    LOG("Surface touchpad not published: %s (%s) status %#x", failure, detail ? detail : "-", status);
    nub->setProperty("TypeCoverTouchpadFailure", failure);
    nub->setProperty("TypeCoverTouchpadStatus", static_cast<UInt32>(status), 32);
    if (detail) nub->setProperty("TypeCoverTouchpadDetail", detail);
    else nub->removeProperty("TypeCoverTouchpadDetail");
    nub->setProperty("TypeCoverTouchpadPresent", false);
    OSSafeReleaseNULL(report);
    if (device) {
        // Its start failed or never ran: detach only, as the start rollback does.
        bool started = false;
        TypeCover::cleanupChild(started, device->getProvider() == this, [&]() {}, [&]() { device->detach(this); });
        OSSafeReleaseNULL(device);
    }
    return false;
}

void SurfaceHIDDriver::noteTouchpadAttempt(bool published) {
    // Read the reply now: the next descriptor read replaces it.
    const bool empty = !published && nub->lastDescriptorEmptySlice();
    if (input_gate) input_gate->runAction(&SurfaceHIDDriver::noteTouchpadAttemptGated,
        reinterpret_cast<void*>(static_cast<uintptr_t>(published)), reinterpret_cast<void*>(static_cast<uintptr_t>(empty)));
}

IOReturn SurfaceHIDDriver::noteTouchpadAttemptGated(OSObject* owner, void* published, void* empty, void*, void*) {
    SurfaceHIDDriver* self = static_cast<SurfaceHIDDriver*>(owner);
    uint32_t delay = self->touchpad_boot_retry.afterAttempt(published != nullptr, empty != nullptr);
    if (!self->touchpad_retry_timer) return kIOReturnSuccess;
    if (delay) self->touchpad_retry_timer->setTimeoutMS(delay);
    else self->touchpad_retry_timer->cancelTimeout();
    return kIOReturnSuccess;
}

void SurfaceHIDDriver::touchpadRetryFired(IOTimerEventSource*) {
    // work_loop. Only asks for the pass: the attach runs on the hub's
    // lifecycle thread, like a reattach, and never blocks the keyboard here.
    if (touchpad_started || !touchpad_boot_retry.fire()) return;
    nub->setProperty("TypeCoverTouchpadBootRetries", touchpad_boot_retry.retries, 32);
    LOG("Surface touchpad: boot retry %u (empty descriptor slice)", touchpad_boot_retry.retries);
    if (!nub->requestTouchpadRetry()) touchpad_boot_retry.refused();
}

IOReturn SurfaceHIDDriver::publishTouchpad(OSObject* owner, void* device, void* report, void*, void*) {
    SurfaceHIDDriver* self = static_cast<SurfaceHIDDriver*>(owner);
    self->touchpad = static_cast<SurfaceHIDDevice*>(device);
    self->tpd_report = static_cast<IOBufferMemoryDescriptor*>(report);
    self->touchpad_started = true;
    return kIOReturnSuccess;
}

void SurfaceHIDDriver::cleanupPenstash() {
    OSSafeReleaseNULL(pen_report);
    if (!penstash) return;
    TypeCover::cleanupChild(penstash_started, penstash->getProvider() == this,
        [&]() { penstash->stop(this); }, [&]() { penstash->detach(this); });
    OSSafeReleaseNULL(penstash);
}

void SurfaceHIDDriver::cleanupPairing() {
    OSSafeReleaseNULL(pairing_report);
    if (!pairing) return;
    TypeCover::cleanupChild(pairing_started, pairing->getProvider() == this,
        [&]() { pairing->stop(this); }, [&]() { pairing->detach(this); });
    OSSafeReleaseNULL(pairing);
}

IOReturn SurfaceHIDDriver::setProperties(OSObject *properties) {
    OSDictionary* dictionary = OSDynamicCast(OSDictionary, properties);
    OSObject* value = dictionary ? dictionary->getObject("KeyRemap") : nullptr;
    if (dictionary && !value && (dictionary->getObject("KeyModifierSwap") || dictionary->getObject("KeyFunctionRow") ||
                                 dictionary->getObject("KeyCopilotTarget")))
        return setKeyOption(dictionary);
    if (!value) return super::setProperties(properties);
    if (!coverSettingWriter()) return kIOReturnNotPrivileged;
    if (dictionary->getCount() != 1) return kIOReturnBadArgument;
    TypeCover::RemapTable table;
    if (!TypeCover::parseRemap(value, table)) return kIOReturnBadArgument;
    if (!input_gate) return kIOReturnNotReady;
    return input_gate->runAction(&SurfaceHIDDriver::setRemapGated, &table);
}

// On the input gate: a key held now keeps what it pressed until it is released.
IOReturn SurfaceHIDDriver::setRemapGated(OSObject* owner, void* table, void*, void*, void*) {
    SurfaceHIDDriver* self = OSDynamicCast(SurfaceHIDDriver, owner);
    if (!self) return kIOReturnBadArgument;
    self->remap_table = *static_cast<const TypeCover::RemapTable*>(table);
    self->publishRemap();
    return kIOReturnSuccess;
}

IOReturn SurfaceHIDDriver::setKeyOption(OSDictionary* dictionary) {
    if (!coverSettingWriter()) return kIOReturnNotPrivileged;
    if (dictionary->getCount() != 1) return kIOReturnBadArgument;
    TypeCover::KeyOptions options = key_options;
    if (OSObject* swap = dictionary->getObject("KeyModifierSwap")) {
        OSBoolean* on = OSDynamicCast(OSBoolean, swap);
        if (!on) return kIOReturnBadArgument;
        options.swapOptionCommand = on->isTrue();
    } else if (OSObject* row = dictionary->getObject("KeyFunctionRow")) {
        OSString* name = OSDynamicCast(OSString, row);
        if (!name || !(name->isEqualTo("special") || name->isEqualTo("standard"))) return kIOReturnBadArgument;
        options.standardFunctionKeys = name->isEqualTo("standard");
    } else {
        OSString* name = OSDynamicCast(OSString, dictionary->getObject("KeyCopilotTarget"));
        int target = name ? TypeCover::copilotTargetIndex(name->getCStringNoCopy()) : -1;
        if (target < 0) return kIOReturnBadArgument;
        options.copilotTarget = static_cast<uint8_t>(target);
    }
    if (!input_gate) return kIOReturnNotReady;
    return input_gate->runAction(&SurfaceHIDDriver::setKeyOptionsGated, &options);
}

// On the input gate, like the table: held keys keep what they pressed.
IOReturn SurfaceHIDDriver::setKeyOptionsGated(OSObject* owner, void* options, void*, void*, void*) {
    SurfaceHIDDriver* self = OSDynamicCast(SurfaceHIDDriver, owner);
    if (!self) return kIOReturnBadArgument;
    self->key_options = *static_cast<const TypeCover::KeyOptions*>(options);
    self->publishRemap();
    return kIOReturnSuccess;
}

void SurfaceHIDDriver::publishRemap() {
    TypeCover::publishKeySettings(this, remap_table, key_options);
}

bool SurfaceHIDDriver::requestCoverReprobe() {
    bool admitted = nub && nub->requestCoverReprobe();
    setProperty("TypeCoverReprobeRequested", admitted);
    return admitted;
}

IOReturn SurfaceHIDDriver::getHIDDescriptor(SurfaceHIDDeviceType device, SurfaceHIDDescriptor *desc) {
    return nub->getHIDDescriptor(device, desc);
}

IOReturn SurfaceHIDDriver::getHIDAttributes(SurfaceHIDDeviceType device, SurfaceHIDAttributes *attr) {
    return nub->getHIDAttributes(device, attr);
}

IOReturn SurfaceHIDDriver::getReportDescriptor(SurfaceHIDDeviceType device, UInt8 *buffer, UInt16 len) {
    return nub->getReportDescriptor(device, buffer, len);
}

IOReturn SurfaceHIDDriver::getRawReport(SurfaceHIDDeviceType device, UInt8 report_id, UInt8 *buffer, UInt16 len, UInt16 *actual) {
    return nub->getHIDRawReport(device, report_id, buffer, len, actual);
}

IOReturn SurfaceHIDDriver::setRawReport(SurfaceHIDDeviceType device, UInt8 report_id, bool feature, UInt8 *buffer, UInt16 len) {
    return nub->setHIDRawReport(device, report_id, feature, buffer, len);
}
