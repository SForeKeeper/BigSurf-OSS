// SPDX-License-Identifier: BSD-3-Clause
#include "PlatformButtons.hpp"
#include "ButtonReports.hpp"
#include "../GPIO/SurfaceWakeRoute.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
OSDefineMetaClassAndStructors(PlatformButtonHID, IOHIDDevice);
OSDefineMetaClassAndStructors(PlatformButtons, IOService);

bool PlatformButtonHID::handleStart(IOService *provider) {
    if (!IOHIDDevice::handleStart(provider)) return false;
    setProperty("Built-In", kOSBooleanTrue);
    return true;
}
IOReturn PlatformButtonHID::newReportDescriptor(IOMemoryDescriptor **out) const {
    if (!out) return kIOReturnBadArgument;
    // Consumer volume bits, a separate Generic Desktop System Power Down, and a
    // keyboard collection for the lock-screen shortcut (ButtonReports.hpp).
    static const UInt8 bytes[] = {
        0x05,0x0c,0x09,1,0xa1,1,0x85,1,0x15,0,0x25,1,0x75,1,0x95,2,
        0x09,0xe9,0x09,0xea,0x81,2,0x75,6,0x95,1,0x81,3,0xc0,
        0x05,1,0x09,0x80,0xa1,1,0x85,2,0x15,0,0x25,1,0x75,1,0x95,1,
        0x09,0x81,0x81,2,0x75,7,0x95,1,0x81,3,0xc0,
        0x05,1,0x09,6,0xa1,1,0x85,3,0x05,7,0x19,0xe0,0x29,0xe7,0x15,0,0x25,1,
        0x75,1,0x95,8,0x81,2,0x95,1,0x75,8,0x15,0,0x25,0x65,0x19,0,0x29,0x65,0x81,0,0xc0
    };
    *out = IOBufferMemoryDescriptor::withBytes(bytes, sizeof(bytes), kIODirectionNone);
    return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}
OSString *PlatformButtonHID::newProductString() const { return OSString::withCString("BigSurf Platform Buttons"); }
OSString *PlatformButtonHID::newTransportString() const { return OSString::withCString("GPIO"); }
IOReturn PlatformButtonHID::report(const BigSurfButtons::Reports &r) {
    const UInt8 *data[] = {r.volume, r.power, r.keyboard};
    const size_t length[] = {sizeof(r.volume), sizeof(r.power), sizeof(r.keyboard)};
    IOReturn result = kIOReturnSuccess;
    for (unsigned i = 0; i < 3; ++i) {
        auto buffer = IOBufferMemoryDescriptor::withBytes(data[i], length[i], kIODirectionNone);
        if (!buffer) return kIOReturnNoMemory;
        IOReturn status = handleReport(buffer, kIOHIDReportTypeInput);
        buffer->release();
        if (status != kIOReturnSuccess) result = status;
    }
    return result;
}

