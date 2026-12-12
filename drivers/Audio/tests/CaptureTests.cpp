// SPDX-License-Identifier: BSD-3-Clause
// Audio A4 host tests: the stage table, then production microphone capture
// (amplifier table, then SmartMic table, codec rate, PDI and PCMSyCM, HDA stream, sdw_prepare_stream,
// PDE11 PS0, FU unmute, trigger, the stop path) after the A3 bring-up, against
// the SoundWire double with its HDA capture stream. Faults: PDE11 never reaches
// PS0, the DMA position stalls, a port-prepare write and the bank switch time
// out, the peripheral detaches mid-stream, a parity error mid-stream.
#include "Check.hpp"
#include "SdwModel.hpp"
#include "../Capture.hpp"
#include "../Stages.hpp"
#include <string>

using namespace BigSurfAudio;
using namespace SdwModel;

namespace {

constexpr uint32_t kProbeTimeoutUs = 5000 * 1000;
constexpr uint64_t kDma = 0x80000000;

#include "SyntheticMicTable.hpp"
constexpr size_t kMicEntries = sizeof(kMicTable) / sizeof(kMicTable[0]);
// The AF04 table's shape at a small size. Stage 4 initialises the amplifier before
// it writes the AF02 table: Linux's VC preset with this table's two patch writes.
const uint32_t kAmpTable[][2] = {
    {0xc003, 0xe0}, {0xc604, 0x40}, {0xc003, 0xc0}, {0xd487, 0x0b}, {0xd487, 0x3b}, {0xd486, 0xc3},
    {0x10007000, 0x41}, {0x10007001, 0x42}, {0x3fc2bf83, 0x00}, {0x3fc2bfc0, 0x03}, {0xd486, 0x43},
    {0x1000db00, 0x07}, {0x1000db01, 0x00}, {0xd540, 0x01}};
constexpr size_t kAmpEntries = sizeof(kAmpTable) / sizeof(kAmpTable[0]);

struct Stopper final : StopScheduler {
    Exec &x;
    explicit Stopper(Exec &e) : x(e) {}
    void scheduleStop() override { x.deferredPending = true; }
};

struct Wraps final : WrapHook {
    unsigned n = 0;
    void wrapped() override { ++n; }
};

struct A4 : Rig {
    Rt1320::Driver codec{link, m};
    std::vector<uint8_t> tableBytes, ampBytes, mem;
    InitTable table, ampTable;
    Stopper stopper{x};
    Wraps wraps;
    Capture cap{link, codec, props, m, m, x, hda, stopper};
    bool initialized = false;
    explicit A4(uint8_t classId = 1) {
        hda.capSPIB = 0x700;
        acpi();
        link.setDriver(&codec);
        link.setClient(&cap);
        codec.setDetachListener(&cap);
        cap.setWrapHook(&wraps);
        m.part.classId = classId;
        m.part.chipVersion = classId ? Rt1320::kVersionVC : Rt1320::kVersionVB;
        m.part.reset();
        for (const auto &e : kMicTable) {
            for (int i = 0; i < 4; ++i) tableBytes.push_back(uint8_t(e[0] >> (8 * i)));
            tableBytes.push_back(uint8_t(e[1]));
        }
        table.data = tableBytes.data();
        table.count = kMicEntries;
        codec.setMicTables(&table, &table);
        for (const auto &e : kAmpTable) {
            for (int i = 0; i < 4; ++i) ampBytes.push_back(uint8_t(e[0] >> (8 * i)));
            ampBytes.push_back(uint8_t(e[1]));
        }
        ampTable.data = ampBytes.data();
        ampTable.count = kAmpEntries;
        codec.setInitTables(&ampTable, &ampTable);
        mem.assign(Cap::kBdlBytes + Cap::kBufferBytes, 0);
        m.dmaDevice = kDma;
        m.dmaCpu = mem.data();
        m.dmaSize = uint32_t(mem.size());
        cap.setBuffers({kDma, mem.data(), Cap::kBdlBytes},
                       {kDma + Cap::kBdlBytes, mem.data() + Cap::kBdlBytes, Cap::kBufferBytes});
        x.deferred = [this] { cap.deferredStop(); };
    }
    void bringUp() {
        link.enableControllerInterrupts();
        if (link.startup() == LinkStatus::Ok) initialized = link.waitForInitialization(kProbeTimeoutUs);
        // The kext's start action: Linux's suspend and resume after a VC init.
        if (initialized) initialized = codec.resumeAfterInit(kProbeTimeoutUs);
    }
    // Index of the first event matching after FROM; SIZE_MAX if none.
    size_t find(char kind, uint32_t addr, int64_t value = -1, size_t from = 0, uint32_t mask = 0xffffffffu) const {
        for (size_t i = from; i < m.events.size(); ++i) {
            const Event &e = m.events[i];
            if (e.kind == kind && e.addr == addr && (value < 0 || (e.value & mask) == (uint32_t(value) & mask))) return i;
        }
        return SIZE_MAX;
    }
    size_t peripheralWrites(uint32_t addr, int value = -1) const {
        size_t n = 0;
        for (const Event &e : m.events) n += e.kind == 'P' && e.addr == addr && (value < 0 || int(e.value) == value);
        return n;
    }
    // Writes to function 4's controls (AF04: PDE23, FU21, FUNC_STATUS) from write FROM on.
    std::vector<Write> af04Writes(size_t from = 0) const {
        std::vector<Write> v;
        for (size_t i = from; i < m.part.writes.size(); ++i) {
            const Write &w = m.part.writes[i];
            if ((w.addr & (1u << 30)) && ((w.addr >> 22) & 0x7) == 4) v.push_back(w);
        }
        return v;
    }
    // Any write to function 4 or to a vendor register from write FROM on, but for the
    // bus clock block of rt1320_bus_config (0xc600-0xc603), which neither table has.
    bool ampTouched(size_t from) const {
        for (size_t i = from; i < m.part.writes.size(); ++i) {
            const Write &w = m.part.writes[i];
            if (w.addr & (1u << 30)) {
                if (((w.addr >> 22) & 0x7) == 4) return true;
            } else if (w.addr >= 0xc000 && (w.addr < 0xc600 || w.addr > 0xc603)) {
                return true;
            }
        }
        return false;
    }
};

const uint32_t kSd = 0x80;
const uint32_t kPcmsycm = Sdw::shimBase(0) + Sdw::shimPcmsycm(Cap::kPdi);

}  // namespace

