// SPDX-License-Identifier: BSD-3-Clause
// Host tests for WifiStandbyCoordinator and StandbyPciState across runtime standby, system sleep, unacknowledged
// DMA stop, disappearing config space (0xffff), transient wake config-space drops and skipped BAR0 restore (#1052).
#include "src/StandbyPower.hpp"
#include <cstdio>
#include <cstdlib>

using namespace bigsurf;
static unsigned checks;
static void check(bool ok, const char *why) {
    ++checks;
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", why);
        std::exit(1);
    }
}

struct FakeMld {
    bool sleeping = false, dmaAck = true;
    unsigned downCalls = 0, upCalls = 0, linkDownCalls = 0;
    bool asleep() const { return sleeping; }
    bool powerDown() {
        ++downCalls;
        sleeping = true;
        return dmaAck;
    }
    void powerUp() {
        ++upCalls;
        sleeping = false;
    }
    void publishLinkDown() { ++linkDownCalls; }
};

// Models IOPCIFamily's IOPCIDevice::setPCIPowerState + IOPCIBridge::setDevicePowerState behavior on 25G241:
// restoreDeviceState(0) discards _restoreDeviceState's error code and only restores saved config when shadowValid is
// set and config space is readable, while enablePCIPowerManagement mutates sleepControlBits if ever called.
struct FakePci {
    uint8_t cfg[256] {};
    uint8_t saved[256] {};
    bool locked = false, readable = true, vanishAfterD3Write = false, saveFail = false;
    bool dropShadowOnRestore = false, skipConfigRestoreOnce = false;
    bool shadowValid = false, shadowPermanent = false, logicalOn = true;
    unsigned saves = 0, restores = 0, d0Writes = 0, retryClears = 0, sleepPolicyCalls = 0, delaysMs = 0;

    FakePci() {
        cfg[0x00] = 0x86; cfg[0x01] = 0x80;  // 8086:a840 CNVW
        cfg[0x02] = 0x40; cfg[0x03] = 0xa8;
        cfg[0x04] = 0x02;                    // PCI_COMMAND_MEMORY
        cfg[0x06] = 0x10;                    // PCI_STATUS_CAP_LIST
        cfg[0x10] = 0x04; cfg[0x13] = 0x80;  // 64-bit BAR0 at 0x80000000
        cfg[0x34] = 0xc8;
        cfg[0xc8] = 0x01;
        cfg[0xcc] = 0x08;                    // D0 + No_Soft_Reset
        cfg[0x41] = 0x80;
    }
    bool lockForArbitration() { check(!locked, "non-reentrant PCI arbitration"); locked = true; return true; }
    void unlockForArbitration() { check(locked, "balanced PCI arbitration"); locked = false; }
    uint8_t configRead8(uint8_t off) { return readable ? cfg[off] : 0xffU; }
    uint16_t configRead16(uint8_t off) {
        if (!readable) return 0xffffU;
        return uint16_t(cfg[off]) | (uint16_t(cfg[uint8_t(off + 1U)]) << 8);
    }
    uint32_t configRead32(uint8_t off) {
        if (!readable) return 0xffffffffU;
        return uint32_t(configRead16(off)) | (uint32_t(configRead16(uint8_t(off + 2U))) << 16);
    }
    void configWrite8(uint8_t off, uint8_t v) {
        if (!readable) return;
        cfg[off] = v;
        if (off == bsp::StandbyPciRetryTimeout && v == 0) ++retryClears;
    }
    void configWrite16(uint8_t off, uint16_t v) {
        check(locked, "PMCSR/config write under arbitration");
        if (!readable) return;
        if (off == 0xcc) {
            const uint16_t state = v & 3U;
            if (state == 0U && (cfg[0xcc] & 3U) != 0U) ++d0Writes;
            const uint16_t preserved = uint16_t(cfg[0xcc] | (uint16_t(cfg[0xcd]) << 8)) & 0x0008U;
            const uint16_t next = preserved | state;
            cfg[0xcc] = uint8_t(next & 0xffU);
            cfg[0xcd] = uint8_t(next >> 8);
            if (state == 3U) {
                // Simulate a function losing BAR0/Command across D3hot until _restoreDeviceState runs.
                cfg[0x04] = 0;
                cfg[0x10] = 0x04; cfg[0x11] = 0; cfg[0x12] = 0; cfg[0x13] = 0;
                if (vanishAfterD3Write) readable = false;
            }
            return;
        }
        cfg[off] = uint8_t(v & 0xffU);
        cfg[uint8_t(off + 1U)] = uint8_t(v >> 8);
    }
    int enablePCIPowerManagement(unsigned) { ++sleepPolicyCalls; return 0; }
    int saveDeviceState(uint32_t options = 0) {
        check(locked, "save under arbitration");
        ++saves;
        if (saveFail || !readable) return -1;
        if (shadowValid && !(options & bsp::StandbyPciShadowPermanent)) return 0;
        for (unsigned i = 0; i < 256; ++i) saved[i] = cfg[i];
        shadowValid = true;
        shadowPermanent = (options & bsp::StandbyPciShadowPermanent) != 0;
        if (!(options & bsp::StandbyPciShadowPermanent)) logicalOn = false;
        return 0;
    }
    int restoreDeviceState(uint32_t = 0) {
        check(locked, "restore under arbitration");
        ++restores;
        if (!logicalOn) {
            logicalOn = true;
            if (readable) cfg[0xcc] = 0x08;
        }
        if (shadowValid && readable && !skipConfigRestoreOnce) {
            for (unsigned i = 0x04; i < 0x40; ++i) cfg[i] = saved[i];
        }
        skipConfigRestoreOnce = false;
        if (!shadowPermanent || dropShadowOnRestore) shadowValid = false;
        return 0;  // IOPCIBridge::setDevicePowerState always returns kIOReturnSuccess on the On path.
    }
    void setMemoryEnable(bool on) {
        if (!readable) return;
        if (on) cfg[0x04] |= 0x02;
        else cfg[0x04] &= uint8_t(~0x02U);
    }
};

