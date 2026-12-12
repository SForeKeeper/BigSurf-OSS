// SPDX-License-Identifier: BSD-3-Clause
// Audio A8 host tests: the production power-down and restore (Power.cpp) over the
// speaker's and capture's stop paths, the SoundWire link's stop and resume and
// the controller's suspend and resume, against the SoundWire double. A power
// loss is the peripheral's registers back at their reset values and the
// peripheral off the bus. Faults: the peripheral absent after the resume, a
// fault before the power-down.
#include "Check.hpp"
#include "SpeakerRig.hpp"
#include "../Power.hpp"
#include <map>

using namespace BigSurfAudio;
using namespace SdwModel;
using namespace SpeakerRig;

namespace {

struct Pci final : PciConfig {
    std::map<uint8_t, uint32_t> regs;
    std::vector<std::pair<uint8_t, uint32_t>> writes;
    bool pmStuck = false;   // PMCSR keeps its value: the function does not leave its D-state
    uint32_t read32(uint8_t o) override { return regs.count(o) ? regs[o] : 0; }
    void write32(uint8_t o, uint32_t v) override {
        writes.push_back({o, v});
        if (o == kPmCap + Hda::PCI_PM_CTRL && pmStuck) return;
        regs[o] = v;
    }
    static constexpr uint8_t kPmCap = 0x50;   // A1
};

struct Listener final : EngineListener {
    std::vector<StopReason> stops;
    void engineStopped(StopReason why) override { stops.push_back(why); }
};

struct A8 : A6 {
    Pci pci;
    Listener listener;
    Power power{link, codec, &cap, &spk, m, pci, m, hda};
    A8() {
        // The multi-link layout the controller's re-initialisation reads back.
        m.regs[kCapML + Hda::ML_MLCD] = 4;
        m.regs[kMlBase + Hda::ML_LCAP] = hda.links[kSdwIndex].lcap;
        m.regs[kMlBase + Hda::ML_LEPTR] = hda.links[kSdwIndex].offset;
        m.regs[Hda::GCTL] = Hda::GCTL_CRST;
        spk.setEngine(nullptr, &listener);
        cap.enableControls();
    }
    void play(uint32_t us) {
        fillOutput();
        Completion never;
        for (uint32_t d = 0; d < us && spk.streaming(); d += Spk::kPollUs) {
            x.wait(never, Spk::kPollUs);
            spk.watchdog();
            x.pump();
        }
    }
    // The kext's power-down (BigSurfAudioDriver::powerDownSteps): the streams' stop
    // paths, the interrupt source off, the bus and the controller.
    void down(StopReason why) {
        power.stopStreams(why);
        power.busDown();
    }
    void powerLoss() {   // what a hibernation leaves: the part at its reset values, off the bus
        m.part.reset();
        m.part.attached = false;
        pci.regs[Hda::PCI_TCSEL] = 0x07 | Hda::PCI_PGCTL_LSRMD;
    }
    bool linkPowered() { return m.regs[kMlBase + Sdw::ML_LCTL] & (0xfu << 16); }
};

}  // namespace

