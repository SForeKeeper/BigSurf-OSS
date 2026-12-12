// Standby interval boundary contract, peer unwind coordinator and CNVi PCI D3hot helper shared by BigSurfPower and its
// SoC peer drivers (#1052, #1057).
//
// BigSurfPower looks up each service in StandbyPeerServices at entry and retains its owner across a display-sleep or explicit
// standby interval and invokes StandbyPeerFunction through IOService::callPlatformFunction with waitForFunction true,
// param1 non-null at entry and null at exit. UART also receives its bound SAM client in param2. Entry runs on
// BigSurfPower's standbyGate thread after the display is dark and before PEPD notification, boundary sampling and
// runtime C10 admission; exit runs after runtime C10 drains, the exit boundary sample is captured and PEPD exit
// completes, matching Linux's dpm_suspend -> acpi_s2idle_prepare_late_lps0 -> s2idle -> acpi_s2idle_restore_early_lps0
// -> dpm_resume ordering (drivers/acpi/x86/s2idle.c, kernel/power/suspend.c).
//
// Peer return convention:
//   0 (kIOReturnSuccess)            Transition completed, or the device deliberately kept D0 by hardware/connection
//                                   policy (for example an attached USB-C partner on Thunderbolt).
//   StandbyPeerOptedOut             Service absent on this boot or disabled by boot argument (-bswifi-standby-off,
//   (kIOReturnUnsupported)          -bsbt-standby-off, -bstb-off); skipped without marking the interval failed.
//   Any other non-zero IOReturn     Transition failed; entry aborts and unwinds every peer already entered, and exit
//                                   marks the interval failed while keeping the peer queued for retry.
//
// DisplayPepd also dispatches StandbyPepdLps0Function to StandbyPepdLps0Service at Intel LPS0 entry/exit (DsmPairs[4])
// so \_SB.PC00.DPOF (IOM + 0x40 bit 17) runs in exact Intel PEPD._DSM function 5/6 order under BigSurfThunderbolt's
// command gate without invoking DSDT GUAM()/SPL1().
//
// Pure C++14 (<stdint.h> only) so the same header compiles into each kext and into host unit tests.
#pragma once
#include <stdint.h>

namespace bsp {
constexpr const char *StandbyPeerService = "BigSurfThunderbolt";
constexpr const char *const StandbyPeerServices[] = {
    "BigSurfWiFi",
    "BigSurfBluetooth",
    "BigSurfThunderbolt",
    // Children quiesce before their transports. Reverse unwind restores
    // PCI decode and IRQ delivery before HID or SAM can issue a command.
    "BigSurfI2CHIDDevice",
    "VoodooI2CControllerDriver",
    "SurfaceSerialHubDriver",
    "VoodooUARTController",
};
enum StandbyLpssPeer : unsigned { TouchPeer = 3, I2cPeer, SamPeer, UartPeer };
constexpr unsigned StandbyPeerCount = sizeof(StandbyPeerServices) / sizeof(StandbyPeerServices[0]);
static_assert(StandbyPeerCount <= 8, "peer mask capacity");
constexpr const char *StandbyPeerFunction = "BigSurfStandbyInterval";
constexpr const char *StandbyPepdLps0Service = "BigSurfThunderbolt";
constexpr const char *StandbyPepdLps0Function = "BigSurfStandbyPepdLps0";
constexpr int32_t StandbyPeerOptedOut = int32_t(0xe00002c7U);  // IOReturn.h kIOReturnUnsupported

// Tracks which peers in StandbyPeerServices entered (or attempted to enter) standby so partial entry failures unwind
// in reverse order and failed exit restores stay queued for interval-owned retry without re-sending false edges to
// peers that already recovered. Serialized by BigSurfPower's standbyGate.
struct StandbyPeerCoordinator {
    uint8_t heldMask {};

    bool anyHeld() const { return heldMask != 0; }