TEST(stage_table_steps) {
    const StageEntry *a4 = stageFor(4), *a5 = stageFor(3), *a3 = stageFor(2), *a2 = stageFor(1);
    CHECK(a4 && a5 && a3 && a2 && !stageFor(0) && !stageFor(5));
    // Stage 4 captures on an initialised amplifier function: A5's step is part of it; the speaker's is not.
    CHECK(a4->steps == (kStepDiscovery | kStepEnumeration | kStepAmplifier | kStepCapture) && !(a4->steps & kStepSpeaker));
    CHECK(a5->steps == (kStepDiscovery | kStepEnumeration | kStepAmplifier) && !(a5->steps & kStepCapture));
    CHECK(a3->steps == (kStepDiscovery | kStepEnumeration) && a2->steps == kStepDiscovery);
    CHECK(std::string(a4->name) == "A4" && std::string(a5->name) == "A5");
}

// The amplifier table does not go in: the SmartMic table is not written after it
// and capture is refused, with nothing sent.
TEST(a4_without_an_initialised_amplifier_writes_no_smartmic_table) {
    A4 t;
    t.m.nakAddress = 0x10007001;   // a patch write of the amplifier table
    t.bringUp();
    CHECK(t.initialized && t.codec.amp().status == Rt1320::AmpStatus::WriteFailed);
    const Rt1320::MicInitReport &mic = t.codec.mic();
    CHECK(mic.status == Rt1320::AmpStatus::AmpNotInitialized && mic.attempts == 1 && mic.written == 0);
    for (const Write &w : t.m.part.writes) CHECK(w.addr != 0xd172 && w.addr != 0xc5d6 && w.addr != 0xc01b);
    CHECK(!t.codec.amp().kr0AfterMicRead && t.af04Writes().empty());
    t.m.nakAddress = UINT32_MAX;
    const unsigned c0 = t.m.commandCount;
    CHECK(t.cap.start() != CaptureStatus::Running && !t.cap.streaming() && t.m.commandCount == c0);
    CHECK(t.m.part.reg(kPde11Act) == 3 && t.m.part.reg(Rt1320::kPde23Actual) == 3);
}

