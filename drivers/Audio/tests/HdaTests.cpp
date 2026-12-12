// SPDX-License-Identifier: BSD-3-Clause
// Audio A2 host tests: production discovery against the HDA register double, with
// the plan's faults (CRST never clears, no SoundWire link capability, link count 0)
// and an operation budget for one discovery; Audio A8's controller suspend and
// resume (hda_suspend, hda_resume) with their order, budget and faults.
#include "Check.hpp"
#include "HdaModel.hpp"
#include "HostAcpi.hpp"

using namespace BigSurfAudio;
using namespace HostAcpi;

namespace {

constexpr uint64_t kBar0 = kBar0LengthA1;   // 0x80000, read by A1; covers 0x30000 + 4 x 0x8000
// A1's PCI function for pciPowerUp: the power-management capability at 0x50,
// BAR0 64-bit memory at the address the system assigned (0x20_1520_0000).
struct PmFunction final : PciConfig, Delay {
    static constexpr uint8_t kCap = 0x50;
    static constexpr uint64_t kAssigned = 0x2015200000ull;
    uint16_t pmcsr = 0x0008;     // D0, No_Soft_Reset
    uint64_t bar0 = kAssigned;
    bool gone = false, stuck = false;
    uint64_t clock = 0, settleAt = 0;
    uint16_t settled = 0;        // the PMCSR state bits once the transition delay has passed
    std::vector<std::pair<uint8_t, uint32_t>> writes;
    unsigned reads = 0;
    uint32_t read32(uint8_t o) override {
        ++reads;
        if (gone) return 0xffffffffu;
        if (o == kCap + Hda::PCI_PM_CTRL) {
            if (settleAt && clock >= settleAt) { pmcsr = uint16_t((pmcsr & ~3u) | settled); settleAt = 0; }
            return pmcsr;
        }
        if (o == Hda::PCI_BAR0) return (uint32_t(bar0) & ~0xfu) | 0x4;   // memory, 64-bit
        if (o == Hda::PCI_BAR0 + 4) return uint32_t(bar0 >> 32);
        return 0;
    }
    void write32(uint8_t o, uint32_t v) override {
        writes.push_back({o, v});
        if (o == kCap + Hda::PCI_PM_CTRL && !stuck) {
            const unsigned from = pmcsr & 3u;
            // The new state shows only after the transition delay of PCI PM 1.2;
            // leaving D3hot without No_Soft_Reset resets the configuration.
            settled = uint16_t(v & 3u);
            settleAt = clock + (from == 3 ? 10000 : from == 2 ? 200 : 0) + 1;
            if (from == 3 && !(pmcsr & Hda::PCI_PM_CTRL_NO_SOFT_RESET)) bar0 = 0;
        }
        if (o == Hda::PCI_BAR0) bar0 = (bar0 & ~uint64_t(0xffffffffu)) | (v & ~0xfu);
        if (o == Hda::PCI_BAR0 + 4) bar0 = (bar0 & 0xffffffffu) | uint64_t(v) << 32;
    }
    void sleep(uint32_t minUs, uint32_t) override { clock += minUs + 1; }
    uint64_t nowUs() override { return clock; }
    PciPowerReport run() { return pciPowerUp(*this, *this, kCap, kAssigned); }
};

Device sndw(uint64_t count) {
    Device d;
    d.names["LNK0"] = P({Uuid(kDevicePropertiesUuid), P({
        Pair("intel-quirk-mask", I(0)),
        Pair("intel-sdw-ip-clock", I(38400000)),
        Pair("mipi-sdw-clock-frequencies-supported", P({I(4800000), I(9600000)})),
        Pair("mipi-sdw-default-frame-rate", I(48000)),
    })});
    d.names["_DSD"] = P({
        Uuid(kDevicePropertiesUuid), P({Pair("mipi-sdw-master-count", I(count))}),
        Uuid(kHierarchicalUuid), P({Pair("mipi-sdw-link-0-subproperties", S("LNK0"))}),
    });
    return d;
}

ControllerReport run(HdaModel::Controller &c, uint64_t count = 4, uint64_t bar = kBar0) {
    Device d = sndw(count);
    return discoverController(c, c, c, bar, d.dsd(), d.scope());
}

}  // namespace