bool PlatformButtons::firmware(IOACPIPlatformDevice *device) {
    // MSHW0040 modern OEM revision, Linux soc_button_array contract.
    // References:
    // - refs/linux/drivers/input/misc/soc_button_array.c: soc_device_check_MSHW0040
    // - refs/linux-surface/patches/6.12/0008-surface-button.patch: accept revision 0 on AMD variants
    //   and verify MSHW0040_DSM_GET_OMPR (bit 2) support via Function 0 query bitmask.
    const UInt8 uuid[] = {0x69,0x5c,0xd0,0x6f,0xe3,0xcd,0xf4,0x49,0x95,0xed,0xab,0x16,0x65,0x49,0x80,0x35};

    // Query Function 0 bitmask (acpi_check_dsm).
    bool dsmSupported = false;
    OSObject *args0[] = {OSData::withBytes(uuid, sizeof(uuid)), OSNumber::withNumber(1ULL, 32),
                         OSNumber::withNumber(0ULL, 32), OSArray::withCapacity(1)};
    if (args0[0] && args0[1] && args0[2] && args0[3]) {
        OSObject *reply0 = nullptr;
        if (device->evaluateObject("_DSM", &reply0, args0, 4) == kIOReturnSuccess && reply0) {
            auto data0 = OSDynamicCast(OSData, reply0);
            if (data0 && data0->getLength() >= 1) {
                const uint8_t *bytes = static_cast<const uint8_t *>(data0->getBytesNoCopy());
                // acpi_check_dsm(BIT(MSHW0040_DSM_GET_OMPR)): bit 0 (any supported) and bit 2.
                if ((bytes[0] & 0x05) == 0x05) dsmSupported = true;
            }
            reply0->release();
        }
    }
    for (auto object : args0) if (object) object->release();

    // Query Function 2: OEM Platform Revision.
    OSObject *args2[] = {OSData::withBytes(uuid, sizeof(uuid)), OSNumber::withNumber(1ULL, 32),
                         OSNumber::withNumber(2ULL, 32), OSArray::withCapacity(1)};
    OSObject *reply2 = nullptr;
    bool evaluated2 = false;
    uint64_t revValue = 0;
    bool hasRevision = false;
    if (args2[0] && args2[1] && args2[2] && args2[3]) {
        if (device->evaluateObject("_DSM", &reply2, args2, 4) == kIOReturnSuccess && reply2) {
            evaluated2 = true;
            if (auto num = OSDynamicCast(OSNumber, reply2)) {
                revValue = num->unsigned64BitValue();
                hasRevision = true;
            } else if (auto data = OSDynamicCast(OSData, reply2)) {
                size_t len = data->getLength();
                const uint8_t *b = static_cast<const uint8_t *>(data->getBytesNoCopy());
                for (size_t i = 0; i < len && i < 8; ++i) revValue |= uint64_t(b[i]) << (i * 8);
                hasRevision = true;
            }
            reply2->release();
        }
    }
    for (auto object : args2) if (object) object->release();

    // linux-surface 0008-surface-button.patch: require OMPR support via function 0;
    // revision 0 is then accepted on modern devices.
    (void)evaluated2;
    if (!dsmSupported) return false;

    if (hasRevision) {
        auto revNumber = OSNumber::withNumber(revValue, 64);
        if (revNumber) {
            setProperty("OEMPlatformRevision", revNumber);
            revNumber->release();
        }
    }

    OSObject *reply = nullptr;
    IOReturn r = device->evaluateObject("_CRS", &reply);
    auto data = OSDynamicCast(OSData, reply);
    bool ok = r == kIOReturnSuccess && data && BigSurfButtons::resources(
        static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength(), resources);
    if (reply) reply->release();
    return ok;
}
void PlatformButtons::diagnostics(const char *stage) {
    setProperty("ButtonStage", stage);
    setProperty("ButtonInputEnabled", inputEnabled);
    setProperty("ButtonHeldMask", state, 8);
    setProperty("ButtonSampleCount", samples, 32);
    setProperty("ButtonFailureCount", failures, 32);
    setProperty("ButtonTransitionCount", transitions, 32);
    setProperty("VolumeChordCount", policy.chord.chords, 32);
    setProperty("PowerKeyHibernateArm", BigSurfButtons::name(policy.pressArm));
    if (s0ixEnabled) setProperty("PowerKeyWakeArmed", powerWakeArmed);
    const char *names[] = {"Power", "VolumeUp", "VolumeDown"};
    for (unsigned i = 0; i < 3; ++i) {
        char key[64];
        snprintf(key, sizeof(key), "%sInterruptCount", names[i]);
        setProperty(key, __sync_fetch_and_add(&irqCount[i], 0), 32);
        snprintf(key, sizeof(key), "%sResourceSource", names[i]); setProperty(key, resources[i].source);
        snprintf(key, sizeof(key), "%sPin", names[i]); setProperty(key, resources[i].pin, 16);
    }
}
void PlatformButtons::interrupt(OSObject *target, void *ref, IOService *, int) {
    // GPIO invokes this under its registry lock. Never enter our workloop here.
    auto self = static_cast<PlatformButtons *>(target);
    unsigned index = static_cast<unsigned>(reinterpret_cast<uintptr_t>(ref));
    if (index < 3) __sync_fetch_and_add(&self->irqCount[index], 1);
    // Linux gpio_keys_gpio_isr: an edge only schedules the debounced read.
    // thread_call_enter never blocks, so it is safe under the GPIO lock.
    if (self->kick) thread_call_enter(self->kick);
}
void PlatformButtons::kicked(thread_call_param_t owner, thread_call_param_t) {
    auto self = static_cast<PlatformButtons *>(owner);
    if (self->gate) self->gate->runAction(wake);
}
IOReturn PlatformButtons::wake(OSObject *owner, void *, void *, void *, void *) {
    auto self = static_cast<PlatformButtons *>(owner);
    // Latch: an edge storm must not keep pushing the sample timer out.
    if (!self->stopping && self->awake && self->bound && !self->fast) { self->fast = true; self->timer->setTimeoutMS(1); }
    return kIOReturnSuccess;
}
void PlatformButtons::releaseInput() {
    if (hidStarted && hid) hid->report(BigSurfButtons::released());
    state = 0;
    policy.clear();
    for (auto &button : debounce) button.clear();
}
void PlatformButtons::disconnect() {
    // Our timer/gate serializes publication. GPIO unregister drains callbacks.
    releaseInput();
    for (unsigned i = 0; i < 3; ++i) {
        if (gpio[i]) {
            if (claimed[i]) gpio[i]->unregisterInterrupt(resources[i].pin);
            gpio[i]->release(); gpio[i] = nullptr;
        }
        claimed[i] = false;
    }
    powerWakeArmed = resumePending = false;
    bound = false;
}
bool PlatformButtons::bind() {
    // Nonblocking and repeatable: no child input service until ALL providers bind.
    OSDictionary *match = serviceMatching("VoodooGPIO");
    OSIterator *iterator = match ? getMatchingServices(match) : nullptr;
    if (match) match->release();
    if (!iterator) return false;
    bool duplicate = false;
    while (auto object = iterator->getNextObject()) {
        auto provider = OSDynamicCast(VoodooGPIO, object);
        if (!provider || provider->isInactive()) continue;
        OSObject *identity = provider->copyProperty("BigSurfACPIResourceSource");
        auto source = OSDynamicCast(OSString, identity);
        for (unsigned i = 0; source && i < 3; ++i) {
            if (!source->isEqualTo(resources[i].source)) continue;
            if (gpio[i] && gpio[i] != provider) duplicate = true;
            else if (!gpio[i]) { provider->retain(); gpio[i] = provider; }
        }
        if (identity) identity->release();
    }
    iterator->release();
    if (duplicate || !gpio[0] || !gpio[1] || !gpio[2]) { disconnect(); return false; }
    for (unsigned i = 0; i < 3; ++i) {
        IOReturn r = gpio[i]->registerInterrupt(resources[i].pin, this, interrupt,
                                               reinterpret_cast<void *>(uintptr_t(i)));
        if (r != kIOReturnSuccess) { disconnect(); return false; }
        claimed[i] = true;
        bool high;
        // gpio_keys requests both edges for GPIO buttons regardless of GpioInt flags.
        if (gpio[i]->setInterruptTypeForPin(resources[i].pin, 3) != kIOReturnSuccess ||
            gpio[i]->readInputForPin(resources[i].pin, &high) != kIOReturnSuccess) {
            disconnect(); return false;
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        if (gpio[i]->enableInterrupt(resources[i].pin) != kIOReturnSuccess) { disconnect(); return false; }
    }
    if (s0ixEnabled) {
        const IOReturn result = SurfacePowerWake::matches(resources[0].source, resources[0].pin)
            ? gpio[0]->setWakeEnabledForPin(resources[0].pin, true) : kIOReturnUnsupported;
        powerWakeArmed = result == kIOReturnSuccess;
        setProperty("PowerKeyWakeArmStatus", UInt32(result), 32);
        setProperty("PowerKeyWakeArmed", powerWakeArmed);
    }
    bound = true;
    return true;
}
bool PlatformButtons::publishInput() {
    if (!inputEnabled || hidStarted) return true;
    if (!hid) {
        hid = new PlatformButtonHID;
        if (!hid || !hid->init()) { if (hid) hid->release(); hid = nullptr; return false; }
    }
    if (!hidAttached) hidAttached = hid->attach(this);
    if (!hidAttached) return false;
    hidStarted = hid->start(this);
    if (!hidStarted) { hid->detach(this); hidAttached = false; hid->release(); hid = nullptr; return false; }
    hid->registerService();
    return true;
}
void PlatformButtons::poll() {
    if (stopping || !awake) return;
    // The GPIO parent may wake after this service. Leave its registration in
    // place until it has captured the wake status and restored the input.
    if (resumePending) {
        if (!gpio[0]->isInactive() && gpio[0]->getProperty("BigSurfGPIOAwake") == kOSBooleanFalse) {
            timer->setTimeoutMS(100);
            return;
        }
        // Use the normal rebind path to recover any pin whose PM restore failed.
        disconnect();
    }
    if (!bound && !bind()) { diagnostics("waiting-for-providers"); timer->setTimeoutMS(1000); return; }
    if (!publishInput()) { ++failures; disconnect(); diagnostics("input-start-failed"); timer->setTimeoutMS(1000); return; }
    uint64_t absolute, ns; clock_get_uptime(&absolute); absolutetime_to_nanoseconds(absolute, &ns);
    const uint64_t now = ns / 1000000;
    UInt8 next = state;
    for (unsigned i = 0; i < 3; ++i) {
        bool high = true;
        if (gpio[i]->isInactive() || gpio[i]->readInputForPin(resources[i].pin, &high) != kIOReturnSuccess) {
            ++failures; disconnect(); diagnostics("provider-unavailable"); timer->setTimeoutMS(1000); return;
        }
        // Electrical active-low sampled on our own workloop; callbacks just count.
        debounce[i].observe(!high, now);
        if (i == 0) wakePress.observe(!high, now);
        bool pressed;
        if (debounce[i].settle(now, pressed)) {
            if (pressed) next |= 1u << i; else next &= ~(1u << i);
            ++transitions;
        }
    }
    ++samples;
    // Bit 0 is power, sent as PowerKeyAction says (by default lock-screen,
    // Ctrl+Cmd+Q: a System Power Down press would sleep the machine;
    // native-power sends it only while hibernation is armed, #436). The
    // volume bits go through the VolumeChordAction filter, which also needs a
    // sample at the end of its window while a button is held.
    const UInt32 chords = policy.chord.chords;
    if (!policy.update(wakePress.filter(next), now, [this](const BigSurfButtons::Reports &r) {
            return !hidStarted || hid->report(r) == kIOReturnSuccess; })) {
        ++failures; disconnect(); diagnostics("report-failed"); timer->setTimeoutMS(1000); return;
    }
    state = next;
    // Sampling is a debounce/state oracle, never counted as interrupt evidence.
    // Linux gpio_keys samples only after an edge. Sample every 10 ms only while
    // a debounce is pending or a button is held; otherwise wait for an edge,
    // with a 1 s backstop that also covers lost edges.
    bool busy = next != 0 || wakePress.suppressing;
    busy = busy || policy.pending();
    for (unsigned i = 0; i < 3; ++i) busy = busy || debounce[i].pending;
    // Publish on every state change too, so a release is never shown as held.
    if ((samples % 100) == 1 || next != 0 || published != next || chords != policy.chord.chords) {
        diagnostics("ready"); published = next;
    }
    fast = busy;
    timer->setTimeoutMS(busy ? 10 : 1000);
}
// #436 (ButtonReports.hpp HibernateArm): the root domain's pmset hibernatemode
// and SleepDisabled, read once per native-power press on the work loop.
BigSurfButtons::HibernateArm PlatformButtons::readHibernateArm(void *) {
    IOPMrootDomain *root = getPMRootDomain();
    if (!root) return BigSurfButtons::HibernateArm::Unreadable;
    OSObject *mode = root->copyProperty("Hibernate Mode");
    OSObject *disabled = root->copyProperty("SleepDisabled");
    auto number = OSDynamicCast(OSNumber, mode);
    const auto arm = BigSurfButtons::hibernateArm(number != nullptr, number ? number->unsigned32BitValue() : 0,
                                                  disabled == kOSBooleanTrue);
    if (mode) mode->release();
    if (disabled) disabled->release();
    return arm;
}
void PlatformButtons::publishSettings() {
    setProperty("PowerKeyInputEnabled", policy.power == BigSurfButtons::PowerAction::NativePower);
    setProperty("PowerKeyAction", BigSurfButtons::name(policy.power));
    setProperty("VolumeChordAction", BigSurfButtons::name(policy.chordAction));
    setProperty("VolumeChordCount", policy.chord.chords, 32);
}
IOReturn PlatformButtons::setProperties(OSObject *properties) {
    // #642: one setting, alone in its dictionary, from an administrator (root
    // or the admin group; aced runs as root), as BigSurfTouchAdapter's
    // settings. It applies from the next report on the driver's work loop; a
    // power press already held keeps the action it started with.
    auto dict = OSDynamicCast(OSDictionary, properties);
    const char *key = nullptr;
    static const char *const settingKeys[] = {"PowerKeyAction", "VolumeChordAction"};
    if (dict) for (auto k : settingKeys) if (dict->getObject(k)) { key = k; break; }
    if (!key) return super::setProperties(properties);
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    auto value = OSDynamicCast(OSString, dict->getObject(key));
    if (!value || dict->getCount() != 1) return kIOReturnBadArgument;
    if (!gate) return kIOReturnNotReady;
    struct Change { const char *key, *value; } change{key, value->getCStringNoCopy()};
    return gate->runAction([](OSObject *owner, void *arg, void *, void *, void *) -> IOReturn {
        auto self = static_cast<PlatformButtons *>(owner);
        auto c = static_cast<Change *>(arg);
        // Without EnableButtonInput there is no HID device to send through.
        if (!self->inputEnabled || self->stopping) return kIOReturnNotReady;
        if (!BigSurfButtons::apply(self->policy, c->key, c->value)) return kIOReturnBadArgument;
        self->publishSettings();
        return kIOReturnSuccess;
    }, &change);
}
void PlatformButtons::tick(OSObject *owner, IOTimerEventSource *) { static_cast<PlatformButtons *>(owner)->poll(); }
IOReturn PlatformButtons::power(OSObject *owner, void *arg, void *, void *, void *) {
    auto self = static_cast<PlatformButtons *>(owner);
    self->awake = arg != nullptr;
    if (!self->awake) {
        self->timer->cancelTimeout();
        if (self->powerWakeArmed) {
            self->releaseInput();
            self->wakePress.begin();
            self->resumePending = true;
        } else self->disconnect();
        self->diagnostics("suspended");
    }
    else if (!self->stopping) self->timer->setTimeoutMS(1);
    return kIOReturnSuccess;
}
IOReturn PlatformButtons::shutdown(OSObject *owner, void *, void *, void *, void *) {
    auto self = static_cast<PlatformButtons *>(owner);
    self->stopping = true;
    if (self->timer) self->timer->cancelTimeout();
    self->disconnect();
    return kIOReturnSuccess;
}
bool PlatformButtons::start(IOService *provider) {
    if (!super::start(provider)) return false;
    auto device = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!device || !firmware(device)) { super::stop(provider); return false; }
    inputEnabled = getProperty("EnableButtonInput") == kOSBooleanTrue;
    int s0ix = 0;
    s0ixEnabled = PE_parse_boot_argn("bigsurf-s0ix", &s0ix, sizeof(s0ix)) && s0ix == 1;
    // The personality's EnablePowerKeyInput is the start value; setProperties
    // (PowerKeyAction, VolumeChordAction) changes both at run time.
    policy.setPower(!inputEnabled ? BigSurfButtons::PowerAction::CountOnly
                    : getProperty("EnablePowerKeyInput") == kOSBooleanTrue ? BigSurfButtons::PowerAction::NativePower
                    : BigSurfButtons::PowerAction::LockScreen);
    policy.readArm = readHibernateArm;
    publishSettings();
    loop = IOWorkLoop::workLoop();
    gate = IOCommandGate::commandGate(this);
    timer = IOTimerEventSource::timerEventSource(this, tick);
    kick = thread_call_allocate(kicked, this);
    if (!loop || !gate || !timer || !kick || loop->addEventSource(gate) != kIOReturnSuccess ||
        loop->addEventSource(timer) != kIOReturnSuccess) { cleanup(); super::stop(provider); return false; }
    PMinit(); pmStarted = true; provider->joinPMtree(this);
    static IOPMPowerState states[2] = {{1,0,0,0,0,0,0,0,0,0,0,0},
        {1,kIOPMPowerOn,kIOPMPowerOn,kIOPMPowerOn,0,0,0,0,0,0,0,0}};
    registerPowerDriver(this, states, 2);
    diagnostics("waiting-for-providers"); registerService();
    // A PM-off callback during registration must not be overwritten here.
    timer->setTimeoutMS(1);
    return true;
}
IOReturn PlatformButtons::setPowerState(unsigned long whichState, IOService *device) {
    if (device == this && gate) gate->runAction(power, reinterpret_cast<void *>(uintptr_t(whichState != 0)));
    return kIOPMAckImplied;
}
void PlatformButtons::cleanup() {
    if (gate && gate->getWorkLoop()) gate->runAction(shutdown);
    else { stopping = true; disconnect(); }
    // Interrupts are unregistered (callbacks drained); wait out a running kick.
    if (kick) { thread_call_cancel_wait(kick); thread_call_free(kick); kick = nullptr; }
    if (hid) {
        if (hidStarted) hid->terminate(kIOServiceRequired | kIOServiceSynchronous);
        else if (hidAttached) hid->detach(this);
        hid->release(); hid = nullptr; hidStarted = hidAttached = false;
    }
    if (timer) { timer->cancelTimeout(); if (timer->getWorkLoop()) loop->removeEventSource(timer); timer->release(); timer = nullptr; }
    if (gate) { if (gate->getWorkLoop()) loop->removeEventSource(gate); gate->release(); gate = nullptr; }
    if (loop) { loop->release(); loop = nullptr; }
}
void PlatformButtons::stop(IOService *provider) {
    if (pmStarted) { PMstop(); pmStarted = false; }
    cleanup(); super::stop(provider);
}
void PlatformButtons::free() { cleanup(); super::free(); }
