#include <IOKit/IOService.h>
#include <IOKit/IOKitKeys.h>
#include "../TypeCover/BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SurfaceSerialHubDriver.hpp"
#ifdef BIT
#undef BIT
#endif
#include "VoodooGPIO.hpp"
#include "WakeResource.hpp"
#include "BindingEpoch.hpp"
#include "PowerReconciliation.hpp"

// Optional diagnostic consumer. No root-domain wake assertion is made here.
class SAMWake : public IOService {
    OSDeclareDefaultStructors(SAMWake);
    VoodooGPIO *gpio {nullptr};
    bool registered {false};
    bool enabled {false};
    bool armed {false};
    UInt64 edges {0};
    SurfaceSerialHubDriver *hub {nullptr};
    thread_call_t power_call {nullptr};
    IOLock *power_lock {nullptr};
    bool stopping {false};
    BigSurfSAMWake::PowerReconciliation recovery;
    VoodooGPIO *ack_gpio {nullptr}, *candidate {nullptr};
    IOLock *binding_lock {nullptr};
    thread_call_t binding_call {nullptr};
    BigSurfSAMWake::BindingEpoch binding_epoch;
    UInt64 candidate_epoch {0};
    IONotifier *match_notifier {nullptr}, *termination_notifier {nullptr};
    static bool matches(IOService *service) {
        OSString *source = OSDynamicCast(OSString, service->getProperty("BigSurfACPIResourceSource"));
        return !service->isInactive() && OSDynamicCast(VoodooGPIO, service) && source &&
            source->isEqualTo("\\_SB.GPI5") && service->getProperty("BigSurfGPIOWakeCapable") == kOSBooleanTrue;
    }
    static bool appeared(void *target, void *, IOService *service, IONotifier *) {
        SAMWake *self = static_cast<SAMWake *>(target);
        if (!matches(service)) return true;
        IOLockLock(self->power_lock);
        VoodooGPIO *replaced = nullptr;
        if (!self->stopping && (!self->gpio || self->gpio->isInactive()) && (!self->candidate || self->candidate->isInactive())) {
            replaced = self->candidate;
            self->candidate = OSDynamicCast(VoodooGPIO, service);
            self->candidate->retain();
            self->candidate_epoch = self->binding_epoch.offer();
            thread_call_enter(self->binding_call);
        }
        IOLockUnlock(self->power_lock);
        OSSafeReleaseNULL(replaced);
        return true;
    }
    static bool disappeared(void *target, void *, IOService *service, IONotifier *) {
        SAMWake *self = static_cast<SAMWake *>(target);
        IOLockLock(self->power_lock);
        if (!self->stopping && (service == self->gpio || service == self->candidate)) {
            if (service == self->candidate) self->binding_epoch.invalidate();
            thread_call_enter(self->binding_call);
        }
        IOLockUnlock(self->power_lock);
        return true;
    }
    // binding_lock serializes GPIO API calls with detach, never PM preparation.
    // No notification removal or GPIO call occurs under power_lock.
    void unbind() {
        IOLockLock(power_lock);
        VoodooGPIO *previous = gpio;
        bool was_registered = registered;
        gpio = nullptr;
        registered = false;
        recovery.unbind();
        IOLockUnlock(power_lock);
        if (!previous) return;
        if (was_registered) {
            previous->deRegisterInterestedDriver(this);
            previous->setWakeEnabledForPin(40, false);
            previous->disableInterrupt(40);
            previous->unregisterInterrupt(40);
        }
        previous->release();
        armed = false;
        setProperty("SAMWakeArmed", false);
        setProperty("SAMWakeArmStateKnown", false);
        setProperty("SAMWakePolicy", "waiting-for-controller");
    }
    static void bindingCall(thread_call_param_t context, thread_call_param_t) {
        SAMWake *self = static_cast<SAMWake *>(context);
        IOLockLock(self->binding_lock);
        IOLockLock(self->power_lock);
        VoodooGPIO *next = self->candidate;
        UInt64 token = self->candidate_epoch;
        self->candidate = nullptr; // Transfer the callback's retained reference.
        bool active = self->binding_epoch.accepts(token);
        bool lost = self->gpio && self->gpio->isInactive();
        IOLockUnlock(self->power_lock);
        if (lost) self->unbind();
        if (active && next && matches(next) && !self->gpio) {
            IOReturn status = next->registerInterrupt(40, self, interrupt, nullptr);
            bool installed = status == kIOReturnSuccess;
            if (installed) status = next->setInterruptTypeForPin(40, IRQ_TYPE_EDGE_RISING);
            IOLockLock(self->power_lock);
            UInt64 recoveryBinding = 0;
            bool keep = status == kIOReturnSuccess && self->binding_epoch.accepts(token) && !next->isInactive();
            if (keep) {
                self->gpio = next;
                self->registered = true;
                // Allow synchronous off to cancel the initial intent while
                // keeping already queued workers out until registration returns.
                recoveryBinding = self->recovery.beginBinding();
            }
            IOLockUnlock(self->power_lock);
            if (keep) {
                next->registerInterestedDriver(self);
                IOLockLock(self->power_lock);
                self->recovery.finishBinding(recoveryBinding);
                if (self->recovery.admitted()) thread_call_enter(self->power_call);
                IOLockUnlock(self->power_lock);
                next = nullptr; // Bound provider owns the retained reference.
                self->setProperty("SAMWakePolicy", "explicit-opt-in");
            } else if (installed) next->unregisterInterrupt(40);
            self->setProperty("SAMWakeSetupStatus", static_cast<UInt32>(status), 32);
            // Only NotReady is transient; other setup failures are published and final.
            if (next && !next->isInactive() && status == kIOReturnNotReady) {
                IOLockLock(self->power_lock);
                if (!self->stopping && !self->candidate) {
                    self->candidate = next;
                    next = nullptr;
                    self->candidate_epoch = self->binding_epoch.offer();
                    uint64_t deadline;
                    clock_interval_to_deadline(1000, kMillisecondScale, &deadline);
                    thread_call_enter_delayed(self->binding_call, deadline);
                }
                IOLockUnlock(self->power_lock);
            }
        }
        OSSafeReleaseNULL(next);
        IOLockUnlock(self->binding_lock);
    }
    static void powerCall(thread_call_param_t context, thread_call_param_t) {
        SAMWake *self = static_cast<SAMWake *>(context);
        IOLockLock(self->power_lock);
        VoodooGPIO *ack = self->ack_gpio;
        self->ack_gpio = nullptr; // This worker now owns acknowledgement + retain.
        bool prepare = !self->stopping && ack && ack == self->gpio && !ack->isInactive();
        IOLockUnlock(self->power_lock);
        if (prepare) {
            IOReturn status = self->hub->prepareForGPIOPowerOff();
            self->setProperty("SAMWakePreparationStatus", static_cast<UInt32>(status), 32);
            self->setProperty("SAMWakePreparationSucceeded", status == kIOReturnSuccess);
        }
        // ACK ownership and current-provider recovery are independent. In
        // particular an old retained ACK must not swallow a replacement hint.
        if (ack) { ack->acknowledgePowerChange(self); ack->release(); }
        IOLockLock(self->power_lock);
        bool on = self->recovery.admitted() && self->gpio && !self->gpio->isInactive();
        UInt64 token = self->recovery.requested;
        IOLockUnlock(self->power_lock);
        bool handled = on && self->hub->recoverFromGPIOPowerOn();
        IOLockLock(self->power_lock);
        if (handled) self->recovery.complete(token);
        if (self->recovery.admitted() && self->gpio && !self->gpio->isInactive() && !self->ack_gpio) {
            uint64_t deadline;
            clock_interval_to_deadline(200, kMillisecondScale, &deadline);
            thread_call_enter_delayed(self->power_call, deadline);
        }
        IOLockUnlock(self->power_lock);
    }
    static void interrupt(OSObject *owner, void *, IOService *, int) {
        SAMWake *self = static_cast<SAMWake *>(owner);
        // Never query SAM here. Display-on clears the asserted EC line.
        self->setProperty("SAMWakeEdges", ++self->edges, 64);
    }
    IOReturn disarm() {
        if (!gpio || !registered) return kIOReturnSuccess;
        IOReturn status = gpio->setWakeEnabledForPin(40, false);
        gpio->disableInterrupt(40);
        armed = false; // Desired state; a failed write leaves hardware uncertain.
        setProperty("SAMWakeDisarmStatus", static_cast<UInt32>(status), 32);
        setProperty("SAMWakeArmStateKnown", status == kIOReturnSuccess);
        setProperty("SAMWakeArmed", false);
        return status;
    }
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("SAMWakePlatformWakeQualified", false);
        setProperty("SAMWakePreparationCanVetoSuspend", false);
        setProperty("SAMWakeArmStateKnown", false);
        setProperty("SAMWakeArmed", false);
        if (getProperty("BigSurfSAMWakeEnabled") != kOSBooleanTrue) {
            setProperty("SAMWakePolicy", "disabled-by-default");
            return true;
        }
        enabled = true;
        IOACPIPlatformDevice *acpi = OSDynamicCast(IOACPIPlatformDevice, provider->getProvider());
        OSObject *resources = nullptr;
        bool valid = acpi && acpi->evaluateObject("_CRS", &resources) == kIOReturnSuccess;
        OSData *data = OSDynamicCast(OSData, resources);
        valid = valid && data && BigSurfSAMWake::exactWakeResource(static_cast<const UInt8 *>(data->getBytesNoCopy()), data->getLength());
        OSSafeReleaseNULL(resources);
        setProperty("SAMWakeResourceValidated", valid);
        if (!valid) { setProperty("SAMWakePolicy", "resource-mismatch"); return true; }
        hub = OSDynamicCast(SurfaceSerialHubDriver, provider);
        power_lock = IOLockAlloc();
        binding_lock = IOLockAlloc();
        power_call = thread_call_allocate(powerCall, this);
        binding_call = thread_call_allocate(bindingCall, this);
        if (!hub || !power_lock || !binding_lock || !power_call || !binding_call) return false;
        setProperty("SAMWakePolicy", "waiting-for-controller");
        // Subscribe to loss first; matching notifications also enumerate existing
        // services, eliminating the lookup/notification startup race.
        termination_notifier = addMatchingNotification(gIOTerminatedNotification,
            serviceMatching("BigSurfGPIO"), disappeared, this);
        match_notifier = addMatchingNotification(gIOMatchedNotification,
            serviceMatching("BigSurfGPIO"), appeared, this);
        if (!termination_notifier || !match_notifier) {
            stop(provider);
            return false;
        }
        return true;
    }
    IOReturn powerStateWillChangeTo(IOPMPowerFlags flags, unsigned long, IOService *device) override {
        IOLockLock(power_lock);
        if (stopping || device != gpio || !registered || (flags & kIOPMPowerOn)) {
            IOLockUnlock(power_lock); return kIOPMAckImplied;
        }
        if (ack_gpio == gpio) { IOLockUnlock(power_lock); return kIOPMAckImplied; }
        // A replacement may begin its own off transition before the worker has
        // drained an inactive old provider. Retire only that old ACK; never let
        // its slot suppress preparation of the current controller.
        VoodooGPIO *previousAck = ack_gpio;
        recovery.cancel(); // A newer explicit off supersedes previous on hints.
        ack_gpio = gpio;
        ack_gpio->retain();
        thread_call_enter(power_call);
        IOLockUnlock(power_lock);
        if (previousAck) { previousAck->acknowledgePowerChange(this); previousAck->release(); }
        return SSH_PM_ACK_BUDGET_US; // XNU's minimum is 10 s; the worker can need more
    }
    IOReturn powerStateDidChangeTo(IOPMPowerFlags flags, unsigned long, IOService *device) override {
        IOLockLock(power_lock);
        if (!stopping && device == gpio && registered && (flags & kIOPMPowerOn)) { recovery.request(); thread_call_enter(power_call); }
        IOLockUnlock(power_lock);
        return kIOPMAckImplied;
    }
    IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override {
        if (type == kBigSurfSAMMessageArmWake || type == kBigSurfSAMMessageDisarmWake || type == kBigSurfSAMMessageReady) {
            if (!enabled) return kIOReturnSuccess;
            auto *request = type == kBigSurfSAMMessageArmWake ? static_cast<BigSurfSAMWakeArmRequest *>(argument) : nullptr;
            if (request) { request->requested = true; request->status = kIOReturnNotReady; }
            if (!binding_lock) return kIOReturnNotReady;
            IOLockLock(binding_lock);
            if (!gpio || !registered || gpio->isInactive()) setProperty("SAMWakeArmStateKnown", false);
            IOReturn status = kIOReturnNotReady;
            if (type == kBigSurfSAMMessageArmWake) {
                // No argument/no validated prerequisites fails closed. All calls
                // here are GPIO-only; BAT/protocol I/O belongs to the hub worker.
                status = BigSurfSAM::armWake<IOReturn>(
                    request && request->allowArm && gpio && registered && !gpio->isInactive(),
                    kIOReturnSuccess, kIOReturnNotReady,
                    [&]() { return gpio->enableInterrupt(40); },
                    [&]() { return gpio->setWakeEnabledForPin(40, true); },
                    [&]() { if (gpio && registered && !gpio->isInactive()) disarm(); });
                armed = status == kIOReturnSuccess;
                if (armed) setProperty("SAMWakeArmStateKnown", true);
                if (request) request->status = status;
                setProperty("SAMWakeArmStatus", static_cast<UInt32>(status), 32);
                setProperty("SAMWakeArmed", armed);
            } else status = disarm();
            IOLockUnlock(binding_lock);
            return status;
        }
        return IOService::message(type, provider, argument);
    }
    void stop(IOService *provider) override {
        if (power_lock) {
            IOLockLock(power_lock); stopping = true; binding_epoch.stop(); recovery.stop(); IOLockUnlock(power_lock);
        }
        // remove() drains callbacks; never hold their state/binding locks here.
        if (match_notifier) { match_notifier->remove(); match_notifier = nullptr; }
        if (termination_notifier) { termination_notifier->remove(); termination_notifier = nullptr; }
        if (binding_call) thread_call_cancel_wait(binding_call);
        if (power_call) thread_call_cancel_wait(power_call);
        if (binding_lock) {
            IOLockLock(binding_lock);
            unbind();
            IOLockUnlock(binding_lock);
        }
        OSSafeReleaseNULL(candidate);
        if (ack_gpio) { ack_gpio->acknowledgePowerChange(this); OSSafeReleaseNULL(ack_gpio); }
        IOService::stop(provider);
    }
    void free() override {
        if (power_call) thread_call_free(power_call);
        if (binding_call) thread_call_free(binding_call);
        if (binding_lock) IOLockFree(binding_lock);
        if (power_lock) IOLockFree(power_lock);
        IOService::free();
    }
};
OSDefineMetaClassAndStructors(SAMWake, IOService);