TEST(discovery_reports_controller_and_links) {
    HdaModel::Controller c;
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::Ok);
    CHECK(r.gcap == 0x00019701 && r.outputStreams == 9 && r.inputStreams == 7 && r.vmin == 1 && r.vmaj == 0);
    CHECK(r.capPP == 0x800 && r.capSPIB == 0x700 && r.capDRSM == 0x500 && r.capML == 0xc00 && r.capGTS == 0x400);
    CHECK(r.capabilityCount == 5);
    CHECK(r.multiLinkCount == 5 && r.soundWire == 3 && r.soundWireSublinks == 4);
    CHECK(!r.links[0].alt && r.links[0].lsdiid[0] == 1);
    CHECK(r.links[1].elid == Hda::ML_ID_SSP && r.links[1].sublinks == 3);
    CHECK(r.links[3].offset == 0x30000 && r.links[3].elid == Hda::ML_ID_SDW);
    CHECK(r.acpi.count == 4 && r.acpi.linkMask == 0x1 && r.acpi.links[0].mclkFreq == 19200000);
    CHECK((r.gctl & Hda::GCTL_CRST) && (r.gctl & Hda::GCTL_UNSOL));
}

TEST(discovery_follows_linux_init_chip_order) {
    HdaModel::Controller c;
    run(c);
    // Clock gating off around the reset, restored after (hda-ctrl.c:209, 290).
    CHECK(c.cgctlWrites.size() == 2 && !(c.cgctlWrites[0] & Hda::PCI_CGCTL_MISCBDCGE) &&
          (c.cgctlWrites[1] & Hda::PCI_CGCTL_MISCBDCGE));
    // WAKESTS cleared once (the controller came up out of reset), LOSIDV zeroed per link.
    CHECK(c.writes(Hda::WAKESTS) == 1);
    for (unsigned i = 0; i < 5; ++i) CHECK(c.writes(c.mlLink(i) + Hda::ML_LOSIDV) == 1);
    // Two reset cycles: four CRST writes.
    CHECK(c.writes(Hda::GCTL) == 5);   // 4 CRST updates + UNSOL
}

TEST(discovery_touches_no_stream_soundwire_or_interrupt_register) {
    HdaModel::Controller c;
    run(c);
    CHECK(!c.touched(0x20, 0x28));          // INTCTL, INTSTS
    CHECK(!c.touched(0x40, 0x400));         // CORB/RIRB, DPLBASE, stream descriptors
    CHECK(!c.touched(0x10000, kBar0));      // alternate-link register blocks, SoundWire shim and IP
    for (const auto &a : c.trace)
        if (a.kind == 'W') CHECK(a.offset == Hda::GCTL || a.offset == Hda::WAKESTS ||
                                 (a.offset & 0x3f) == Hda::ML_LOSIDV);
}

TEST(budget_one_discovery) {
    HdaModel::Controller c;
    const ControllerReport r = run(c);
    // CRST shows after 2 reads: get_caps 2 x (RMW 2 + 2 polls) + LLCH and 5 caps 6
    // + GCAP 1 = 15; init_chip GCTL 1 + WAKESTS 1 + 2 x 4 + UNSOL 2 + MLCD 1 +
    // links 10 + LOSIDV 5 + GCTL 1 = 29; SoundWire LSDIID 4. Measured 48, ceiling +8%.
    CHECK(c.operations <= 52);
    if (c.operations > 52) std::printf("  operations %u\n", c.operations);
    CHECK(c.pciOperations <= 4);
    CHECK(r.resetPolls <= 8 && c.sleeps <= 8);
}

TEST(fault_crst_never_clears_on_exit) {
    HdaModel::Controller c;
    c.crstLatency = -1;   // enters reset, never leaves it
    c.crstEnterLatency = 1;
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::ResetExitTimeout);
    CHECK(c.clock >= Hda::RESET_TIMEOUT_US && c.clock < Hda::RESET_TIMEOUT_US + 1000);
    CHECK(r.resetPolls <= 205);
    CHECK(c.cgctlWrites.empty());   // failed in get_caps, before init_chip touched CGCTL
}

