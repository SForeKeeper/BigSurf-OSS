// SPDX-License-Identifier: BSD-3-Clause
// Audio A5 host tests: production amplifier initialisation (on VC silicon
// Linux's preset with the MCU patch out of the class's ACPI table, on VA/VB the
// ACPI table; MCU-ready wait, FUNC_STATUS write-back, readback over the addresses
// Linux's regmap would compare, every mismatch listed) after the A3 bring-up,
// against the SoundWire double with a synthetic table shaped like the DSDT's
// (vendor writes, inline MCU patch, DSP mailbox, 0xd486, MCU parameters). Faults:
// KR0_INT_READY never 0x1f, a NAK mid-sequence, a detach mid-sequence, silicon
// that does not match the class, PDE23 not in PS3, a class-1 table with no patch.
#include "Check.hpp"
#include "LinuxVcPreset.hpp"
#include "SdwModel.hpp"
#include "../Rt1320.hpp"

using namespace BigSurfAudio;
using namespace SdwModel;

namespace {

constexpr uint32_t kProbeTimeoutUs = 5000 * 1000;

struct Table {
    std::vector<uint8_t> bytes;
    InitTable t;
    void add(uint32_t a, uint8_t v) {
        for (int i = 0; i < 4; ++i) bytes.push_back(uint8_t(a >> (8 * i)));
        bytes.push_back(v);
    }
    const InitTable &done() {
        t.data = bytes.data();
        t.count = bytes.size() / 5;
        return t;
    }
};

// The DSDT table's shape at a small size (patch inline before the
// mailbox, 0xd486 after it, MCU parameters 0x1000db00.. and 0xd540 last). The
// vendor values are the class-1 ACPI table's where it differs from Linux's
// preset (0xcd00, which Linux does not write, 0xd478 0x64, mailbox 0x03, 0xd540
// 0x01): a class-1 init must put none of them on the bus.
Table fixture(unsigned patchWrites) {
    Table t;
    t.add(0xcd00, 0xf5);
    t.add(0xc003, 0xe0);
    t.add(0xc604, 0x40);   // three addresses Linux lists as readable and not as volatile
    t.add(0xd500, 0x00);
    t.add(0xd500, 0x17);   // written twice: the readback compares the last value
    t.add(0xd478, 0x64);
    t.add(0xd487, 0x0b);
    t.add(0xd487, 0x3b);
    t.add(0xd486, 0xc3);
    t.add(0xf080, 0x00);   // not in Linux's readable list
    for (unsigned i = 0; i < patchWrites; ++i) t.add(0x10007000 + i, uint8_t(0x40 + i));
    for (uint32_t a : {0x3fc2bf83u, 0x3fc2bf82u, 0x3fc2bf81u, 0x3fc2bf80u, 0x3fc2bfc7u, 0x3fc2bfc6u, 0x3fc2bfc5u,
                       0x3fc2bfc4u, 0x3fc2bfc3u, 0x3fc2bfc2u, 0x3fc2bfc1u})
        t.add(a, 0x00);
    t.add(0x3fc2bfc0, 0x03);
    t.add(0xd486, 0x43);
    for (uint32_t i = 0; i < 8; ++i) t.add(0x1000db00 + i, uint8_t(0x10 + i));
    t.add(0xd540, 0x01);
    return t;
}

// The SoundWire sublink's SDI ID bit in WAKEEN and STATESTS (LSDIID).
constexpr uint16_t kLsdiid = 1u << 4;

struct Amp : Rig {
    Rt1320::Driver driver{link, m};
    Table t0 = fixture(24), t1 = fixture(16);
    bool initialized = false;
    // SIMPLECLOCKSTOP false: a part whose _DSD lacks the simplified
    // ClockStopPrepare property (the Surface's has it).
    explicit Amp(uint8_t classId = 1, bool simpleClockStop = true) {
        clockStop.simple = simpleClockStop;
        hda.links[kSdwIndex].lsdiid[0] = kLsdiid;
        acpi();
        link.setDriver(&driver);
        m.part.classId = classId;
        m.part.chipVersion = classId ? Rt1320::kVersionVC : Rt1320::kVersionVB;
        m.part.reset();
    }
    void run() {
        driver.setInitTables(&t0.done(), &t1.done());
        link.enableControllerInterrupts();
        if (link.startup() == LinkStatus::Ok) initialized = link.waitForInitialization(kProbeTimeoutUs);
        // The kext's start action: Linux's suspend and resume after a VC init.
        if (initialized) initialized = driver.resumeAfterInit(kProbeTimeoutUs);
    }
    // The init's writes: vendor, patch and DSP addresses, no SCP or SDCA register.
    // On VC they are the sequence written at PS3 and then the preset's PS0 phase.
    std::vector<Write> initWrites() const {
        std::vector<Write> v;
        for (const Write &w : m.part.writes)
            if (w.addr >= 0xc000 && !(w.addr & (1u << 30))) v.push_back(w);
        return v;
    }
    size_t tableWrites() const { return initWrites().size(); }
    // Every SDCA control write (bit 30). FUNC_STATUS may appear, and on VC the
    // preset's two PDE23 requests before it.
    std::vector<Write> sdcaWrites() const {
        std::vector<Write> v;
        for (const Write &w : m.part.writes) if (w.addr & (1u << 30)) v.push_back(w);
        return v;
    }
    // Bus and register writes in order, for the clock-stop tests. BROADCASTS:
    // writes to the broadcast address at ADDR; DIRECT: to the part's own number.
    std::vector<size_t> partWrites(uint32_t addr, bool broadcast) const {
        std::vector<size_t> at;
        for (size_t i = 0; i < m.events.size(); ++i) {
            const Event &e = m.events[i];
            if (e.kind == 'P' && e.addr == addr && (e.width == Sdw::BROADCAST_DEV_NUM) == broadcast) at.push_back(i);
        }
        return at;
    }
    // The first write of register O (WIDTH bits) at or after event FROM whose
    // value has BITS set (CLEAR: has them clear); SIZE_MAX when there is none.
    size_t mmioWrite(uint32_t o, unsigned width, uint32_t bits, bool clear = false, size_t from = 0) const {
        for (size_t i = from; i < m.events.size(); ++i) {
            const Event &e = m.events[i];
            if (e.kind != 'M' || e.width != width || e.addr != o) continue;
            if (clear ? !(e.value & bits) : (e.value & bits) == bits) return i;
        }
        return SIZE_MAX;
    }
    size_t busStatReads() const {
        size_t n = 0;
        for (const Model::Access &x : m.accesses) n += x.read && x.addr == Sdw::SCP_STAT;
        return n;
    }
    bool ps3AndMuted() {
        return m.part.regs[Rt1320::kPde23Actual] == 3 && m.part.regs[Rt1320::kPde23Request] == 3 &&
               m.part.regs[Rt1320::kFu21Mute1] == 1 && m.part.regs[Rt1320::kFu21Mute2] == 1;
    }
    // The class-1 sequence the driver derives from t1.
    Rt1320::InitSequence sequence1() { return Rt1320::initSequence(t1.done(), true); }
    // The preset as it went onto the bus: the init's writes and the PDE23 requests, in order.
    std::vector<Write> presetWrites() const {
        std::vector<Write> v;
        for (const Write &w : m.part.writes)
            if ((w.addr >= 0xc000 && !(w.addr & (1u << 30))) || w.addr == Rt1320::kPde23Request) v.push_back(w);
        return v;
    }
};

// What rt1320_vc_preset writes, from the tests' own copy of Linux's list: every
// entry, the PDE23 PS0 and PS3 requests included, with the patch (the table's
// writes to the patch window, in table order) ahead of 0x3fc2bf83.
std::vector<LinuxVcPreset::Entry> linuxPreset(const InitTable &acpi) {
    std::vector<LinuxVcPreset::Entry> v;
    for (size_t i = 0; i < LinuxVcPreset::kCount; ++i) {
        if (LinuxVcPreset::kEntries[i].address == LinuxVcPreset::kPatchBefore)
            for (size_t k = 0; k < acpi.count; ++k)
                if (acpi.address(k) >= 0x10007000 && acpi.address(k) <= 0x10007fff)
                    v.push_back({acpi.address(k), acpi.value(k)});
        v.push_back(LinuxVcPreset::kEntries[i]);
    }
    return v;
}

}  // namespace