TEST(a4_start_stop_in_linux_order) {
    A4 t;
    t.bringUp();
    CHECK(t.initialized);
    const Rt1320::MicInitReport &mic = t.codec.mic();
    // The SmartMic table's entries on the bus: on this VC part the two 0xd487
    // writes and the 0xc003 write stay off it, because the amplifier's preset started
    // the MCU before the table and Linux writes those registers only ahead of
    // that start (rt1320-sdw.c:157, :167-168, start at :206).
    std::vector<const uint32_t *> micWrites;
    for (const auto &e : kMicTable)
        if (!Rt1320::vcWrittenBeforeMcuOnly(e[0])) micWrites.push_back(e);
    CHECK(micWrites.size() == kMicEntries - 3);
    CHECK(mic.status == Rt1320::AmpStatus::Ok && mic.written == micWrites.size() && mic.heldBack == 3 &&
          mic.entries == kMicEntries && mic.functionStatus == 0x20);
    // The amplifier's init sequence first, then its preset's PS0 phase (the MCU
    // parameter block with 0xd540, the nine analog registers), then those
    // SmartMic entries, each in order, value for value, and no other
    // vendor-register write.
    const Rt1320::AmpReport &amp = t.codec.amp();
    const Rt1320::InitSequence ampSequence = Rt1320::initSequence(t.ampTable, true);
    const size_t ampWrites = ampSequence.count();
    CHECK(amp.status == Rt1320::AmpStatus::Ok && amp.written == ampWrites && t.codec.amplifierReady());
    std::vector<Write> vendor;
    for (const Write &w : t.m.part.writes)
        if (w.addr >= 0xc000 && !(w.addr & (1u << 30))) vendor.push_back(w);
    const size_t ps0Writes = Rt1320::kVcPs0ParametersCount + Rt1320::kVcAnalogTailCount;
    // After the SmartMic entries come the bus reset and the second attach's
    // rewrite of Linux's cached registers (Rt1320::Driver::resyncAfterResume),
    // ascending; AmpTests holds its content.
    const size_t beforeRewrite = ampWrites + ps0Writes + micWrites.size();
    CHECK(amp.resyncEntries && amp.resyncWritten == amp.resyncEntries && vendor.size() == beforeRewrite + amp.resyncWritten);
    for (size_t i = beforeRewrite + 1; i < vendor.size(); ++i) CHECK(vendor[i].addr > vendor[i - 1].addr);
    for (size_t i = 0; i < beforeRewrite && vendor.size() == beforeRewrite + amp.resyncWritten; ++i) {
        if (i < ampWrites) {
            CHECK(vendor[i].addr == ampSequence.address(i) && vendor[i].value == ampSequence.value(i));
        } else if (i < ampWrites + ps0Writes) {
            const size_t k = i - ampWrites;
            const Rt1320::RegValue e = k < Rt1320::kVcPs0ParametersCount
                                           ? Rt1320::kVcPs0Parameters[k]
                                           : Rt1320::kVcAnalogTail[k - Rt1320::kVcPs0ParametersCount];
            CHECK(vendor[i].addr == e.address && vendor[i].value == e.value);
        } else {
            const uint32_t *e = micWrites[i - ampWrites - ps0Writes];
            CHECK(vendor[i].addr == e[0] && vendor[i].value == e[1]);
        }
    }
    // AF04's controls: the preset's PDE23 PS0 and PS3 requests, the FUNC_STATUS
    // write-back of A5 and nothing else; PDE23 ends at PS3, FU21 is never written.
    CHECK(t.af04Writes().size() == 3 && t.af04Writes()[0].addr == Rt1320::kPde23Request &&
          t.af04Writes()[0].value == Rt1320::kPs0 && t.af04Writes()[1].addr == Rt1320::kPde23Request &&
          t.af04Writes()[1].value == Rt1320::kPs3 && t.af04Writes()[2].addr == Rt1320::kFunctionStatus);
    CHECK(amp.pde23After == 3 && amp.fu21Mute[0] == 1 && amp.fu21Mute[1] == 1);
    // The MCU still reports ready after the SmartMic table, and the
    // readout finds the nine analog registers as the preset's PS0 phase wrote
    // them, 0xc5d1 among them. The two differences are from Linux's readings while
    // playing: 0x1000cc46 holds the 0x00 written and SAPU 29's status reads 0.
    CHECK(amp.kr0AfterMicRead && amp.kr0AfterMic == Rt1320::kKr0Ready);
    CHECK(amp.analogAfterInit.attempted && amp.analogAfterInit.failures == 0 && amp.analogAfterInit.differences == 2 &&
          amp.analogAfterInit.value[1] == 0x89 && amp.analogAfterInit.value[0] == 0xfc);
    const size_t afterInit = t.m.part.writes.size();
    t.m.events.clear();
    CHECK(t.cap.start() == CaptureStatus::Running);
    t.cap.runFor(2000 * 1000);
    CHECK(t.cap.streaming());
    t.cap.stop();
    const CaptureReport &r = t.cap.report();
    CHECK(r.status == CaptureStatus::Stopped && r.stopReason == StopReason::Request && r.stopResult == Xfer::Ok);
    // The capture itself writes nothing of the amplifier: no AF04 control, no vendor register.
    CHECK(!t.ampTouched(afterInit) && t.m.part.reg(Rt1320::kPde23Actual) == 3 && t.m.part.reg(Rt1320::kFu21Mute1) == 1 &&
          t.m.part.reg(Rt1320::kFu21Mute2) == 1);
    // hw_params: codec, CPU DAI, FE.
    const size_t cs113 = t.find('P', Rt1320::kCs113Rate, 0x09), cs14 = t.find('P', Rt1320::kCs14Rate, 0x09);
    const size_t portctrl = t.find('M', kCdns + Sdw::CDNS_PORTCTRL + 3 * Sdw::CDNS_PORT_OFFSET);
    const size_t pdi = t.find('M', kCdns + Sdw::cdnsPdiConfig(3), Sdw::PDI_CONFIG_SOFT_RESET | 0xf00 | 3);
    const size_t clear = t.find('M', kPcmsycm, 0x8000), map = t.find('M', kPcmsycm, 0x8130);
    const size_t tag = t.find('M', kSd, 1u << 20, 0, 0xf00000u), fmt = t.find('M', kSd + 0x12, 0x0033);
    const size_t bdl = t.find('M', kSd + 0x18, uint32_t(kDma));
    CHECK(cs113 < cs14 && cs14 < portctrl && portctrl < pdi && pdi < clear && clear < map && map < tag && tag < fmt &&
          fmt < bdl);
    // prepare: slave ports DP8 then DP10 into bank 1, the manager port, the clock,
    // rt1320_bus_config, then the bank switch to frame shape 50 x 4 (0x09).
    const size_t scale = t.find('P', Sdw::SCP_BUSCLOCK_SCALE_B1, 3, bdl);
    const size_t dp8 = t.find('P', Sdw::dpn(8, Sdw::DPN_PORTCTRL), -1, bdl);
    const size_t dp8h = t.find('P', Sdw::dpn(8, Sdw::DPN_HCTRL, 1), 0x23);
    const size_t dp10o = t.find('P', Sdw::dpn(10, Sdw::DPN_OFFSETCTRL1, 1), 49);
    const size_t mcfg = t.find('M', kCdns + Sdw::cdnsDpn(3, Sdw::CDNS_DPN_CONFIG, 1), 23u << 8, 0, 0x1f00);
    const size_t clk1 = t.find('M', kCdns + Sdw::MCP_CLK_CTRL1, 3, bdl, 0xff);
    const size_t busconf = t.find('P', 0xc600, 0x04);
    const size_t frame1 = t.find('P', Sdw::SCP_FRAMECTRL_B1, 0x09);
    CHECK(bdl < scale && scale < dp8 && dp8 < dp8h && dp8h < dp10o && dp10o < mcfg && mcfg < clk1 && clk1 < busconf &&
          busconf < frame1);
    // DAPM up, then trigger: HDA run first, then the ports enabled in bank 0 and the switch.
    const size_t ps0 = t.find('P', Rt1320::kPde11Request, 0), unmute = t.find('P', Rt1320::kFu14Mute1 + 1, 0);
    const size_t run = t.find('M', kSd, 0x1e, 0, 0x1e);
    const size_t en8 = t.find('P', Sdw::dpn(8, Sdw::DPN_CHANNELEN, 0), 3), en10 = t.find('P', Sdw::dpn(10, Sdw::DPN_CHANNELEN, 0), 3);
    const size_t men = t.find('M', kCdns + Sdw::cdnsDpn(3, Sdw::CDNS_DPN_CH_EN, 0), 0xf);
    const size_t frame0 = t.find('P', Sdw::SCP_FRAMECTRL_B0, 0x09);
    CHECK(frame1 < ps0 && ps0 < unmute && unmute < run && run < en8 && en8 < en10 && en10 < men && men < frame0);
    // stop: DMA off, ports disabled, switch, the HDA reset, deprepare's switch,
    // PCMSyCM cleared, FU muted, PDE11 PS3.
    const size_t runOff = t.find('M', kSd, 0, frame0, 0x1e);
    const size_t dis8 = t.find('P', Sdw::dpn(8, Sdw::DPN_CHANNELEN, 1), 0, runOff);
    const size_t frameStop = t.find('P', Sdw::SCP_FRAMECTRL_B1, 0x09, runOff);
    const size_t crst = t.find('M', kSd, 1, frameStop, 0x1);
    const size_t frameDeprep = t.find('P', Sdw::SCP_FRAMECTRL_B0, 0x09, crst);
    const size_t unmap = t.find('M', kPcmsycm, 0x8000, frameDeprep);
    const size_t mute = t.find('P', Rt1320::kFu113Mute1, 1, unmap), ps3 = t.find('P', Rt1320::kPde11Request, 3, mute);
    CHECK(frame0 < runOff && runOff < dis8 && dis8 < frameStop && frameStop < crst && crst < frameDeprep &&
          frameDeprep < unmap && unmap < mute && mute < ps3 && ps3 != SIZE_MAX);
    CHECK(t.m.bankSwitches == 4 && t.link.counters().bankSwitches == 4 && t.link.busParams().currBank == 0);
    // The bandwidth allocation as Linux computes it for 4 x 24 bit at 48 kHz.
    const SdwStreamReport &s = t.cap.sdw().report();
    CHECK(s.currDrFreq == 9600000 && s.row == 50 && s.col == 4 && s.frameCtrl == 0x09 && s.divider == 3 && s.scale == 3);
    CHECK(s.hwidth == 2 && t.cap.sdw().masterPort().offset1 == 1 && t.cap.sdw().slavePort(1).offset1 == 49);
    CHECK(t.cap.sdw().masterPort().hstart == 2 && t.cap.sdw().masterPort().hstop == 3 &&
          t.cap.sdw().masterPort().sampleInterval == 200);
    CHECK(t.link.busParams().bandwidth == 0);
    // The stream ran and carried the model's square waves.
    CHECK(t.m.samplesWithSignal > 0 && r.rmsWindows >= 1);
    for (unsigned c = 0; c < 4; ++c) CHECK(r.rms[c] == uint32_t(t.m.amplitude[c]) && r.peak[c] == uint32_t(t.m.amplitude[c]));
    CHECK(r.frameRateMilliHz > 47950000 && r.frameRateMilliHz < 48050000);
    CHECK(r.wraps >= 22 && r.wraps <= 24 && t.wraps.n == r.wraps && r.periods >= 4 * r.wraps);
    CHECK(r.streamInterrupts >= r.periods && r.stalls == 0 && r.parity == 0 && r.clash == 0);
    CHECK(r.pde11Actual == 0 && r.pde11AfterStop == 3 && r.pcmsycm == 0x8130 && r.pcmsycmAfterStop == 0x8000);
    CHECK((r.bitsSeen & 0xff) == 0);   // the model's samples sit in the high 24 bits
    CHECK(!t.m.dmaRunning && t.m.part.reg(Sdw::dpn(8, Sdw::DPN_CHANNELEN, 0)) == 0 &&
          t.m.part.reg(Sdw::dpn(8, Sdw::DPN_CHANNELEN, 1)) == 0);
}