TEST(fault_crst_never_enters_reset) {
    HdaModel::Controller c;
    c.crstEnterLatency = -1;
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::ResetEnterTimeout && r.multiLinkCount == 0);
}

TEST(fault_reset_in_init_chip_restores_clock_gating) {
    unsigned resets = 0;
    struct Stuck : HdaModel::Controller {
        unsigned *resets;
        void write32(uint32_t o, uint32_t v) override {
            HdaModel::Controller::write32(o, v);
            if (o == Hda::GCTL && !(v & Hda::GCTL_CRST) && ++*resets == 2) pending = -1;   // second entry hangs
        }
        using HdaModel::Controller::write32;
    } s;
    s.resets = &resets;
    const ControllerReport r = run(s);
    CHECK(r.status == HdaStatus::ResetEnterTimeout);
    CHECK(s.cgctlWrites.size() == 2 && (s.cgctlWrites[1] & Hda::PCI_CGCTL_MISCBDCGE));
}

TEST(fault_no_multilink_capability) {
    HdaModel::Controller c;
    c.regs[0x0500] = (Hda::CAP_DRSM << 16) | 0x0400;   // chain skips ML
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::NoSoundWireLink && r.capML == 0 && r.multiLinkCount == 0);
}

TEST(fault_no_soundwire_alternate_link) {
    HdaModel::Controller c;
    c.link(3, Hda::ML_LCAP_ALT, 0xc1000000u | 0x18000);   // link 3 is a second DMIC
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::NoSoundWireLink);
}

TEST(fault_multilink_reads_all_ones) {
    HdaModel::Controller c;
    c.regs[HdaModel::Controller::ML + Hda::ML_MLCD] = 0xffffffffu;   // MLCD + 1 wraps to 0
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::NoSoundWireLink && r.multiLinkCount == 0);
}

TEST(fault_link_count_zero) {
    HdaModel::Controller c;
    const ControllerReport r = run(c, 0);
    CHECK(r.status == HdaStatus::Acpi && r.acpiStatus == AcpiStatus::NoLinks);
}

TEST(fault_acpi_count_above_hardware_sublinks) {
    HdaModel::Controller c;
    c.link(3, Hda::ML_LCAP_ALT | (1u << 20), 0x30000);   // 2 sublinks
    const ControllerReport r = run(c, 4);
    CHECK(r.status == HdaStatus::SublinkCount && r.soundWireSublinks == 2);
}

TEST(fault_unknown_alternate_link) {
    HdaModel::Controller c;
    c.link(4, Hda::ML_LCAP_ALT, 0xc5000000u);
    const ControllerReport r = run(c);
    CHECK(r.status == HdaStatus::UnsupportedLink);
    CHECK(c.cgctlWrites.size() == 2);   // the error path still restores clock gating
}

TEST(fault_soundwire_outside_bar) {
    HdaModel::Controller c;
    const ControllerReport r = run(c, 4, 0x40000);   // 0x30000 + 4 x 0x8000 = 0x50000
    CHECK(r.status == HdaStatus::BarTooSmall);
}

// A1: BAR0 is 0x80000 bytes. The SoundWire instances the hardware reports
// (LEPTR 0x30000, 0x8000 a sublink) end at 0x50000 for its 4 sublinks, inside it,
// and the exact fit is accepted while one byte less is not.
TEST(a1_bar0_covers_the_soundwire_instances) {
    HdaModel::Controller c;
    const ControllerReport r = run(c, 4, kBar0LengthA1);
    CHECK(r.status == HdaStatus::Ok && r.soundWireSublinks == 4);
    const uint64_t end = uint64_t(r.links[r.soundWire].offset) + uint64_t(Hda::SDW_INSTANCE_OFFSET) * r.soundWireSublinks;
    CHECK(end == 0x50000 && end <= kBar0LengthA1);
    HdaModel::Controller exact, less;
    CHECK(run(exact, 4, end).status == HdaStatus::Ok);
    CHECK(run(less, 4, end - 1).status == HdaStatus::BarTooSmall);
    CHECK(kPciClassAudioDsp == 0x040100);   // the function's class: audio with a DSP, not 0x0403
}