// The class-1 init (Rt1320::Driver::initAmplifier) puts the whole of Linux's VC
// preset on the bus, entry for entry: the writes at PS3 with the ACPI table's
// patch where Linux loads its patch file, the PDE23 PS0 request, the MCU
// parameter block, 0xd540 and the nine analog registers, the PDE23 PS3 request,
// and then FUNC_STATUS. Nothing else of the ACPI table and no FU21 write.
TEST(a5_class1_writes_linux_vc_preset_in_order_muted_in_ps3) {
    Amp a(1);
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(a.initialized && r.status == Rt1320::AmpStatus::Ok && r.vc && r.attempts == 1);
    const std::vector<LinuxVcPreset::Entry> linux = linuxPreset(a.t1.t);
    const std::vector<Write> bus = a.presetWrites();
    // After the preset the bus carries the rewrite of Linux's first resume and
    // nothing else (a5_class1_rewrites_linuxs_cached_registers_after_the_preset).
    CHECK(linux.size() == LinuxVcPreset::kCount + 16 && bus.size() == linux.size() + r.resyncWritten);
    const std::vector<Write> wrote(bus.begin(), bus.begin() + std::min(bus.size(), linux.size()));
    CHECK(r.written == 92 + 16 && r.entries == r.written);   // the part written at PS3
    size_t same = 0;
    for (size_t i = 0; i < wrote.size() && i < linux.size(); ++i)
        same += wrote[i].addr == linux[i].address && wrote[i].value == linux[i].value;
    CHECK(same == linux.size());
    // Where the ACPI table and Linux differ, Linux's value is the one written.
    auto last = [&wrote](uint32_t address) {
        int v = -1;
        for (const Write &w : wrote) if (w.addr == address) v = w.value;
        return v;
    };
    CHECK(last(0xe801) == 0x01 && last(0xc901) == 0x04 && last(0xc900) == 0x73 && last(0xd478) == 0xff);
    CHECK(last(0xdd0b) == 0x0d && last(0xdd0a) == 0xff && last(0xdd09) == 0x0d && last(0xdd08) == 0xff);
    CHECK(last(0x3fc2bfc0) == 0x07 && last(0x1000cc46) == 0x00);
    CHECK(last(0xcd00) == -1 && last(0xcf02) == -1 && last(0xd613) == -1 && last(0xda81) == -1 && last(0xda8d) == -1);
    // The PS0 part of the preset (rt1320-sdw.c:208-253), with Linux's 0xd540 and
    // not the ACPI table's 0x01.
    CHECK(last(0x1000db00) == 0x07 && last(0xd540) == 0x21 && last(0xc01b) == 0xfc && last(0xc5d6) == 0x01);
    CHECK(r.ps0.entries == Rt1320::kVcPs0ParametersCount + Rt1320::kVcAnalogTailCount && r.ps0.written == r.ps0.entries &&
          r.ps0.result == Xfer::Ok && r.analogAfterPs0.attempted);
    const Rt1320::InitSequence s = a.sequence1();
    CHECK(r.readbackComplete && r.readbackMismatches == 0 && r.readbackHash == r.comparedHash);
    CHECK(r.tableHash == Rt1320::tableHash(s) && r.comparedHash == Rt1320::comparedHash(s));
    // Linux's list writes 0xc003, 0xd487, 0xd486 and 0xd500 twice: every other address is read once.
    CHECK(r.readbackCount && r.readbackCount + r.readbackExcluded == r.entries - 4 && a.driver.amplifierReady());
    CHECK(r.readbackList.count == 0 && r.readbackExcludedList.count == 0);
    CHECK(r.functionStatusBefore == 0x20 && r.functionStatusAfter == 0x00);
    CHECK(r.pde23Before == 3 && r.pde23AtMcu == 3 && r.pde23After == 3 && r.fu21Mute[0] == 1 && r.fu21Mute[1] == 1);
    CHECK(r.kr0 == Rt1320::kKr0Ready && r.kr0Polls >= 2);
    // The SDCA writes are the preset's two PDE23 requests and then FUNC_STATUS =
    // FUNCTION_NEEDS_INITIALIZATION (write 1 to clear): FU21 is never written.
    const std::vector<Write> sdca = a.sdcaWrites();
    CHECK(sdca.size() == 3 && sdca[0].addr == Rt1320::kPde23Request && sdca[0].value == Rt1320::kPs0 &&
          sdca[1].addr == Rt1320::kPde23Request && sdca[1].value == Rt1320::kPs3 &&
          sdca[2].addr == Rt1320::kFunctionStatus && sdca[2].value == 0x20);
    CHECK(a.ps3AndMuted() && a.driver.ps0PhaseNeeded() && a.driver.ps0Done());
}