TEST(a4_restarts_after_a_stop) {
    A4 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    t.cap.runFor(200 * 1000);
    t.cap.stop();
    CHECK(t.cap.start() == CaptureStatus::Running);
    t.cap.runFor(1100 * 1000);
    t.cap.stop();
    const CaptureReport &r = t.cap.report();
    CHECK(r.starts == 2 && r.status == CaptureStatus::Stopped && r.rmsWindows >= 1 && r.rms[3] == 400000);
    CHECK(t.m.bankSwitches == 8 && t.link.busParams().bandwidth == 0);
}

TEST(a4_class0_has_no_clock_scaling) {
    A4 t(0);
    t.m.part.regs[Sdw::SCP_BUS_CLOCK_BASE] = 0x01;   // the base rt1320_bus_config reads
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    t.cap.stop();
    const SdwStreamReport &s = t.cap.sdw().report();
    CHECK(!s.scaleWritten && t.peripheralWrites(Sdw::SCP_BUSCLOCK_SCALE_B1) == 0);
    CHECK(s.currDrFreq == 9600000 && s.col == 4 && s.divider == 3);
}

TEST(budget_start_stop) {
    A4 t;
    t.bringUp();
    const unsigned c0 = t.link.counters().commands, m0 = t.m.operations, w0 = t.x.waits;
    CHECK(t.cap.start() == CaptureStatus::Running);
    const unsigned startCommands = t.link.counters().commands - c0;
    const unsigned startMmio = t.m.operations - m0, startWaits = t.x.waits - w0;
    const CaptureReport &r = t.cap.report();
    // Start: CS113, CS14 (3 each, paged SDCA); prepare: scale 1, two ports x 9
    // writes + 1 read, bus_config read + 4 paged writes (3 each), bank switch 1;
    // PDE11 write 3 + 3 per poll; 4 FU writes x 3; enable: scale 1, ports again 20,
    // bus_config 1 + 12, channel enables 2, bank switch 1.
    const unsigned expected = 6 + (1 + 20 + 1 + 12 + 1) + 3 + 3 * (r.pde11Polls + 1) + 12 + (1 + 20 + 1 + 12 + 2 + 1);
    CHECK(startCommands == expected);
    if (startCommands != expected) std::printf("  start commands %u expected %u\n", startCommands, expected);
    // MMIO: a transfer wait costs at most 14 (FIFO words, the interrupt path, the
    // response; A5 measures 13.5), plus the HDA stream, PDI, PCMSyCM, Cadence port
    // and clock registers and the bank switches' sync arm/go: at most 120. Measured
    // 1267 for 86 waits.
    CHECK(startMmio <= 14 * startWaits + 120);
    if (startMmio > 14 * startWaits + 120) std::printf("  start MMIO %u for %u waits\n", startMmio, startWaits);
    // A period interrupt: primary (2), INTSTS, STS read and write, DPIB, then
    // INTSTS again (the loop ends), LCTL, INTCTL re-enable: at most 12.
    const unsigned before = t.m.operations, irqs = t.x.interrupts;
    t.cap.runFor(1000 * 1000);
    const unsigned perIrq = (t.m.operations - before) / (t.x.interrupts - irqs);
    CHECK(perIrq <= 12);
    if (perIrq > 12) std::printf("  MMIO per interrupt %u\n", perIrq);
    t.cap.stop();
}

