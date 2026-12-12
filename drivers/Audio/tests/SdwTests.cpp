// SPDX-License-Identifier: BSD-3-Clause
// Audio A3 host tests: production link power-up, Cadence start, interrupt path,
// enumeration and RT1320 identification against the SoundWire double, with the
// plan's faults (nothing attaches; a NAKed, ignored or unanswered command; parity
// and bus-clash interrupts) and an operation budget for one bring-up.
#include "Check.hpp"
#include "SdwModel.hpp"
#include "../Rt1320.hpp"

using namespace BigSurfAudio;
using namespace SdwModel;

namespace {

constexpr uint32_t kProbeTimeoutUs = 5000 * 1000;   // RT1320_PROBE_TIMEOUT

struct Bringup : Rig {
    Rt1320::Driver driver{link, m};
    LinkStatus status = LinkStatus::NotRun;
    bool initialized = false;
    Bringup() { acpi(); link.setDriver(&driver); }
    void run() {
        link.enableControllerInterrupts();
        status = link.startup();
        if (status == LinkStatus::Ok) initialized = link.waitForInitialization(kProbeTimeoutUs);
    }
};

bool onlyScpWrites(const Part &p) {
    for (const Write &w : p.writes)
        if (w.addr >= 0x100) return false;
    return true;
}

}  // namespace

TEST(a3_enumerates_class1_and_reads_identity) {
    Bringup b;
    b.run();
    CHECK(b.status == LinkStatus::Ok);
    CHECK(b.initialized);
    Peripheral *p = b.link.attached();
    CHECK(p == b.link.peripheral(1));   // SWRB, class 1
    CHECK(p && p->devNum == 1 && p->status == SlaveStatus::Attached && !p->initFailed);
    CHECK(b.link.lastDeviceId().classId == 1 && b.link.lastDeviceId().mfg == 0x025d &&
          b.link.lastDeviceId().part == 0x1320 && b.link.lastDeviceId().version == 3);
    const Rt1320::Identity &id = b.driver.identity();
    CHECK(id.done && id.status == Xfer::Ok);
    CHECK(id.version == 2 && id.devId == Rt1320::kDevId && id.functionStatus == 0x20);
    CHECK(id.pde23Actual == 3 && id.fu21Mute[0] == 1 && id.fu21Mute[1] == 1);
    // Class 1 sets the bus clock base and scale: 19.2 MHz base, 9.6 MHz bus = scale 2 -> index 2.
    CHECK(p && p->clockBase == Sdw::SCP_BASE_CLOCK_19200000_HZ && p->clockScale == 2);
    CHECK(b.link.attachUs() > 0 && b.link.attachUs() < 100000);   // through the attach interrupt, before the 100 ms check
}

TEST(a3_link_configuration_matches_linux_for_the_dsdt_values) {
    Bringup b;
    b.run();
    const LinkConfig &c = b.link.config();
    CHECK(c.mclk == 19200000 && c.currDrFreq == 19200000);
    CHECK(c.syncprd == Sdw::SYNCPRD_38_4 && c.clockSource == Sdw::MLCS_XTAL);   // 19.2 MHz: not /6 MHz, /2.4 MHz
    CHECK(c.divider == 1);                       // 19.2 MHz * 2 / 19.2 MHz - 1
    CHECK(c.row == 50 && c.col == 8);            // 19.2 MHz / 48 kHz / 50
    CHECK(c.frameShape == ((1u << 3) | 3u));     // row index 1 (50), column index 3 (8)
    CHECK(c.sspInterval == 12);                  // 48 kHz / 4 kHz
    CHECK(c.actmctl == (Sdw::ACTMCTL_DACTQE | Sdw::ACTMCTL_DODS | (3u << 3) | Sdw::ACTMCTL_DOAISE));
    CHECK((c.lctl & (1u << 16)) && (c.lctl & Sdw::LCTL_INTEN));
    CHECK((c.lsync & Sdw::LSYNC_SYNCPRD) == Sdw::SYNCPRD_38_4 && (c.lsync & (1u << 24)) && (c.lsync & Sdw::LSYNC_SYNCGO));
    CHECK(((c.lvsctl & Sdw::LVSCTL_MLCS_MASK) >> Sdw::LVSCTL_MLCS_SHIFT) == Sdw::MLCS_XTAL);
    CHECK((c.ipMcpConfig & Sdw::IP_CONFIG_MMASTER) && !(c.ipMcpConfig & (Sdw::IP_CONFIG_CMD | Sdw::IP_CONFIG_OP)));
    CHECK(!(c.mcpConfig & Sdw::MCP_CONFIG_BUS_REL));
    CHECK((c.ipMcpControl & Sdw::IP_CONTROL_CMD_ACCEPT) && !(c.ipMcpControl & Sdw::IP_CONTROL_BLOCK_WAKEUP));
    CHECK(c.intMask == (Sdw::INT_SLAVE_MASK | Sdw::INT_CTRL_CLASH | Sdw::INT_DATA_CLASH | Sdw::INT_PARITY |
                        Sdw::INT_RX_WL | Sdw::INT_IRQ));
    CHECK(b.link.counters().selfClearing == 0);
}