// After the class-1 init the kext's start action runs Linux's first runtime
// suspend and resume (Rt1320::Driver::resumeAfterInit): the link goes down and
// comes back with a bus reset, the part enumerates a second time and reports
// FUNC_STATUS 0x41 (reset, initialisation kept), and the attach then writes what
// the regcache_sync of rt1320_dev_resume (rt1320-sdw.c:3656) writes: every
// register Linux's regmap holds cached at its first resume, ascending, each once
// (0xc600-0xc603 are a stream prepare's and not among them). The expected list
// is worked out by LinuxVcPreset::resumeSync from Linux's readable and volatile
// tables. The second attach writes neither the preset nor FUNC_STATUS, and
// nothing after the reset writes MCU memory or an SDCA control: PDE23 stays at
// PS3 and FU21 muted.
TEST(a5_class1_bus_reset_and_linuxs_resume_sync_follow_the_preset) {
    Amp a(1);
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    const Rt1320::ResumeReport &u = a.driver.resume();
    CHECK(a.initialized && u.attempted && u.linkDown == LinkStatus::Ok && u.linkUp == LinkStatus::Ok && u.reattached);
    CHECK(a.driver.identity().attaches == 2 && a.driver.identity().detaches == 1 &&
          a.driver.identity().functionStatus == 0x41 && r.attempts == 1 && r.functionStatusBefore == 0x20);
    const std::vector<LinuxVcPreset::Entry> linux = linuxPreset(a.t1.t);
    const std::vector<LinuxVcPreset::Entry> sync = LinuxVcPreset::resumeSync(linux);
    CHECK(sync.size() == 85 && r.resyncEntries == sync.size() && r.resyncWritten == sync.size());
    // The bus in order: the part is given its device number twice, and everything
    // written at 0xc000 or above after the second time is the sync.
    std::vector<Write> after;
    size_t enumerations = 0, statusWrites = 0, statusWritesAfterReset = 0;
    for (const Write &w : a.m.part.writes) {
        if (w.addr == Sdw::SCP_DEVNUMBER && w.dev == 0) ++enumerations;
        if (w.addr == Rt1320::kFunctionStatus) ++(enumerations == 2 ? statusWritesAfterReset : statusWrites);
        if (enumerations == 2 && w.addr >= 0xc000) after.push_back(w);
    }
    CHECK(enumerations == 2 && statusWrites == 1 && statusWritesAfterReset == 0 && after.size() == sync.size());
    size_t same = 0, ascending = 0;
    for (size_t i = 0; i < after.size() && i < sync.size(); ++i) {
        same += after[i].addr == sync[i].address && after[i].value == sync[i].value;
        ascending += i == 0 || after[i].addr > after[i - 1].addr;
    }
    CHECK(same == sync.size() && ascending == sync.size());
    auto count = [&after](uint32_t first, uint32_t last) {
        size_t n = 0;
        for (const Write &w : after) n += w.addr >= first && w.addr <= last;
        return n;
    };
    // Not the registers Linux holds volatile, and no MCU memory: the patch,
    // 0x1000cc46 (which the running MCU has set to its own value) and the
    // parameter block stay as the preset and the MCU left them.
    CHECK(!count(0xc003, 0xc003) && !count(0xc900, 0xc900) && !count(0xd486, 0xd487) && !count(0xd540, 0xd540) &&
          !count(0x10000000, 0xffffffff));
    CHECK(count(0xc480, 0xc487) == 8 && count(0xc600, 0xc603) == 0);
    CHECK(!after.empty() && after.front().addr == 0xc019 && after.back().addr == 0xf084);
    CHECK(r.status == Rt1320::AmpStatus::Ok && a.driver.amplifierReady() && a.ps3AndMuted() && a.sdcaWrites().size() == 3);
    CHECK(r.sapuAfterResync.valid && r.sapuAfterResync.status == a.m.part.regs[Rt1320::kSapuProtectionStatus]);
}

// The bus reset costs the part its initialisation: it reports
// FUNCTION_NEEDS_INITIALIZATION again on the second attach (FUNC_STATUS 0x61).
// rt1320_io_init then writes the preset a second time and FUNC_STATUS after it
// (rt1320-sdw.c:2473-2490), and the sync follows as on any resume.
TEST(a5_bus_reset_that_costs_the_initialisation_gets_the_preset_again_before_the_sync) {
    Amp a(1);
    a.m.busResetFunctionStatus = 0x61;
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    size_t statusWrites = 0;
    for (const Write &w : a.m.part.writes) statusWrites += w.addr == Rt1320::kFunctionStatus;
    CHECK(a.initialized && r.attempts == 2 && r.rewritten && r.functionStatusBefore == 0x61 && statusWrites == 2);
    CHECK(r.resyncEntries == 85 && r.resyncWritten == 85 && r.sapuAfterResync.valid);
    CHECK(a.tableWrites() == 2 * (r.entries + r.ps0.entries) + r.resyncWritten);
    CHECK(r.status == Rt1320::AmpStatus::Ok && a.driver.amplifierReady() && a.ps3AndMuted());
}

// Driver::resumeAfterInit through SoundWireLink::stopBus(true) and
// resumeBusRuntime, with the Surface's properties (a simplified part): Linux's
// runtime suspend sends the part one message, the ClockStopNow broadcast, with the
// slave interrupts masked and BLOCK_WAKEUP set before it; WAKEEN is armed behind
// the power-down and disarmed before the power-up; the start writes CLK_STOP_CLR
// to MCP_CONTROL (the whole register, as cdns_clear_bit does) before the bus reset.
TEST(a5_clock_stop_of_a_simplified_part_is_the_clockstopnow_broadcast_alone) {
    Amp a(1);
    a.run();
    const Rt1320::ResumeReport &u = a.driver.resume();
    CHECK(a.initialized && u.reattached && u.clockStop.status == LinkStatus::Ok && u.clockStop.peripheralPresent);
    CHECK(u.clockStop.prepared == 0 && u.clockStop.preparePolls == 0 && u.clockStop.now == Xfer::Ok &&
          !u.clockStop.contextKept);
    const std::vector<size_t> now = a.partWrites(Sdw::SCP_CTRL, true);
    CHECK(now.size() == 1 && a.m.events[now[0]].value == Sdw::SCP_CTRL_CLK_STP_NOW);
    CHECK(a.partWrites(Sdw::SCP_SYSTEMCTRL, false).empty() && a.busStatReads() == 0);
    if (now.size() != 1) return;
    const uint32_t intmask = kCdns + Sdw::MCP_INTMASK, ipControl = kCdns + Sdw::IP_OFFSET + Sdw::IP_MCP_CONTROL;
    const uint32_t lctl = kMlBase + Sdw::ML_LCTL, spa = 1u << Sdw::LCTL_SPA_SHIFT;
    // Before the broadcast: the last INTMASK write has the slave interrupts off,
    // the last IP_MCP_CONTROL write has BLOCK_WAKEUP.
    size_t maskOff = SIZE_MAX, block = SIZE_MAX;
    for (size_t i = 0; i < now[0]; ++i) {
        const Event &e = a.m.events[i];
        if (e.kind != 'M') continue;
        if (e.addr == intmask) maskOff = (e.value & Sdw::INT_SLAVE_MASK) ? SIZE_MAX : i;
        if (e.addr == ipControl) block = (e.value & Sdw::IP_CONTROL_BLOCK_WAKEUP) ? i : SIZE_MAX;
    }
    CHECK(maskOff != SIZE_MAX && block != SIZE_MAX);
    // After it: power-down, WAKEEN armed, WAKEEN disarmed, power-up, CLK_STOP_CLR,
    // the bus reset, in that order.
    const size_t down = a.mmioWrite(lctl, 32, spa, true, now[0]);
    const size_t armed = a.mmioWrite(Sdw::HDA_WAKEEN, 16, kLsdiid, false, now[0]);
    const size_t disarmed = a.mmioWrite(Sdw::HDA_WAKEEN, 16, kLsdiid, true, armed == SIZE_MAX ? now[0] : armed);
    const size_t up = a.mmioWrite(lctl, 32, spa, false, down == SIZE_MAX ? now[0] : down);
    const size_t clr = a.mmioWrite(kCdns + Sdw::MCP_CONTROL, 32, Sdw::CONTROL_CLK_STOP_CLR, false, now[0]);
    const size_t reset = a.mmioWrite(kCdns + Sdw::MCP_CONTROL, 32, Sdw::CONTROL_HW_RST, false, now[0]);
    CHECK(down != SIZE_MAX && armed != SIZE_MAX && disarmed != SIZE_MAX && up != SIZE_MAX && clr != SIZE_MAX &&
          reset != SIZE_MAX);
    CHECK(down < armed && armed < disarmed && disarmed < up && up < clr && clr < reset);
    if (clr != SIZE_MAX) CHECK(a.m.events[clr].value == Sdw::CONTROL_CLK_STOP_CLR);
    CHECK(a.m.busResets == 2 && !a.m.clockStopped && a.driver.amp().resyncWritten == 85 && a.driver.amplifierReady() &&
          a.ps3AndMuted() && a.sdcaWrites().size() == 3);
}