TEST(fault_pde11_never_reaches_ps0) {
    A4 t;
    t.m.pde11DelayUs = UINT64_MAX;
    t.bringUp();
    const uint64_t t0 = t.m.clock;
    CHECK(t.cap.start() == CaptureStatus::PowerUp);
    const CaptureReport &r = t.cap.report();
    CHECK(r.pde11Polls == Rt1320::kPdeRetry && r.pde11Actual == 3 && t.m.clock - t0 >= 2000 * 1000);
    CHECK(std::string(r.failedStep) == "PDE11 actual" && r.stopReason == StopReason::StartFailed);
    CHECK(t.find('M', kSd, 2, 0, 2) == SIZE_MAX && t.peripheralWrites(Rt1320::kFu113Mute1, 0) == 0);   // never run or unmuted
    CHECK(t.m.bankSwitches == 2 && t.link.busParams().bandwidth == 0);   // prepare and deprepare
    CHECK(t.m.part.reg(Rt1320::kPde11Request) == 3 && t.peripheralWrites(Rt1320::kPde11Request, 3) == 1);
    CHECK(t.m.regs16[kPcmsycm] == 0x8000 && !t.m.dmaRunning);
}

// PDE11's state counts as reached only when it was read in that transition: the
// report keeps the last start's PS0 and the last stop's PS3, and a start whose
// reads of the actual state are all NAKed took the old value for this one.
TEST(pde11_is_reached_only_by_a_read_of_this_transition) {
    A4 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running && t.cap.report().pde11Actual == Rt1320::kPs0);
    t.cap.stop();
    CHECK(t.cap.report().pde11AfterStop == Rt1320::kPs3);
    t.m.nakAddress = Rt1320::kPde11Actual;
    t.m.events.clear();
    CHECK(t.cap.start() == CaptureStatus::PowerUp);
    const CaptureReport &r = t.cap.report();
    CHECK(r.pde11Polls == Rt1320::kPdeRetry && r.pde11Actual == 0xff);
    CHECK(r.pde11StopPolls == Rt1320::kPdeRetry && r.pde11AfterStop == 0xff && r.stopsPs3 == 1);
    CHECK(t.peripheralWrites(Rt1320::kFu113Mute1, 0) == 0 && t.find('M', kSd, 2, 0, 2) == SIZE_MAX);   // not unmuted, no DMA run
    CHECK(t.peripheralWrites(Rt1320::kPde11Request, 3) == 1 && t.m.part.reg(Rt1320::kPde11Request) == 3);
    CHECK(t.link.streamCount() == 0 && t.link.busParams().bandwidth == 0 && !t.m.dmaRunning);
}

