#include "SAMTelemetry.hpp"
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <IOKit/IOUserClient.h>
#include <sys/proc.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#define super SurfaceSerialHubClient
OSDefineMetaClassAndStructors(SAMTelemetry, SurfaceSerialHubClient)
namespace {
// Linux ssam_retry: up to three attempts on a timeout or I/O error.
UInt64 uptimeNs() {
    UInt64 ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns;
}
template<class F> IOReturn retry(F request) {
    IOReturn result = kIOReturnError;
    for (unsigned i = 0; i < 3; ++i) {
        result = request();
        if (result != kIOReturnTimeout && result != kIOReturnIOError && result != kIOReturnNotResponding) break;
    }
    return result;
}
class HubTransport final : public BigSurfSAM::Transport {
    SurfaceSerialHubDriver *hub;
    volatile UInt32 *available;
    UInt32 *sources, *states, *length;
public:
    explicit HubTransport(SurfaceSerialHubDriver *value, volatile UInt32 *ready, UInt32 *sq, UInt32 *st, UInt32 *len) : hub(value), available(ready), sources(sq), states(st), length(len) {}
    bool read(const BigSurfSAM::Command &c, uint8_t *bytes, uint16_t capacity, uint16_t &actual) override {
        if (!__sync_fetch_and_add(available, 0)) return false;
        uint8_t argument[4] {uint8_t(c.argument), uint8_t(c.argument >> 8), uint8_t(c.argument >> 16), uint8_t(c.argument >> 24)};
        if (c.category == 0x26 && c.command == 1) { ++*sources; *length = 0; }
        if (c.category == 0x26 && c.command == 2) ++*states;
        bool ok = retry([&] { return hub->getResponseCapacity(c.category, c.target, c.instance, c.command,
            c.hasArgument ? argument : nullptr, c.hasArgument ? 4 : 0, true, bytes, capacity, &actual); }) == kIOReturnSuccess;
        if (c.category == 0x26 && c.command == 1 && ok) *length = actual;
        return ok;
    }
};
void number(OSDictionary *d, const char *key, UInt64 value) {
    OSNumber *n = OSNumber::withNumber(value, 64);
    if (n) { d->setObject(key, n); n->release(); }
}
void string(OSDictionary *d, const char *key, const char *value) {
    OSString *s = OSString::withCString(value);
    if (s) { d->setObject(key, s); s->release(); }
}
void known(OSDictionary *d, const char *key, UInt32 value) {
    if (value != BigSurfSAM::Unknown) number(d, key, value);
}
}
bool SAMTelemetry::start(IOService *provider) {
    if (!super::start(provider)) return false;
    hub = OSDynamicCast(SurfaceSerialHubDriver, provider);
    if (!hub) return false;
    // Explicit opt-in personality; preserve the installed TypeCover bundle.
    fanEnabled = getProperty("BigSurfPollFanRPM") == kOSBooleanTrue;
    postureCandidate = getProperty("BigSurfPostureCandidate") == kOSBooleanTrue;
    postureEnabled = getProperty("BigSurfPollPosture") == kOSBooleanTrue;
    // -sam-smc (#220): SMC keys from this poll's values; absent, nothing below touches SMC.
    smcEnabled = BigSurfSAM::smcplugin::requested();
    loop = IOWorkLoop::workLoop();
    gate = IOCommandGate::commandGate(this);
    timer = IOTimerEventSource::timerEventSource(this, tick);
    eventTimer = IOTimerEventSource::timerEventSource(this, tick);
    acRecheckTimer = IOTimerEventSource::timerEventSource(this, tick);
    postureRecheckTimer = IOTimerEventSource::timerEventSource(this, tick);
    events = IOInterruptEventSource::interruptEventSource(this, invalidate);
    if (!loop || !gate || !timer || !eventTimer || !acRecheckTimer || !postureRecheckTimer || !events || loop->addEventSource(gate) != kIOReturnSuccess) {
        cleanup(); return false;
    }
    if (loop->addEventSource(timer) != kIOReturnSuccess) { cleanup(); return false; }
    if (loop->addEventSource(eventTimer) != kIOReturnSuccess) { cleanup(); return false; }
    if (loop->addEventSource(acRecheckTimer) != kIOReturnSuccess) { cleanup(); return false; }
    if (loop->addEventSource(postureRecheckTimer) != kIOReturnSuccess) { cleanup(); return false; }
    if (loop->addEventSource(events) != kIOReturnSuccess) { cleanup(); return false; }
    // Registration runs on the provider gate. Callbacks only signal events,
    // never query synchronously from the provider workloop.
    subscribed = hub->registerEvent(this, SurfaceSerialEventHostManagedV1, 2, 0) == kIOReturnSuccess;
    if (postureEnabled) postureSubscribed = hub->registerEvent(this, SurfaceSerialEventHostManagedV1, 0x26, 0) == kIOReturnSuccess;
    setProperty("PostureEventsSubscribed", postureSubscribed);
    setProperty("BatteryEventsSubscribed", subscribed);
    setProperty("TelemetrySchemaVersion", 1, 32);
    setProperty("ReadOnlyTelemetry", false);
    setProperty("ChargeLimitValid", false);
    powerSource = new SAMPowerSource;
    if (!powerSource || !powerSource->init()) { cleanup(); return false; }
    powerAttached = powerSource->attach(this);
    if (!powerAttached) { cleanup(); return false; }
    powerStarted = powerSource->start(this);
    if (!powerStarted) { cleanup(); return false; }
    powerSource->publish(BigSurfSAM::Sample {});
    powerSource->registerService();
    if (gate->runAction(begin) != kIOReturnSuccess) { cleanup(); return false; }
    registerService();
    republish.noteRegistered();
    return true;
}
IOReturn SAMTelemetry::message(UInt32 type, IOService *provider, void *argument) {
    if (type == kBigSurfSAMMessageCoverConnection) {
        // ssam_kip_sw_notif on CONNECTION_CHANGED: settle for up to 15 queries.
        __sync_lock_test_and_set(&postureRecheck, BigSurfSAM::PostureConnectionUpdates);
        signalInvalidation();
        return kIOReturnSuccess;
    }
    if (type == kBigSurfSAMMessageQuiesce || type == kBigSurfSAMMessageReady) {
        // Called on the provider gate: never wait for our workloop here.
        __sync_lock_test_and_set(&available, 0);
        __sync_fetch_and_add(&epoch, 1);
        // Linux surface_charger resume re-checks AC, which schedules the 5 s battery update.
        __sync_lock_test_and_set(&acRecheck, type == kBigSurfSAMMessageReady);
        // ssam_tablet_sw_resume: one delayed query; suspend cancels the sequence.
        __sync_lock_test_and_set(&postureRecheck, type == kBigSurfSAMMessageReady ? BigSurfSAM::PostureResumeUpdates : 0);
        // Linux surface_battery resume runs spwr_battery_recheck_full; a SAM reset rereads everything.
        requests.request(BigSurfSAM::ReadAll);
        if (type == kBigSurfSAMMessageReady) { republish.ready(); __sync_lock_test_and_set(&available, 1); }
        signalInvalidation();
        return kIOReturnSuccess;
    }
    return super::message(type, provider, argument);
}
void SAMTelemetry::signalInvalidation() {
    if (!callbacks.enter()) return;
    // A successful lease pins source attachment as well as object lifetime.
    events->interruptOccurred(nullptr, nullptr, 0);
    callbacks.leave();
}
void SAMTelemetry::publishUnavailable() {
    timer->cancelTimeout();
    eventTimer->cancelTimeout();
    acRecheckTimer->cancelTimeout();
    postureRecheckTimer->cancelTimeout();
    postureSettle.cancel();
    powerSource->publish(BigSurfSAM::Sample {});
    publishAvailability(false, false, 0);
    batteryHold.reset(__sync_fetch_and_add(&epoch, 0));
    shown = BigSurfSAM::Sample {};
    removeProperty("Telemetry");
    if (smcEnabled) BigSurfSAM::smcplugin::unavailable();
    setProperty("PlatformProfileValid", false);
    setProperty("TransportAvailable", false);
}
// BatteryStale: the published battery holds a failed field's last good value,
// read at BatteryStaleSinceNs. BatteryUnavailableCount counts valid-to-
// unavailable publishes (the menu's X or empty battery), the last at
// BatteryLastUnavailableNs; all times are uptime ns, as HIDInputLastLateNs.
void SAMTelemetry::publishAvailability(bool valid, bool stale, UInt64 staleSince) {
    const UInt32 drops = batteryShown.drops;
    batteryShown.note(valid, uptimeNs());
    setProperty("BatteryStale", stale);
    setProperty("BatteryStaleSinceNs", stale ? staleSince : 0, 64);
    if (drops != batteryShown.drops || !getProperty("BatteryUnavailableCount")) {
        setProperty("BatteryUnavailableCount", batteryShown.drops, 32);
        setProperty("BatteryLastUnavailableNs", batteryShown.lastDropNs, 64);
    }
}
void SAMTelemetry::eventReceived(UInt8 tc, UInt8 tid, UInt8 iid, UInt8 cid, UInt8 *, UInt16) {
    const BigSurfSAM::Notification kind = BigSurfSAM::notification(tc, tid, iid, cid);
    if (kind == BigSurfSAM::Notification::Posture) __sync_fetch_and_add(&postureEvents, 1);
    if (kind == BigSurfSAM::Notification::Status) __sync_fetch_and_add(&statusEvents, 1);
    if (kind == BigSurfSAM::Notification::Information) __sync_fetch_and_add(&informationEvents, 1);
    if (kind == BigSurfSAM::Notification::AC) __sync_fetch_and_add(&adapterEvents, 1);
    // An event rereads only what its Linux handler rereads (reads()). The 5 s
    // battery recheck after an adapter change is armed by the refresh that
    // sees PSR change (adapterChanged).
    const UInt32 reads = BigSurfSAM::reads(kind);
    if (!reads) return;
    requests.request(reads);
    // The software interrupt transfers invalidations to our own workloop.
    // Do not enter our gate or manipulate a timer from the provider gate.
    // The handoff closes and drains before cleanup removes the event source.
    signalInvalidation();
}
void SAMTelemetry::invalidate(OSObject *owner, IOInterruptEventSource *, int) {
    SAMTelemetry *self = OSDynamicCast(SAMTelemetry, owner);
    if (self && !self->stopping) {
        if (!__sync_fetch_and_add(&self->available, 0)) self->publishUnavailable();
        else {
            // Events before the 1 ms deadline share one refresh (RefreshRequests).
            if (self->requests.waiting()) self->eventTimer->setTimeoutMS(1);
            // Linux surface_battery: SPWR_AC_BAT_UPDATE_DELAY (5000 ms) is a dedicated
            // delayed work that must not be cancelled by immediate BST/BIX events.
            if (__sync_lock_test_and_set(&self->acRecheck, 0))
                self->acRecheckTimer->setTimeoutMS(5000);
            // sp11-linux/kernel/sp11-tablet-mode-resume-resync.patch:
            // ssam_tablet_sw_resume queries immediately and once after 2s; a
            // KIP connection change re-queries every 2 s until settled (15 at
            // most). A separate source preserves that deadline across events.
            const UInt32 updates = __sync_lock_test_and_set(&self->postureRecheck, 0);
            if (updates && self->postureEnabled) {
                self->postureSettle.schedule(updates);
                self->postureRecheckTimer->setTimeoutMS(BigSurfSAM::PostureSettleDelayMs);
            }
            // aced rewrites its stored values (PlatformProfile) after a SAM reset.
            if (self->republish.take()) {
                self->restoreChargeLimit();
                self->registerService(kIOServiceAsynchronous);
            }
        }
    }
}
void SAMTelemetry::tick(OSObject *owner, IOTimerEventSource *sender) {
    SAMTelemetry *self = OSDynamicCast(SAMTelemetry, owner);
    if (!self || self->stopping) return;
    using BigSurfSAM::RefreshSource;
    const RefreshSource source = sender == self->timer ? RefreshSource::Periodic :
        sender == self->acRecheckTimer ? RefreshSource::AdapterRecheck :
        sender == self->postureRecheckTimer ? RefreshSource::PostureRecheck : RefreshSource::Event;
    if (source == RefreshSource::PostureRecheck && !self->postureSettle.fire()) return;
    // Every source takes the pending event reads; one a sweep took reads nothing later.
    const UInt32 reads = BigSurfSAM::refreshReads(source, self->requests.take());
    if (reads) self->refresh(reads);
    if (source == RefreshSource::PostureRecheck && self->postureSettle.rearm() && !self->stopping)
        self->postureRecheckTimer->setTimeoutMS(BigSurfSAM::PostureSettleDelayMs);
}
void SAMTelemetry::refresh(UInt32 reads) {
    // Invalidation actions run after this refresh on our workloop, so an event
    // during a slow read always schedules another refresh.
    if (!__sync_fetch_and_add(&available, 0)) { publishUnavailable(); return; }
    const UInt32 started = __sync_fetch_and_add(&epoch, 0);
    // Only a full sweep restarts the 30 s period, so events cannot postpone it.
    const bool full = reads == BigSurfSAM::ReadAll;
    if (full) timer->setTimeoutMS(30000);
    if (full) ++fullSweeps; else ++partialRefreshes;
    if (!subscribed) subscribed = hub->registerEvent(this, SurfaceSerialEventHostManagedV1, 2, 0) == kIOReturnSuccess;
    if (postureEnabled && !postureSubscribed) postureSubscribed = hub->registerEvent(this, SurfaceSerialEventHostManagedV1, 0x26, 0) == kIOReturnSuccess;
    setProperty("BatteryEventsSubscribed", subscribed);
    setProperty("PostureEventsSubscribed", postureSubscribed);
    if (postureCache.epoch != started) postureCache.reset(started);
    HubTransport transport(hub, &available, &postureSourceQueries, &postureStateQueries, &postureReplyLength);
    BigSurfSAM::Sample s = BigSurfSAM::collect(transport, fanEnabled, postureEnabled, getProperty("BigSurfPollThermalLabels") == kOSBooleanTrue, postureCandidate ? &postureCache : nullptr, reads);
    setProperty("PostureSourceQueryCount", postureSourceQueries, 32);
    setProperty("PostureStateQueryCount", postureStateQueries, 32);
    setProperty("PostureSourceReplyLength", postureReplyLength, 32);
    setProperty("PostureEventCount", __sync_fetch_and_add(&postureEvents, 0), 32);
    setProperty("BatteryStatusEventCount", __sync_fetch_and_add(&statusEvents, 0), 32);
    setProperty("BatteryInformationEventCount", __sync_fetch_and_add(&informationEvents, 0), 32);
    setProperty("AdapterEventCount", __sync_fetch_and_add(&adapterEvents, 0), 32);
    setProperty("TelemetryFullSweeps", fullSweeps, 32);
    setProperty("TelemetryPartialRefreshes", partialRefreshes, 32);
    UInt32 profile = 0;
    const bool profileRead = reads & BigSurfSAM::ReadProfile;
    bool profileValid = profileRead && readProfile(profile);
    // A quiesce/ready cycle invalidates even a successful old response.
    if (!__sync_fetch_and_add(&available, 0) || started != __sync_fetch_and_add(&epoch, 0)) { postureCache.reset(__sync_fetch_and_add(&epoch, 0)); publishUnavailable(); return; }
    setProperty("TransportAvailable", true);
    // Linux reads the protection policy once, at probe; a failed read is retried on the next sweep.
    if (full && !chargeLimit.policyRead && readProtectionPolicy()) publishChargeLimit();
    if (postureEnabled && (reads & BigSurfSAM::ReadPosture)) postureSettle.answered(s.postureValid && s.tabletValid);
    setProperty("PostureSettleRemaining", postureSettle.count, 32);
    if (reads & BigSurfSAM::ReadPresence) setAlarm(s, started);
    // The Telemetry dictionary below reports this refresh's reads; the power
    // source gets failed and unread battery fields from their last good read.
    if (batteryHold.epoch != started) batteryHold.reset(started);
    const BigSurfSAM::Applied applied = BigSurfSAM::apply(batteryHold, shown, s, reads, uptimeNs());
    const UInt32 held = applied.held;
    if (applied.adapterChanged) acRecheckTimer->setTimeoutMS(5000);
    setProperty("BatteryHeldPolls", batteryHold.heldPolls, 32);
    if (reads & BigSurfSAM::ReadBattery) {
        powerSource->publish(applied.published);
        publishAvailability(BigSurfSAM::power(applied.published).valid, applied.held != 0, applied.staleSince);
    }
    if (smcEnabled && (reads & BigSurfSAM::ReadSensors)) {
        // The key set follows the advertised mask of the first poll that read it.
        if (s.sensorsValid && !BigSurfSAM::smcplugin::armed()) BigSurfSAM::smcplugin::arm(this, s.sensors, fanEnabled);
        BigSurfSAM::smcplugin::publish(s);
        char text[256]; BigSurfSAM::smcplugin::status(text, sizeof(text));
        setProperty("SMCStatus", text);
        setProperty("SMCReads", BigSurfSAM::smcplugin::reads(), 64);
    }
    if (profileRead) {
        setProperty("PlatformProfileValid", profileValid);
        setProperty("PlatformProfile", profile, 32);
    }
    // The dictionary shows each group from the last refresh that read it
    // (apply/merge); a full sweep replaces every group, so no value survives a failed read.
    const BigSurfSAM::Sample &v = shown;
    OSDictionary *d = OSDictionary::withCapacity(52);
    if (d) {
        number(d, "Generation", ++generation);
        number(d, "RefreshReads", applied.groups);
        number(d, "FullSweeps", fullSweeps);
        number(d, "PartialRefreshes", partialRefreshes);
        d->setObject("PresenceValid", v.presenceValid ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("InformationValid", v.informationValid ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("StatusValid", v.statusValid ? kOSBooleanTrue : kOSBooleanFalse);
        d->setObject("ACValid", v.acValid ? kOSBooleanTrue : kOSBooleanFalse);
        number(d, "BatteryHeldFields", held);
        d->setObject("SensorsValid", v.sensorsValid ? kOSBooleanTrue : kOSBooleanFalse);
        if (v.presenceValid) { number(d, "BatterySTA", v.presence); d->setObject("BatteryPresent", (v.presence & 0x10) ? kOSBooleanTrue : kOSBooleanFalse); }
        if (v.acValid) { number(d, "ACSourceRaw", v.ac); d->setObject("ACOnline", v.ac ? kOSBooleanTrue : kOSBooleanFalse); }
        if (v.informationValid) {
            const char *keys[] = {"PowerUnit", "DesignCapacity", "FullCapacity", "Technology", "DesignVoltageMV",
                "WarningCapacity", "LowCapacity", "CycleCount", "MeasurementAccuracy", "MaxSamplingTimeMS",
                "MinSamplingTimeMS", "MaxAverageIntervalMS", "MinAverageIntervalMS", "CapacityGranularity1", "CapacityGranularity2"};
            for (unsigned i = 0; i < 15; ++i) known(d, keys[i], v.info.fields[i]);
            string(d, "CapacityUnit", v.info.fields[0] ? "mAh" : "mWh");
            string(d, "RateUnit", v.info.fields[0] ? "mA" : "mW");
            string(d, "Model", v.info.model); string(d, "Serial", v.info.serial);
            string(d, "Chemistry", v.info.chemistry); string(d, "Manufacturer", v.info.manufacturer);
        }
        if (v.statusValid) {
            known(d, "StateBits", v.bst.state); known(d, "RateMagnitude", v.bst.rate);
            known(d, "RemainingCapacity", v.bst.remaining); known(d, "VoltageMV", v.bst.voltage);
        }
        if (v.sensorsValid) number(d, "AvailableThermalSensors", v.sensors);
        number(d, "ValidThermalSensors", v.temperatureValid);
        OSArray *temperatures = OSArray::withCapacity(16);
        if (temperatures) {
            for (unsigned i = 0; i < 16; ++i) {
                OSDictionary *entry = OSDictionary::withCapacity(2);
                if (!entry) continue;
                if (v.temperatureValid & (1U << i)) {
                    number(entry, "Instance", i + 1);
                    if (v.nameValid & (1U << i)) string(entry, "FirmwareLabel", v.names[i]);
                    // OSNumber has no signed type: publish signed decimal text,
                    // with explicit unit, to avoid turning negatives into huge unsigned values.
                    char value[24]; snprintf(value, sizeof(value), "%d", v.milliCelsius[i]);
                    string(entry, "MilliCelsius", value);
                    temperatures->setObject(entry);
                }
                entry->release();
            }
            d->setObject("Temperatures", temperatures); temperatures->release();
        }
        if (postureEnabled) {
            d->setObject("PostureValid", v.postureValid ? kOSBooleanTrue : kOSBooleanFalse);
            if (v.postureValid) { number(d, "PostureSource", v.postureSource); number(d, "PostureState", v.postureState); }
            if (v.tabletValid) d->setObject("TabletMode", v.tablet ? kOSBooleanTrue : kOSBooleanFalse);
        }
        if (fanEnabled) {
            d->setObject("FanValid", v.fanValid ? kOSBooleanTrue : kOSBooleanFalse);
            if (v.fanValid) number(d, "FanRPM", v.fan);
        }
        // One replace per refresh; groups not read keep their last read (merge).
        setProperty("Telemetry", d); d->release();
    }
}
IOReturn SAMTelemetry::begin(OSObject *owner, void *, void *, void *, void *) {
    SAMTelemetry *self = OSDynamicCast(SAMTelemetry, owner);
    if (!self->callbacks.open()) return kIOReturnAborted;
    self->timer->setTimeoutMS(1);
    return kIOReturnSuccess;
}
IOReturn SAMTelemetry::shutDown(OSObject *owner, void *, void *, void *, void *) {
    SAMTelemetry *self = OSDynamicCast(SAMTelemetry, owner);
    self->stopping = true;
    if (self->timer) self->timer->cancelTimeout();
    if (self->eventTimer) self->eventTimer->cancelTimeout();
    if (self->acRecheckTimer) self->acRecheckTimer->cancelTimeout();
    if (self->postureRecheckTimer) self->postureRecheckTimer->cancelTimeout();
    return kIOReturnSuccess;
}
void SAMTelemetry::cleanup() {
    // Close first so provider callbacks cannot race event-source removal. A
    // refresh already running may still register an initially failed endpoint;
    // drain it before reading subscription flags for the final unregistration.
    callbacks.close();
    if (gate && gate->getWorkLoop()) gate->runAction(shutDown);
    if (smcEnabled) BigSurfSAM::smcplugin::disarm();
    if (hub && subscribed) { hub->unregisterEvent(this, SurfaceSerialEventHostManagedV1, 2, 0); subscribed = false; }
    if (hub && postureSubscribed) { hub->unregisterEvent(this, SurfaceSerialEventHostManagedV1, 0x26, 0); postureSubscribed = false; }
    // Do not hold our private gate while calling the provider. Every admitted
    // callback only signals and leaves; none can wait on this cleanup thread.
    // Teardown cannot release an attached source while such a signal is active.
    while (!callbacks.drained()) IOSleep(1);
    if (events) { if (events->getWorkLoop()) loop->removeEventSource(events); events->release(); events = nullptr; }
    if (postureRecheckTimer) { postureRecheckTimer->cancelTimeout(); if (postureRecheckTimer->getWorkLoop()) loop->removeEventSource(postureRecheckTimer); postureRecheckTimer->release(); postureRecheckTimer = nullptr; }
    if (acRecheckTimer) { acRecheckTimer->cancelTimeout(); if (acRecheckTimer->getWorkLoop()) loop->removeEventSource(acRecheckTimer); acRecheckTimer->release(); acRecheckTimer = nullptr; }
    if (eventTimer) { eventTimer->cancelTimeout(); if (eventTimer->getWorkLoop()) loop->removeEventSource(eventTimer); eventTimer->release(); eventTimer = nullptr; }
    if (timer) { timer->cancelTimeout(); if (timer->getWorkLoop()) loop->removeEventSource(timer); timer->release(); timer = nullptr; }
    if (gate) { if (gate->getWorkLoop()) loop->removeEventSource(gate); gate->release(); gate = nullptr; }
    if (powerSource) { if (powerStarted) { powerSource->publish(BigSurfSAM::Sample {}); powerSource->stop(this); } if (powerAttached) powerSource->detach(this); powerSource->release(); powerSource = nullptr; powerStarted = powerAttached = false; }
    if (loop) { loop->release(); loop = nullptr; }
    hub = nullptr;
}
void SAMTelemetry::stop(IOService *provider) { cleanup(); super::stop(provider); }
void SAMTelemetry::free() { cleanup(); super::free(); }

// Linux surface_battery programs _BTP to the design warning capacity when the
// battery appears, so the EC raises a status event at the warning level.
void SAMTelemetry::setAlarm(const BigSurfSAM::Sample &s, UInt32 started) {
    const bool present = s.presenceValid && (s.presence & 0x10);
    if (!present) { alarmEpoch = UINT32_MAX; return; }
    if (!s.informationValid || alarmEpoch == started) return;
    const UInt32 warning = s.info.fields[5] == BigSurfSAM::Unknown ? 0 : s.info.fields[5];
    UInt8 bytes[4] {UInt8(warning), UInt8(warning >> 8), UInt8(warning >> 16), UInt8(warning >> 24)};
    const bool set = retry([&] { return hub->submitCommandAndWaitACK(2, 1, 1, 4, bytes, 4); }) == kIOReturnSuccess;
    setProperty("BatteryAlarmSet", set);
    setProperty("BatteryAlarm", warning, 32);
    if (set) alarmEpoch = started;
}
// Explicit administrator policy only: no profile changes at load or AC changes.
bool SAMTelemetry::readProfile(UInt32 &profile) {
    if (!__sync_fetch_and_add(&available, 0)) return false;
    UInt8 bytes[8]; UInt16 actual = 0;
    if (retry([&] { return hub->getResponseCapacity(3, 1, 0, 2, nullptr, 0, true, bytes, sizeof(bytes), &actual); }) != kIOReturnSuccess || actual != 8) return false;
    profile = BigSurfSAM::le32(bytes); return profile >= 1 && profile <= 4;
}
bool SAMTelemetry::writeProfile(UInt32 profile) {
    if (!__sync_fetch_and_add(&available, 0)) return false;
    UInt8 bytes[4] {UInt8(profile), 0, 0, 0};
    return retry([&] { return hub->submitCommandAndWaitACK(3, 1, 0, 3, bytes, 4); }) == kIOReturnSuccess;
}
bool SAMTelemetry::readProtectionPolicy() {
    if (!__sync_fetch_and_add(&available, 0)) return false;
    UInt8 policy = 0; UInt16 actual = 0;
    using namespace BigSurfSAM;
    // Linux's probe sends it once, without ssam_retry (patch :171).
    if (hub->getResponseCapacity(PolicyCategory, PolicyTarget, PolicyInstance, PolicyCommand, nullptr, 0, true,
                                 &policy, sizeof(policy), &actual) != kIOReturnSuccess || actual != PolicyResponseLength) return false;
    chargeLimit.policyAnswered(policy);
    return true;
}
// ssam_retry(ssam_bat_set_charge_mode, ...) (patch :103): ACK only, no response.
bool SAMTelemetry::writeChargeMode(UInt32 limit) {
    using namespace BigSurfSAM;
    UInt8 payload[ChargeModeLength];
    chargeModePayload(limit, payload);
    return retry([&] { return hub->submitCommandAndWaitACK(ChargeModeCategory, ChargeModeTarget, ChargeModeInstance,
                                                           ChargeModeCommand, payload, ChargeModeLength); }) == kIOReturnSuccess;
}
void SAMTelemetry::publishChargeLimit() {
    if (chargeLimit.policyRead) {
        setProperty("SAMProtectionPolicy", chargeLimit.policy, 8);
        setProperty("ChargeLimitSupported", chargeLimit.supported);
    }
    setProperty("ChargeLimitValid", chargeLimit.valid);
    if (chargeLimit.valid) setProperty("ChargeLimit", chargeLimit.limit, 32);
    else removeProperty("ChargeLimit");
}
// surface_battery_resume (patch :208-215) re-sends the last limit in case the
// firmware lost it. Linux only warns on failure; here the readout turns unknown
// (ChargeLimitValid false), since nothing reads a kernel warning.
void SAMTelemetry::restoreChargeLimit() {
    if (!chargeLimit.valid || !__sync_fetch_and_add(&available, 0)) return;
    const bool ok = writeChargeMode(chargeLimit.limit);
    setProperty("ChargeLimitLastRestoreSucceeded", ok);
    if (!ok) chargeLimit.reset();
    publishChargeLimit();
}
// Explicit administrator request only: nothing is written at load. Linux's probe
// sets adaptive charging because its sysfs value needs a known start; here the
// value reads unknown (ChargeLimitValid false) until a write, and a write at load
// would replace a limit the firmware holds without the owner asking.
IOReturn SAMTelemetry::setChargeLimit(OSObject *owner, void *argument, void *, void *, void *) {
    SAMTelemetry *self = OSDynamicCast(SAMTelemetry, owner);
    if (self->stopping || !__sync_fetch_and_add(&self->available, 0)) return kIOReturnNotReady;
    const UInt32 limit = *static_cast<UInt32 *>(argument);
    if (!self->chargeLimit.policyRead) {
        if (!self->readProtectionPolicy()) return kIOReturnIOError;
        self->publishChargeLimit();
    }
    // Linux exposes the property only when the policy has bit 4 (patch :171-172).
    if (!self->chargeLimit.supported) return kIOReturnUnsupported;
    const bool ok = self->writeChargeMode(limit);
    self->setProperty("ChargeLimitLastRequestSucceeded", ok);
    if (!ok) return kIOReturnIOError;
    self->chargeLimit.acknowledged(limit);
    self->publishChargeLimit();
    return kIOReturnSuccess;
}
IOReturn SAMTelemetry::setProperties(OSObject *properties) {
    if (IOUserClient::clientHasPrivilege(current_task(), kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
    OSDictionary *dictionary = OSDynamicCast(OSDictionary, properties);
    // ChargeLimit 50..100 alone in the dictionary (100 is adaptive charging).
    if (dictionary && dictionary->getObject("ChargeLimit")) {
        OSNumber *limit = OSDynamicCast(OSNumber, dictionary->getObject("ChargeLimit"));
        if (!limit || dictionary->getCount() != 1 || !BigSurfSAM::chargeLimitInRange(limit->unsigned64BitValue())) return kIOReturnBadArgument;
        UInt32 requested = limit->unsigned32BitValue();
        return gate ? gate->runAction(setChargeLimit, &requested) : kIOReturnNotReady;
    }
    OSNumber *profile = dictionary ? OSDynamicCast(OSNumber, dictionary->getObject("PlatformProfile")) : nullptr;
    OSObject *expectedObject = dictionary ? dictionary->getObject("ExpectedPlatformProfile") : nullptr;
    OSNumber *expected = OSDynamicCast(OSNumber, expectedObject);
    if (!profile || dictionary->getCount() != (expectedObject ? 2U : 1U) || profile->unsigned64BitValue() < 1 || profile->unsigned64BitValue() > 4 ||
        (expectedObject && (!expected || expected->unsigned64BitValue() < 1 || expected->unsigned64BitValue() > 4))) return kIOReturnBadArgument;
    UInt32 requested[2] {profile->unsigned32BitValue(), expected ? expected->unsigned32BitValue() : 0};
    return gate ? gate->runAction(setProfile, requested) : kIOReturnNotReady;
}
IOReturn SAMTelemetry::setProfile(OSObject *owner, void *argument, void *, void *, void *) {
    SAMTelemetry *self = OSDynamicCast(SAMTelemetry, owner);
    if (self->stopping || !__sync_fetch_and_add(&self->available, 0)) return kIOReturnNotReady;
    const UInt32 started = __sync_fetch_and_add(&self->epoch, 0);
    UInt32 previous = 0, observed = 0, requested = *static_cast<UInt32 *>(argument);
    self->setProperty("PlatformProfileLastRequestSucceeded", false);
    self->setProperty("PlatformProfileTMPReadbackVerified", false);
    self->setProperty("FanProfileACKConfirmed", false);
    self->setProperty("PlatformProfileRollbackAttempted", false);
    self->setProperty("PlatformProfileRollbackTMPVerified", false);
    self->setProperty("PlatformProfileRollbackFanACKConfirmed", false);
    self->setProperty("PlatformProfileRollbackTMPVerifiedFanACKConfirmed", false);
    self->setProperty("PlatformProfileStage", "read-previous");
    if (!self->readProfile(previous)) return kIOReturnIOError;
    UInt32 expected = static_cast<UInt32 *>(argument)[1];
    if (expected && previous != expected) { self->setProperty("PlatformProfileStage", "conditional-conflict"); return kIOReturnBusy; }
    self->setProperty("PlatformProfileStage", "write-tmp-readback");
    bool thermal = self->writeProfile(requested) && self->readProfile(observed) && observed == requested;
    self->setProperty("PlatformProfileStage", thermal ? "fan-ack" : "tmp-failed");
    UInt8 fan = BigSurfSAM::fanProfile(requested);
    bool submitted = thermal && started == __sync_fetch_and_add(&self->epoch, 0) && __sync_fetch_and_add(&self->available, 0) && (!self->fanEnabled || retry([&] { return self->hub->submitCommandAndWaitACK(5, 1, 1, 0x0e, &fan, 1); }) == kIOReturnSuccess);
    self->setProperty("PlatformProfileTMPReadbackVerified", thermal);
    self->setProperty("FanProfileACKConfirmed", submitted && self->fanEnabled);
    self->setProperty("FanProfileReadbackAvailable", false);
    bool rollbackAllowed = !submitted && started == __sync_fetch_and_add(&self->epoch, 0) && __sync_fetch_and_add(&self->available, 0);
    self->setProperty("PlatformProfileRollbackAttempted", rollbackAllowed);
    self->setProperty("PlatformProfileRollbackTMPVerified", false);
    self->setProperty("PlatformProfileRollbackFanACKConfirmed", false);
    if (rollbackAllowed) {
        // Bounded best-effort rollback; a failed read/write may have reached EC.
        bool restored = started == __sync_fetch_and_add(&self->epoch, 0) && __sync_fetch_and_add(&self->available, 0) && self->writeProfile(previous) && self->readProfile(observed) && observed == previous;
        self->setProperty("PlatformProfileRollbackTMPVerified", restored);
        fan = BigSurfSAM::fanProfile(previous);
        bool fanRestored = self->fanEnabled && started == __sync_fetch_and_add(&self->epoch, 0) && __sync_fetch_and_add(&self->available, 0) && retry([&] { return self->hub->submitCommandAndWaitACK(5, 1, 1, 0x0e, &fan, 1); }) == kIOReturnSuccess;
        self->setProperty("PlatformProfileRollbackFanACKConfirmed", fanRestored);
        restored = restored && (!self->fanEnabled || fanRestored);
        self->setProperty("PlatformProfileRollbackTMPVerifiedFanACKConfirmed", restored);
    }
    submitted = submitted && __sync_fetch_and_add(&self->available, 0) && started == __sync_fetch_and_add(&self->epoch, 0);
    self->setProperty("PlatformProfileStage", submitted ? "complete" : (__sync_fetch_and_add(&self->available, 0) ? "failed" : "unavailable"));
    self->setProperty("PlatformProfileLastRequestSucceeded", submitted);
    if (submitted) { self->setProperty("PlatformProfile", requested, 32); self->setProperty("PlatformProfileValid", true); }
    else self->setProperty("PlatformProfileValid", false);
    self->timer->setTimeoutMS(1);
    return submitted ? kIOReturnSuccess : kIOReturnIOError;
}