// A part without the simplified ClockStopPrepare state machine gets
// sdw_bus_prep_clk_stop's sequence: ClockStopPrepare (mode 0, no WakeUpEnable) in
// SCP_SystemCtrl, then SCP_Stat read from the broadcast address until
// ClockStop_NotFinished clears, and only then ClockStopNow. The part here answers
// NotFinished three times and then finishes.
TEST(a5_clock_stop_prepares_a_part_that_is_not_simplified_and_waits_for_it) {
    Amp a(1, false);
    a.m.part.clockStopPrepareReads = 3;
    a.run();
    const Rt1320::ResumeReport &u = a.driver.resume();
    CHECK(a.initialized && u.reattached && u.clockStop.status == LinkStatus::Ok);
    CHECK(u.clockStop.prepared == 1 && u.clockStop.preparePolls == 4 && u.clockStop.prepare == Xfer::Ok &&
          a.busStatReads() == 4);
    const std::vector<size_t> prep = a.partWrites(Sdw::SCP_SYSTEMCTRL, false), now = a.partWrites(Sdw::SCP_CTRL, true);
    CHECK(prep.size() == 1 && now.size() == 1);
    if (prep.size() == 1 && now.size() == 1)
        CHECK(a.m.events[prep[0]].value == Sdw::SCP_SYSTEMCTRL_CLK_STP_PREP && prep[0] < now[0]);
    CHECK(a.m.busResets == 2 && a.driver.amp().resyncWritten == 85 && a.driver.amplifierReady() && a.ps3AndMuted() &&
          a.sdcaWrites().size() == 3);
}

// The part never clears ClockStop_NotFinished. sdw_bus_wait_for_clk_prep_deprep
// gives up after the rt1320 driver's 64 reads, sdw_cdns_clock_stop returns the
// error before ClockStopNow, and intel_stop_bus powers the link down all the
// same, with WAKEEN left off. The resume is the one that follows a clock stop:
// bus reset, second attach, the sync.
TEST(fault_a5_clock_stop_prepare_that_never_finishes_powers_the_link_down_without_clockstopnow) {
    Amp a(1, false);
    a.m.part.clockStopPrepareReads = -1;
    a.run();
    const Rt1320::ResumeReport &u = a.driver.resume();
    CHECK(u.clockStop.status == LinkStatus::ClockStopPrepare && u.clockStop.prepare == Xfer::Timeout &&
          u.clockStop.prepared == 1 && u.clockStop.preparePolls == 64);
    CHECK(a.partWrites(Sdw::SCP_SYSTEMCTRL, false).size() == 1 && a.partWrites(Sdw::SCP_CTRL, true).empty() &&
          !a.m.clockStopped);
    CHECK(a.mmioWrite(Sdw::HDA_WAKEEN, 16, kLsdiid) == SIZE_MAX);
    CHECK(u.linkDown == LinkStatus::Ok && u.linkUp == LinkStatus::Ok && u.reattached && a.initialized);
    CHECK(a.m.busResets == 2 && a.driver.identity().attaches == 2 && a.driver.amp().resyncWritten == 85 &&
          a.driver.amplifierReady() && a.ps3AndMuted() && a.sdcaWrites().size() == 3);
}

// The controller kept its context over the link power-down (MCP_STAT still shows
// clock stop at the start), the case intel_start_bus_after_reset handles for a
// power domain another master keeps up. The bus leaves clock stop without a bus
// reset: CLK_STOP_CLR, then ClockStopPrepare cleared at the part and the wait for
// it (sdw_bus_exit_clk_stop). The part stays attached, so no second attach runs
// and the sync is not written.
TEST(a5_start_that_finds_the_controller_context_kept_leaves_clock_stop_without_a_bus_reset) {
    Amp a(1, false);
    a.m.part.clockStopPrepareReads = 2;
    a.m.ipKeepsContext = true;
    a.run();
    const Rt1320::ResumeReport &u = a.driver.resume();
    CHECK(u.clockStop.status == LinkStatus::Ok && u.clockStop.contextKept && u.linkUp == LinkStatus::Ok && u.reattached);
    CHECK(u.clockStop.deprepared == 1 && u.clockStop.deprepare == Xfer::Ok && !a.m.clockStopped);
    const std::vector<size_t> prep = a.partWrites(Sdw::SCP_SYSTEMCTRL, false);
    CHECK(prep.size() == 2);
    if (prep.size() == 2)
        CHECK(a.m.events[prep[0]].value == Sdw::SCP_SYSTEMCTRL_CLK_STP_PREP && a.m.events[prep[1]].value == 0);
    CHECK(a.busStatReads() == 6);   // 2 NotFinished and the clear, for the prepare and again for its removal
    CHECK(a.m.busResets == 1 && a.driver.identity().attaches == 1 && a.driver.identity().detaches == 0 &&
          a.driver.amp().resyncWritten == 0);
    CHECK(a.initialized && a.driver.ready() && a.ps3AndMuted());
}

// The part does not come back after the bus reset: the driver is not ready, so
// nothing can power the amplifier, and the ClockStopNow broadcast that precedes
// the power-down is the last write the part sees.
TEST(fault_a5_part_absent_after_the_bus_reset_leaves_the_amplifier_refused) {
    Amp a(1);
    a.driver.setInitTables(&a.t0.done(), &a.t1.done());
    a.link.enableControllerInterrupts();
    CHECK(a.link.startup() == LinkStatus::Ok && a.link.waitForInitialization(kProbeTimeoutUs));
    const size_t written = a.m.part.writes.size();
    a.m.part.present = false;
    CHECK(!a.driver.resumeAfterInit(kProbeTimeoutUs));
    const Rt1320::ResumeReport &u = a.driver.resume();
    CHECK(u.attempted && u.linkUp == LinkStatus::Ok && !u.reattached && !a.driver.ready());
    CHECK(a.m.part.writes.size() == written + 1 && a.m.part.writes.back().addr == Sdw::SCP_CTRL &&
          a.m.part.writes.back().dev == Sdw::BROADCAST_DEV_NUM && a.driver.amp().resyncEntries == 0 && a.ps3AndMuted());
}

// The amplifier NAKs a write of the sync (0xc480, which only the sync
// addresses): it stops there, the amplifier is not reported ready, and PDE23 and
// the FU21 mutes are as the preset left them.
TEST(fault_a5_nak_in_the_resume_sync_refuses) {
    Amp a(1);
    a.m.nakAddress = 0xc480;
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::WriteFailed && r.failedAddress == 0xc480 && r.failedResult == Xfer::Nak);
    CHECK(r.resyncWritten == 16 && r.resyncEntries == 85 && !r.sapuAfterResync.attempted);
    CHECK(!a.driver.amplifierReady() && a.ps3AndMuted() && a.sdcaWrites().size() == 3);
}