TEST(fault_position_stalls) {
    A4 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    const uint64_t stall = t.m.clock + 500 * 1000;
    t.m.stallAtUs = stall;
    t.cap.runFor(3000 * 1000);
    const CaptureReport &r = t.cap.report();
    CHECK(!t.cap.streaming() && r.stopReason == StopReason::Stall && r.stalls == 1 && r.stopResult == Xfer::Ok);
    CHECK(r.status == CaptureStatus::Stopped && r.pde11AfterStop == 3 && !t.m.dmaRunning);
    CHECK(t.m.clock - stall >= Cap::kStallUs && t.m.clock - stall <= Cap::kStallUs + 2 * Cap::kWatchdogUs + 100 * 1000);
    CHECK(t.m.bankSwitches == 4);
}

TEST(fault_port_prepare_write_times_out) {
    A4 t;
    t.bringUp();
    t.m.hangAddress = Sdw::dpn(10, Sdw::DPN_OFFSETCTRL1, 1);
    const uint64_t t0 = t.m.clock;
    CHECK(t.cap.start() == CaptureStatus::Prepare);
    const CaptureReport &r = t.cap.report();
    CHECK(r.failedResult == Xfer::Timeout && std::string(r.failedStep) == "DPN_OffsetCtrl1" &&
          r.failedAddress == Sdw::dpn(10, Sdw::DPN_OFFSETCTRL1, 1));
    CHECK(t.m.clock - t0 >= Sdw::TX_TIMEOUT_US);
    CHECK(t.m.bankSwitches == 0 && t.peripheralWrites(Rt1320::kPde11Request) == 0);
    CHECK(t.link.busParams().currDrFreq == 19200000 && t.link.busParams().bandwidth == 0 &&
          t.link.busParams().nextBank == 1);   // restore_params
    CHECK(t.find('M', kSd, 1, 0, 1) != SIZE_MAX && t.m.part.reg(Rt1320::kPde11Request) == 3);   // hw_free ran
}

TEST(fault_bank_switch_times_out) {
    A4 t;
    t.bringUp();
    t.m.bankSwitchHang = true;
    const uint64_t t0 = t.m.clock;
    CHECK(t.cap.start() == CaptureStatus::Prepare);
    CHECK(std::string(t.cap.report().failedStep) == "bank switch" && t.cap.report().failedResult == Xfer::Timeout);
    CHECK(t.m.clock - t0 >= Sdw::BANK_SWITCH_TIMEOUT_US && t.link.counters().bankSwitchTimeouts == 1);
    CHECK(t.link.busParams().currBank == 0 && t.link.busParams().currDrFreq == 19200000);
}