TEST(power_down_and_restore_in_linux_order) {
    A8 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running && t.spk.startEngine() == SpeakerStatus::Running);
    t.play(100 * 1000);
    t.m.events.clear();
    const unsigned c0 = t.m.commandCount, o0 = t.m.operations;
    t.down(StopReason::PowerDown);
    const unsigned c1 = t.m.commandCount, o1 = t.m.operations;
    const PowerReport &p = t.power.report();
    // The speaker's stop path first (FU21 mute, PDE23 PS3), then the capture's.
    const size_t mute = t.find('P', Rt1320::kFu21Mute1, 1), ps3 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs3);
    const size_t pde11 = t.find('P', Rt1320::kPde11Request, Rt1320::kPs3);
    CHECK(t.nextPeripheralWrite(0) == mute && mute < ps3 && ps3 < pde11 && pde11 != SIZE_MAX);
    CHECK(p.pde23AtDown == Rt1320::kPs3 && p.pde11AtDown == Rt1320::kPs3 && p.streamsStopped == 2);
    CHECK(t.spk.report().stopReason == StopReason::PowerDown && t.cap.report().stopReason == StopReason::PowerDown);
    CHECK(t.listener.stops.empty());        // Audio A8a: no engine stop is queued into the sleep
    CHECK(!t.spk.report().verifyPending);   // a power-down is no fault
    // Then the bus (SPA off) and the controller (LSRMD, CRST into reset).
    const size_t spa = t.find('M', kMlBase + Sdw::ML_LCTL, 0, 0, 0xfu << 16);
    const size_t crst = t.find('M', Hda::GCTL, 0, 0, Hda::GCTL_CRST);
    CHECK(pde11 < spa && spa < crst && crst != SIZE_MAX);
    CHECK(p.linkDown == LinkStatus::Ok && p.controllerDown == HdaStatus::Ok && p.down && !t.linkPowered());
    CHECK(t.pci.regs[Hda::PCI_TCSEL] & Hda::PCI_PGCTL_LSRMD);
    CHECK(t.link.streamCount() == 0 && t.speakerOff());
    t.down(StopReason::PowerDown);   // a second one changes nothing
    CHECK(p.powerDowns == 1 && t.m.commandCount == c1);
    // A status work queued by an interrupt before the power-down runs after it: no MMIO.
    const size_t e0 = t.m.events.size();
    t.x.workPending = true;
    t.x.pump();
    CHECK(!t.x.workPending && t.m.events.size() == e0 && t.m.commandCount == c1);

    t.powerLoss();
    t.m.events.clear();
    t.pci.writes.clear();
    const uint64_t t0 = t.m.clock;
    const unsigned c2 = t.m.commandCount, o2 = t.m.operations;
    CHECK(t.listener.stops.empty());
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::Ok);
    const unsigned c3 = t.m.commandCount, o3 = t.m.operations;
    // Audio A8a: the engine that ran into the power-down is told once the restore has ended.
    CHECK(t.listener.stops.size() == 1 && t.listener.stops[0] == StopReason::PowerDown);
    // TCSEL cleared first, the controller out of reset, then the link powered and
    // the peripheral re-initialised: amplifier init and its readback, SmartMic table.
    CHECK(!t.pci.writes.empty() && t.pci.writes[0].first == Hda::PCI_TCSEL &&
          (t.pci.regs[Hda::PCI_TCSEL] & Hda::PCI_TCSEL_MASK) == 0);
    const size_t out = t.find('M', Hda::GCTL, Hda::GCTL_CRST, 0, Hda::GCTL_CRST);
    const size_t up = t.find('M', kMlBase + Sdw::ML_LCTL, 1u << 16, 0, 1u << 16);
    const size_t first = t.nextPeripheralWrite(0);
    CHECK(out < up && up < first && first != SIZE_MAX);
    // The amplifier before the SmartMic, as at boot: the first entry of Linux's
    // preset (rt1320-sdw.c:115) and the last one ahead of its PS0 request (:206).
    CHECK(t.find('P', 0xc003, 0xe0) < t.find('P', 0xd172, 0x2a));
    CHECK(t.find('P', 0xd486, 0x43) < t.find('P', 0xd172, 0x2a));
    CHECK(p.amp == Rt1320::AmpStatus::Ok && p.mic == Rt1320::AmpStatus::Ok && p.ampRewritten && p.hashMatch);
    CHECK(p.resumes == 1 && p.resumeFailures == 0 && p.reenumerationUs > 0 && p.reenumerationUs < 100 * 1000);
    CHECK(p.restoreUs == t.m.clock - t0 && t.codec.amp().reinits == 1);
    // No stream restarts: the amplifier stays muted in PS3 until the engine starts.
    CHECK(t.speakerOff() && t.m.part.reg(Rt1320::kPde11Actual) == Rt1320::kPs3 && t.link.streamCount() == 0);
    CHECK(t.find('M', kOutSd, 2, 0, 2) == SIZE_MAX);
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.cap.start() == CaptureStatus::Running);
    t.play(100 * 1000);
    CHECK(t.spk.streaming() && t.m.playedFrames > 0);
    t.spk.stop(StopReason::Request);
    t.cap.stop(StopReason::Request);
    // Budgets: the power-down is the speaker's stop (73 commands), the capture's
    // and the two PS readbacks, then the link and controller registers (250
    // commands); the restore is the controller init, the link power-up, the
    // enumeration, the amplifier's init with its readback and the short SmartMic
    // table: 744 commands, 3 an access, of which the amplifier's 100 writes (Linux's
    // 92 preset entries ahead of the PS0 request and the rig table's 8 patch
    // writes) are 300, the readback of their 96 addresses 288 and the passive
    // readout's 21 reads 63.
    // Audio A5a adds the two SAPU 29 reads (6 commands) to the stop and to the re-init.
    // LOSIDV adds 3 accesses. The Surface has 4 more capture descriptors than the
    // old fixture, each with an SDCTL read and an SDSTS clear during shutdown.
    CHECK(c1 - c0 <= 256 && o1 - o0 <= 3183);
    // The amplifier init's PS0 phase adds 357 commands to the restore: two FU21
    // mute reads, the PDE23 PS0 and PS3 requests with one poll each, the 46
    // writes and their 46 readbacks, and the passive readout's 21 reads after it.
    // The rewrite of Linux's cached registers after the preset adds 396: its 130
    // writes (85 sixteen-bit registers, the rig's 8 patch bytes, 0x1000cc46 and
    // the 36-byte block) and SAPU 29's two reads, at 10 operations a command.
    CHECK(c3 - c2 <= 744 + 357 + 396 && o3 - o2 <= 7547 + 3570 + 3960);
    if (c3 - c2 > 744 + 357 + 396 || o3 - o2 > 7547 + 3570 + 3960)
        std::printf("  restore commands %u operations %u\n", unsigned(c3 - c2), unsigned(o3 - o2));
}

