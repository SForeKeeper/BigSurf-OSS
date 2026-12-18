// SPDX-License-Identifier: MIT
#include "UnboundPci.hpp"
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>

namespace bsp { namespace s0ix {
namespace {
struct PciPower {
    IOPCIDevice &device;
    uint16_t read() { return readConfigPmcsr(device); }
    IOReturn enable(unsigned state) { return device.enablePCIPowerManagement(state); }
    IOReturn save() { return device.saveDeviceState(); }
    IOReturn restore() { return device.restoreDeviceState(); }
    IOReturn ioError() { return kIOReturnIOError; }
};

void removeNotifier(IONotifier *&notifier) {
    if (notifier) { notifier->remove(); notifier = nullptr; }
}
}

bool UnboundPci::reconcile(Slot &slot, bool release, bool giveUp) {
    auto *device = __atomic_load_n(&slot.device, __ATOMIC_ACQUIRE);
    if (!device) return true;
    if (!device->lockForArbitration()) return false;
    PciPower pci {*device};
    if (giveUp) slot.relinquished = true;
    if (!device->isInactive() && slot.busy && slot.general) {
        if (release) {
            slot.policy.restore(pci);
        } else if (__atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) && __atomic_load_n(&awake_, __ATOMIC_ACQUIRE) &&
                   !slot.relinquished &&
                   !device->getBusyState() && !device->getChildEntry(gIOServicePlane) &&
                   !device->isOpen() && device->getPowerState() == kIOPCIDeviceOnState) {
            slot.policy.apply(pci);
        }
        device->setProperty("BigSurfUnboundD3State", slot.policy.status);
        device->setProperty("BigSurfUnboundD3Return", uint64_t(uint32_t(slot.policy.result)), 32);
        device->setProperty("BigSurfUnboundD3PMCSR", uint64_t(slot.policy.pmcsr), 16);
    }
    const bool released = !slot.policy.managed;
    device->unlockForArbitration();
    return !release || released;
}

IOReturn UnboundPci::interest(void *target, void *ref, UInt32 message, IOService *, void *argument, vm_size_t) {
    auto *self = static_cast<UnboundPci *>(target);
    auto &slot = *static_cast<Slot *>(ref);
    if (message == kIOMessageServiceBusyStateChange) {
        // startMatching marks the nub busy synchronously, before getResources
        // needs its BARs in D0. Restore here before a later driver's probe.
        if (__atomic_load_n(&self->awake_, __ATOMIC_ACQUIRE))
            self->reconcile(slot, argument != nullptr);
    } else if (message == kIOMessageServiceIsAttemptingOpen) {
        // open() broadcasts this before handleOpen. Yield for the boot even
        // if the opener has yet to attach, or ultimately declines the nub.
        self->reconcile(slot, true, true);
    }
    return kIOReturnSuccess;
}

bool UnboundPci::pciMatched(void *target, void *ref, IOService *service, IONotifier *) {
    auto *self = static_cast<UnboundPci *>(target);
    auto &slot = *static_cast<Slot *>(ref);
    auto *device = OSDynamicCast(IOPCIDevice, service);
    if (!device || !device->lockForArbitration()) return true;
    IOPCIDevice *empty = nullptr;
    if (__atomic_compare_exchange_n(&slot.device, &empty, device, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {
        device->retain();
        slot.general = device->registerInterest(gIOGeneralInterest, interest, self, &slot);
        slot.busy = device->registerInterest(gIOBusyInterest, interest, self, &slot);
        self->reconcile(slot);
    }
    device->unlockForArbitration();
    return true;
}

IOReturn UnboundPci::power(void *target, void *, UInt32 message, IOService *, void *argument, vm_size_t size) {
    auto *self = static_cast<UnboundPci *>(target);
    if (message == kIOMessageSystemWillSleep) {
        __atomic_store_n(&self->awake_, false, __ATOMIC_RELEASE);
    } else {
        if (message != kIOMessageSystemWillNotSleep) {
            if (message != kIOMessageSystemCapabilityChange || !argument ||
                size < sizeof(IOPMSystemCapabilityChangeParameters)) return kIOReturnSuccess;
            auto *p = static_cast<IOPMSystemCapabilityChangeParameters *>(argument);
            if (!(p->changeFlags & kIOPMSystemCapabilityDidChange) ||
                (p->fromCapabilities & kIOPMSystemCapabilityCPU) ||
                !(p->toCapabilities & kIOPMSystemCapabilityCPU)) return kIOReturnSuccess;
        }
        // Native PCI restoration can return an unbound nub to D0.
        __atomic_store_n(&self->awake_, true, __ATOMIC_RELEASE);
        for (auto &slot : self->slots_) self->reconcile(slot);
    }
    return kIOReturnSuccess;
}

bool UnboundPci::rootMatched(void *target, void *, IOService *, IONotifier *) {
    auto *self = static_cast<UnboundPci *>(target);
    self->power_ = registerPrioritySleepWakeInterest(power, self, nullptr);
    if (!self->power_) return true;
    __atomic_store_n(&self->awake_, true, __ATOMIC_RELEASE);
    for (auto &slot : self->slots_) {
        auto *match = IOService::serviceMatching("IOPCIDevice");
        if (!match) continue;
        auto *id = OSString::withCString(slot.primaryId);
        if (id && match->setObject(kIOPCIPrimaryMatchKey, id))
            slot.match = IOService::addMatchingNotification(gIOFirstMatchNotification, match, pciMatched, self, &slot);
        if (id) id->release();
        match->release();
    }
    return true;
}

// Under the runtime standby gate. Publish the policy before sweeping so concurrent matches
// see the new state under nub arbitration. A later exit can retry a refused restore.
bool UnboundPci::setEnabled(bool enabled) {
    __atomic_store_n(&enabled_, enabled, __ATOMIC_RELEASE);
    bool ok = true;
    for (auto &slot : slots_)
        if (!reconcile(slot, !enabled)) ok = false;
    return ok;
}

void UnboundPci::start(bool enabled) {
    __atomic_store_n(&enabled_, enabled, __ATOMIC_RELEASE);
    auto *match = IOService::serviceMatching("IOPMrootDomain");
    if (!match) return;
    rootMatch_ = IOService::addMatchingNotification(gIOFirstPublishNotification, match, rootMatched, this, nullptr);
    match->release();
}

void UnboundPci::stop() {
    removeNotifier(rootMatch_);
    removeNotifier(power_);
    __atomic_store_n(&awake_, false, __ATOMIC_RELEASE);
    for (auto &slot : slots_) {
        removeNotifier(slot.match);
        reconcile(slot, true);
        removeNotifier(slot.busy);
        removeNotifier(slot.general);
        if (slot.device) { slot.device->release(); slot.device = nullptr; }
    }
}
} }