TEST(a3_follows_intel_start_bus_order) {
    Bringup b;
    b.run();
    const Model &m = b.m;
    const size_t spa = m.firstWrite(kMlBase + Sdw::ML_LCTL, 1u << 16);
    const size_t lvsctl = m.firstWrite(kVs + Sdw::VS_LVSCTL);
    const size_t syncprd = m.firstWrite(kMlBase + Sdw::ML_LSYNC, Sdw::LSYNC_SYNCPU);
    const size_t inten = m.firstWrite(kMlBase + Sdw::ML_LCTL, Sdw::LCTL_INTEN);
    const size_t soft = m.firstWrite(kCdns + Sdw::MCP_CONTROL, Sdw::CONTROL_SOFT_RST);
    const size_t arm = m.firstWrite(kMlBase + Sdw::ML_LSYNC, 1u << 24);
    const size_t clk = m.firstWrite(kCdns + Sdw::MCP_CLK_CTRL0);
    const size_t go = m.firstWrite(kMlBase + Sdw::ML_LSYNC, Sdw::LSYNC_SYNCGO);
    const size_t mask = m.firstWrite(kCdns + Sdw::MCP_INTMASK);
    const size_t hw = m.firstWrite(kCdns + Sdw::MCP_CONTROL, Sdw::CONTROL_HW_RST);
    CHECK(spa < lvsctl && lvsctl < syncprd && syncprd < inten && inten < soft);
    CHECK(soft < arm && arm < clk && clk < go && go < mask && mask < hw);
    CHECK(m.firstWrite(Sdw::HDA_INTCTL) < spa);
}

TEST(a3_class0_peripheral_matches_swra_without_clock_scaling) {
    Bringup b;
    b.m.part.classId = 0;
    b.m.part.chipVersion = 1;
    b.m.part.reset();
    b.run();
    CHECK(b.initialized && b.link.attached() == b.link.peripheral(0));
    for (const Write &w : b.m.part.writes)
        CHECK(w.addr != Sdw::SCP_BUS_CLOCK_BASE && w.addr != Sdw::SCP_BUSCLOCK_SCALE_B0);
    CHECK(b.driver.identity().version == 1 && b.driver.identity().devId == Rt1320::kDevId);
}

TEST(a3_amplifier_functions_untouched) {
    Bringup b;
    b.run();
    // Writes: DEVNUMBER, SCP clock base/scale, INT1/INTMASK1, DP0_INTMASK and the page registers only.
    CHECK(onlyScpWrites(b.m.part));
    CHECK(b.m.part.regs[Rt1320::kPde23Request] == 3 && b.m.part.regs[Rt1320::kFu21Mute1] == 1);
    // No data port, stream or PDI register of the Cadence block is written.
    for (const auto &w : b.m.wtrace) CHECK(!(w.first >= kCdns + 0x100 && w.first < kCdns + 0x4000));
}

TEST(budget_one_a3_bringup) {
    Bringup b;
    b.run();
    // Commands: DEVID 6 + DEVNUMBER 1 + the DEVID read that ends the loop 6;
    // peripheral init: clock base and two scales 3, INT1 1, INTMASK1 2, DP0_INTMASK 2;
    // identity: 7 paged reads of 3 commands = 42. MMIO measured 475 for power-up,
    // start, the interrupt path and both status-work passes; ceiling +8%.
    CHECK(b.link.counters().commands == 42);
    CHECK(b.m.operations <= 513);
    if (b.m.operations > 513) std::printf("  operations %u\n", b.m.operations);
    CHECK(b.link.counters().powerPolls <= 3 && b.link.counters().syncPolls <= 3);
}