int main() {
    // Normal standby interval: stops firmware/DMA, parks 00:14.3 in D3hot without touching sleepControlBits, then
    // restores D0 + BAR0 + MemoryEnable + clears 0x41 before powerUp().
    {
        WifiStandbyCoordinator coord;
        FakeMld mld;
        FakePci pci;
        auto delay = [&](unsigned ms) { pci.delaysMs += ms; };
        coord.standbyActive = true;
        check(coord.reconcile(mld, pci, false, delay), "standby entry succeeds");
        check(mld.asleep() && mld.downCalls == 1 && mld.linkDownCalls == 1, "mld quiesced on standby entry");
        check(coord.pciState.restoreDue && coord.pciState.pmcsr == 0x000b && coord.releases == 1, "00:14.3 entered D3hot");
        check(pci.sleepPolicyCalls == 0 && pci.delaysMs == 10, "nub sleep policy untouched and 10 ms D3hot delay waited");
        coord.standbyActive = false;
        check(coord.reconcile(mld, pci, false, delay), "standby exit succeeds");
        check(!coord.pciState.restoreDue && coord.pciState.pmcsr == 0x0008 && coord.restores == 1, "00:14.3 restored to D0");
        check((pci.configRead32(0x10) & ~0xfU) == 0x80000000U && (pci.configRead16(0x04) & 2U) != 0 &&
              pci.retryClears == 1 && pci.sleepPolicyCalls == 0 && pci.delaysMs == 20 && !mld.asleep() && mld.upCalls == 1,
              "BAR0, MemoryEnable and 0x41 retry timeout restored before powerUp");
    }
    // Disappearance (0xffff) right after D3hot write is rejected as an entry failure, never accepted as CNVi D3hot.
    {
        WifiStandbyCoordinator coord;
        FakeMld mld;
        FakePci pci;
        pci.vanishAfterD3Write = true;
        coord.standbyActive = true;
        check(!coord.reconcile(mld, pci, false), "all-ones PMCSR after D3hot write fails entry");
        check(coord.releases == 0 && coord.failures == 1 && coord.pciState.restoreDue,
              "failed disappearance keeps restoreDue owed until device returns");
        pci.readable = true;
        coord.standbyActive = false;
        check(coord.reconcile(mld, pci, false) && !coord.pciState.restoreDue && !mld.asleep(),
              "returning config space lets exit recover D0 and mld");
    }
    // Unacknowledged DMA stop: 00:14.3 must stay in PCI D0 so active DMA never loses bus/BAR state.
    {
        WifiStandbyCoordinator coord;
        FakeMld mld;
        FakePci pci;
        mld.dmaAck = false;
        coord.standbyActive = true;
        check(!coord.reconcile(mld, pci, false), "unacknowledged DMA stop fails standby entry");
        check(!coord.pciState.restoreDue && pci.saves == 0 && coord.failures == 1, "PCI stays in D0 when DMA stop fails");
        coord.standbyActive = false;
        check(coord.reconcile(mld, pci, false) && !mld.asleep() && mld.upCalls == 1, "exit recovers mld from D0");
    }
    // Transiently unreadable config space and skipped _restoreDeviceState on wake keep mld asleep; repeat call repeats
    // the physical PMCSR D0 write and verifies BAR0 restoration.
    {
        WifiStandbyCoordinator coord;
        FakeMld mld;
        FakePci pci;
        coord.standbyActive = true;
        check(coord.reconcile(mld, pci, false) && coord.pciState.pmcsr == 0x000b, "entered D3hot");
        pci.readable = false;
        coord.standbyActive = false;
        check(!coord.reconcile(mld, pci, false), "unreadable config space fails first restore");
        check(coord.pciState.restoreDue && mld.asleep() && mld.upCalls == 0, "mld stays asleep while PCI is unreadable");
        pci.readable = true;
        pci.skipConfigRestoreOnce = true;  // IOPCIBridge::setDevicePowerState returns 0 without restoring BAR0.
        check(!coord.reconcile(mld, pci, false), "unrestored BAR0 fails restore despite IOPCIBridge returning 0");
        check(coord.pciState.restoreDue && pci.d0Writes == 1 && mld.asleep(), "physical D0 write issued, BAR0 still missing");
        check(coord.reconcile(mld, pci, false) && !coord.pciState.restoreDue && !mld.asleep() && mld.upCalls == 1,
              "next retry restores BAR0 and wakes mld");
    }
    // System sleep arriving during runtime standby restores PCI D0 for IOPCIFamily while keeping mld asleep.
    {
        WifiStandbyCoordinator coord;
        FakeMld mld;
        FakePci pci;
        coord.standbyActive = true;
        check(coord.reconcile(mld, pci, false) && coord.pciState.restoreDue, "entered runtime standby D3hot");
        coord.systemAwake = false;
        check(coord.reconcile(mld, pci, false) && !coord.pciState.restoreDue && mld.asleep() && mld.upCalls == 0,
              "system sleep reclaims D0 without waking mld");
        coord.standbyActive = false;
        coord.systemAwake = true;
        pci.cfg[0x41] = 0x80;
        check(coord.reconcile(mld, pci, true) && !mld.asleep() && pci.cfg[0x41] == 0, "system wake clears 0x41 and wakes mld");
    }
    // Driver teardown restores PCI D0 before detach.
    {
        WifiStandbyCoordinator coord;
        FakeMld mld;
        FakePci pci;
        coord.standbyActive = true;
        check(coord.reconcile(mld, pci, false) && coord.pciState.restoreDue, "entered standby before stop");
        check(coord.teardown(pci) && !coord.pciState.restoreDue && coord.pciState.pmcsr == 0x0008, "teardown restores D0");
    }
    std::printf("PASS StandbyPowerTests checks=%u\n", checks);
    return 0;
}