// A stop on another thread (the stop thread call after a detach, a power-down)
// arrives at any message of a capture start. It ran through the start: the
// stream it released was prepared and enabled afterwards and nobody stopped it.
// Now the start ends through the stop path, and the stop returns after it.
TEST(a_stop_from_another_thread_at_any_message_of_a_capture_start_ends_the_start) {
    unsigned arrivals = 0;
    for (unsigned target = 1; target < 300; ++target) {
        A4 t;
        t.bringUp();
        const unsigned c0 = t.m.commandCount;
        bool arrived = false, downAtReturn = false;
        t.x.second([&] {
            arrived = true;
            t.cap.stop(StopReason::Shutdown);
            downAtReturn = !t.cap.streaming() && t.link.streamCount() == 0 && !t.m.dmaRunning;
        }, [&] { return t.m.commandCount - c0 >= target; });
        const CaptureStatus s = t.cap.start();
        const bool during = arrived;
        t.x.join();
        if (!during) {   // past the start's last message
            CHECK(s == CaptureStatus::Running);
            break;
        }
        ++arrivals;
        const CaptureReport &r = t.cap.report();
        const BusParams &b = t.link.busParams();
        const bool ok = s == CaptureStatus::Interrupted && r.status == CaptureStatus::Interrupted &&
                        r.stopReason == StopReason::Shutdown && downAtReturn && !t.cap.streaming() &&
                        t.link.streamCount() == 0 && b.bandwidth == 0 && b.currBank == t.m.masterBank &&
                        t.m.part.reg(Rt1320::kPde11Request) == 3 && !t.m.dmaRunning &&
                        t.m.part.reg(Sdw::dpn(Rt1320::kMicPortA, Sdw::DPN_CHANNELEN, 0)) == 0 &&
                        t.m.part.reg(Sdw::dpn(Rt1320::kMicPortA, Sdw::DPN_CHANNELEN, 1)) == 0;
        CHECK(ok);
        if (!ok) {
            std::printf("  stop at command %u: start %s, status %s, reason %s, down at the stop's return %d, streaming %d, "
                        "%u streams, bandwidth %u, PDE11 %u, DMA %d\n", target, statusName(s), statusName(r.status),
                        reasonName(r.stopReason), downAtReturn, t.cap.streaming(), t.link.streamCount(), b.bandwidth,
                        t.m.part.reg(Rt1320::kPde11Request), t.m.dmaRunning);
            break;
        }
        // And the next start works.
        const bool again = t.cap.start() == CaptureStatus::Running;
        CHECK(again);
        t.cap.stop();
        CHECK(t.link.streamCount() == 0 && t.link.busParams().bandwidth == 0);
        if (!again) break;
    }
    CHECK(arrivals > 50);
}

// A thread that waits for the bus gets it between two messages of another
// thread. Not between the two bytes of a 16-bit control: the part holds the high
// byte until the low byte commits both, so another control's high byte in
// between would be committed instead (FU21's volume with FU113's high byte).
// Here another thread writes and reads FU21's volume at every message boundary
// of a capture start and a volume change.
TEST(the_two_bytes_of_a_16_bit_control_are_one_bus_sequence) {
    A4 t;
    t.bringUp();
    t.cap.enableControls();
    CHECK(t.cap.setVolume(0x20) == ControlResult::Recorded);
    Peripheral &p = *t.link.attached();
    const uint16_t amp = 0xe200;   // -30 dB
    unsigned others = 0;
    bool inside = false;
    t.x.betweenMessages = [&] {
        if (inside) return;
        inside = true;
        uint16_t v = 0;
        const bool ok = t.link.writeMbq(p, Rt1320::kFu21Volume1, amp) == Xfer::Ok &&
                        t.link.readMbq(p, Rt1320::kFu21Volume1, v) == Xfer::Ok && v == amp;
        CHECK(ok);
        ++others;
        inside = false;
    };
    t.m.accesses.clear();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.cap.setVolume(0x30) == ControlResult::Applied);
    t.x.betweenMessages = nullptr;
    CHECK(others > 20);
    // Past the page program, the access after a high byte's write is the same
    // control's low byte, and after a volume's low byte read its high byte.
    const auto volume = [](uint32_t a) {
        a &= ~Sdw::SDCA_MBQ;
        return a == Rt1320::kFu21Volume1 || a == Rt1320::kFu113Volume1 || a == Rt1320::kFu113Volume1 + 1 ||
               a == Rt1320::kFu14Volume1 || a == Rt1320::kFu14Volume1 + 1;
    };
    std::vector<Model::Access> data;
    for (const Model::Access &a : t.m.accesses)
        if (a.addr != Sdw::SCP_ADDRPAGE1 && a.addr != Sdw::SCP_ADDRPAGE2) data.push_back(a);
    unsigned pairs = 0, split = 0;
    for (size_t i = 0; i < data.size(); ++i) {
        if (!volume(data[i].addr)) continue;
        const bool first = data[i].read ? !(data[i].addr & Sdw::SDCA_MBQ) : (data[i].addr & Sdw::SDCA_MBQ) != 0;
        if (!first) continue;
        ++pairs;
        if (i + 1 == data.size() || data[i + 1].read != data[i].read ||
            data[i + 1].addr != (data[i].addr ^ Sdw::SDCA_MBQ))
            ++split;
        ++i;
    }
    CHECK(pairs >= 16 + 2 * others && split == 0);
    if (split) std::printf("  %u of %u pairs split\n", split, pairs);
    for (unsigned c = 0; c < 4; ++c) CHECK(t.cap.report().volumeRead[c] == Rt1320::fu113Value(0x30));
    t.cap.stop();
}