// An FU21 mute that does not read 1 when the preset reaches its PS0 phase (the
// amplifier answers 0 for either channel's mute): PDE23 is not requested out of
// PS3, none of the PS0 phase's registers is written and the amplifier is not
// reported ready.
TEST(fault_a5_cleared_mute_keeps_the_preset_out_of_ps0) {
    for (const uint32_t mute : {Rt1320::kFu21Mute1, Rt1320::kFu21Mute2}) {
        Amp a(1);
        a.m.readsAs[mute] = 0x00;
        a.run();
        const Rt1320::AmpReport &r = a.driver.amp();
        CHECK(r.status == Rt1320::AmpStatus::NotMuted && r.failedAddress == mute && !a.driver.amplifierReady());
        CHECK(a.sdcaWrites().empty() && a.tableWrites() == r.entries && !a.driver.ps0Done());
        CHECK(a.m.part.regs[Rt1320::kPde23Actual] == 3 && a.m.part.regs[Rt1320::kPde23Request] == 3);
    }
}

// A write of the PS0 phase that the amplifier NAKs, at the last MCU parameter
// entry (0xd540) or at the fourth analog register (0xc5f7): the phase stops
// there and writes nothing after it, PDE23 is requested back to PS3 and reaches
// it, FU21 is not written, FUNC_STATUS is not written back and the amplifier is
// not reported ready.
TEST(fault_a5_nak_in_the_ps0_phase_returns_to_ps3_and_refuses) {
    for (const uint32_t nak : {uint32_t(0xd540), uint32_t(0xc5f7)}) {
        Amp a(1);
        a.m.nakAddress = nak;
        a.run();
        const Rt1320::AmpReport &r = a.driver.amp();
        CHECK(r.status == Rt1320::AmpStatus::WriteFailed && r.failedAddress == nak && r.failedResult == Xfer::Nak);
        CHECK(r.ps0.written == (nak == 0xd540 ? Rt1320::kVcPs0ParametersCount - 1 : Rt1320::kVcPs0ParametersCount + 3) &&
              !a.driver.amplifierReady() && !a.driver.ps0Done() && !r.analogAfterPs0.attempted);
        bool later = false;   // 0xc5d6 is the phase's last entry
        for (const Write &w : a.initWrites()) later |= w.addr == 0xc5d6;
        CHECK(!later);
        const std::vector<Write> sdca = a.sdcaWrites();
        CHECK(sdca.size() == 2 && sdca[0].value == Rt1320::kPs0 && sdca[1].addr == Rt1320::kPde23Request &&
              sdca[1].value == Rt1320::kPs3 && a.ps3AndMuted() && r.pde23After == 3);
    }
}

// PDE23 that never reports PS0 (its actual state keeps reading PS3): the block
// is not written, PS3 is requested again and the amplifier is not reported ready.
TEST(fault_a5_pde23_never_reaches_ps0) {
    Amp a(1);
    a.m.stuckAddress = Rt1320::kPde23Actual;
    a.m.stuckValue = Rt1320::kPs3;
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::Ps0Failed && r.failedAddress == Rt1320::kPde23Actual && !a.driver.amplifierReady());
    CHECK(a.tableWrites() == r.entries && r.ps0.written == 0 && !a.driver.ps0Done());
    const std::vector<Write> sdca = a.sdcaWrites();
    CHECK(sdca.size() == 2 && sdca[0].value == Rt1320::kPs0 && sdca[1].value == Rt1320::kPs3);
}

// rt1320_vc_preset waits for KR0_INT_READY before its PDE23 PS0 request
// (rt1320-sdw.c:2353-2365): after the 0xd486 write that follows the mailbox, the
// last write of the init.
TEST(a5_mcu_wait_follows_the_last_write_before_the_ps0_request) {
    Amp a(1);
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    const Rt1320::InitSequence s = a.sequence1();
    CHECK(r.mcuWaitIndex == s.count() && s.address(r.mcuWaitIndex - 1) == 0xd486 && s.value(r.mcuWaitIndex - 1) == 0x43 &&
          s.address(r.mcuWaitIndex - 2) == 0x1000cc46 && s.address(r.mcuWaitIndex - 3) == 0x3fc2bfc0);
    CHECK(!a.m.part.kr0Reads.empty());
    size_t scpBefore = 0;   // SCP writes (DEVNUMBER, clock, masks, pages) before the first KR0 read
    for (size_t i = 0; i < a.m.part.kr0Reads[0]; ++i) scpBefore += a.m.part.writes[i].addr < 0xc000;
    CHECK(a.m.part.kr0Reads[0] - scpBefore == r.mcuWaitIndex);   // every entry of the init before the wait
}

TEST(a5_class0_vab_table_without_mcu_wait) {
    Amp a(0);
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::Ok && !r.vc && r.classId == 0);
    CHECK(r.written == a.t0.t.count && r.kr0Polls == 0);   // rt1320_vab_preset has no wait
    // The class-0 ACPI table as it stands, entry for entry.
    const std::vector<Write> wrote = a.initWrites();
    CHECK(wrote.size() == a.t0.t.count);
    for (size_t i = 0; i < wrote.size() && i < a.t0.t.count; ++i)
        CHECK(wrote[i].addr == a.t0.t.address(i) && wrote[i].value == a.t0.t.value(i));
    CHECK(r.readbackHash == Rt1320::comparedHash(Rt1320::initSequence(a.t0.t, false)) && r.readbackCount == 3 &&
          a.driver.amplifierReady());
    CHECK(a.ps3AndMuted() && a.sdcaWrites().size() == 1 && !a.driver.ps0PhaseNeeded());
}

// Audio A5a: SAPU 29's Protection_Mode and Protection_Status, read once the table
// is in, PDE23 at PS3. Reads only.
TEST(a5a_sapu29_is_read_after_the_table_write) {
    Amp a(1);
    a.m.part.regs[Rt1320::kSapuProtectionMode] = 0x02;
    a.m.part.regs[Rt1320::kSapuProtectionStatus] = 0x40;
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::Ok && r.sapu.attempted && r.sapu.valid && r.sapu.result == Xfer::Ok);
    CHECK(r.sapu.mode == 0x02 && r.sapu.status == 0x40 && r.pde23After == 3);
    CHECK(Rt1320::kSapuProtectionMode == Sdw::sdcaCtl(4, 0x29, 0x10, 0) &&
          Rt1320::kSapuProtectionStatus == Sdw::sdcaCtl(4, 0x29, 0x11, 0));
    CHECK(a.ps3AndMuted() && a.sdcaWrites().size() == 3);   // PDE23 twice and FUNC_STATUS: entity 0x29 is never written
    for (const Write &w : a.m.part.writes) CHECK((w.addr & 0xfffffe00u) != (Rt1320::kSapuProtectionMode & 0xfffffe00u));
}