    template <class CallPeer>
    int32_t enter(CallPeer &&callPeer) {
        for (unsigned idx = 0; idx < StandbyPeerCount; ++idx) {
            const uint8_t bit = uint8_t(1U << idx);
            if (heldMask & bit) continue;
            const int32_t rc = callPeer(idx, true);
            if (rc == StandbyPeerOptedOut) continue;
            heldMask |= bit;
            if (rc != 0) return rc;
        }
        return 0;
    }

    template <class CallPeer>
    int32_t leave(CallPeer &&callPeer) {
        int32_t firstError = 0;
        for (unsigned step = 0; step < StandbyPeerCount; ++step) {
            const unsigned idx = StandbyPeerCount - 1U - step;
            const uint8_t bit = uint8_t(1U << idx);
            if (!(heldMask & bit)) continue;
            // Linux restores the LPSS MFD in early resume. A failed parent
            // leaves its own child queued while the other branch can recover.
            if ((idx == TouchPeer && (heldMask & (1U << I2cPeer))) ||
                (idx == SamPeer && (heldMask & (1U << UartPeer)))) continue;
            const int32_t rc = callPeer(idx, false);
            if (rc == 0 || rc == StandbyPeerOptedOut) heldMask &= uint8_t(~bit);
            else if (!firstError) firstError = rc;
        }
        return firstError;
    }
};

// The interval owns one reference per selected service, including the parent
// used to identify each child. Retries always address the original instance.
template<class Service> struct StandbyLpssBindings {
    Service *owners[StandbyPeerCount] {};
    template<class Find> void acquire(Find find) {
        owners[I2cPeer] = find(I2cPeer, nullptr);
        owners[UartPeer] = find(UartPeer, nullptr);
        if (owners[I2cPeer]) owners[TouchPeer] = find(TouchPeer, owners[I2cPeer]);
        if (owners[UartPeer]) owners[SamPeer] = find(SamPeer, owners[UartPeer]);
    }
    void release() {
        for (auto &owner : owners) {
            if (owner) owner->release();
            owner = nullptr;
        }
    }
};

// Standard Type-0 PCI configuration offsets and PMCSR bits used by StandbyPciState (PCIe Base Specification 5.0
// section 7.5.2; drivers/net/wireless/intel/iwlwifi/pcie/drv.c _iwl_pci_resume PCI_CFG_RETRY_TIMEOUT = 0x41).
constexpr uint8_t StandbyPciVendorId = 0x00;
constexpr uint8_t StandbyPciCommand = 0x04;
constexpr uint16_t StandbyPciCommandMemory = 0x0002;
constexpr uint8_t StandbyPciStatus = 0x06;
constexpr uint16_t StandbyPciStatusCapList = 0x0010;
constexpr uint8_t StandbyPciBar0 = 0x10;
constexpr uint32_t StandbyPciBarAddressMask = ~uint32_t(0x0fU);
constexpr uint8_t StandbyPciCapList = 0x34;
constexpr uint8_t StandbyPciCapIdPm = 0x01;
constexpr uint8_t StandbyPciPmcsrOffset = 0x04;
constexpr uint16_t StandbyPciPmcsrStateMask = 0x0003;
constexpr uint16_t StandbyPciPmcsrD3hot = 0x0003;
constexpr uint16_t StandbyPciPmcsrPmeEnable = 0x0100;
constexpr uint16_t StandbyPciPmcsrPmeStatus = 0x8000;
constexpr uint8_t StandbyPciRetryTimeout = 0x41;
constexpr uint32_t StandbyPciShadowPermanent = 0x80000000U;  // IOPCIDevice.h kIOPCIConfigShadowPermanent
constexpr unsigned StandbyPciD3hotDelayMs = 10;              // PCIe Base Spec 5.0 Table 5-13 t_D3hot_D0
constexpr unsigned StandbyPciCapWalkLimit = 48;

struct StandbyNoDelay {
    void operator()(unsigned) const {}
};

template <class Pci>
inline uint8_t findStandbyPmcsr(Pci &pci) {
    const uint16_t status = pci.configRead16(StandbyPciStatus);
    if (status == 0xffffU || !(status & StandbyPciStatusCapList)) return 0;
    uint8_t ptr = uint8_t(pci.configRead8(StandbyPciCapList) & 0xfcU);
    for (unsigned hops = 0; hops < StandbyPciCapWalkLimit && ptr >= 0x40U && ptr <= 0xf8U; ++hops) {
        const uint8_t id = pci.configRead8(ptr);
        if (id == 0xffU) return 0;
        if (id == StandbyPciCapIdPm) return uint8_t(ptr + StandbyPciPmcsrOffset);
        ptr = uint8_t(pci.configRead8(uint8_t(ptr + 1U)) & 0xfcU);
    }
    return 0;
}

// Driver-owned PCI D0 <-> D3hot transition for bound Bus-0 CNVi endpoints (00:14.3 CNVW, 00:14.7 BTPC) across a
// runtime standby interval (#1052).
//
// Why this does not drive IOPCIDevice::enablePCIPowerManagement + saveDeviceState(0):
//   1. In IOPCIFamily (IOPCIDevice.cpp:setPCIPowerState, IOPCIBridge.cpp:setDevicePowerState), restoreDeviceState(0)
//      stores reserved->pciPMState = kIOPCIDeviceOnState before writing PMCSR, discards _restoreDeviceState's return
//      code, and clears kIOPCIConfigShadowValid when kIOPCIConfigShadowPermanent is unset. A transient config-space
//      read failure on the first wake attempt therefore prevents every subsequent restoreDeviceState(0) call from
//      repeating either the physical PMCSR D0 write or the BAR/MSI-X restore.
//   2. Calling enablePCIPowerManagement(3) and enablePCIPowerManagement(0) mutates and then clears the nub's
//      sleepControlBits and pmSleepEnabled flags for system sleep (IOPCIDevice.cpp:1522-1565).
//   3. Surface Lunar Lake DSDT defines empty S023/_PS0/_PS3 methods and no _PR3 D3cold power resource on CNVW or BTPC,
//      so Bus-0 config space stays readable in D3hot; an all-ones (0xffff) PMCSR readback indicates an inaccessible
//      function, not valid D3hot entry.
//
// Instead, enter() snapshots config and MSI/MSI-X state with saveDeviceState(kIOPCIConfigShadowPermanent) (which
// refreshes the shadow even after an earlier CNVi TOP reset, leaves sleepControlBits untouched, and keeps the shadow
// valid across retries), writes PMCSR D3hot directly with the 10 ms PCIe spec delay, and requires a non-0xffff D3hot
// readback. restore() drives the physical PMCSR D0 write whenever hardware PMCSR is still out of D0, runs
// restoreDeviceState(0), and verifies Vendor/Device ID, BAR0 and Memory Space Enable in hardware before clearing
// restoreDue.
//
// Caller contract: serialized by the owning driver's gate or worker, only after firmware/DMA/interrupts are quiesced on
// entry and before any BAR0 MMIO read or write on exit.
struct StandbyPciState {
    uint32_t savedVendorDevice {};
    uint32_t savedBar0 {};
    uint16_t savedCommand {};
    uint16_t pmcsr {0xffff};
    uint8_t pmcsrOffset {};
    bool restoreDue {};

