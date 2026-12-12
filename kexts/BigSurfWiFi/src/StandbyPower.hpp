// SPDX-License-Identifier: BSD-3-Clause
// Coordinates CNVi Wi-Fi (8086:a840, 00:14.3 CNVW) power state across macOS system sleep
// (IOEthernetController::setPowerState) and BigSurfPower display-sleep standby intervals (#1052).
//
// Linux comparison (drivers/net/wireless/intel/iwlwifi/mld/mac80211.c, pcie/drv.c _iwl_pci_resume):
// without WoWLAN, mac80211's __ieee80211_suspend runs drv_stop (stopping timers, firmware and DMA) and
// pci_pm_suspend_noirq moves 00:14.3 to PCI_D3hot so CNVi releases its 38.4 MHz crystal and IMG clock
// requests (CNVI_D3_STS, CNVI_PGD0_PG_STS, XTAL_AGGR_OFF_STS, IMG_OFF_STS) and satisfies PEPD._DSM's D3
// LPI constraint on \_SB.PC00.CNVW; on resume pci_pm_resume_noirq restores D0, _iwl_pci_resume clears
// PCI_CFG_RETRY_TIMEOUT (0x41) and marks firmware gone, and mac80211 restarts the firmware.
//
// Differences here:
//   - macOS display sleep does not invoke setPowerState on non-display PCI endpoints or move their nubs
//     to D3hot, so runtime standby drives StandbyPciState directly under BigSurfWiFi's IOCommandGate.
//   - If DMA stop fails to acknowledge during powerDown(), 00:14.3 stays in PCI D0 so active DMA never
//     loses BAR/bus state.
//   - If PCI D0 restoration fails on wake, ItlMld stays in its sleeping state so no MMIO read or write
//     reaches 00:14.3 while PMCSR is out of D0.
//   - If system sleep arrives while runtime standby holds 00:14.3 in D3hot, D0 is restored first so
//     IOPCIFamily's system-sleep save owns the transition from D0.
#pragma once
#include <stdint.h>
#include "../../BigSurfPower/StandbyPeer.hpp"
namespace bigsurf {

struct WifiStandbyCoordinator {
    bool systemAwake {true};
    bool standbyActive {false};
    bool unacknowledgedStop {false};
    bsp::StandbyPciState pciState {};
    uint32_t releases {0};
    uint32_t restores {0};
    uint32_t failures {0};

    template <class Mld, class Pci, class DelayMs = bsp::StandbyNoDelay>
    bool reconcile(Mld &mld, Pci &pci, bool clearRetryOnSystemWake, DelayMs &&delayMs = bsp::StandbyNoDelay {}) {
        const bool wantAwake = systemAwake && !standbyActive;
        if (!wantAwake) {
            if (!mld.asleep()) {
                const bool stopped = mld.powerDown();
                mld.publishLinkDown();
                unacknowledgedStop = !stopped;
                if (!stopped) {
                    ++failures;
                    return false;
                }
            }
            if (systemAwake && standbyActive) {
                if (unacknowledgedStop) return false;
                if (!pciState.restoreDue) {
                    if (!pciState.enter(pci, delayMs)) {
                        ++failures;
                        return false;
                    }
                    ++releases;
                }
                return true;
            }
            if (pciState.restoreDue && !pciState.restore(pci, true, delayMs)) {
                ++failures;
                return false;
            }
            return !unacknowledgedStop;
        }
        if (pciState.restoreDue) {
            if (!pciState.restore(pci, true, delayMs)) {
                ++failures;
                return false;
            }
            ++restores;
        } else if (clearRetryOnSystemWake) {
            pci.configWrite8(bsp::StandbyPciRetryTimeout, 0);
        }
        if (mld.asleep()) {
            unacknowledgedStop = false;
            mld.powerUp();
        }
        return true;
    }

    template <class Pci, class DelayMs = bsp::StandbyNoDelay>
    bool teardown(Pci &pci, DelayMs &&delayMs = bsp::StandbyNoDelay {}) {
        standbyActive = false;
        return !pciState.restoreDue || pciState.restore(pci, true, delayMs);
    }
};

}  // namespace bigsurf