// A NAKed (or unanswered) SAPU 29 read leaves the reading invalid, names the
// control and changes nothing else of the init.
TEST(fault_sapu29_read_nak_changes_nothing_else) {
    Amp ok(1);
    ok.run();
    for (const uint32_t address : {Rt1320::kSapuProtectionMode, Rt1320::kSapuProtectionStatus}) {
        Amp a(1);
        a.m.nakAddress = address;
        a.run();
        const Rt1320::AmpReport &r = a.driver.amp(), &g = ok.driver.amp();
        CHECK(r.sapu.attempted && !r.sapu.valid && r.sapu.result == Xfer::Nak && r.sapu.failedAddress == address);
        CHECK(r.status == Rt1320::AmpStatus::Ok && r.readbackComplete && r.readbackHash == g.readbackHash &&
              r.tableHash == g.tableHash && r.written == g.written && r.functionStatusAfter == g.functionStatusAfter);
        CHECK(a.ps3AndMuted() && a.sdcaWrites().size() == 3 && a.initialized && a.driver.amplifierReady());
    }
    Amp silent(1);
    silent.m.part.regs[Rt1320::kSapuProtectionMode] = 0x02;
    silent.m.ignoreAddress = Rt1320::kSapuProtectionMode;
    silent.run();
    CHECK(!silent.driver.amp().sapu.valid && silent.driver.amp().sapu.result == Xfer::Ignored &&
          silent.driver.amp().status == Rt1320::AmpStatus::Ok && silent.ps3AndMuted());
}

// the part changes registers of Linux's volatile list itself and Linux
// defines no read for the patch window: a difference there is listed and does not
// keep the amplifier from starting. Every such difference is published.
TEST(a5_readback_difference_on_an_excluded_address_does_not_refuse) {
    Amp a(1);
    a.m.readsAs[0xc900] = 0x70;       // volatile (rt1320-sdw.c:963), written 0x73
    a.m.readsAs[0xd486] = 0x40;       // volatile (:976), written 0xc3 then 0x43
    a.m.readsAs[0x10007003] = 0xee;   // the patch window: volatile (:998) and not readable
    a.m.readsAs[0xf080] = 0x5a;       // not readable
    a.m.readsAs[0x1000cc46] = 0x5a;   // volatile (:999), written 0x00
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::Ok && r.readbackComplete && r.readbackMismatches == 0);
    CHECK(r.readbackList.count == 0 && r.readbackHash == r.comparedHash && a.driver.amplifierReady());
    const Rt1320::MismatchList &x = r.readbackExcludedList;
    CHECK(x.count == 5 && x.listed() == 5 && x.notListed() == 0);
    // In sequence order: index, address, the sequence's last value, what was read.
    // 0xc900 is the 24th entry of Linux's list (rt1320-sdw.c:138).
    const Rt1320::InitSequence s = a.sequence1();
    CHECK(x.item[0].address == 0xc900 && x.item[0].index == 23 && x.item[0].written == 0x73 && x.item[0].read == 0x70);
    CHECK(x.item[1].address == 0xf080 && x.item[1].written == 0xff && x.item[1].read == 0x5a);
    CHECK(x.item[2].address == 0x10007003 && x.item[2].written == 0x43 && x.item[2].read == 0xee);
    CHECK(x.item[3].address == 0x1000cc46 && x.item[3].written == 0x00 && x.item[3].read == 0x5a);
    CHECK(x.item[4].address == 0xd486 && x.item[4].written == 0x43 && x.item[4].read == 0x40 &&
          x.item[4].index == s.count() - 1 && s.address(x.item[4].index) == 0xd486);
    CHECK(Rt1320::readbackExcluded(0xc900) == Rt1320::Excluded::Volatile &&
          Rt1320::readbackExcluded(0xf080) == Rt1320::Excluded::NotReadable);
}

// More differences than the list holds: the first 32 are listed, the rest counted.
TEST(a5_mismatch_list_counts_what_it_cannot_hold) {
    Amp a(1);
    a.t1 = fixture(40);
    for (uint32_t i = 0; i < 40; ++i) a.m.readsAs[0x10007000 + i] = 0xff;
    a.run();
    const Rt1320::MismatchList &x = a.driver.amp().readbackExcludedList;
    CHECK(x.count == 40 && x.listed() == Rt1320::kMismatchListMax && x.notListed() == 8);
    CHECK(x.item[31].address == 0x10007000 + 31 && x.item[31].read == 0xff && a.driver.amplifierReady());
}

// the passive readout after the init, PDE23 at PS3: the nine analog
// registers, the registers where Linux's preset is not the ACPI table, SAPU 29.
// Reads only, and a read that fails (the amplifier NAKs SAPU 29's mode) changes
// nothing else.
TEST(a5_readout_after_the_init_is_reads_only) {
    Amp a(1);
    a.m.part.regs[Rt1320::kSapuProtectionStatus] = 0x02;
    a.m.readsAs[0x1000cc46] = 0x5a;   // what the part holds under Linux after the preset wrote 0x00
    a.m.nakAddress = Rt1320::kSapuProtectionMode;
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    const Rt1320::AnalogReadout &g = r.analogAfterInit;
    CHECK(g.attempted && g.failures == 1 && g.result[9 + 10] == Xfer::Nak && Rt1320::kVcAnalogTail[2].address == 0xc5d8);
    // The nine as the init's PS0 phase wrote them.
    CHECK(g.result[0] == Xfer::Ok && g.value[0] == 0xfc && g.value[7] == 0x2a && g.value[1] == 0x89 && g.tailAnswered());
    // After the nine: 0xe801, 0x3fc2bfc0, 0xc900, 0x1000cc46, 0xc901, 0xd478,
    // 0xdd08-0xdd0b as the init wrote them, then SAPU 29 mode and status.
    const uint32_t after[] = {0xe801, 0x3fc2bfc0, 0xc900, 0x1000cc46, 0xc901, 0xd478, 0xdd08, 0xdd09, 0xdd0a, 0xdd0b,
                              Rt1320::kSapuProtectionMode, Rt1320::kSapuProtectionStatus};
    const uint8_t read[] = {0x01, 0x07, 0x73, 0x5a, 0x04, 0xff, 0xff, 0x0d, 0xff, 0x0d, 0x00, 0x02};
    CHECK(Rt1320::kAnalogReadoutCount == 9 + 12);
    for (size_t i = 0; i < 12; ++i)
        CHECK(Rt1320::analogReadoutEntry(9 + i).address == after[i] &&
              (i == 10 || (g.result[9 + i] == Xfer::Ok && g.value[9 + i] == read[i])));
    // SAPU 29's status, which is not the 0x03 Linux read while playing.
    CHECK(g.differences == 1);
    CHECK(r.status == Rt1320::AmpStatus::Ok && a.driver.amplifierReady() && a.ps3AndMuted());
    CHECK(a.tableWrites() == r.entries + r.ps0.entries + r.resyncWritten && r.resyncWritten == r.resyncEntries &&
          a.sdcaWrites().size() == 3 && r.analogAfterPs0.attempted &&
          !r.analogWhilePlaying.attempted);
    // Linux's order and values (rt1320-sdw.c:245-253).
    const uint32_t order[] = {0xc01b, 0xc5d1, 0xc5d8, 0xc5f7, 0xc5f6, 0xc065, 0xc06b, 0xd172, 0xc5d6};
    const uint8_t values[] = {0xfc, 0x89, 0x0a, 0x22, 0x22, 0xa5, 0x0a, 0x2a, 0x01};
    for (size_t i = 0; i < Rt1320::kVcAnalogTailCount; ++i)
        CHECK(Rt1320::kVcAnalogTail[i].address == order[i] && Rt1320::kVcAnalogTail[i].value == values[i]);
}