// The function's D-state before the first MMIO access (pci_power_up).
TEST(pci_function_in_d0_is_not_written) {
    PmFunction f;   // what a function IOPCIFamily holds in its on state reads
    const PciPowerReport r = f.run();
    CHECK(r.result == PciPower::AlreadyD0 && r.pmcsrBefore == 0x0008 && r.pmcsrAfter == 0x0008 && !r.barRestored);
    CHECK(f.writes.empty() && f.reads == 1 && f.clock == 0);   // budget: one read
    PmFunction none;
    const PciPowerReport n = pciPowerUp(none, none, 0, PmFunction::kAssigned);
    CHECK(n.result == PciPower::NoCapability && none.reads == 0 && none.writes.empty());
}

TEST(pci_function_in_d3hot_is_powered_up_before_use) {
    PmFunction f;
    f.pmcsr = 0x010b;   // D3hot, No_Soft_Reset, PME_En
    PciPowerReport r = f.run();
    CHECK(r.result == PciPower::PoweredUp && r.pmcsrBefore == 0x010b && (r.pmcsrAfter & 3) == 0 && !r.barRestored);
    CHECK(f.writes.size() == 1 && f.writes[0].first == PmFunction::kCap + 4 && (f.writes[0].second & 0xffff) == 0);
    CHECK(f.clock >= Hda::PCI_PM_D3HOT_WAIT_US && f.reads == 2 && f.bar0 == PmFunction::kAssigned);
    // Without No_Soft_Reset the function comes back with BAR0 cleared: it gets its address back.
    PmFunction soft;
    soft.pmcsr = 0x0003;
    r = soft.run();
    CHECK(r.result == PciPower::PoweredUp && r.barRestored && soft.bar0 == PmFunction::kAssigned);
    CHECK(soft.writes.size() == 3 && soft.writes[1].first == Hda::PCI_BAR0 && soft.writes[2].first == Hda::PCI_BAR0 + 4);
    CHECK(soft.writes[1].second == 0x15200000u && soft.writes[2].second == 0x20u);
    // From D2 the delay is 200 us and nothing is reset.
    PmFunction d2;
    d2.pmcsr = 0x0002;
    r = d2.run();
    CHECK(r.result == PciPower::PoweredUp && !r.barRestored && d2.writes.size() == 1);
    CHECK(d2.clock >= Hda::PCI_PM_D2_DELAY_US && d2.clock < Hda::PCI_PM_D3HOT_WAIT_US);
}

TEST(fault_pci_function_absent_or_stuck_is_refused) {
    PmFunction gone;
    gone.gone = true;
    PciPowerReport r = gone.run();
    CHECK(r.result == PciPower::Absent && gone.writes.empty());
    PmFunction stuck;
    stuck.pmcsr = 0x0003;
    stuck.stuck = true;
    r = stuck.run();
    CHECK(r.result == PciPower::Refused && (r.pmcsrAfter & 3) == 3 && !r.barRestored);
    CHECK(stuck.writes.size() == 1);   // no BAR write on a function that did not come up
}

// The interrupt source hda_dsp_probe would take (hda.c:864-888).
TEST(interrupt_choice_is_msi_then_the_legacy_line) {
    const uint32_t level = 1, msi = kInterruptTypeMessaged;
    // What IOPCIFamily resolves for functions of this machine: MSI alone, or the
    // IOAPIC line and then MSI.
    const uint32_t onlyMsi[] = {msi}, both[] = {level, msi}, legacy[] = {level}, two[] = {level, level};
    InterruptChoice c = chooseInterrupt(onlyMsi, 1);
    CHECK(c.kind == InterruptKind::Msi && c.index == 0);
    c = chooseInterrupt(both, 2);
    CHECK(c.kind == InterruptKind::Msi && c.index == 1);
    c = chooseInterrupt(legacy, 1);
    CHECK(c.kind == InterruptKind::Legacy && c.index == 0);
    c = chooseInterrupt(two, 2);
    CHECK(c.kind == InterruptKind::Legacy && c.index == 0);
    // No source at all (A1 read no interrupt property before a driver asked): nothing to register.
    c = chooseInterrupt(nullptr, 0);
    CHECK(c.kind == InterruptKind::None && c.index == -1);
}