TEST(fault_nothing_attaches) {
    Bringup b;
    b.m.part.present = false;
    b.run();
    CHECK(b.status == LinkStatus::Ok && !b.initialized);
    CHECK(b.link.counters().attachCheck == 1 && b.link.counters().deviceIdReads == 0);
    CHECK(b.link.counters().commands == 0 && !b.driver.identity().done);
    CHECK(b.m.clock >= kProbeTimeoutUs && b.m.clock < kProbeTimeoutUs + 20000);
}

TEST(fault_device_id_nak_retried_while_device0_attached) {
    Bringup b;
    b.m.nakCommand = 1;   // first word of the first DEVID read
    b.run();
    // The status work re-checks device 0 after a pass (cadence_master.c:1092-1105) and
    // reads the ID again; the 100 ms attach check finds nothing left to do.
    CHECK(b.initialized && b.link.counters().nak == 1);
    CHECK(b.link.attachUs() < Sdw::DELAYED_ENUMERATION_US);
}

TEST(fault_device_number_write_always_nak) {
    Bringup b;
    b.m.nakAddress = Sdw::SCP_DEVNUMBER;
    b.run();
    CHECK(!b.initialized && b.link.counters().nak >= 2);   // status work and the attach check
    CHECK(b.link.peripheral(1)->devNum == 0 && !b.driver.identity().done);
}

TEST(fault_identity_read_ignored) {
    Bringup b;
    b.m.ignoreAddress = Rt1320::kDevVersionId1;
    b.run();
    CHECK(b.initialized);
    CHECK(b.driver.identity().status == Xfer::Ignored && b.driver.identity().version == 0);
    CHECK(b.driver.identity().devId == Rt1320::kDevId);   // the other reads still ran, as Linux's do
    // The other ignored read ends the DEVID loop once device 0 is empty (bus.c:851-855).
    CHECK(b.link.counters().ignored == 2);
}

TEST(fault_identity_read_unanswered_times_out) {
    Bringup b;
    b.m.hangAddress = Rt1320::kFunctionStatus;
    b.run();
    CHECK(b.initialized && b.driver.identity().status == Xfer::Timeout);
    CHECK(b.link.counters().timeouts == 1);
    CHECK(b.m.clock >= Sdw::TX_TIMEOUT_US);
}

TEST(fault_page_write_ignored_is_page_fail) {
    Bringup b;
    b.m.ignoreAddress = Sdw::SCP_ADDRPAGE1;
    b.run();
    CHECK(b.initialized && b.driver.identity().status == Xfer::PageFail);
}

// The part attaches a frame before the 100 ms attach check. The interrupt masks
// INT_SLAVE_MASK and enters the status work's thread call; the check runs first
// and enumerates. The thread call, run during one of the check's messages,
// finds the status lock taken and leaves its request, which was dropped: the
// peripheral interrupts stayed masked, so no alert or detach was seen again.
TEST(a_status_work_request_during_the_attach_check_is_run_after_it) {
    uint64_t due = 0;   // from startup's return to the attach check
    {
        Bringup a;
        a.link.enableControllerInterrupts();
        CHECK(a.link.startup() == LinkStatus::Ok);
        const uint64_t t0 = a.m.clock;
        Completion never;
        while (!a.link.attachCheckDue()) a.x.wait(never, 1);
        due = a.m.clock - t0;
    }
    Bringup b;
    b.link.enableControllerInterrupts();
    CHECK(b.link.startup() == LinkStatus::Ok);
    b.m.attachAt = b.m.clock + due - kFrameUs;
    b.x.workHeldUntil = b.m.attachAt + 200;
    const unsigned checks = b.link.counters().attachCheck;
    CHECK(b.link.waitForInitialization(kProbeTimeoutUs));
    CHECK(b.link.counters().attachCheck == checks + 1 && b.link.counters().slaveInterrupts >= 1);
    CHECK(b.link.counters().statusWork >= 1);
    CHECK((b.m.intMask() & Sdw::INT_SLAVE_MASK) == Sdw::INT_SLAVE_MASK);
    // A detach is seen.
    b.m.detachAtUs = b.m.clock + 1000;
    Completion never;
    b.x.wait(never, 5000);
    CHECK(!b.link.attached());
}

