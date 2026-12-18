#include "../S0ix.hpp"
#include "../S0ixHandoff.hpp"
#include "../StandbyPeer.hpp"
#include "../UnboundD3.hpp"
#include <cassert>
#include <cstring>

using namespace bsp::s0ix;

struct MonitorDouble {
    ParkSlot &slot;
    bool interrupt {}, wakeAtMonitor {}, wakeFromMwait {};
    unsigned monitors {}, waits {}, extension {};
    unsigned interruptAtWait {};

    void monitor(ParkSlot &watched) {
        assert(&watched == &slot);
        ++monitors;
        if (wakeAtMonitor) assert(slot.release(ParkRequest::Restart));
    }
    bool pending() { return interrupt; }
    void mwait(unsigned hint, unsigned options) {
        assert(hint == SurfaceSuspendHint);
        ++waits;
        extension = options;
        if (wakeFromMwait) assert(slot.release(ParkRequest::Restart));
        if (options == 1) {
            assert(waits <= interruptAtWait);
            interrupt = waits == interruptAtWait;
        }
    }
};

// The PMC's LTR_IGN register behind holdLtr/releaseLtr (S0ix.hpp), with every write kept in order.
struct LtrRegister {
    uint32_t value;
    unsigned reads {}, writes {};
    uint32_t read(uint32_t offset) {
        assert(offset == LtrIgnore);
        ++reads;
        return value;
    }
    void write(uint32_t offset, uint32_t next) {
        assert(offset == LtrIgnore);
        ++writes;
        value = next;
    }
};

// One sleep: every IP's LTR is ignored except ME's, and the wake puts back what the register held, including a
// bit above the IP range and a firmware-set ME bit.
void ltrHold() {
    LtrRegister pmc {0x80000041};
    LtrHold hold;
    holdLtr(hold, pmc);
    assert(pmc.value == 0x8fffffbf && hold.saved == 0x80000041 && pmc.reads == 1 && pmc.writes == 1);
    // A second sleep action before the wake must not take the all-ignore value for the running one.
    holdLtr(hold, pmc);
    assert(hold.saved == 0x80000041 && pmc.reads == 1 && pmc.writes == 1);
    releaseLtr(hold, pmc);
    assert(pmc.value == 0x80000041 && pmc.writes == 2);
    // A wake with no hold (the sleep was not type 7) leaves the register alone.
    releaseLtr(hold, pmc);
    assert(pmc.writes == 2);
    // The next cycle saves the register as it is then.
    pmc.value = 0x00000008;
    holdLtr(hold, pmc);
    assert(hold.saved == 0x00000008 && pmc.value == 0x0fffffbf);
    releaseLtr(hold, pmc);
    assert(pmc.value == 0x00000008);
}

// captureLtr against a PMC whose every register returns its own offset: the standby report's LTR row i must be
// the IP that bit i of LTR_IGN names, which is Linux's lnl_ltr_show_map order with the offsets of
// drivers/platform/x86/intel/pmc/core.h (CNP_PMC_LTR_XHCI 0x1b70, _CNV 0x1bf0, _LPSS 0x1b8c, LNL_PMC_LTR_OSSE
// 0x1b88, CNP_PMC_LTR_CUR_PLT 0x1b50, _CUR_ASLT 0x1b54). The sample is 31 reads, one per register, and no write.
void ltrReadout() {
    unsigned reads = 0;
    uint32_t ltr[LtrRegisters] {}, ignore = 0;
    captureLtr(ltr, ignore, [&](uint32_t offset) { assert(reads || offset == LtrIgnore); ++reads; return offset; });
    assert(reads == LtrRegisters + 1 && ignore == LtrIgnore);
    assert(ltr[4] == 0x1b70 && ltr[10] == 0x1bf0 && ltr[11] == 0x1b8c && ltr[27] == 0x1b88);
    assert(ltr[28] == 0x1b50 && ltr[29] == 0x1b54);
    for (unsigned i = 0; i < LtrRegisters; ++i)
        for (unsigned j = i + 1; j < LtrRegisters; ++j) assert(ltr[i] != ltr[j]);
    // The ignore mask covers exactly the entries that have a bit: indices 0 to 27.
    assert(LtrIgnoreAll == (1U << 28) - 1 && (LtrMe & LtrIgnoreAll));
}

template <size_t Size>
void fixChecksum(uint8_t (&table)[Size]) {
    table[9] = 0;
    for (size_t i = 0; i < Size; ++i) if (i != 9) table[9] -= table[i];
}