// Audio A8b: an interrupt already on its way when the power-down began (the filter
// ran and cleared GIE; its thread half comes after the controller's suspend) must
// not set GIE again on a controller in reset, nor touch it at all.
TEST(an_interrupt_delivered_after_the_power_down_leaves_intctl_0) {
    A8 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running && t.spk.startEngine() == SpeakerStatus::Running);
    t.play(100 * 1000);
    CHECK((t.m.regs[Hda::INTCTL] & (Hda::INT_CTRL_EN | Hda::INT_GLOBAL_EN)) == (Hda::INT_CTRL_EN | Hda::INT_GLOBAL_EN));
    t.power.stopStreams(StopReason::PowerDown);
    CHECK(t.speakerOff() && !t.power.report().down);
    // The bus raises an interrupt as the source is being disabled: the filter runs.
    t.m.intstat |= Sdw::INT_PARITY;
    CHECK(t.link.primary());
    t.power.busDown();
    const PowerReport &p = t.power.report();
    CHECK(p.down && p.controllerDown == HdaStatus::Ok && p.intctlAtDown == 0 && t.m.regs[Hda::INTCTL] == 0);
    CHECK(t.link.controllerInterruptsOff());
    const unsigned operations = t.m.operations, commands = t.m.commandCount;
    const size_t events = t.m.events.size();
    t.link.thread();                // the half that was on its way
    CHECK(!t.link.primary());       // and anything the line delivers later
    t.link.thread();
    CHECK(t.m.regs[Hda::INTCTL] == 0);
    CHECK(t.m.operations == operations && t.m.commandCount == commands && t.m.events.size() == events);   // budget: none
    // The restore turns them on again and the bus enumerates by them.
    t.powerLoss();
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::Ok && !t.link.controllerInterruptsOff());
    CHECK((t.m.regs[Hda::INTCTL] & (Hda::INT_CTRL_EN | Hda::INT_GLOBAL_EN)) == (Hda::INT_CTRL_EN | Hda::INT_GLOBAL_EN));
    // The bus step alone, with no stream step before it, does nothing.
    A8 u;
    u.bringUp();
    u.power.busDown();
    CHECK(!u.power.report().down && !u.link.controllerInterruptsOff() && u.linkPowered());
}