// the register dump that ends the attach after the bus reset, the last
// one that writes. Its bus traffic is one read of each address of kDumpRanges,
// in order, after the sync's last write, and no write: the part holds what the
// init, the reset and the sync left. The first attach takes no dump. A register the part does not
// answer (0xc5c3) is counted and the dump goes on.
TEST(a5_register_dump_after_the_init_reads_every_address_and_writes_nothing) {
    Amp a(1);
    a.m.part.regs[0xc700] = 0xa7;            // a register no table writes
    a.m.readsAs[0x1000cc46] = 0x5a;
    a.m.nakReadAddress = 0xc5c3;
    a.driver.enableRegisterDump();
    a.run();
    const Rt1320::RegisterDump &d = a.driver.initDump();
    const size_t n = Rt1320::kDumpCount;
    CHECK(a.initialized && d.complete() && !d.ended && d.failures == 1 && n == 4570);
    CHECK(Rt1320::dumpAddress(0) == 0x4d && Rt1320::dumpAddress(1) == 0xc000 && Rt1320::dumpAddress(n - 1) == Rt1320::kPde23Actual);
    // The data commands in bus order, without the SCP_ADDRPAGE writes of a paged
    // access. The dump is the last run that starts with reads of 0x4d and 0xc000.
    std::vector<decltype(a.m.accesses)::value_type> bus;
    for (const auto &x : a.m.accesses)
        if (x.addr != Sdw::SCP_ADDRPAGE1 && x.addr != Sdw::SCP_ADDRPAGE2) bus.push_back(x);
    size_t start = bus.size();
    for (size_t i = 0; i + 1 < bus.size(); ++i)
        if (bus[i].read && bus[i].addr == 0x4d && bus[i + 1].read && bus[i + 1].addr == 0xc000) start = i;
    // The model lists the commands the part answered: all but the read of 0xc5c3.
    CHECK(start + n - 1 <= bus.size());
    size_t wrong = 0, at = start;
    for (size_t i = 0; i < n && at < bus.size(); ++i) {
        const uint32_t address = Rt1320::dumpAddress(i);
        if (address == 0xc5c3) {
            wrong += d.answered[i] != 0;
            continue;
        }
        const auto &x = bus[at++];
        if (!x.read || x.addr != address) ++wrong;
        if (!d.answered[i] || d.value[i] != (address == 0x1000cc46 ? 0x5a : a.m.part.regs[address])) ++wrong;
    }
    // Nothing after the dump writes a vendor, MCU or SDCA register.
    for (size_t i = at; i < bus.size(); ++i) wrong += !bus[i].read && bus[i].addr >= 0xc000;
    if (wrong) std::printf("  wrong %zu start %zu of %zu\n", wrong, start, bus.size());
    CHECK(wrong == 0);
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(a.tableWrites() == r.entries + r.ps0.entries + r.resyncWritten && a.sdcaWrites().size() == 3 &&
          a.ps3AndMuted() && a.driver.amplifierReady() && !a.driver.playingDump().started);
    // 3 commands per address (SCP_ADDRPAGE1/2, the read), 1 for 0x4d, which needs
    // no page; a boot that did not ask for the dump has none of them.
    Amp plain(1);
    plain.m.nakReadAddress = 0xc5c3;
    plain.run();
    CHECK(!plain.driver.initDump().started &&
          a.link.counters().commands - plain.link.counters().commands == 3 * unsigned(n - 1) + 1);
}

TEST(a5_no_tables_is_identity_only) {
    Amp a(1);
    a.link.enableControllerInterrupts();
    a.link.startup();
    CHECK(a.link.waitForInitialization(kProbeTimeoutUs));
    CHECK(a.driver.amp().status == Rt1320::AmpStatus::NotRun && a.tableWrites() == 0 && a.sdcaWrites().empty());
}

TEST(budget_class1_table_write) {
    Amp a(1);
    a.driver.setInitTables(&a.t0.done(), &a.t1.done());
    a.link.enableControllerInterrupts();
    CHECK(a.link.startup() == LinkStatus::Ok && a.link.waitForInitialization(kProbeTimeoutUs));
    // Per sequence entry a paged write is 3 commands (SCP_ADDRPAGE1/2, data), the
    // readback 3 per distinct address; A3 bring-up 42; amplifier reads PDE23 and
    // the KR0 polls 3 each; FUNC_STATUS write and the five final reads 3 each.
    const Rt1320::AmpReport &r = a.driver.amp();
    // Audio A5a: the two SAPU 29 reads, 3 each. Audio A5's readout: 3 per address.
    // The preset's PS0 phase, 3 each: two FU21 mute reads, the PS0 request and one
    // poll of its actual state, each entry's write and its read back, the PS3
    // request and one poll, and the readout once the phase is in.
    const unsigned ps0Entries = unsigned(r.ps0.entries);
    const unsigned readback = 3 * unsigned(r.readbackCount + r.readbackExcluded);
    const unsigned readout = 3 * unsigned(Rt1320::kAnalogReadoutCount);
    const unsigned expected = 42 + 3 + 3 * r.kr0Polls + 3 + 3 * unsigned(r.entries) + 3 + readback + 5 * 3 + 2 * 3 +
                              readout + 3 * (2 + 2 + 2 * ps0Entries + 2) + readout;
    const unsigned first = a.link.counters().commands;
    CHECK(first == expected);
    if (first != expected) std::printf("  commands %u expected %u\n", first, expected);
    // MMIO per command after the A3 bring-up (475): FIFO word, interrupt path and
    // response read. Measured 9.
    const unsigned perCommand = (a.m.operations - 475) / (expected - 42);
    CHECK(perCommand <= 10);
    if (perCommand > 10) std::printf("  MMIO per command %u\n", perCommand);
    // The clock stop, the bus reset and the attach after it (resumeAfterInit):
    // the ClockStopNow broadcast (1; a simplified part gets no prepare), the
    // bring-up without the three version reads (33), the verification's readback and
    // analog readout, the sync at 3 per write with SAPU 29's two reads, and the
    // readout that ends the attach.
    const unsigned operations = a.m.operations;
    CHECK(a.driver.resumeAfterInit(kProbeTimeoutUs));
    const unsigned resume = 1 + 33 + readback + readout + 3 * unsigned(a.driver.amp().resyncEntries) + 2 * 3 + readout;
    const unsigned second = a.link.counters().commands - first;
    CHECK(second == resume);
    if (second != resume) std::printf("  resume commands %u expected %u\n", second, resume);
    // The link's power-down, power-up and start cost the same MMIO as the first
    // bring-up within a few accesses; the commands stay at the same cost each.
    const unsigned perResume = (a.m.operations - operations - 475) / (resume - 34);
    CHECK(perResume <= 10);
    if (perResume > 10) std::printf("  MMIO per resume command %u (%u operations)\n", perResume, a.m.operations - operations);
}

TEST(fault_kr0_never_ready) {
    Amp a(1);
    a.m.kr0DelayUs = UINT64_MAX;
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::McuNotReady && r.kr0Polls == Rt1320::kKr0Retry);
    CHECK(r.written == r.mcuWaitIndex && a.tableWrites() == r.mcuWaitIndex);   // nothing after the wait
    for (const Write &w : a.m.part.writes) CHECK(w.addr < 0x1000db00 || w.addr > 0x1000dbff);
    CHECK(a.sdcaWrites().empty() && r.functionStatusAfter == 0x20);            // FUNC_STATUS left as found
    CHECK(r.pde23After == 3 && a.ps3AndMuted() && !a.driver.amplifierReady());
    CHECK(r.durationUs >= Rt1320::kKr0Retry * Rt1320::kKr0SleepMinUs);
}

