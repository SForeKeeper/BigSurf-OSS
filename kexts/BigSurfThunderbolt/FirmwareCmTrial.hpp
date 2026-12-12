// IOKit power clients and live PCI evidence for the Surface firmware CM trial.
// TDM0's matching thread owns them until the synchronous platform _OSC returns.
#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <mach/mach_time.h>

namespace bstb { namespace fwcm {

// XNU's ACPI IOPCIDevice::setPowerState can run outside the PCI configurator
// workloop. An independent power child keeps each device on without replacing
// the device driver's own power request. PMstop removes this client's vote.
class PowerHold {
    IOService *child = nullptr;
public:
    bool acquire(IOPCIDevice &parent) {
        if (parent.getPowerState() != kIOPCIDeviceOnState) return false;
        child = new IOService;
        if (!child || !child->init()) return false;
        child->PMinit();
        IOPMPowerState states[2] {};
        states[0].version = states[1].version = 1;
        states[1].capabilityFlags = kIOPMDeviceUsable;
        states[1].inputPowerRequirement = kIOPMPowerOn;
        if (parent.addPowerChild(child) != kIOReturnSuccess ||
            child->registerPowerDriver(child, states, 2) != kIOReturnSuccess ||
            child->changePowerStateTo(1) != kIOReturnSuccess) return false;
        // addPowerChild queues PM work. In IOService::all_done the child's
        // up-transition requests domain power before publishing its new state.
        // Bound matching-thread latency to one second per asynchronous join.
        for (unsigned ms = 0; ms < 1000 && child->getPowerState() != 1; ms += 10) IOSleep(10);
        return child->getPowerState() == 1 && parent.getPowerState() == kIOPCIDeviceOnState;
    }
    ~PowerHold() {
        if (child) {
            child->PMstop();
            child->release();
        }
    }
};

struct PortSample {
    uint16_t link, slot;
    uint32_t bridges;
    bool complete;
};

// Scope the count to this TRP and read config ID from hardware. A registered
// IOPCIDevice can persist after the link that made its config space reachable.
inline PortSample samplePort(IOPCIDevice &port, IOByteCount express) {
    PortSample s {};
    IORegistryIterator *it = IORegistryIterator::iterateOver(&port, gIOServicePlane, kIORegistryIterateRecursively);
    if (it) {
        while (OSObject *child = it->getNextObject()) {
            auto *pci = OSDynamicCast(IOPCIDevice, child);
            if (pci && pci->configRead32(0) == 0x57868086) ++s.bridges;
        }
        s.complete = it->isValid();
        it->release();
    }
    s.link = port.configRead16(express + 0x12);
    s.slot = port.configRead16(express + 0x1a); // PCIe Slot Status, bit 8 latches DLL state changes
    return s;
}

// IOResources lives for the boot, including across NHI rematch and kext reload.
// Arbitration serializes only the test-and-set, never the AML or PM waits.
inline bool claimBoot(IOService &resources) {
    constexpr const char *key = "BigSurfFirmwareCmAttempted";
    if (!resources.lockForArbitration(false)) return false;
    const bool claimed = !resources.getProperty(key) && resources.setProperty(key, true);
    resources.unlockForArbitration();
    return claimed;
}

}}  // namespace bstb::fwcm