    template <class Pci, class DelayMs = StandbyNoDelay>
    bool enter(Pci &pci, DelayMs &&delayMs = StandbyNoDelay {}) {
        return enterPrepared(pci, delayMs, [](uint32_t, uint16_t) { return true; }, [] { return true; });
    }

    // LPSS supplies its child quiesce and context save here. The arbitration
    // lock covers the physical D0 check through the last BAR access and D3.
    template <class Pci, class DelayMs, class Valid, class Prepare>
    bool enterPrepared(Pci &pci, DelayMs delayMs, Valid valid, Prepare prepare) {
        if (!pci.lockForArbitration()) return false;
        if (!pmcsrOffset) pmcsrOffset = findStandbyPmcsr(pci);
        pmcsr = pmcsrOffset ? pci.configRead16(pmcsrOffset) : 0xffffU;
        const uint32_t vendorDevice = pci.configRead32(StandbyPciVendorId);
        const uint32_t bar = pci.configRead32(StandbyPciBar0);
        const uint32_t bar0 = bar & StandbyPciBarAddressMask;
        const uint16_t command = pci.configRead16(StandbyPciCommand);
        bool entered = false;
        if (!restoreDue && pmcsrOffset && vendorDevice != 0U && vendorDevice != 0xffffffffU && bar0 != 0U &&
            command != 0xffffU && pmcsr != 0xffffU && (pmcsr & StandbyPciPmcsrStateMask) == 0U &&
            valid(bar, command) && pci.saveDeviceState(StandbyPciShadowPermanent) == 0 && prepare()) {
            savedVendorDevice = vendorDevice;
            savedBar0 = bar0;
            savedCommand = command;
            restoreDue = true;
            pci.configWrite16(pmcsrOffset,
                uint16_t((pmcsr & ~StandbyPciPmcsrStateMask) | StandbyPciPmcsrPmeStatus | StandbyPciPmcsrD3hot));
            delayMs(StandbyPciD3hotDelayMs);
            pmcsr = pci.configRead16(pmcsrOffset);
            entered = pmcsr != 0xffffU && (pmcsr & StandbyPciPmcsrStateMask) == StandbyPciPmcsrD3hot;
        }
        pci.unlockForArbitration();
        if (restoreDue && !entered) restore(pci, false, delayMs);
        return entered;
    }