// hda_suspend (hda-dsp.c:780-858) after the streams stopped: stream interrupts,
// SIE, CIE/GIE off, statuses cleared, LSRMD, then the link into reset.
TEST(suspend_controller_in_hda_suspend_order) {
    HdaModel::Controller c;
    const ControllerReport r = run(c);
    c.regs[Hda::INTCTL] = Hda::INT_GLOBAL_EN | Hda::INT_CTRL_EN | 0xff;
    c.pci[Hda::PCI_TCSEL] = 0x02;
    c.regs[Hda::SD_BASE + 2 * Hda::SD_INTERVAL] = 0x00100000 | Hda::SD_INT_MASK;   // a stream left with its enables
    c.trace.clear();
    c.pciWrites.clear();
    const unsigned o0 = c.operations, p0 = c.pciOperations;
    CHECK(suspendController(c, c, c, r) == HdaStatus::Ok);
    size_t sie = SIZE_MAX, gie = SIZE_MAX, crst = SIZE_MAX, firstSd = SIZE_MAX;
    for (size_t i = 0; i < c.trace.size(); ++i) {
        const HdaModel::Access &a = c.trace[i];
        if (a.kind != 'W') continue;
        if (a.width == 32 && a.offset == Hda::SD_BASE + 2 * Hda::SD_INTERVAL && firstSd == SIZE_MAX) {
            CHECK(a.value == 0x00100000);
            firstSd = i;
        }
        if (a.offset == Hda::INTCTL && !(a.value & 0xff) && sie == SIZE_MAX) sie = i;
        if (a.offset == Hda::INTCTL && !(a.value & (Hda::INT_GLOBAL_EN | Hda::INT_CTRL_EN))) gie = i;
        if (a.offset == Hda::GCTL && !(a.value & Hda::GCTL_CRST)) crst = i;
    }
    CHECK(firstSd < sie && sie <= gie && gie < crst && crst != SIZE_MAX);
    CHECK(c.regs[Hda::INTCTL] == 0 && !(c.crst & Hda::GCTL_CRST));
    CHECK(c.pci[Hda::PCI_TCSEL] == (0x02 | Hda::PCI_PGCTL_LSRMD) && c.pciWrites.size() == 1);
    // 16 streams' SD_CTL and status, the interrupt registers, the reset poll.
    CHECK(c.operations - o0 <= 80 && c.pciOperations - p0 <= 2);
}

// hda_resume (hda-dsp.c:860-899): TCSEL cleared, hda_dsp_ctrl_init_chip, and the
// multi-link layout the link driver was built on still there.
TEST(resume_controller_clears_tcsel_and_reinitialises) {
    HdaModel::Controller c;
    const ControllerReport r = run(c);
    CHECK(suspendController(c, c, c, r) == HdaStatus::Ok);
    c.pci[Hda::PCI_TCSEL] = 0x07 | Hda::PCI_PGCTL_LSRMD;
    c.pciWrites.clear();
    const unsigned o0 = c.operations;
    CHECK(resumeController(c, c, c, r) == HdaStatus::Ok);
    CHECK(!c.pciWrites.empty() && c.pciWrites[0].first == Hda::PCI_TCSEL);
    CHECK((c.pci[Hda::PCI_TCSEL] & Hda::PCI_TCSEL_MASK) == 0 && (c.crst & Hda::GCTL_CRST));
    CHECK(c.operations - o0 <= 60);
    // A resume on a controller whose SoundWire link moved is refused.
    CHECK(suspendController(c, c, c, r) == HdaStatus::Ok);
    c.link(3, Hda::ML_LCAP_ALT | (3u << 20), 0x00000000u | 0x38000);
    CHECK(resumeController(c, c, c, r) == HdaStatus::LayoutChanged);
}

TEST(fault_resume_controller_crst_never_clears) {
    HdaModel::Controller c;
    const ControllerReport r = run(c);
    CHECK(suspendController(c, c, c, r) == HdaStatus::Ok);
    c.crstLatency = -1;
    c.crstEnterLatency = 1;
    CHECK(resumeController(c, c, c, r) == HdaStatus::ResetExitTimeout);
}

int main() { return Check::run(); }