// Another thread (a speaker fault stop's FU21 mute) asks for the bus while the
// capture start programs its ports. It sleeps on the message lock and is woken
// at every message's end; the bank switch is the first wait of the start with
// the bus free, so without the lock around it this message goes out on top of
// the deferred FRAMECTRL write and its response completes the bank switch.
TEST(a_message_waiting_at_the_bank_switch_is_sent_after_it) {
    for (unsigned target = 1; target < 40; ++target) {
        A4 t;
        t.bringUp();
        Peripheral &p = *t.link.attached();
        t.m.part.regs[Rt1320::kFu21Mute1] = 0;
        const unsigned c0 = t.m.commandCount;
        const LinkCounters before = t.link.counters();
        Xfer mute = Xfer::Invalid;
        unsigned switchesAtMute = 0;
        t.x.second([&] {
            mute = t.link.write(p, Rt1320::kFu21Mute1, 1);
            switchesAtMute = t.link.counters().bankSwitches - before.bankSwitches;
        }, [&] { return t.cap.sdw().state() == SdwState::Configured && t.m.commandCount - c0 >= target; });
        const CaptureStatus s = t.cap.start();
        t.x.join();
        const LinkCounters &c = t.link.counters();
        const bool ok = s == CaptureStatus::Running && mute == Xfer::Ok && t.m.part.reg(Rt1320::kFu21Mute1) == 1 &&
                        c.timeouts == before.timeouts && c.bankSwitches - before.bankSwitches == 2 &&
                        (c.bankSwitchResponse & Sdw::RESP_ACK) && t.link.busParams().currBank == t.m.masterBank;
        CHECK(ok);
        if (!ok) {
            std::printf("  arrival at command %u: start %s, mute %s after %u bank switches, timeouts %u\n", target,
                        statusName(s), xferName(mute), switchesAtMute, c.timeouts - before.timeouts);
            break;
        }
        t.cap.stop();
    }
}

TEST(fault_detach_mid_stream) {
    A4 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    const uint64_t at = t.m.clock + 500 * 1000;
    t.m.detachAtUs = at;
    t.cap.runFor(2000 * 1000);
    const CaptureReport &r = t.cap.report();
    CHECK(!t.cap.streaming() && r.stopReason == StopReason::Detach && r.status == CaptureStatus::Stopped);
    CHECK(!t.m.dmaRunning && r.stopResult != Xfer::Ok && r.forcedRelease);
    CHECK(t.m.regs[kCdns + Sdw::cdnsDpn(3, Sdw::CDNS_DPN_CH_EN, 0)] == 0 &&
          t.m.regs[kCdns + Sdw::cdnsDpn(3, Sdw::CDNS_DPN_CH_EN, 1)] == 0);
    CHECK(t.link.busParams().bandwidth == 0 && r.pcmsycmAfterStop == 0x8000);
    CHECK(r.pde11StopPolls == 0);   // nobody answered the PS3 request: no wait
    CHECK(t.codec.identity().detaches == 2);   // the bring-up's bus reset, and this one
}

TEST(fault_parity_mid_stream_stops) {
    A4 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    t.cap.runFor(100 * 1000);
    t.m.intstat |= Sdw::INT_PARITY;
    t.cap.runFor(500 * 1000);
    const CaptureReport &r = t.cap.report();
    CHECK(!t.cap.streaming() && r.stopReason == StopReason::BusError && r.parity == 1 && r.stopResult == Xfer::Ok);
    CHECK(r.pde11AfterStop == 3 && t.m.bankSwitches == 4);
}

TEST(fault_dma_never_runs) {
    A4 t;
    t.m.runLatency = -1;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::HdaStart && t.cap.report().hdaResult == StreamResult::RunTimeout);
    CHECK(t.find('P', Sdw::dpn(8, Sdw::DPN_CHANNELEN, 0), 3) == SIZE_MAX);   // the ports never enabled
    CHECK(t.cap.report().pde11AfterStop == 3 && t.m.bankSwitches == 2);
}

int main() { return Check::run(); }