// A1: the function has a power-management capability at 0x50. A wake can
// hand it back in D3hot; the restore brings it to D0 before the controller's
// first register access, and touches no register when it stays where it is.
TEST(restore_brings_the_pci_function_to_d0_first) {
    A8 t;
    t.power.setPci(Pci::kPmCap, 0x2015200000ull);
    t.bringUp();
    t.down(StopReason::PowerDown);
    t.powerLoss();
    t.pci.regs[Pci::kPmCap + Hda::PCI_PM_CTRL] = 0x000b;   // D3hot, No_Soft_Reset
    t.pci.pmStuck = true;
    t.pci.writes.clear();
    const unsigned operations = t.m.operations, commands = t.m.commandCount;
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::PciPower);
    CHECK(t.power.report().pciAtResume.result == PciPower::Refused);
    CHECK(t.m.operations == operations && t.m.commandCount == commands);   // budget: no MMIO, no command
    CHECK(t.pci.writes.size() == 1 && t.pci.writes[0].first == Pci::kPmCap + Hda::PCI_PM_CTRL);
    CHECK(t.speakerOff() && !t.spk.streaming());
    // The function answers: D0 first, then the restore as before.
    A8 u;
    u.power.setPci(Pci::kPmCap, 0x2015200000ull);
    u.bringUp();
    u.down(StopReason::PowerDown);
    u.powerLoss();
    u.pci.regs[Pci::kPmCap + Hda::PCI_PM_CTRL] = 0x000b;
    u.pci.writes.clear();
    CHECK(u.power.restore(kProbeTimeoutUs) == ResumeResult::Ok);
    const PciPowerReport &p = u.power.report().pciAtResume;
    CHECK(p.result == PciPower::PoweredUp && p.pmcsrBefore == 0x000b && (p.pmcsrAfter & 3) == 0 && !p.barRestored);
    CHECK(!u.pci.writes.empty() && u.pci.writes[0].first == Pci::kPmCap + Hda::PCI_PM_CTRL &&
          (u.pci.writes[0].second & 0xffff) == 0);   // the PMCSR write is the restore's first
    CHECK(u.speakerOff());
}

TEST(restore_without_power_loss_verifies_instead_of_rewriting) {
    A8 t;
    t.bringUp();
    const uint64_t written = t.codec.amp().written;
    t.down(StopReason::PowerDown);
    t.m.part.attached = false;   // the bus reset at the resume detaches it; its registers stay
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::Ok);
    const PowerReport &p = t.power.report();
    CHECK(!p.ampRewritten && p.hashMatch && t.codec.amp().written == written && t.codec.amp().verifies >= 1);
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.spk.stop(StopReason::Request);
}

TEST(fault_peripheral_absent_after_resume) {
    A8 t;
    t.bringUp();
    t.down(StopReason::PowerDown);
    t.powerLoss();
    t.m.part.present = false;
    const uint64_t t0 = t.m.clock;
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::PeripheralAbsent);
    const PowerReport &p = t.power.report();
    CHECK(p.absentAfterResume == 1 && p.resumeFailures == 1 && p.lastResume == ResumeResult::PeripheralAbsent);
    CHECK(t.m.clock - t0 >= kProbeTimeoutUs && t.m.clock - t0 < kProbeTimeoutUs + 100 * 1000);
    // The device stays; every engine start is refused, nothing is written.
    t.m.events.clear();
    CHECK(t.spk.startEngine() == SpeakerStatus::NoPeripheral);
    CHECK(t.cap.start() != CaptureStatus::Running);
    CHECK(t.spk.setVolume(0x20) == ControlResult::Detached && t.m.events.empty());
    // A later power cycle with the part back recovers.
    t.down(StopReason::PowerDown);
    t.powerLoss();
    t.m.part.present = true;
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::Ok && p.resumes == 2);
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.spk.stop(StopReason::Request);
}

TEST(a_fault_before_the_power_down_is_cleared_by_the_reinit) {
    A8 t;
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.m.outFifoAtUs = t.m.clock + 50 * 1000;
    t.play(200 * 1000);
    CHECK(t.spk.report().verifyPending);
    t.m.outFifoAtUs = UINT64_MAX;
    t.down(StopReason::PowerDown);
    CHECK(t.power.report().streamsStopped == 0);
    t.powerLoss();
    CHECK(t.power.restore(kProbeTimeoutUs) == ResumeResult::Ok);
    CHECK(!t.spk.report().verifyPending && t.power.report().ampRewritten);
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.spk.stop(StopReason::Request);
}

TEST(shutdown_runs_the_power_down) {
    A8 t;
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.play(50 * 1000);
    const size_t from = t.m.events.size();
    t.down(StopReason::Shutdown);
    CHECK(t.nextPeripheralWrite(from) == t.find('P', Rt1320::kFu21Mute1, 1, from));
    CHECK(t.speakerOff() && t.spk.report().stopReason == StopReason::Shutdown && !t.linkPowered());
}

int main() { return Check::run(); }