// What Speaker::writeVolume's two messages rely on: a thread that waits for the
// bus does not get it between two messages another thread sends with no wait
// in between (a 16-bit control's high byte, then its low byte). It gets it
// where that thread calls yieldBus.
TEST(a_waiting_thread_gets_the_bus_only_where_the_sender_yields) {
    Bringup b;
    b.run();
    Peripheral &p = *b.link.attached();
    const uint32_t vol = Rt1320::kFu21Volume1, mute = Rt1320::kFu21Mute1, other = Rt1320::kFu113Volume1;
    const unsigned c0 = b.m.commandCount;
    b.m.accesses.clear();
    b.x.second([&] { CHECK(b.link.writeMbq(p, other, 0x1e00) == Xfer::Ok); },
               [&] { return b.m.commandCount > c0; });   // arrives during the first message
    CHECK(b.link.write(p, vol | Sdw::SDCA_MBQ, 0xe2) == Xfer::Ok && b.link.write(p, vol, 0x00) == Xfer::Ok);
    CHECK(!b.x.secondFinished());
    b.link.yieldBus();
    CHECK(b.link.write(p, mute, 1) == Xfer::Ok);
    b.x.join();
    std::vector<uint32_t> order;
    for (const Model::Access &a : b.m.accesses)
        if (a.addr != Sdw::SCP_ADDRPAGE1 && a.addr != Sdw::SCP_ADDRPAGE2) order.push_back(a.addr);
    const std::vector<uint32_t> expected = {vol | Sdw::SDCA_MBQ, vol, other | Sdw::SDCA_MBQ, other, mute};
    CHECK(order == expected);
    CHECK(b.link.counters().busYields == 1 && b.link.counters().messageWaits >= 1);
}

// The interrupt action runs under the gate: while another thread keeps the gate
// a response is served late, after its command's 500 ms. Its completion must
// not answer the next command. Here the amplifier does not take the next write
// (FU21 mute); it was reported Ok on the timed-out command's ACKs.
TEST(fault_a_response_served_after_the_timeout_does_not_answer_the_next_command) {
    Bringup b;
    b.run();
    Peripheral &p = *b.link.attached();
    const unsigned timeouts = b.link.counters().timeouts;
    b.x.irqHeldUntil = b.m.clock + 2 * Sdw::TX_TIMEOUT_US;
    uint8_t v = 0;
    CHECK(b.link.read(p, Rt1320::kFunctionStatus, v) == Xfer::PageFail && b.link.counters().timeouts == timeouts + 1);
    Completion never;
    b.x.wait(never, Sdw::TX_TIMEOUT_US);   // the gate is free again: the late interrupt is served
    b.m.ignoreAddress = Rt1320::kFu21Mute1;
    CHECK(b.link.write(p, Rt1320::kFu21Mute1, 1) == Xfer::Ignored);
    b.m.ignoreAddress = UINT32_MAX;
    b.m.part.regs[Rt1320::kPde23Actual] = 3;
    CHECK(b.link.write(p, Rt1320::kFu21Mute1, 1) == Xfer::Ok && b.m.part.reg(Rt1320::kFu21Mute1) == 1);
    CHECK(b.link.read(p, Rt1320::kPde23Actual, v) == Xfer::Ok && v == 3);
    CHECK(b.link.counters().timeouts == timeouts + 1);
}