int main() {
    ltrHold();
    ltrReadout();
    uint8_t fadt[276] {};
    std::memcpy(fadt, "FACP", 4);
    bsp::firmware::put32(fadt + 4, sizeof(fadt));
    bsp::firmware::put32(fadt + 112, 0x0020c4f5);
    fadt[46] = 9;
    bsp::firmware::put32(fadt + 80, 0x1860);
    fadt[92] = 0x20;
    fadt[220] = 1;
    fadt[223] = 1;
    bsp::firmware::put32(fadt + 224, 0x1860);
    fixChecksum(fadt);
    assert(hasLowPowerS0(fadt, sizeof(fadt)));
    assert(surfaceWakeFadt(fadt, sizeof(fadt)));
    fadt[224] ^= 1;
    fixChecksum(fadt);
    assert(!surfaceWakeFadt(fadt, sizeof(fadt)));
    fadt[114] ^= 0x20;
    fixChecksum(fadt);
    assert(!hasLowPowerS0(fadt, sizeof(fadt)));

    // Two Native C-State descriptors from Surface. The first counter uses FFH, the second SystemMemory.
    uint8_t lpit[148] {};
    std::memcpy(lpit, "LPIT", 4);
    bsp::firmware::put32(lpit + 4, sizeof(lpit));
    lpit[40] = lpit[96] = 56;
    lpit[72] = 0x7f;
    lpit[129] = 32;
    lpit[131] = 3;
    bsp::firmware::put32(lpit + 132, 0xfe00193c);
    fixChecksum(lpit);
    assert(pwrmBase(lpit, sizeof(lpit)) == SurfacePwrmBase);
    assert(pwrmBase(lpit, sizeof(lpit) - 1) == 0);
    lpit[9] ^= 1;
    assert(pwrmBase(lpit, sizeof(lpit)) == 0);
    lpit[96] = 0;
    fixChecksum(lpit);
    assert(pwrmBase(lpit, sizeof(lpit)) == 0);
    lpit[96] = 56;
    lpit[104] = 1;
    fixChecksum(lpit);
    assert(pwrmBase(lpit, sizeof(lpit)) == 0);
    lpit[104] = 0;
    lpit[132] = 0;
    fixChecksum(lpit);
    assert(pwrmBase(lpit, sizeof(lpit)) == 0);
    lpit[132] = 0x3c;
    std::memcpy(lpit + 72, lpit + 128, 12);
    fixChecksum(lpit);
    assert(pwrmBase(lpit, sizeof(lpit)) == 0);

    // Linux addresses enabled residency counters by hardware mode. Count the MMIO reads and
    // cross the 32-bit wrap with an odd delta, which exposes rounding before subtraction.
    uint32_t ticks[8] {}, residencyReads = 0;
    captureLpmResidency(0x80000082, ticks, [&](uint32_t offset) {
        assert(offset == (residencyReads++ ? 0x17bcU : 0x17a4U));
        return offset;
    });
    assert(residencyReads == 2 && ticks[1] == 0x17a4 && ticks[7] == 0x17bc && !ticks[0]);
    assert(lpmResidencyUS(0xfffffffeU, 1) == 91);
    assert(microseconds(1) == 122);
    assert(microseconds(UINT32_MAX) == 523986009990ULL);
    unsigned blockers = 0;
    for (uint32_t offset = FirstBlocker; offset <= LastBlocker; offset += 4)
        blockers += isBlockerSlot(offset);
    assert(blockers == 105);
    assert(isBlockerSlot(0x20dc));  // CLINK_VNN_REQ_STS
    assert(isBlockerSlot(0x20f8));  // GPIOCOM5_VNN_REQ_STS first DWORD
    assert(!isBlockerSlot(GpioCom5SecondSlot));
    assert(isBlockerSlot(0x218c) && isBlockerSlot(0x21a8));  // lnl_signal_status_map
    assert(!isBlockerSlot(LastBlocker + 4));

    {
        // StandbyPeerCoordinator unwinds partial entry failures in reverse order and retries only peers still owed.
        bsp::StandbyPeerCoordinator peers;
        unsigned log[12] {}, n = 0;
        int32_t rcByPeer[bsp::StandbyPeerCount] {0, -5, 0};
        assert(peers.enter([&](unsigned idx, bool active) {
            log[n++] = idx * 10 + unsigned(active);
            return rcByPeer[idx];
        }) == -5);
        assert(n == 2 && log[0] == 1 && log[1] == 11 && peers.heldMask == 0x03);
        rcByPeer[1] = -7;
        assert(peers.leave([&](unsigned idx, bool active) {
            log[n++] = idx * 10 + unsigned(active);
            return rcByPeer[idx];
        }) == -7);
        assert(n == 4 && log[2] == 10 && log[3] == 0 && peers.heldMask == 0x02);
        rcByPeer[1] = 0;
        assert(peers.leave([&](unsigned idx, bool active) {
            log[n++] = idx * 10 + unsigned(active);
            return rcByPeer[idx];
        }) == 0);
        assert(n == 5 && log[4] == 10 && !peers.anyHeld());
        // Opted-out / absent peers (StandbyPeerOptedOut) are skipped without failing or owing a restore.
        rcByPeer[0] = bsp::StandbyPeerOptedOut;
        rcByPeer[1] = 0;
        for (unsigned idx = 2; idx < bsp::StandbyPeerCount; ++idx) rcByPeer[idx] = bsp::StandbyPeerOptedOut;
        n = 0;
        assert(peers.enter([&](unsigned idx, bool) { ++n; return rcByPeer[idx]; }) == 0);
        assert(n == bsp::StandbyPeerCount && peers.heldMask == 0x02);
        assert(peers.leave([&](unsigned idx, bool) { assert(idx == 1); return 0; }) == 0 && !peers.anyHeld());
    }
    {
        // A failed early PCI restore holds only its own client. Replace the
        // registry's current hub while D3 is held and retry the original pair.
        struct Owner { unsigned exits {}, releases {}; void release() { ++releases; } };
        Owner devices[bsp::StandbyPeerCount], replacement;
        Owner *currentSam = &devices[bsp::SamPeer];
        bsp::StandbyLpssBindings<Owner> binding;
        binding.acquire([&](unsigned idx, Owner *parent) {
            if (idx == bsp::SamPeer) { assert(parent == &devices[bsp::UartPeer]); return currentSam; }
            if (idx == bsp::TouchPeer) assert(parent == &devices[bsp::I2cPeer]);
            return &devices[idx];
        });
        bsp::StandbyPeerCoordinator peers;
        assert(peers.enter([](unsigned idx, bool) { return idx >= bsp::TouchPeer ? 0 : bsp::StandbyPeerOptedOut; }) == 0);
        currentSam = &replacement;
        bool uartReady = false;
        auto restore = [&](unsigned idx, bool) {
            ++binding.owners[idx]->exits;
            return idx == bsp::UartPeer && !uartReady ? -7 : 0;
        };
        assert(peers.leave(restore) == -7);
        assert(!devices[bsp::SamPeer].exits && devices[bsp::I2cPeer].exits == 1 && devices[bsp::TouchPeer].exits == 1);
        uartReady = true;
        assert(peers.leave(restore) == 0 && devices[bsp::SamPeer].exits == 1 && !currentSam->exits);
        binding.release();
        assert(devices[bsp::SamPeer].releases == 1 && currentSam->releases == 0);
    }
    struct FakeStandbyPci {
        uint8_t cfg[256] {};
        uint8_t saved[256] {};
        bool locked {}, readable {true}, vanishAfterD3Write {}, saveFail {}, skipRestoreOnce {};
        bool shadowValid {}, shadowPermanent {}, logicalOn {true};
        unsigned saves {}, restores {}, d0Writes {}, retryClears {}, sleepPolicyCalls {};
        FakeStandbyPci() {
            cfg[0x00] = 0x86; cfg[0x01] = 0x80; cfg[0x02] = 0x40; cfg[0x03] = 0xa8;
            cfg[0x04] = 0x02;
            cfg[0x06] = 0x10;  // PCI_STATUS_CAP_LIST
            cfg[0x10] = 0x04; cfg[0x13] = 0x80;
            cfg[0x34] = 0xc8;  // PM capability at 0xc8 -> PMCSR at 0xcc
            cfg[0xc8] = 0x01;
            cfg[0xcc] = 0x08;  // D0 + No_Soft_Reset
            cfg[0x41] = 0x80;  // non-zero PCI_CFG_RETRY_TIMEOUT
        }
        bool lockForArbitration() { assert(!locked); locked = true; return true; }
        void unlockForArbitration() { assert(locked); locked = false; }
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
            if (off == 0x41 && v == 0) ++retryClears;
        }
        void configWrite16(uint8_t off, uint16_t v) {
            assert(locked);
            if (!readable) return;
            if (off == 0xcc) {
                const uint16_t state = v & 3U;
                if (state == 0U && (cfg[0xcc] & 3U) != 0U) ++d0Writes;
                cfg[0xcc] = uint8_t(0x08U | state);
                if (state == 3U) {
                    cfg[0x04] = 0; cfg[0x13] = 0;
                    if (vanishAfterD3Write) readable = false;
                }
                return;
            }
            cfg[off] = uint8_t(v & 0xffU);
            cfg[uint8_t(off + 1U)] = uint8_t(v >> 8);
        }
        int enablePCIPowerManagement(unsigned) { ++sleepPolicyCalls; return 0; }
        int saveDeviceState(uint32_t options = 0) {
            assert(locked);
            ++saves;
            if (saveFail || !readable) return -1;
            if (shadowValid && !(options & bsp::StandbyPciShadowPermanent)) return 0;
            std::memcpy(saved, cfg, sizeof(cfg));
            shadowValid = true;
            shadowPermanent = (options & bsp::StandbyPciShadowPermanent) != 0;
            if (!shadowPermanent) logicalOn = false;
            return 0;
        }
        int restoreDeviceState(uint32_t = 0) {
            assert(locked);
            ++restores;
            if (!logicalOn) { logicalOn = true; if (readable) cfg[0xcc] = 0x08; }
            if (shadowValid && readable && !skipRestoreOnce) std::memcpy(cfg + 4, saved + 4, 0x3c);
            skipRestoreOnce = false;
            if (!shadowPermanent) shadowValid = false;
            return 0;
        }
        void setMemoryEnable(bool on) {
            if (!readable) return;
            if (on) cfg[0x04] |= 0x02;
            else cfg[0x04] &= uint8_t(~0x02U);
        }
    };
    {
        FakeStandbyPci pci;
        bsp::StandbyPciState st;
        assert(st.enter(pci) && st.restoreDue && st.pmcsr == 0x000b && !pci.locked && pci.sleepPolicyCalls == 0);
        assert(st.restore(pci, true) && !st.restoreDue && st.pmcsr == 0x0008 && pci.retryClears == 1);
        assert((pci.configRead32(0x10) & ~0xfU) == 0x80000000U && (pci.configRead16(0x04) & 2U) == 2U);
        // All-ones PMCSR after D3hot write is rejected as an entry failure, never accepted as CNVi D3hot.
        pci.vanishAfterD3Write = true;
        assert(!st.enter(pci) && st.restoreDue && st.pmcsr == 0xffffU);
        // Unreadable first restore keeps restoreDue set; second restore repeats physical D0 write and restores BAR0.
        assert(!st.restore(pci, false) && st.restoreDue);
        pci.readable = true;
        pci.vanishAfterD3Write = false;
        pci.skipRestoreOnce = true;
        assert(!st.restore(pci, false) && st.restoreDue && pci.d0Writes == 2);
        assert(st.restore(pci, false) && !st.restoreDue && st.pmcsr == 0x0008);
        // A save error refuses entry without touching PMCSR or leaving restoreDue set.
        pci.saveFail = true;
        assert(!st.enter(pci) && !st.restoreDue && st.pmcsr == 0x0008);
        // classifyDevicePmcsr distinguishes Valid, Unreadable and NoPmCap.
        uint16_t classified = 0xffffU;
        assert(classifyDevicePmcsr(pci, classified) == PciPmcsrKind::Valid && classified == 0x0008);
        pci.readable = false;
        assert(classifyDevicePmcsr(pci, classified) == PciPmcsrKind::Unreadable && classified == 0xffffU);
        pci.readable = true;
        pci.cfg[0x06] = 0;
        assert(classifyDevicePmcsr(pci, classified) == PciPmcsrKind::NoPmCap && classified == 0xffffU);
    }
    {
        // Latch mode qualification (pmc_core_lpm_latch_mode_show): c10 vs selected-LPM vs stale interval samples.
        uint32_t lpmA[8] {10, 20}, lpmB[8] {10, 20};
        assert(classifyLpmLatch(true, 0, true, 0) == LpmLatchSource::C10);
        assert(!lpmLatchCapturedInInterval(LpmLatchSource::C10, 0, 0x0b, true, 500, 500, lpmA, lpmB));
        assert(lpmLatchCapturedInInterval(LpmLatchSource::C10, 0, 0x0b, true, 500, 501, lpmA, lpmB));
        const uint32_t subMode1 = LpmLatchModeBit | (1U << 1);
        assert(classifyLpmLatch(true, subMode1, true, subMode1) == LpmLatchSource::Substate);
        assert(!lpmLatchCapturedInInterval(LpmLatchSource::Substate, subMode1, 0x0b, true, 500, 900, lpmA, lpmB));
        lpmB[1] = 21;
        assert(lpmLatchCapturedInInterval(LpmLatchSource::Substate, subMode1, 0x0b, true, 500, 900, lpmA, lpmB));
        assert(classifyLpmLatch(true, 0, true, subMode1) == LpmLatchSource::Mixed);
        assert(!lpmLatchCapturedInInterval(LpmLatchSource::Mixed, subMode1, 0x0b, true, 500, 900, lpmA, lpmB));
    }

    // LPM status uses consecutive DWORDs. The sparse PMT requirement indices
    // address a different interface.
    LpmSnapshot pmc {};
    unsigned reads = 0;
    captureLpm(pmc, [&](uint32_t offset) {
        ++reads;
        return offset;
    });
    assert(reads == 29 && pmc.latchMode == 0x16f8);
    for (unsigned i = 0; i < 14; ++i) {
        assert(pmc.latched[i] == 0x1700 + 4 * i);
        assert(pmc.live[i] == 0x175c + 4 * i);
    }

    uint64_t counts[256] {};
    counts[31] = counts[32] = counts[255] = 1;
    uint32_t vectors[8] {};
    collectPendingVectors(counts, vectors);
    assert(vectors[0] == 0x80000000 && vectors[1] == 1 && vectors[7] == 0x80000000);
    uint32_t nextCycle[8] {};
    collectPendingVectors(counts, nextCycle);
    for (auto word : nextCycle) assert(word == 0);

    const uint8_t microsoft[] = {0xff, 3};
    const uint8_t intel[] = {0x7f};
    const uint8_t unsupported[] = {0xfe, 3};
    assert(dsmMask(microsoft, sizeof(microsoft)) == 0x3ff);
    assert(dsmMask(intel, sizeof(intel)) == 0x7f);
    assert(dsmMask(unsupported, sizeof(unsupported)) == 0);
    assert(dsmMask(nullptr, 0) == 0);

    bsp::CPU lunar;
    lunar.seen = lunar.invariantTSC = true;
    lunar.leaf1c = 1U << 3;
    lunar.features = 1U << 2;
    lunar.mwait = 0x10002020;
    lunar.monitorMin = lunar.monitorMax = 64;
    lunar.monitorFlags = 3;
    bsp::firmware::Candidate c10 {SurfaceSuspendHint, 3, 1048, 200, false, true};
    assert(hasSuspendHint(lunar, &c10, 1));
    c10.busMasterCheck = true;
    assert(!hasSuspendHint(lunar, &c10, 1));
    c10.busMasterCheck = false;
    lunar.mwait = 0x2020;
    assert(!hasSuspendHint(lunar, &c10, 1));

    ParkSlot slot;
    MonitorDouble io {slot};
    assert(slot.release(ParkRequest::Restart));
    assert(waitForRestart(slot, SurfaceSuspendHint, io) == ParkRequest::Restart);
    assert(!io.monitors && !io.waits);
    assert(!slot.release(ParkRequest::PowerOff));

    slot.store(ParkRequest::Park);
    io.wakeAtMonitor = true;
    assert(waitForRestart(slot, SurfaceSuspendHint, io) == ParkRequest::Restart);
    assert(io.monitors == 1 && !io.waits);

    slot.store(ParkRequest::Park);
    io.wakeAtMonitor = false;
    io.wakeFromMwait = true;
    assert(waitForRestart(slot, SurfaceSuspendHint, io) == ParkRequest::Restart);
    assert(io.monitors == 2 && io.waits == 1 && io.extension == 0);

    slot.store(ParkRequest::Park);
    assert(slot.release(ParkRequest::PowerOff));
    assert(waitForRestart(slot, SurfaceSuspendHint, io) == ParkRequest::PowerOff);
    slot.store(ParkRequest::PoweredOff);
    assert(!slot.release(ParkRequest::Restart));

    MonitorDouble bsp {slot};
    bsp.interrupt = true;
    assert(!waitForInterrupt(slot, SurfaceSuspendHint, bsp));
    assert(bsp.waits == 0);

    // The first MWAIT returns without a pending LAPIC interrupt (e.g. an SMI).
    // Only the second return has an interrupt for Apple's resume path to service.
    bsp.interrupt = false;
    bsp.interruptAtWait = 2;
    assert(waitForInterrupt(slot, SurfaceSuspendHint, bsp));
    assert(bsp.waits == 2 && bsp.interrupt && bsp.extension == 1);
}