TEST(fault_write_nak_mid_table) {
    Amp a(1);
    a.m.nakAddress = 0x10007008;   // a patch write
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::WriteFailed && r.failedResult == Xfer::Nak);
    CHECK(r.failedAddress == 0x10007008 && a.sequence1().address(r.failedIndex) == 0x10007008 && r.written == r.failedIndex);
    CHECK(a.tableWrites() == r.failedIndex && a.sdcaWrites().empty());
    CHECK(r.pde23After == 3 && r.fu21Mute[0] == 1 && r.fu21Mute[1] == 1 && a.ps3AndMuted());
    CHECK(!r.readbackComplete && !a.driver.amplifierReady());
}

TEST(fault_detach_mid_table_ends_muted_in_ps3) {
    Amp a(1);
    a.m.detachAtAddress = 0x1000700a;
    a.m.reattachDelayUs = 20000;   // comes back from its reset values
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::WriteFailed);
    CHECK(r.failedResult == Xfer::PageFail || r.failedResult == Xfer::Ignored);
    CHECK(r.attempts == 1 && !a.driver.amplifierReady());
    CHECK(a.sdcaWrites().empty() && a.ps3AndMuted());
    // when the part re-attaches from reset without the fault, updateStatus
    // reruns rt1320_io_init as Linux does (:2473).
    Completion never;
    a.x.wait(never, 200000);
    CHECK(a.driver.identity().detaches == 1 && a.driver.identity().attaches == 2);
    CHECK(r.attempts == 2 && r.status == Rt1320::AmpStatus::Ok && a.driver.amplifierReady() && a.ps3AndMuted());
    Peripheral *p = a.link.peripheral(1);
    CHECK(p->status == SlaveStatus::Attached && p->devNum == 1);
}

// after initial bring-up and resumeAfterInit (attaches 1 and 2), every
// later SoundWire detach withdraws the amplifier until re-attachment finishes,
// rewrites the preset when FUNCTION_NEEDS_INITIALIZATION is set, verifies when
// kept, and rewrites kVcResync on both paths.
TEST(reattach_after_resume_reruns_preset_and_sync_or_verifies) {
    Amp a(1);
    const uint8_t micBytes[5] = {0xd6, 0xc5, 0, 0, 1};
    const InitTable mic{micBytes, 1};
    a.driver.setMicTables(&mic, &mic);
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(a.driver.identity().attaches == 2 && r.attempts == 1 && r.reinits == 1 && !r.rewritten &&
          r.resyncWritten == 85 && a.driver.amplifierReady() && a.driver.mic().attempts == 1);

    // Attach 3: idle reset (FUNCTION_NEEDS_INITIALIZATION set).
    a.m.reattachKeepsState = false;
    a.m.reattachDelayUs = 100 * 1000;
    a.m.detachAtUs = a.m.clock + 10 * 1000;
    Completion never;
    a.x.wait(never, 30 * 1000);
    CHECK(!a.driver.ready() && r.withdrawn && !a.driver.amplifierReady());
    a.x.wait(never, 300 * 1000);
    CHECK(a.driver.identity().attaches == 3 && a.driver.identity().detaches == 2);
    CHECK(r.attempts == 2 && r.reinits == 2 && r.rewritten && !r.withdrawn && a.driver.amplifierReady());
    CHECK(r.resyncEntries == 85 && r.resyncWritten == 85 && a.driver.ps0Done() && a.ps3AndMuted());
    CHECK(a.driver.mic().attempts == 2 && a.driver.mic().status == Rt1320::AmpStatus::Ok);

    // Attach 4: lost sync only (state kept, FUNCTION_NEEDS_INITIALIZATION clear).
    const unsigned verifiesBefore = r.verifies;
    a.m.reattachKeepsState = true;
    a.m.reattachDelayUs = 100 * 1000;
    a.m.detachAtUs = a.m.clock + 10 * 1000;
    a.x.wait(never, 300 * 1000);
    CHECK(a.driver.identity().attaches == 4 && a.driver.identity().detaches == 3);
    CHECK(r.attempts == 2 && r.reinits == 3 && !r.rewritten && r.verifies == verifiesBefore + 1);
    CHECK(!r.withdrawn && r.resyncWritten == 85 && a.driver.amplifierReady() && a.driver.mic().attempts == 2);
}

// if re-initialisation, verification or kVcResync fails on a later attach,
// amplifierReady() stays false so stream start is refused.
TEST(fault_reattach_failure_keeps_amplifier_withdrawn) {
    const uint8_t micBytes[5] = {0xd6, 0xc5, 0, 0, 1};
    const InitTable mic{micBytes, 1};
    for (const uint32_t faultAddr : {0x10007002u, 0xc480u, Rt1320::kFunctionStatus}) {
        Amp a(1);
        a.driver.setMicTables(&mic, &mic);
        a.run();
        CHECK(a.driver.amplifierReady() && a.driver.mic().status == Rt1320::AmpStatus::Ok);
        a.m.reattachKeepsState = faultAddr == Rt1320::kFunctionStatus;
        if (faultAddr == Rt1320::kFunctionStatus) a.m.ignoreAddress = faultAddr;
        else a.m.nakAddress = faultAddr;
        a.m.reattachDelayUs = 50 * 1000;
        a.m.detachAtUs = a.m.clock + 10 * 1000;
        Completion never;
        a.x.wait(never, 200 * 1000);
        const Rt1320::AmpReport &r = a.driver.amp();
        CHECK(a.driver.identity().attaches == 3 && r.withdrawn && !a.driver.amplifierReady() && a.ps3AndMuted());
        if (faultAddr != 0xc480u) CHECK(a.driver.mic().status != Rt1320::AmpStatus::Ok);
    }
}

// The class-1 ACPI table gives only the MCU patch: without one there is no
// sequence to write, and nothing is written.
TEST(fault_class1_table_without_a_patch) {
    Amp a(1);
    a.t1 = fixture(0);
    a.run();
    const Rt1320::AmpReport &r = a.driver.amp();
    CHECK(r.status == Rt1320::AmpStatus::NoMcuPatch && a.tableWrites() == 0 && a.sdcaWrites().empty());
    CHECK(a.ps3AndMuted() && !a.driver.amplifierReady() && !a.driver.ps0PhaseNeeded());
}

TEST(fault_class_and_silicon_disagree) {
    Amp a(1);
    a.m.part.chipVersion = Rt1320::kVersionVB;   // class 1 table carries the VC patch
    a.m.part.reset();
    a.run();
    CHECK(a.driver.amp().status == Rt1320::AmpStatus::SiliconMismatch && a.tableWrites() == 0);
}

TEST(fault_pde23_not_in_ps3) {
    Amp a(1);
    a.m.part.regs[Rt1320::kPde23Actual] = 0;
    a.run();
    CHECK(a.driver.amp().status == Rt1320::AmpStatus::NotPs3 && a.tableWrites() == 0);
}

TEST(fault_identity_failed_skips_the_table) {
    Amp a(1);
    a.m.ignoreAddress = Rt1320::kDevId0;
    a.run();
    CHECK(a.driver.amp().status == Rt1320::AmpStatus::IdentityFailed && a.tableWrites() == 0);
}

int main() { return Check::run(); }