// The same with the next command sent at once (the thread that timed out goes
// on): the late interrupt is served during that command's wait, a frame before
// its own response. The timed-out command's words are still in the RX FIFO and
// RX_WL is pending; both are dropped before the command is written, so a read
// returns its own data.
TEST(fault_a_late_response_is_dropped_before_the_next_command_is_written) {
    Bringup b;
    b.run();
    Peripheral &p = *b.link.attached();
    b.m.responseDelayUs = kFrameUs;
    b.m.part.regs[Rt1320::kPde23Actual] = 3;
    b.m.part.regs[Rt1320::kFu21Mute1] = 1;
    const unsigned timeouts = b.link.counters().timeouts;
    // The page program's wait starts two frames from here and ends 500 ms later.
    b.x.irqHeldUntil = b.m.clock + 2 * kFrameUs + Sdw::TX_TIMEOUT_US + 1;
    uint8_t v = 0xff, mute = 0xff;
    CHECK(b.link.read(p, Rt1320::kFunctionStatus, v) == Xfer::PageFail && b.link.counters().timeouts == timeouts + 1);
    CHECK(b.link.read(p, Rt1320::kPde23Actual, v) == Xfer::Ok && v == 3);
    CHECK(b.link.read(p, Rt1320::kFu21Mute1, mute) == Xfer::Ok && mute == 1);
    b.m.ignoreAddress = Rt1320::kFu21Mute1;
    CHECK(b.link.write(p, Rt1320::kFu21Mute1, 1) == Xfer::Ignored);
    CHECK(b.link.counters().timeouts == timeouts + 1 && b.link.counters().staleResponses == 2);
}

TEST(fault_parity_interrupt_counted_enumeration_continues) {
    Bringup b;
    b.m.raiseAtAttach = Sdw::INT_PARITY;
    b.run();
    CHECK(b.initialized && b.link.counters().parity == 1);
    CHECK((b.m.intstat & Sdw::INT_PARITY) == 0);   // acknowledged by the handler
}

TEST(fault_bus_clash_interrupts_counted) {
    Bringup b;
    b.m.raiseAtAttach = Sdw::INT_CTRL_CLASH | Sdw::INT_DATA_CLASH;
    b.run();
    CHECK(b.initialized && b.link.counters().controlClash == 1 && b.link.counters().dataClash == 1);
}

TEST(fault_peripheral_reports_initial_bus_clash) {
    Bringup b;
    b.m.part.regs[Sdw::SCP_INT1] = Sdw::SCP_INT1_BUS_CLASH;
    b.run();
    CHECK(b.initialized && b.link.attached()->initialInt1 == Sdw::SCP_INT1_BUS_CLASH);
    CHECK(b.m.part.regs[Sdw::SCP_INT1] == 0);   // cleared before INTMASK1 (bus.c:1429-1445)
}

TEST(fault_unknown_device_is_not_numbered) {
    Bringup b;
    b.m.part.classId = 2;   // no ACPI entry
    b.run();
    CHECK(!b.initialized && b.link.unmatchedDevice());
    CHECK(b.link.peripheral(0)->devNum == 0 && b.link.peripheral(1)->devNum == 0);
    // 22 reads per pass (bus.c:925-926); the status work passes 12 times while device 0
    // stays attached (cadence_master.c:1092-1105), the attach check once.
    CHECK(b.link.counters().deviceIdReads == 2 * Sdw::MAX_DEVICES * (1 + Sdw::MAX_DEVICES + 1));
    if (b.link.counters().deviceIdReads != 286) std::printf("  reads %u\n", b.link.counters().deviceIdReads);
}

TEST(fault_sublink_never_powers) {
    Bringup b;
    b.m.cpaLatency = -1;
    b.run();
    CHECK(b.status == LinkStatus::PowerUp && b.link.counters().powerPolls == Sdw::ML_POLL_RETRY);
    CHECK(!b.m.touched(kCdns, kCdns + 0x5000) && !b.m.touched(kVs, kVs + 0x100));
}

TEST(fault_syncpu_never_clears) {
    Bringup b;
    b.m.syncpuLatency = -1;
    b.run();
    CHECK(b.status == LinkStatus::SyncPu && !b.m.touched(kCdns, kCdns + 0x5000));
}

TEST(fault_config_update_never_clears) {
    Bringup b;
    b.m.configUpdateLatency = -1;
    b.run();
    CHECK(b.status == LinkStatus::ConfigUpdate && b.m.firstWrite(kCdns + Sdw::MCP_INTMASK) == SIZE_MAX);
}

TEST(fault_soft_reset_never_clears) {
    Bringup b;
    b.m.softResetLatency = -1;
    b.run();
    CHECK(b.status == LinkStatus::SoftReset);
}

TEST(fault_layout_differs_from_ace2) {
    Bringup b;
    b.hda.links[kSdwIndex].offset = 0x28000;
    b.run();
    CHECK(b.status == LinkStatus::Layout && b.m.wtrace.size() == 2);   // only INTSTS and INTCTL
}

int main() { return Check::run(); }