    template <class Pci, class DelayMs = StandbyNoDelay>
    bool restore(Pci &pci, bool clearRetryTimeout, DelayMs &&delayMs = StandbyNoDelay {}) {
        if (!pci.lockForArbitration()) return false;
        bool restored = restoreLocked(pci, clearRetryTimeout, delayMs);
        pci.unlockForArbitration();
        return restored;
    }

    // LPSS keeps arbitration through image replay under the same D0 check.
    template <class Pci, class DelayMs>
    bool restoreLocked(Pci &pci, bool clearRetryTimeout, DelayMs delayMs) {
        if (!restoreDue) {
            if (!pmcsrOffset) pmcsrOffset = findStandbyPmcsr(pci);
            pmcsr = pmcsrOffset ? pci.configRead16(pmcsrOffset) : 0xffffU;
            return pmcsr != 0xffffU && (pmcsr & StandbyPciPmcsrStateMask) == 0U;
        }
        if (!pmcsrOffset) pmcsrOffset = findStandbyPmcsr(pci);
        pmcsr = pmcsrOffset ? pci.configRead16(pmcsrOffset) : 0xffffU;
        if (pmcsr != 0xffffU && (pmcsr & StandbyPciPmcsrStateMask) != 0U) {
            pci.configWrite16(pmcsrOffset,
                uint16_t((pmcsr & ~(StandbyPciPmcsrPmeEnable | StandbyPciPmcsrStateMask)) | StandbyPciPmcsrPmeStatus));
            delayMs(StandbyPciD3hotDelayMs);
            pmcsr = pci.configRead16(pmcsrOffset);
        }
        if (pmcsr != 0xffffU && (pmcsr & StandbyPciPmcsrStateMask) == 0U) {
            const auto restored = pci.restoreDeviceState(0);
            const uint16_t needMem = uint16_t(savedCommand & StandbyPciCommandMemory);
            if (needMem) pci.setMemoryEnable(true);
            if (clearRetryTimeout) pci.configWrite8(StandbyPciRetryTimeout, 0);
            pmcsr = pci.configRead16(pmcsrOffset);
            const uint32_t vendorDevice = pci.configRead32(StandbyPciVendorId);
            const uint32_t bar0 = pci.configRead32(StandbyPciBar0) & StandbyPciBarAddressMask;
            const uint16_t command = pci.configRead16(StandbyPciCommand);
            if (restored == 0 && pmcsr != 0xffffU && (pmcsr & StandbyPciPmcsrStateMask) == 0U &&
                vendorDevice == savedVendorDevice && bar0 == savedBar0 && command != 0xffffU &&
                (command & needMem) == needMem) {
                restoreDue = false;
            }
        }
        return !restoreDue;
    }
};
}  // namespace bsp
