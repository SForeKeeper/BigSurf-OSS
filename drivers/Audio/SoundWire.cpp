// SPDX-License-Identifier: BSD-3-Clause
// Audio A3 SoundWire link; see SoundWire.hpp. Line references are to Linux v7.3:
// cadence_master.c, bus.c, intel_ace2x.c, intel_bus_common.c and intel_auxdevice.c
// under drivers/soundwire, hda-mlink.c and hda.c under sound/soc/sof/intel.
#include "SoundWire.hpp"

namespace BigSurfAudio {

using namespace Sdw;

const char *xferName(Xfer x) {
    switch (x) {
    case Xfer::Ok: return "ok";
    case Xfer::Ignored: return "ignored";
    case Xfer::Nak: return "nak";
    case Xfer::Timeout: return "timeout";
    case Xfer::PageFail: return "page-fail";
    case Xfer::Invalid: return "invalid";
    }
    return "unknown";
}

const char *statusName(LinkStatus s) {
    switch (s) {
    case LinkStatus::NotRun: return "not-run";
    case LinkStatus::Ok: return "ok";
    case LinkStatus::Layout: return "layout";
    case LinkStatus::Disabled: return "disabled";
    case LinkStatus::PowerUp: return "power-up-timeout";
    case LinkStatus::SyncPu: return "syncpu-timeout";
    case LinkStatus::ClockStop: return "clock-stop";
    case LinkStatus::ConfigUpdate: return "config-update-timeout";
    case LinkStatus::SoftReset: return "soft-reset-timeout";
    case LinkStatus::FrameShape: return "frame-shape";
    case LinkStatus::PowerDown: return "power-down";
    case LinkStatus::ClockStopPrepare: return "clock-stop-prepare";
    case LinkStatus::ClockStopNow: return "clock-stop-now";
    case LinkStatus::ClockStopEnter: return "clock-stop-enter-timeout";
    case LinkStatus::ClockStopExit: return "clock-stop-exit-timeout";
    }
    return "unknown";
}

// sdw_extract_slave_id (bus.c:797-811) with the masks of sdw.h:515-527.
SlaveId slaveIdFromAddress(uint64_t addr) {
    SlaveId id;
    id.version = uint8_t((addr >> 44) & 0xf);
    id.unique = uint8_t((addr >> 40) & 0xf);
    id.mfg = uint16_t((addr >> 24) & 0xffff);
    id.part = uint16_t((addr >> 8) & 0xffff);
    id.classId = uint8_t(addr & 0xff);
    return id;
}

namespace {
// sdw_rows / sdw_cols and their lookups (stream.c:29-63): an unknown value
// selects index 0, as Linux does after its warning.
const int kRows[24] = {48, 50, 60, 64, 75, 80, 125, 147, 96, 100, 120, 128,
                       150, 160, 250, 0, 192, 200, 240, 256, 72, 144, 90, 180};
const int kCols[8] = {2, 4, 6, 8, 10, 12, 14, 16};
unsigned rowIndex(uint32_t row) { const int i = frameRowIndex(row); return i < 0 ? 0 : unsigned(i); }
unsigned colIndex(uint32_t col) { const int i = frameColIndex(col); return i < 0 ? 0 : unsigned(i); }
}  // namespace

int Sdw::frameRowIndex(uint32_t row) {   // sdw_find_row_index (bus.c)
    for (int i = 0; i < 24; ++i) if (kRows[i] && kRows[i] == int(row)) return i;
    return -1;
}
int Sdw::frameColIndex(uint32_t col) {   // sdw_find_col_index (bus.c)
    for (int i = 0; i < 8; ++i) if (kCols[i] == int(col)) return i;
    return -1;
}

bool Sdw::scaleIndex(uint32_t mclk, uint32_t currDrFreq, uint8_t &base, uint8_t &index) {
    const uint32_t curr = currDrFreq >> 1;
    if (!mclk || !curr) return false;
    if (!(19200000 % mclk)) { mclk = 19200000; base = SCP_BASE_CLOCK_19200000_HZ; }
    else if (!(22579200 % mclk)) { mclk = 22579200; base = SCP_BASE_CLOCK_22579200_HZ; }
    else if (!(24576000 % mclk)) { mclk = 24576000; base = SCP_BASE_CLOCK_24576000_HZ; }
    else if (!(32000000 % mclk)) { mclk = 32000000; base = SCP_BASE_CLOCK_32000000_HZ; }
    else if (!(96000000 % mclk)) { mclk = 24000000; base = SCP_BASE_CLOCK_24000000_HZ; }
    else return false;
    if (mclk % curr) return false;
    const uint32_t scale = mclk / curr;
    unsigned i = 0;
    while ((2u << i) <= scale) ++i;   // ilog2
    if ((1u << i) != scale || i > 6) return false;
    index = uint8_t(i + 1);
    return true;
}

SoundWireLink::SoundWireLink(Mmio &mmio, Delay &delay, Executor &executor, const ControllerReport &controller,
                             unsigned link, const LinkProperties &props)
    : mmio_(mmio), delay_(delay), exec_(executor), hda_(controller), link_(link), props_(props) {
    if (hda_.soundWire >= 0)
        mlBase_ = hda_.capML + Hda::ML_BASE + Hda::ML_INTERVAL * unsigned(hda_.soundWire);
    cdns_ = ipBase(link);
    vs_ = vsBase(link);
    // sdw_bus_master_add (bus.c:115-124): device numbers 0 (enumeration), 12, 13
    // (groups), 14 (manager) and 15 (broadcast) are never assigned.
    assigned_ = uint16_t((1u << ENUM_DEV_NUM) | (1u << 12) | (1u << 13) | (1u << 14) | (1u << 15));
    // bus.c:160-161: the bus starts at the highest clock.
    config_.mclk = props.mclkFreq;
    config_.maxClock = props.maxClockFreq;
    config_.currDrFreq = props.maxClockFreq * DOUBLE_RATE_FACTOR;
    bus_.currDrFreq = config_.currDrFreq;
}

void SoundWireLink::addPeripheral(uint64_t adr, const ClockStopProps &clockStop) {
    // find_slave (slave.c:113-134): only peripherals on this link.
    if (((adr >> 48) & 0xf) != link_ || peripheralCount_ >= kMaxPeripherals) return;
    Peripheral &p = peripherals_[peripheralCount_++];
    p.id = slaveIdFromAddress(adr);
    p.clockStop = clockStop;
    if (!p.clockStop.timeout) p.clockStop.timeout = CLK_STOP_DISCO_TIMEOUT;   // sdw_drv_probe (bus_type.c:134-135)
    // sdw_acpi_find_one (slave.c:166-205): the unique ID is ignored unless
    // another entry has the same version, manufacturer, part and class.
    bool duplicate = false;
    for (unsigned i = 0; i + 1 < peripheralCount_; ++i) {
        SlaveId &o = peripherals_[i].id;
        if (o.version == p.id.version && o.mfg == p.id.mfg && o.part == p.id.part && o.classId == p.id.classId)
            duplicate = true;
    }
    if (!duplicate) p.id.unique = IGNORED_UNIQUE_ID;
}

// --- controller interrupt -----------------------------------------------------

void SoundWireLink::enableControllerInterrupts() {
    // hda_dsp_ctrl_init_chip (hda-ctrl.c:262-270): clear INTSTS, then CIE and GIE.
    mmio_.write32(HDA_INTSTS, HDA_INT_CTRL_EN | HDA_INT_ALL_STREAM);
    const uint32_t v = mmio_.read32(HDA_INTCTL);
    mmio_.write32(HDA_INTCTL, v | HDA_INT_CTRL_EN | HDA_INT_GLOBAL_EN);
    irqOff_ = false;
}

// Audio A8b, before the power-down's bus and controller steps: CIE and GIE off
// (hda_dsp_ctrl_stop_chip, hda-ctrl.c:316-318; suspendController then runs the
// whole of it), and from here neither handler touches the controller: an
// interrupt already on its way to thread() must not set GIE again on a
// controller that is being reset.
void SoundWireLink::disableControllerInterrupts() {
    irqOff_ = true;
    const uint32_t v = mmio_.read32(HDA_INTCTL);
    mmio_.write32(HDA_INTCTL, v & ~(HDA_INT_CTRL_EN | HDA_INT_GLOBAL_EN));
}

// hda_dsp_interrupt_handler (hda.c:688-708)
bool SoundWireLink::primary() {
    if (irqOff_) return false;
    if (!(mmio_.read32(HDA_INTSTS) & HDA_INTSTS_GIS)) return false;
    const uint32_t v = mmio_.read32(HDA_INTCTL);
    mmio_.write32(HDA_INTCTL, v & ~HDA_INT_GLOBAL_EN);
    return true;
}

// hda_dsp_interrupt_thread (hda.c:711-750). No stream interrupt is enabled and
// DSP-less mode has no IPC; the wake path (hda.c:738-741, lnl.c:135-149) only
// clears STATESTS for the LSDIID bits of wake-capable peripherals, and the RT1320
// is not one (intel_auxdevice.c:47-77, rt1320-sdw.c:1139-1140), so it has nothing
// to clear here.
void SoundWireLink::thread() {
    if (irqOff_) return;   // Audio A8b: delivered after the power-down began
    // lnl_dsp_check_sdw_irq -> hdac_bus_eml_check_interrupt (lnl.c:121-126, hda-mlink.c:536-552)
    if (client_) client_->streamInterrupt();                      // hda_dsp_stream_threaded_handler (hda.c:719)
    if (captureClient_) captureClient_->streamInterrupt();
    if (mlBase_ && (mlRead(ML_LCTL) & LCTL_INTSTS)) cdnsIrq();   // sdw_intel_thread (intel_init.c:143-151)
    const uint32_t v = mmio_.read32(HDA_INTCTL);
    mmio_.write32(HDA_INTCTL, v | HDA_INT_GLOBAL_EN);
}

uint16_t SoundWireLink::setOutputStreamValid(uint8_t tag, bool enabled) {
    // snd_hdac_ext_bus_link_{set,clear}_stream_id (hda/core/ext/controller.c).
    const uint32_t offset = mlBase_ + Hda::ML_LOSIDV;
    const uint16_t bit = uint16_t(1u << tag);
    const uint16_t old = mmio_.read16(offset);
    const uint16_t value = enabled ? uint16_t(old | bit) : uint16_t(old & ~bit);
    if (value == old) return old;
    mmio_.write16(offset, value);
    return mmio_.read16(offset);
}

// --- link power (intel_link_power_up, intel_ace2x.c:533-601) ----------------------

bool SoundWireLink::powerUp() {
    const uint32_t mclk = props_.mclkFreq;
    if (mclk % 6000000) {                                      // :543-554
        if (mclk % 2400000) {
            config_.syncprd = SYNCPRD_24_576;
            config_.clockSource = MLCS_CARDINAL;
        } else {
            config_.syncprd = SYNCPRD_38_4;
            config_.clockSource = MLCS_XTAL;
        }
    } else {
        config_.syncprd = SYNCPRD_96;
        config_.clockSource = MLCS_AUDIO_PLL;
    }
    const uint32_t lcap = hda_.links[hda_.soundWire].lcap;
    const bool lss = lcap & LCAP_LSS, intc = lcap & LCAP_INTC;   // hdaml_lnk_enum (hda-mlink.c:136-138)

    // hdac_bus_eml_sdw_power_up_unlocked -> hdaml_link_init (hda-mlink.c:227-238)
    // and check_sublink_power (:202-225). The per-sublink reference count is 0:
    // this driver powers the sublink up once.
    const uint32_t lctl = mlRead(ML_LCTL);
    mlWrite(ML_LCTL, lctl | (1u << (LCTL_SPA_SHIFT + link_)));
    const uint32_t cpa = 1u << (LCTL_CPA_SHIFT + link_);
    delay_.sleep(ML_POLL_MIN_US, ML_POLL_MIN_US + ML_POLL_SLACK_US);
    bool powered = false;
    for (unsigned retry = ML_POLL_RETRY; retry && !powered; --retry) {
        ++counters_.powerPolls;
        if (mlRead(ML_LCTL) & cpa) { powered = true; break; }
        delay_.sleep(ML_POLL_MIN_US, ML_POLL_MIN_US + ML_POLL_SLACK_US);
    }
    if (!powered) {
        status_ = LinkStatus::PowerUp;
        return false;
    }

    // intel_shim_vs_set_clock_source (intel_ace2x.c:475-487)
    const uint32_t lvsctl = mmio_.read32(vs_ + VS_LVSCTL);
    config_.lvsctl = (lvsctl & ~LVSCTL_MLCS_MASK) | (config_.clockSource << LVSCTL_MLCS_SHIFT);
    mmio_.write32(vs_ + VS_LVSCTL, config_.lvsctl);

    // First link up (shim_mask 0, :566-588): SYNCPRD with SYNCPU, wait for SYNCPU
    // to clear, then the link interrupt. hdac_bus_eml_*: skipped without LSS or INTC
    // (hda-mlink.c:499-515, 554-602).
    if (lss) {
        const uint32_t lsync = mlRead(ML_LSYNC);                // hdaml_link_set_syncprd (:294-309)
        mlWrite(ML_LSYNC, (lsync & ~LSYNC_SYNCPRD) | (config_.syncprd & LSYNC_SYNCPRD) | LSYNC_SYNCPU);
        bool cleared = false;                                    // hdaml_wait_bit (:276-292)
        for (unsigned timeout = ML_POLL_RETRY; timeout; --timeout) {
            ++counters_.syncPolls;
            if (!(mlRead(ML_LSYNC) & LSYNC_SYNCPU)) { cleared = true; break; }
            delay_.sleep(ML_POLL_MIN_US, ML_POLL_MIN_US + ML_POLL_SLACK_US);
        }
        if (!cleared) {
            status_ = LinkStatus::SyncPu;
            return false;
        }
    }
    if (intc) {                                                  // hdaml_link_enable_interrupt (:254-265)
        const uint32_t v = mlRead(ML_LCTL);
        mlWrite(ML_LCTL, v | LCTL_INTEN);
    }
    linkUp_ = true;                                              // :592
    shimVsInit();                                                // :594
    config_.lctl = mlRead(ML_LCTL);
    config_.lsync = mlRead(ML_LSYNC);
    return true;
}

// intel_shim_vs_init (intel_ace2x.c:433-473)
void SoundWireLink::shimVsInit() {
    uint16_t act = mmio_.read16(vs_ + VS_ACTMCTL);
    auto replace = [&act](uint16_t mask, uint16_t value) {
        unsigned shift = 0;
        while (!((mask >> shift) & 1)) ++shift;
        act = uint16_t((act & ~mask) | ((value << shift) & mask));
    };
    replace(ACTMCTL_CLDE, props_.clde);
    replace(ACTMCTL_DOAISE2, props_.doaise2);
    replace(ACTMCTL_DODSE2, props_.dodse2);
    replace(ACTMCTL_CLDS, props_.clds);
    replace(ACTMCTL_CLSS, props_.clss);
    replace(ACTMCTL_DOAISE, props_.doaise);
    replace(ACTMCTL_DOAIS, props_.doais);
    replace(ACTMCTL_DODSE, props_.dodse);
    replace(ACTMCTL_DODS, props_.dods);
    act |= ACTMCTL_DACTQE;
    mmio_.write16(vs_ + VS_ACTMCTL, act);
    config_.actmctl = act;
    delay_.sleep(10, 15);
}

// --- Cadence -----------------------------------------------------------------

// cdns_set_wait (cadence_master.c:241-257)
bool SoundWireLink::setWait(uint32_t offset, uint32_t mask, uint32_t value) {
    for (unsigned timeout = SET_WAIT_POLLS; timeout; --timeout) {
        if ((readl(offset) & mask) == value) return true;
        delay_.sleep(SET_WAIT_MIN_US, SET_WAIT_MAX_US);
    }
    return false;
}

// cdns_config_update (cadence_master.c:271-286) with cdns_clear_bit (:259-265)
LinkStatus SoundWireLink::configUpdate() {
    if (readl(MCP_STAT) & STAT_CLK_STOP) return LinkStatus::ClockStop;   // sdw_cdns_is_clock_stop (:1678-1681)
    writel(MCP_CONFIG_UPDATE, CONFIG_UPDATE_BIT);
    return setWait(MCP_CONFIG_UPDATE, CONFIG_UPDATE_BIT, 0) ? LinkStatus::Ok : LinkStatus::ConfigUpdate;
}

// sdw_cdns_check_self_clearing_bits (cadence_master.c:1116-1162): Linux logs
// each bit still set; the bits are kept for the report.
void SoundWireLink::checkSelfClearingBits(bool initialDelay, unsigned resetIterations) {
    if (initialDelay) delay_.sleep(1000, 1500);
    if (readl(IP_OFFSET + IP_MCP_CONTROL) & IP_CONTROL_SW_RST) counters_.selfClearing |= 1u << 0;
    uint32_t control = readl(MCP_CONTROL);
    if (control & CONTROL_CMD_RST) counters_.selfClearing |= 1u << 1;
    if (control & CONTROL_SOFT_RST) counters_.selfClearing |= 1u << 2;
    if (control & CONTROL_CLK_STOP_CLR) counters_.selfClearing |= 1u << 3;
    if (readl(MCP_CONFIG_UPDATE) & CONFIG_UPDATE_BIT) counters_.selfClearing |= 1u << 4;
    unsigned i = 0;
    while (control & CONTROL_HW_RST) {
        if (i == resetIterations) {
            counters_.selfClearing |= 1u << 5;
            break;
        }
        ++i;
        ++counters_.hwResetPolls;
        delay_.sleep(1000, 1500);
        control = readl(MCP_CONTROL);
    }
}

// sdw_intel_sync_arm / sync_go (intel_ace2x.c:634-667, hda-mlink.c:316-334)
void SoundWireLink::syncArm() {
    if (!(hda_.links[hda_.soundWire].lcap & LCAP_LSS)) return;
    const uint32_t v = mlRead(ML_LSYNC);
    mlWrite(ML_LSYNC, v | (1u << (LSYNC_CMDSYNC_SHIFT + link_)));
}
void SoundWireLink::syncGo() {
    if (!(hda_.links[hda_.soundWire].lcap & LCAP_LSS)) return;
    const uint32_t v = mlRead(ML_LSYNC);
    mlWrite(ML_LSYNC, v | LSYNC_SYNCGO);
}

// sdw_cdns_enable_interrupt(cdns, true) (cadence_master.c:1209-1273). Data ports
// run in normal mode, so DPINT stays off (:1226-1227).
void SoundWireLink::enableInterrupt() {
    const uint32_t mask = INT_SLAVE_MASK | INT_CTRL_CLASH | INT_DATA_CLASH | INT_PARITY | INT_RX_WL | INT_IRQ;
    uint32_t s = readl(MCP_SLAVE_INTSTAT0);
    writel(MCP_SLAVE_INTSTAT0, s);
    s = readl(MCP_SLAVE_INTSTAT1);
    writel(MCP_SLAVE_INTSTAT1, s);
    interruptEnabled_ = true;
    statusCancelled_ = false;
    writel(MCP_SLAVE_INTMASK0, SLAVE_INTMASK0_MASK);
    writel(MCP_SLAVE_INTMASK1, SLAVE_INTMASK1_MASK);
    writel(MCP_INTMASK, mask);
    config_.intMask = mask;
}

// intel_start_bus (intel_bus_common.c:12-73); multi_link is set (md_flags 0,
// intel_auxdevice.c:401-414), so sync arm and go bracket the configuration.
LinkStatus SoundWireLink::startBus() {
    // sdw_cdns_soft_reset (cadence_master.c:1406-1425)
    updatel(MCP_CONTROL, CONTROL_SOFT_RST, CONTROL_SOFT_RST);
    LinkStatus s = configUpdate();
    if (s != LinkStatus::Ok) return s;
    if (!setWait(MCP_CONTROL, CONTROL_SOFT_RST, 0)) return LinkStatus::SoftReset;

    syncArm();
    s = cdnsInit();
    if (s != LinkStatus::Ok) return s;
    return commitAndExitReset();
}

// sdw_cdns_init (cadence_master.c:1431-1490), cdns_init_clock_ctrl (:1353-1398).
// One step of a bus start (startBus, startBusAfterReset), between sync arm and
// the configuration's commit.
LinkStatus SoundWireLink::cdnsInit() {
    if (!props_.defaultFrameRate || !props_.defaultRow) return LinkStatus::FrameShape;
    // Linux divides by curr_dr_freq without a check; a zero max clock would
    // divide by zero in the kernel, so it is refused here.
    if (!config_.currDrFreq) return LinkStatus::FrameShape;
    config_.divider = props_.mclkFreq * DOUBLE_RATE_FACTOR / config_.currDrFreq - 1;
    updatel(MCP_CLK_CTRL0, CLK_MCLKD_MASK, config_.divider);
    updatel(MCP_CLK_CTRL1, CLK_MCLKD_MASK, config_.divider);
    config_.row = props_.defaultRow;
    config_.col = config_.currDrFreq / props_.defaultFrameRate / props_.defaultRow;   // :1380-1381
    config_.frameShape = (rowIndex(config_.row) << FRAME_SHAPE_ROW_SHIFT) | colIndex(config_.col);
    writel(MCP_FRAME_SHAPE_INIT, config_.frameShape);
    bus_.currDrFreq = config_.currDrFreq;
    bus_.row = config_.row;
    bus_.col = config_.col;
    config_.sspInterval = props_.defaultFrameRate / GSYNC_HZ;
    writel(MCP_SSP_CTRL0, config_.sspInterval);
    writel(MCP_SSP_CTRL1, config_.sspInterval);
    checkSelfClearingBits(false, 0);
    msgCount_ = readl(MCP_FIFOLEVEL);
    updatel(MCP_CONTROL, CONTROL_CMD_RST, CONTROL_CMD_RST);
    updatel(IP_OFFSET + IP_MCP_CONTROL, IP_CONTROL_CMD_ACCEPT, IP_CONTROL_CMD_ACCEPT);
    updatel(IP_OFFSET + IP_MCP_CONTROL, IP_CONTROL_BLOCK_WAKEUP, 0);
    uint32_t v = readl(MCP_CONFIG);
    writel(MCP_CONFIG, v & ~MCP_CONFIG_BUS_REL);
    v = readl(IP_OFFSET + IP_MCP_CONFIG);
    v = (v & ~IP_CONFIG_OP) | IP_CONFIG_OP_NORMAL;
    v &= ~(IP_CONFIG_CMD | IP_CONFIG_SNIFFER);
    v |= IP_CONFIG_MMASTER;
    writel(IP_OFFSET + IP_MCP_CONFIG, v);
    return LinkStatus::Ok;
}

// The end of a bus start that resets the bus, the same calls in intel_start_bus
// (intel_bus_common.c:38-70) and intel_start_bus_after_reset (:132-164): the
// configuration committed between sync arm and sync go, the interrupts on, the
// bus reset of sdw_cdns_exit_reset, and the attach check 100 ms later.
LinkStatus SoundWireLink::commitAndExitReset() {
    writel(MCP_CONFIG_UPDATE, CONFIG_UPDATE_BIT);                // sdw_cdns_config_update (:292-297)
    syncGo();
    if (!setWait(MCP_CONFIG_UPDATE, CONFIG_UPDATE_BIT, 0)) return LinkStatus::ConfigUpdate;   // :303-308
    enableInterrupt();
    // sdw_cdns_exit_reset (:1172-1182)
    updatel(MCP_CONTROL, CONTROL_HW_RST, CONTROL_HW_RST);
    const LinkStatus s = configUpdate();
    if (s != LinkStatus::Ok) return s;
    scheduleAttachCheck();
    return LinkStatus::Ok;
}

// The last two calls of every bus start: sdw_cdns_check_self_clearing_bits with
// the 1 ms initial delay, then schedule_delayed_work(&cdns->attach_dwork, 100 ms)
// (intel_bus_common.c:66-70, 161-164, 197-200).
void SoundWireLink::scheduleAttachCheck() {
    checkSelfClearingBits(true, MASTER_RESET_ITERATIONS);
    config_.mcpConfig = readl(MCP_CONFIG);
    config_.mcpControl = readl(MCP_CONTROL);
    config_.ipMcpConfig = readl(IP_OFFSET + IP_MCP_CONFIG);
    config_.ipMcpControl = readl(IP_OFFSET + IP_MCP_CONTROL);
    config_.lsync = mlRead(ML_LSYNC);
    startUs_ = delay_.nowUs();
    attachAt_ = startUs_ + DELAYED_ENUMERATION_US;
    attachDue_ = true;
}

// --- Audio A8 -------------------------------------------------------------------

// sdw_cdns_enable_interrupt(cdns, false) (cadence_master.c:1209-1273): no status
// clear, the three masks 0. The status work runs under the same gate as this
// call, so none is running; one queued before it returns at once in
// statusWork (Linux's cancel_work_sync, :1263-1264).
void SoundWireLink::disableInterrupt() {
    interruptEnabled_ = false;
    writel(MCP_SLAVE_INTMASK0, 0);
    writel(MCP_SLAVE_INTMASK1, 0);
    writel(MCP_INTMASK, 0);
    config_.intMask = 0;
}

// intel_link_power_down (intel_ace2x.c:602-628): the last link down turns the
// link interrupt off (hdac_bus_eml_enable_interrupt_unlocked, hda-mlink.c:254-265,
// skipped without INTC as at power-up), then hdaml_link_shutdown (:240-252) clears
// SPA and check_sublink_power (:202-225) waits for CPA to clear.
bool SoundWireLink::powerDown() {
    linkUp_ = false;
    const uint32_t lcap = hda_.links[hda_.soundWire].lcap;
    if (lcap & LCAP_INTC) {
        const uint32_t v = mlRead(ML_LCTL);
        mlWrite(ML_LCTL, v & ~LCTL_INTEN);
    }
    const uint32_t lctl = mlRead(ML_LCTL);
    mlWrite(ML_LCTL, lctl & ~(1u << (LCTL_SPA_SHIFT + link_)));
    const uint32_t cpa = 1u << (LCTL_CPA_SHIFT + link_);
    delay_.sleep(ML_POLL_MIN_US, ML_POLL_MIN_US + ML_POLL_SLACK_US);
    for (unsigned retry = ML_POLL_RETRY; retry; --retry) {
        ++counters_.powerPolls;
        if (!(mlRead(ML_LCTL) & cpa)) return true;
        delay_.sleep(ML_POLL_MIN_US, ML_POLL_MIN_US + ML_POLL_SLACK_US);
    }
    return false;
}

// intel_shim_wake (intel_ace2x.c:499-531): WAKEEN without this sublink's LSDIID
// bits, then STATESTS written back with them (write 1 to clear).
void SoundWireLink::shimWake(bool enable) {
    const uint16_t lsdiid = hda_.links[hda_.soundWire].lsdiid[link_ < kMaxSublinks ? link_ : 0];
    uint16_t en = mmio_.read16(HDA_WAKEEN);
    if (enable) {
        mmio_.write16(HDA_WAKEEN, uint16_t(en | lsdiid));
        return;
    }
    mmio_.write16(HDA_WAKEEN, uint16_t(en & ~lsdiid));
    const uint16_t sts = mmio_.read16(HDA_STATESTS);
    mmio_.write16(HDA_STATESTS, uint16_t(sts | lsdiid));
}

// --- clock stop (a runtime suspend and resume of the link) -------------------------
//
// Linux's order for SDW_INTEL_CLK_STOP_BUS_RESET, which stopBus(true) and
// resumeBusRuntime follow:
//   suspend  intel_stop_bus: sdw_cdns_clock_stop (enterClockStop: slave
//            interrupts masked, BLOCK_WAKEUP, prepareClockStop, the ClockStopNow
//            broadcast, MCP_STAT), Cadence interrupts off, link power-down, WAKEEN.
//   resume   intel_resume_runtime: WAKEEN off, link power-up,
//            intel_start_bus_after_reset (startBusAfterReset: clockRestart, then
//            the bus reset, or exitClockStop when the IP kept its context).

uint32_t SoundWireLink::clockStopTimeout() const {   // bus->clk_stop_timeout (bus_type.c:137-138)
    uint32_t t = CLK_STOP_BUS_TIMEOUT;
    for (unsigned i = 0; i < peripheralCount_; ++i)
        if (peripherals_[i].clockStop.timeout > t) t = peripherals_[i].clockStop.timeout;
    return t;
}

// sdw_bus_wait_for_clk_prep_deprep (bus.c:1019-1048): SCP_Stat read from the
// broadcast address, where every attached peripheral's ClockStop_NotFinished is
// ORed, until it reads 0. Timeout when the bound passes first (Linux's
// -ETIMEDOUT); a failed read ends the wait with its own result.
Xfer SoundWireLink::waitClockStopPrepare(unsigned &polls) {
    for (uint32_t retry = clockStopTimeout(); retry; --retry) {
        uint8_t stat = 0;
        ++polls;
        const Xfer x = transfer(nullptr, BROADCAST_DEV_NUM, SCP_STAT, true, 1, &stat);
        if (x != Xfer::Ok) return x;
        if (!(stat & SCP_STAT_CLK_STP_NF)) return Xfer::Ok;
        delay_.sleep(CLK_STOP_POLL_MIN_US, CLK_STOP_POLL_MAX_US);
    }
    return Xfer::Timeout;
}

// sdw_bus_prep_clk_stop (bus.c:1057-1146), always for clock stop mode 0. A
// peripheral that is not simplified gets ClockStopPrepare in SCP_SystemCtrl, with
// WakeUpEnable when it is wake capable (sdw_slave_clk_stop_prepare, :982-1017);
// then one wait covers them all. Linux's pre- and post-prepare callbacks are the
// codec driver's ops->clk_stop, which the rt1320 driver does not define
// (rt1320_slave_ops, rt1320-sdw.c:3416-3420). Ignored (no ACK) is not a failure
// here: a peripheral that lost sync is skipped, and the caller treats an Ignored
// result as success.
Xfer SoundWireLink::prepareClockStop() {
    bool simple = true;
    for (unsigned i = 0; i < peripheralCount_; ++i) {
        Peripheral &p = peripherals_[i];
        if (!p.devNum || (p.status != SlaveStatus::Attached && p.status != SlaveStatus::Alert)) continue;
        if (p.clockStop.simple) continue;
        simple = false;
        ++clockStop_.prepared;
        const uint8_t v = uint8_t(SCP_SYSTEMCTRL_CLK_STP_PREP | (p.clockStop.wakeCapable ? SCP_SYSTEMCTRL_WAKE_UP_EN : 0));
        const Xfer x = write(p, SCP_SYSTEMCTRL, v);
        if (x != Xfer::Ok && x != Xfer::Ignored) return x;
    }
    return simple ? Xfer::Ok : waitClockStopPrepare(clockStop_.preparePolls);
}

// sdw_cdns_clock_stop(cdns, true) (cadence_master.c:1690-1769). The caller is
// stopBus. A result other than Ok leaves the clock running with the slave
// interrupts masked and BLOCK_WAKEUP set, as in Linux; stopBus powers the link
// down next either way.
LinkStatus SoundWireLink::enterClockStop() {
    checkSelfClearingBits(false, 0);                              // :1696
    if (readl(MCP_STAT) & STAT_CLK_STOP) return LinkStatus::Ok;   // :1699-1702
    // :1709. The status work runs under the same gate as this call, so none is
    // running; one that is queued must not run while the messages below sleep,
    // because it would unmask the slave interrupts again.
    statusCancelled_ = true;
    updatel(MCP_INTMASK, INT_SLAVE_MASK, 0);                      // cdns_enable_slave_interrupts(false) (:1716)
    updatel(IP_OFFSET + IP_MCP_CONTROL, IP_CONTROL_BLOCK_WAKEUP, IP_CONTROL_BLOCK_WAKEUP);   // :1723-1726
    for (unsigned i = 0; i < peripheralCount_; ++i) {            // :1728-1734
        const SlaveStatus st = peripherals_[i].status;
        if (st == SlaveStatus::Attached || st == SlaveStatus::Alert) clockStop_.peripheralPresent = true;
    }
    const LinkStatus s = configUpdate();                          // :1737
    if (s != LinkStatus::Ok) return s;
    if (clockStop_.peripheralPresent) {                           // :1744-1750
        clockStop_.prepare = prepareClockStop();
        if (clockStop_.prepare != Xfer::Ok && clockStop_.prepare != Xfer::Ignored) return LinkStatus::ClockStopPrepare;
    }
    // sdw_bus_clk_stop (bus.c:1157-1174): ClockStopNow to the broadcast address.
    // Attached peripherals ACK it; with none present nobody does, and that is not
    // an error (:1756-1760).
    uint8_t now = SCP_CTRL_CLK_STP_NOW;
    clockStop_.now = transfer(nullptr, BROADCAST_DEV_NUM, SCP_CTRL, false, 1, &now);
    if (clockStop_.now != Xfer::Ok && clockStop_.now != Xfer::Ignored && clockStop_.peripheralPresent)
        return LinkStatus::ClockStopNow;
    return setWait(MCP_STAT, STAT_CLK_STOP, STAT_CLK_STOP) ? LinkStatus::Ok : LinkStatus::ClockStopEnter;   // :1762-1766
}

LinkStatus SoundWireLink::stopBus(bool clockStop) {
    attachDue_ = false;   // cancel_delayed_work_sync(&cdns->attach_dwork) (:212)
    clockStop_ = ClockStopReport();
    if (clockStop) clockStop_.status = enterClockStop();   // :214-220
    disableInterrupt();   // :222
    const bool down = powerDown();   // :228
    // :234. WAKEEN is armed only behind a clock stop that succeeded, and Linux
    // returns before this call when the power-down failed (:229-232); the wake is
    // then left disabled here. The RT1320 is not wake capable, so nothing is
    // expected to latch in STATESTS; resumeBusRuntime's first step clears it.
    shimWake(down && clockStop_.status == LinkStatus::Ok);
    status_ = down ? LinkStatus::NotRun : LinkStatus::PowerDown;
    return down ? LinkStatus::Ok : LinkStatus::PowerDown;
}

// sdw_bus_exit_clk_stop (bus.c:1186-1256): the peripherals that got
// ClockStopPrepare have it cleared (SCP_SystemCtrl read, written back without
// the bit), then one wait covers them all. Linux only warns about a failure in
// here and goes on; the last one is kept for the report.
void SoundWireLink::exitClockStop() {
    bool simple = true;
    for (unsigned i = 0; i < peripheralCount_; ++i) {
        Peripheral &p = peripherals_[i];
        if (!p.devNum || (p.status != SlaveStatus::Attached && p.status != SlaveStatus::Alert)) continue;
        if (p.clockStop.simple) continue;
        simple = false;
        ++clockStop_.deprepared;
        uint8_t v = 0;
        Xfer x = read(p, SCP_SYSTEMCTRL, v);
        if (x == Xfer::Ok) x = write(p, SCP_SYSTEMCTRL, uint8_t(v & ~SCP_SYSTEMCTRL_CLK_STP_PREP));
        if (x != Xfer::Ok) clockStop_.deprepare = x;
    }
    if (simple) return;
    unsigned polls = 0;
    const Xfer x = waitClockStopPrepare(polls);
    if (x != Xfer::Ok) clockStop_.deprepare = x;
}

// sdw_cdns_clock_restart (cadence_master.c:1779-1824). BUSRESET: the IP was
// re-initialised and the caller resets the bus next; otherwise the bus resumes
// where the clock stop left it and the peripherals' prepare is cleared.
LinkStatus SoundWireLink::clockRestart(bool busReset) {
    updatel(MCP_INTMASK, INT_SLAVE_MASK, INT_SLAVE_MASK);        // cdns_enable_slave_interrupts(true) (:1784)
    // cdns_clear_bit (:259-265) writes the register, not the bit: MCP_CONTROL
    // holds CLK_STOP_CLR alone until it self-clears.
    writel(MCP_CONTROL, CONTROL_CLK_STOP_CLR);                   // :1786-1787
    if (!setWait(MCP_CONTROL, CONTROL_CLK_STOP_CLR, 0)) return LinkStatus::ClockStopExit;
    if (!setWait(MCP_STAT, STAT_CLK_STOP, 0)) return LinkStatus::ClockStopExit;   // :1793
    updatel(IP_OFFSET + IP_MCP_CONTROL, IP_CONTROL_BLOCK_WAKEUP, 0);   // :1799-1800
    updatel(IP_OFFSET + IP_MCP_CONTROL, IP_CONTROL_CMD_ACCEPT, IP_CONTROL_CMD_ACCEPT);   // :1802-1803
    if (busReset) return LinkStatus::Ok;
    updatel(IP_OFFSET + IP_MCP_CONFIG, IP_CONFIG_OP, IP_CONFIG_OP_NORMAL);   // :1808-1810
    const LinkStatus s = configUpdate();                         // :1812
    if (s != LinkStatus::Ok) return s;
    exitClockStop();                                             // :1818-1820
    return LinkStatus::Ok;
}

// sdw_clear_slave_status (bus.c:2029-2056): every peripheral that is not
// UNATTACHED becomes so and the codec driver is told (sdw_update_slave_status),
// which clears its hw_init (rt1320_update_status, rt1320-sdw.c:2535-2552). The
// initialisation completion is re-armed as sdw_modify_slave_status does (:946-947).
void SoundWireLink::clearSlaveStatus() {
    for (unsigned i = 0; i < peripheralCount_; ++i) {
        Peripheral &p = peripherals_[i];
        if (p.status == SlaveStatus::Unattached) continue;
        modifyStatus(p, SlaveStatus::Unattached);
        if (driver_) driver_->updateStatus(p, SlaveStatus::Unattached);
    }
    initialized_.done = false;
}

LinkStatus SoundWireLink::resumeBus() {
    if (!powerUp()) return status_;   // intel_resume :734 (sdw_intel_link_power_up)
    clearSlaveStatus();               // :744
    // The master and every peripheral restart in bank 0 after the bus reset, and
    // the software bank follows them. Linux keeps bus->params across a system
    // resume, which agrees only after an even number of bank switches.
    bus_.currBank = 0;
    bus_.nextBank = 1;
    lastAttachUs_ = 0;
    status_ = startBus();             // :746
    return status_;
}

// intel_start_bus_after_reset (intel_bus_common.c:75-167), called by
// resumeBusRuntime with the link powered up.
LinkStatus SoundWireLink::startBusAfterReset() {
    // :91. The power-down gates the IP unless another master of the same power
    // domain stayed active (Linux's comment, :84-90); a gated IP comes back with
    // MCP_STAT clear and needs the whole start.
    clockStop_.contextKept = readl(MCP_STAT) & STAT_CLK_STOP;
    if (clockStop_.contextKept) {
        enableInterrupt();                                       // :116
        const LinkStatus s = clockRestart(false);                // :123; the interrupts stay on when it fails
        if (s != LinkStatus::Ok) return s;
        scheduleAttachCheck();                                   // :161-164
        return LinkStatus::Ok;
    }
    clearSlaveStatus();                                          // :100-101
    // The master and every peripheral restart in bank 0 after the bus reset, and
    // the software bank follows them, as in resumeBus.
    bus_.currBank = 0;
    bus_.nextBank = 1;
    lastAttachUs_ = 0;
    syncArm();                                                   // :107-108
    // :113. Linux does not look at sdw_cdns_init's result here. Its only failure
    // is a frame property of 0, which startup refused before this could run.
    LinkStatus s = cdnsInit();
    if (s != LinkStatus::Ok) return s;
    s = clockRestart(true);                                      // :123
    if (s != LinkStatus::Ok) {
        disableInterrupt();                                      // :126-127
        return s;
    }
    return commitAndExitReset();                                 // :132-164
}

LinkStatus SoundWireLink::resumeBusRuntime() {
    shimWake(false);                  // intel_resume_runtime :792, "unconditionally disable WAKEEN interrupt"
    if (!powerUp()) return status_;   // :817
    status_ = startBusAfterReset();   // :823
    if (status_ != LinkStatus::Ok) powerDown();   // :824-827
    return status_;
}

LinkStatus SoundWireLink::startup() {
    // The ACE2 layout Linux hard-codes (intel_init.c:75-78) is what LEPTR
    // advertises for the SoundWire link; a different LEPTR would put these
    // fixed addresses into another block, so it is checked once here.
    if (hda_.soundWire < 0 || hda_.links[hda_.soundWire].offset != shimBase(0) ||
        link_ >= hda_.links[hda_.soundWire].sublinks) {
        status_ = LinkStatus::Layout;
        return status_;
    }
    if (!props_.enabled) {                                        // intel_link_startup (:393-398)
        status_ = LinkStatus::Disabled;
        return status_;
    }
    if (!powerUp()) return status_;
    status_ = startBus();
    return status_;
}

bool SoundWireLink::waitForInitialization(uint32_t timeoutUs) {
    const uint64_t end = delay_.nowUs() + timeoutUs;
    while (!initialized_.done) {
        const uint64_t now = delay_.nowUs();
        if (now >= end) break;
        uint64_t until = end;
        if (attachDue_ && attachAt_ < until) until = attachAt_ > now ? attachAt_ : now;
        if (until > now && exec_.wait(initialized_, uint32_t(until - now))) break;
        if (attachCheckDue()) attachCheck();
    }
    return initialized_.done;
}

// --- interrupt (sdw_cdns_irq, cadence_master.c:911-1003) ----------------------

void SoundWireLink::readResponse() {   // cdns_read_response (:602-622)
    unsigned n = readl(MCP_FIFOSTAT) & RX_FIFO_AVAIL;
    if (n > RESPONSE_BUF) n = RESPONSE_BUF;
    for (unsigned i = 0; i < n; ++i) response_[i] = readl(IP_OFFSET + IP_MCP_CMD_BASE + i * CMD_WORD_LEN);
}

void SoundWireLink::cdnsIrq() {
    if (!linkUp_) return;
    uint32_t s = readl(MCP_INTSTAT);
    if (s & INT_RESERVED) return;
    if (!(s & INT_IRQ)) return;
    ++counters_.interrupts;
    if (s & INT_RX_WL) {
        ++counters_.rxWatermark;
        readResponse();
        writel(MCP_INTSTAT, INT_RX_WL);   // clear before completing (:937-942)
        s &= ~INT_RX_WL;
        if (deferring_) {                 // defer->msg: the bank switch's write (:943-946)
            counters_.bankSwitchResponse = response_[0];
            exec_.complete(deferred_);
        } else {
            exec_.complete(tx_);
        }
    }
    if (s & INT_PARITY) ++counters_.parity;
    if (s & INT_CTRL_CLASH) ++counters_.controlClash;
    if (s & INT_DATA_CLASH) ++counters_.dataClash;
    if (s & (INT_PARITY | INT_CTRL_CLASH | INT_DATA_CLASH)) {
        if (client_) client_->busError(s);
        if (captureClient_) captureClient_->busError(s);
    }
    if (s & INT_SLAVE_MASK) {
        ++counters_.slaveInterrupts;
        updatel(MCP_INTMASK, INT_SLAVE_MASK, 0);
        s &= ~INT_SLAVE_MASK;
        if (interruptEnabled_) exec_.scheduleStatusWork();
    }
    writel(MCP_INTSTAT, s);
}

// --- bank switch (stream.c:754-966) -------------------------------------------

// do_bank_switch holds bus->msg_lock from before pre_bank_switch until the
// deferred response (stream.c:872-874, 931-939; multi_link is set for Intel,
// intel_auxdevice.c:402): no other message is on the bus while the FRAMECTRL
// write is pending, so the next response in the FIFO is that write's.
Xfer SoundWireLink::bankSwitch(uint8_t frameCtrl, uint32_t timeoutUs) {
    lockMessages();
    const Xfer r = bankSwitchLocked(frameCtrl, timeoutUs);
    unlockMessages();
    return r;
}

Xfer SoundWireLink::bankSwitchLocked(uint8_t frameCtrl, uint32_t timeoutUs) {
    // intel_pre_bank_switch (intel_bus_common.c:243-255)
    syncArm();
    // sdw_bank_switch (stream.c:754-827): FRAMECTRL of the next bank to the
    // broadcast address, ssp_sync, sent by cdns_xfer_msg_defer (cadence_master.c:
    // 796-812) as one command whose last word carries the SSP tag (:647-648).
    const uint16_t addr = uint16_t(bus_.nextBank ? SCP_FRAMECTRL_B1 : SCP_FRAMECTRL_B0);
    beginCommand();
    deferred_.done = false;
    deferring_ = true;
    if (msgCount_ != 1) {
        writel(MCP_FIFOLEVEL, 1);
        msgCount_ = 1;
    }
    writel(IP_OFFSET + IP_MCP_CMD_BASE, 1u << CMD_SSP_TAG_SHIFT | uint32_t(BROADCAST_DEV_NUM) << CMD_DEV_ADDR_SHIFT |
                                            CMD_WRITE << CMD_COMMAND_SHIFT | uint32_t(addr) << CMD_REG_ADDR_SHIFT |
                                            frameCtrl);
    ++counters_.commands;
    // intel_post_bank_switch (intel_bus_common.c:257-288): sync go only when the
    // CMDSYNC bits are armed (hdac_bus_eml_sdw_check_cmdsync_unlocked, hda-mlink.c:677-681).
    if (mlBase_ && (mlRead(ML_LSYNC) & (0xfu << LSYNC_CMDSYNC_SHIFT))) syncGo();
    const bool done = exec_.wait(deferred_, timeoutUs);
    deferring_ = false;
    if (!done) {   // "Controller Timed out on bank switch" (stream.c:840-843): the banks stay
        ++counters_.timeouts;
        ++counters_.bankSwitchTimeouts;
        rxStale_ = true;
        return Xfer::Timeout;
    }
    ++counters_.bankSwitches;
    bus_.currBank = uint8_t(!bus_.currBank);
    bus_.nextBank = uint8_t(!bus_.nextBank);
    return Xfer::Ok;
}

// --- commands ----------------------------------------------------------------

// cdns_fill_msg_resp (cadence_master.c:563-600)
Xfer SoundWireLink::fillResponse(unsigned count, uint8_t *buf, bool isRead) {
    bool nack = false, noAck = false;
    for (unsigned i = 0; i < count; ++i) {
        if (!(response_[i] & RESP_ACK)) noAck = true;
        if (response_[i] & RESP_NACK) nack = true;
    }
    if (nack) { ++counters_.nak; return Xfer::Nak; }
    if (noAck) { ++counters_.ignored; return Xfer::Ignored; }
    ++counters_.acked;
    if (isRead)
        for (unsigned i = 0; i < count; ++i) buf[i] = uint8_t(response_[i] >> RESP_RDATA_SHIFT);
    return Xfer::Ok;
}

// A response can be served after its command's wait gave up: the interrupt
// action runs under the gate, so a thread that keeps the gate delays it, and a
// timed-out bank switch's write answers when its SSP goes out. That completion
// and those words must not answer the next command: every later write would be
// judged on the previous command's ACK and every read return another command's
// data. So a command starts with tx_ not done, and after a timeout the commands
// that follow first empty the RX FIFO and clear a pending RX_WL, until the FIFO
// was found empty. Linux has the late completion too (tx_complete is satisfied
// by it, cadence_master.c:660-670, 943-948) but not its cause: its interrupt
// thread takes no driver lock, and msg_lock covers the bank switch.
void SoundWireLink::beginCommand() {
    tx_.done = false;
    if (!rxStale_) return;
    const unsigned n = readl(MCP_FIFOSTAT) & RX_FIFO_AVAIL;
    if (n) {
        counters_.staleResponses += n;
        readResponse();   // cdns_read_response, as the timeout's drain (:667-668)
    }
    writel(MCP_INTSTAT, INT_RX_WL);
    rxStale_ = n != 0;
}

// _cdns_xfer_msg (cadence_master.c:624-674), not deferred
Xfer SoundWireLink::xferWords(uint8_t devNum, uint32_t cmd, uint16_t addr, unsigned count, const uint8_t *wbuf,
                              uint8_t *rbuf) {
    beginCommand();
    if (msgCount_ != count) {
        writel(MCP_FIFOLEVEL, count);
        msgCount_ = count;
    }
    for (unsigned i = 0; i < count; ++i) {
        uint32_t data = uint32_t(devNum) << CMD_DEV_ADDR_SHIFT | cmd << CMD_COMMAND_SHIFT |
                        uint32_t(uint16_t(addr + i)) << CMD_REG_ADDR_SHIFT;
        if (cmd == CMD_WRITE) data |= wbuf[i];
        writel(IP_OFFSET + IP_MCP_CMD_BASE + i * CMD_WORD_LEN, data);   // SSP tag 0: no ssp_sync messages
        ++counters_.commands;
    }
    const bool done = exec_.wait(tx_, TX_TIMEOUT_US);
    tx_.done = false;
    if (!done) {
        ++counters_.timeouts;
        rxStale_ = true;
        readResponse();   // drain the RX FIFO (:667-668)
        return Xfer::Timeout;
    }
    return fillResponse(count, rbuf, cmd == CMD_READ);
}

// cdns_program_scp_addr (cadence_master.c:676-739)
Xfer SoundWireLink::programScpAddr(uint8_t devNum, uint8_t page1, uint8_t page2) {
    beginCommand();
    if (msgCount_ != SCP_RX_FIFOLEVEL) {
        writel(MCP_FIFOLEVEL, SCP_RX_FIFOLEVEL);
        msgCount_ = SCP_RX_FIFOLEVEL;
    }
    const uint32_t base = uint32_t(devNum) << CMD_DEV_ADDR_SHIFT | 0x3u << CMD_COMMAND_SHIFT;
    writel(IP_OFFSET + IP_MCP_CMD_BASE, base | SCP_ADDRPAGE1 << CMD_REG_ADDR_SHIFT | page1);
    writel(IP_OFFSET + IP_MCP_CMD_BASE + CMD_WORD_LEN, base | SCP_ADDRPAGE2 << CMD_REG_ADDR_SHIFT | page2);
    counters_.commands += 2;
    const bool done = exec_.wait(tx_, TX_TIMEOUT_US);
    tx_.done = false;
    if (!done) {   // no drain here (:705-711); the next command's beginCommand does it
        ++counters_.timeouts;
        rxStale_ = true;
        return Xfer::Timeout;
    }
    bool nack = false, noAck = false;
    for (unsigned i = 0; i < 2; ++i) {
        if (!(response_[i] & RESP_ACK)) {
            noAck = true;
            if (response_[i] & RESP_NACK) nack = true;
        }
    }
    if (nack) { ++counters_.nak; return Xfer::Nak; }
    if (noAck) { ++counters_.ignored; return Xfer::Ignored; }
    return Xfer::Ok;
}

// sdw_transfer's bus->msg_lock (bus.c:290-304): one message at a time, its page
// program and its data command together. Every caller holds the driver's gate,
// but a transfer's wait releases it, and the status work, the stop thread call,
// the audio engine's start and stop and setProperties are separate threads: the
// next one's page program must not land between this one's page program and its
// data command, nor its response be taken for this one's. A waiter sleeps on the
// gate until the message in flight is done; the message itself ends within
// TX_TIMEOUT_US (a bank switch, which holds the lock too, within its own timeout).
Xfer SoundWireLink::transfer(Peripheral *p, uint8_t devNum, uint32_t addr, bool isRead, unsigned count,
                             uint8_t *buf) {
    lockMessages();
    const Xfer r = transferLocked(p, devNum, addr, isRead, count, buf);
    unlockMessages();
    return r;
}

void SoundWireLink::lockMessages() {
    if (msgBusy_) {
        ++counters_.messageWaits;
        ++msgWaiters_;
        while (msgBusy_) {
            msgFree_.done = false;
            exec_.wait(msgFree_, TX_TIMEOUT_US);
        }
        --msgWaiters_;
        exec_.complete(msgTaken_);   // a thread in yieldBus goes on, behind this message
    }
    msgBusy_ = true;
}

void SoundWireLink::unlockMessages() {
    msgBusy_ = false;
    exec_.complete(msgFree_);
}

void SoundWireLink::yieldBus() {
    if (!msgWaiters_) return;
    ++counters_.busYields;
    // The waiters were woken when the last message ended and run as soon as
    // this thread sleeps; the first to take the bus ends the sleep.
    msgTaken_.done = false;
    exec_.wait(msgTaken_, TX_TIMEOUT_US);
}

void SoundWireLink::acquireBus() {
    if (!busLocked_) {
        busLocked_ = true;
        return;
    }
    ++counters_.busLockWaits;
    BusWaiter w;
    if (busTail_) busTail_->next = &w;
    else busHead_ = &w;
    busTail_ = &w;
    // The holder's releaseBus passes the lock on (busLocked_ stays set).
    while (!w.turn.done) exec_.wait(w.turn, TX_TIMEOUT_US);
}

void SoundWireLink::releaseBus() {
    BusWaiter *w = busHead_;
    if (!w) {
        busLocked_ = false;
        return;
    }
    busHead_ = w->next;
    if (!busHead_) busTail_ = nullptr;
    exec_.complete(w->turn);
}

// sdw_transfer (bus.c:294-344) of one message built by sdw_fill_msg (:361-409),
// sent by cdns_xfer_msg (cadence_master.c:770-793). Intel forces err_threshold
// to 0 (intel_auxdevice.c:375-378), so do_transfer (bus.c:234-250) tries once.
Xfer SoundWireLink::transferLocked(Peripheral *p, uint8_t devNum, uint32_t addr, bool isRead, unsigned count,
                                   uint8_t *buf) {
    bool page = false;
    uint8_t page1 = 0, page2 = 0;
    uint16_t addr16 = uint16_t(addr);
    if (addr >= REG_NO_PAGE) {
        if (addr >= REG_MAX) return Xfer::Invalid;
        // The RT1320 sets paging_support (rt1320-sdw.c:1087), so 0x8000-0xffff pages too.
        if (devNum == ENUM_DEV_NUM || devNum == 15 || !p) return Xfer::Invalid;
        page1 = uint8_t((addr & ADDRPAGE1_MASK) >> ADDRPAGE1_SHIFT);
        page2 = uint8_t((addr & ADDRPAGE2_MASK) >> ADDRPAGE2_SHIFT);
        addr16 = uint16_t(addr16 | 0x8000);
        page = true;
    }
    if (page) {
        // cdns_prep_msg (:741-768): a failed page write returns SDW_CMD_FAIL_OTHER
        // from cdns_xfer_msg, which find_response_code maps to -EIO.
        if (programScpAddr(devNum, page1, page2) != Xfer::Ok) return Xfer::PageFail;
    }
    const uint32_t cmd = isRead ? CMD_READ : CMD_WRITE;
    unsigned i = 0;
    for (; i < count / CMD_LEN; ++i) {
        const Xfer r = xferWords(devNum, cmd, uint16_t(addr16 + i * CMD_LEN), CMD_LEN, buf + i * CMD_LEN,
                                 buf + i * CMD_LEN);
        if (r != Xfer::Ok) return r;
    }
    if (!(count % CMD_LEN)) return Xfer::Ok;
    return xferWords(devNum, cmd, uint16_t(addr16 + i * CMD_LEN), count % CMD_LEN, buf + i * CMD_LEN,
                     buf + i * CMD_LEN);
}

Xfer SoundWireLink::read(Peripheral &p, uint32_t addr, uint8_t &value) {   // sdw_read_no_pm (bus.c:556-567)
    return transfer(&p, p.devNum, addr, true, 1, &value);
}

Xfer SoundWireLink::write(Peripheral &p, uint32_t addr, uint8_t value) {   // sdw_write_no_pm (bus.c:479-483)
    return transfer(&p, p.devNum, addr, false, 1, &value);
}

Xfer SoundWireLink::update(Peripheral &p, uint32_t addr, uint8_t mask, uint8_t value) {   // bus.c:569-581
    uint8_t tmp = 0;
    const Xfer r = read(p, addr, tmp);
    if (r != Xfer::Ok) return r;
    return write(p, addr, uint8_t((tmp & ~mask) | (value & mask)));
}

Xfer SoundWireLink::writeMbq(Peripheral &p, uint32_t reg, uint16_t value) {
    uint8_t hi = uint8_t(value >> 8), lo = uint8_t(value);
    lockMessages();
    Xfer r = transferLocked(&p, p.devNum, reg | SDCA_MBQ, false, 1, &hi);
    if (r == Xfer::Ok) r = transferLocked(&p, p.devNum, reg, false, 1, &lo);
    unlockMessages();
    return r;
}

Xfer SoundWireLink::readMbq(Peripheral &p, uint32_t reg, uint16_t &value) {
    uint8_t hi = 0, lo = 0;
    lockMessages();
    Xfer r = transferLocked(&p, p.devNum, reg, true, 1, &lo);
    if (r == Xfer::Ok) r = transferLocked(&p, p.devNum, reg | SDCA_MBQ, true, 1, &hi);
    unlockMessages();
    value = uint16_t(hi << 8 | lo);
    return r;
}

// --- peripheral status -----------------------------------------------------------

Peripheral *SoundWireLink::byDevNum(unsigned n) {   // sdw_get_slave (bus.c:699-709)
    for (unsigned i = 0; i < peripheralCount_; ++i)
        if (peripherals_[i].devNum == n) return &peripherals_[i];
    return nullptr;
}

Peripheral *SoundWireLink::attached() {
    for (unsigned i = 0; i < peripheralCount_; ++i)
        if (peripherals_[i].initialized) return &peripherals_[i];
    return nullptr;
}

void SoundWireLink::modifyStatus(Peripheral &p, SlaveStatus s) {   // sdw_modify_slave_status (bus.c:932-959)
    if (s == SlaveStatus::Unattached) {
        p.enumerated = false;
        p.initialized = false;
    } else if (s == SlaveStatus::Attached && p.status == SlaveStatus::Unattached) {
        p.enumerated = true;
    }
    p.status = s;
}

// sdw_program_device_num (bus.c:827-929) with sdw_assign_device_num (:752-795)
// and intel_get_device_num_ida (intel_auxdevice.c:265-279) for a peripheral that
// is not wake-capable: the first free number.
void SoundWireLink::programDeviceNumber(bool &programmed) {
    programmed = false;
    unsigned count = 0;
    Xfer r = Xfer::Ok;
    do {
        uint8_t buf[NUM_DEV_ID_REGISTERS] = {};
        ++counters_.deviceIdReads;
        r = transfer(nullptr, ENUM_DEV_NUM, SCP_DEVID_0, true, NUM_DEV_ID_REGISTERS, buf);
        if (r == Xfer::Ignored) return;   // end of device ID reads
        if (r != Xfer::Ok) return;
        const uint64_t addr = uint64_t(buf[5]) | uint64_t(buf[4]) << 8 | uint64_t(buf[3]) << 16 |
                              uint64_t(buf[2]) << 24 | uint64_t(buf[1]) << 32 | uint64_t(buf[0]) << 40;
        const SlaveId id = slaveIdFromAddress(addr);
        lastId_ = id;
        bool found = false;
        for (unsigned i = 0; i < peripheralCount_; ++i) {
            Peripheral &p = peripherals_[i];
            // sdw_compare_devid (bus.c:711-721)
            if (p.id.mfg != id.mfg || p.id.part != id.part || p.id.classId != id.classId ||
                (p.id.unique != IGNORED_UNIQUE_ID && p.id.unique != id.unique))
                continue;
            found = true;
            if (p.status != SlaveStatus::Unattached) return;   // :872-873
            if (!p.devNum && !p.devNumSticky) {
                unsigned bit = 0;
                while (bit < MAX_DEVICES && (assigned_ & (1u << bit))) ++bit;
                if (bit == MAX_DEVICES) return;
                assigned_ = uint16_t(assigned_ | (1u << bit));
                p.devNumSticky = uint8_t(bit);
            }
            p.devNum = 0;
            uint8_t number = p.devNumSticky;
            r = transfer(&p, ENUM_DEV_NUM, SCP_DEVNUMBER, false, 1, &number);
            if (r != Xfer::Ok) return;
            p.devNum = p.devNumSticky;
            // generic_new_peripheral_assigned (intel_auxdevice.c:126-153) programs
            // LSDIID only for wake-capable peripherals; the RT1320 is not one.
            programmed = true;
            break;
        }
        if (!found) unmatched_ = true;   // sdw_slave_add without a driver (:899-911)
        ++count;
    } while (r == Xfer::Ok && count < MAX_DEVICES * 2);
}

// sdw_slave_set_frequency (bus.c:1377-1417) and sdw_slave_get_scale_index (:1290-1363)
// for SDCA peripherals (class non-zero; the RT1320 driver sets no
// clock_reg_supported), then sdw_initialize_slave (:1419-1498) with the RT1320's
// properties: scp_int1_mask BUS_CLASH | PARITY, INVALID_INITIAL_PARITY, a DP0
// with no implementation-defined interrupts (rt1320-sdw.c:1084-1137).
bool SoundWireLink::initializeSlave(Peripheral &p) {
    Xfer r = Xfer::Ok;
    if (p.id.classId) {
        uint8_t base = 0, index = 0;
        if (!scaleIndex(config_.mclk, bus_.currDrFreq, base, index)) return false;
        if ((r = write(p, SCP_BUS_CLOCK_BASE, base)) != Xfer::Ok) { p.initResult = r; return false; }
        if ((r = write(p, SCP_BUSCLOCK_SCALE_B0, uint8_t(index))) != Xfer::Ok) { p.initResult = r; return false; }
        if ((r = write(p, SCP_BUSCLOCK_SCALE_B1, uint8_t(index))) != Xfer::Ok) { p.initResult = r; return false; }
        p.clockBase = base;
        p.clockScale = uint8_t(index);
    }
    // SDW_MASTER_QUIRKS_CLEAR_INITIAL_CLASH (intel_auxdevice.c:191-192, bus.c:1429-1445)
    uint8_t int1 = 0;
    if ((r = read(p, SCP_INT1, int1)) != Xfer::Ok) { p.initResult = r; return false; }
    p.initialInt1 = int1;
    if (int1 & SCP_INT1_BUS_CLASH)
        if ((r = write(p, SCP_INT1, SCP_INT1_BUS_CLASH)) != Xfer::Ok) { p.initResult = r; return false; }
    // CLEAR_INITIAL_PARITY is skipped: the RT1320 sets INVALID_INITIAL_PARITY (bus.c:1446-1447).
    const uint8_t int1Mask = SCP_INT1_BUS_CLASH | SCP_INT1_PARITY;
    if ((r = update(p, SCP_INTMASK1, int1Mask, int1Mask)) != Xfer::Ok) { p.initResult = r; return false; }
    const uint8_t dp0 = DP0_INT_PORT_READY | DP0_INT_BRA_FAILURE;
    if ((r = update(p, DP0_INTMASK, dp0, dp0)) != Xfer::Ok) { p.initResult = r; return false; }
    return true;
}

// sdw_handle_slave_alerts (bus.c:1645-1854) for what this stage enables: SCP_INT1
// parity and bus clash, acked with a write of the bits seen, and the recheck loop.
// Port interrupts are counted, not serviced: no data port is configured, and the
// DP0 sources enabled (PORT_READY, BRA_FAILURE) need a port prepare or BRA.
static constexpr uint32_t SCP_INTSTAT2 = 0x42, DP0_INT = 0x00;
static constexpr uint8_t SCP_INT1_IMPL_DEF = 1u << 2, SCP_INT1_PORT0_3 = 0xfu << 3, SCP_INT1_SCP2_CASCADE = 1u << 7,
                         DP0_SDCA_CASCADE = 1u << 3;
static constexpr unsigned READ_INTR_CLEAR_RETRY = 10;   // bus.h:194

void SoundWireLink::handleSlaveStatus(const SlaveStatus *status) {   // sdw_handle_slave_status (bus.c:1881-2028)
    for (unsigned i = 1; i <= MAX_DEVICES; ++i) {
        if (!(assigned_ & (1u << i))) continue;
        Peripheral *p = byDevNum(i);
        if (!p) continue;
        if (status[i] == SlaveStatus::Unattached && p->status != SlaveStatus::Unattached) {
            modifyStatus(*p, SlaveStatus::Unattached);
            if (driver_) driver_->updateStatus(*p, SlaveStatus::Unattached);
        }
    }
    if (status[0] == SlaveStatus::Attached) {
        bool programmed = false;
        programDeviceNumber(programmed);
        if (programmed) return;
    }
    for (unsigned i = 1; i <= MAX_DEVICES; ++i) {
        if (!(assigned_ & (1u << i))) continue;
        Peripheral *p = byDevNum(i);
        if (!p) continue;
        bool initializing = false;
        switch (status[i]) {
        case SlaveStatus::Unattached:
            if (p->status == SlaveStatus::Unattached) break;
            modifyStatus(*p, SlaveStatus::Unattached);
            break;
        case SlaveStatus::Alert: {
            if (p->status != SlaveStatus::Attached && p->status != SlaveStatus::Alert) continue;
            modifyStatus(*p, SlaveStatus::Alert);
            ++counters_.alerts;
            uint8_t buf = 0, buf2[2] = {}, dp0 = 0;
            if (read(*p, SCP_INT1, buf) != Xfer::Ok) break;
            if (transfer(p, p->devNum, SCP_INTSTAT2, true, 2, buf2) != Xfer::Ok) break;
            if (p->id.classId && read(*p, DP0_INT, dp0) != Xfer::Ok) break;
            unsigned count = 0;
            bool stat = false;
            do {
                uint8_t clear = 0;
                if (buf & SCP_INT1_PARITY) { ++counters_.peripheralParity; clear |= SCP_INT1_PARITY; }
                if (buf & SCP_INT1_BUS_CLASH) { ++counters_.peripheralBusClash; clear |= SCP_INT1_BUS_CLASH; }
                if (buf & SCP_INT1_IMPL_DEF) clear |= SCP_INT1_IMPL_DEF;
                if ((buf & (SCP_INT1_PORT0_3 | SCP_INT1_SCP2_CASCADE)) || buf2[0] || buf2[1]) ++counters_.portAlerts;
                if (write(*p, SCP_INT1, clear) != Xfer::Ok) break;
                if (read(*p, SCP_INT1, buf) != Xfer::Ok) break;
                if (transfer(p, p->devNum, SCP_INTSTAT2, true, 2, buf2) != Xfer::Ok) break;
                if (p->id.classId && read(*p, DP0_INT, dp0) != Xfer::Ok) break;
                stat = buf || buf2[0] || buf2[1] || (dp0 & DP0_SDCA_CASCADE);
                ++count;
            } while (stat && count < READ_INTR_CLEAR_RETRY);
            break;
        }
        case SlaveStatus::Attached: {
            if (p->status == SlaveStatus::Attached) break;
            const SlaveStatus prev = p->status;
            modifyStatus(*p, SlaveStatus::Attached);
            if (prev == SlaveStatus::Alert) break;
            initializing = true;
            if (!initializeSlave(*p)) p->initFailed = true;
            break;
        }
        default:
            break;
        }
        if (driver_) driver_->updateStatus(*p, status[i]);
        if (initializing) {
            p->initialized = true;
            lastAttachUs_ = delay_.nowUs() - startUs_;
            if (!attachUs_) attachUs_ = lastAttachUs_;
            exec_.complete(initialized_);   // complete_all(&slave->initialization_complete)
        }
    }
}

// cdns_update_slave_status (cadence_master.c:827-909)
void SoundWireLink::updateSlaveStatus(uint64_t slaveIntstat) {
    SlaveStatus status[MAX_DEVICES + 1];
    bool isSlave = false;
    for (unsigned i = 0; i <= MAX_DEVICES; ++i) {
        const uint32_t mask = uint32_t(slaveIntstat >> (i * SLAVE_STATUS_NUM)) & SLAVE_STATUS_BITS;
        unsigned set = 0;
        status[i] = SlaveStatus::Unattached;
        if (mask) {
            isSlave = true;
            if (mask & SLAVE_INTSTAT_RESERVED) { status[i] = SlaveStatus::Reserved; ++set; }
            if (mask & SLAVE_INTSTAT_ATTACHED) { status[i] = SlaveStatus::Attached; ++set; }
            if (mask & SLAVE_INTSTAT_ALERT) { status[i] = SlaveStatus::Alert; ++set; }
            if (mask & SLAVE_INTSTAT_NPRESENT) { status[i] = SlaveStatus::Unattached; ++set; }
        }
        if (set != 1) status[i] = SlaveStatus((readl(MCP_SLAVE_STAT) >> (i * 2)) & 0x3);
    }
    if (isSlave) handleSlaveStatus(status);
}

void SoundWireLink::statusWork() {
    // Queued before disableInterrupt/powerDown (the power-down's gated action):
    // the link is off and the controller in reset, so touch nothing, as cdnsIrq.
    if (!linkUp_ || !interruptEnabled_ || statusCancelled_) return;
    // status_update_lock: a second request while one runs is run after it.
    if (statusRunning_) {
        statusAgain_ = true;
        return;
    }
    statusRunning_ = true;
    do {
        statusAgain_ = false;
        ++counters_.statusWork;
        writel(MCP_INTSTAT, INT_SLAVE_MASK);
        const uint32_t s0 = readl(MCP_SLAVE_INTSTAT0);
        const uint32_t s1 = readl(MCP_SLAVE_INTSTAT1);
        writel(MCP_SLAVE_INTSTAT0, s0);
        writel(MCP_SLAVE_INTSTAT1, s1);
        uint64_t intstat = uint64_t(s1) << 32 | s0;
        unsigned retry = 0;
        for (;;) {
            updateSlaveStatus(intstat);
            const uint32_t dev0 = readl(MCP_SLAVE_STAT) & 3;
            if (dev0 != uint32_t(SlaveStatus::Attached) || retry++ >= MAX_DEVICES) break;
            intstat = SLAVE_INTSTAT_ATTACHED;
        }
        updatel(MCP_INTMASK, INT_SLAVE_MASK, INT_SLAVE_MASK);
        if (attachPending_) {
            attachPending_ = false;
            attachCheckLocked();
        }
    } while (statusAgain_);
    statusRunning_ = false;
}

void SoundWireLink::attachCheck() {
    attachDue_ = false;
    if (statusRunning_) {   // status_update_lock held by the status work
        attachPending_ = true;
        return;
    }
    statusRunning_ = true;
    attachCheckLocked();
    statusRunning_ = false;
    // A status work that came meanwhile found the lock taken and left its request
    // (Linux's blocks on status_update_lock, cadence_master.c:897-899, 1024-1026,
    // and runs when the check is done). It handles what the check's own writes
    // raised (the part attaching under its new device number) and unmasks
    // INT_SLAVE_MASK, which cdnsIrq masked for it.
    if (statusAgain_) {
        statusAgain_ = false;
        statusWork();
    }
}

void SoundWireLink::attachCheckLocked() {
    ++counters_.attachCheck;
    uint32_t val = readl(MCP_SLAVE_STAT);
    SlaveStatus status[MAX_DEVICES + 1];
    for (unsigned i = 0; i <= MAX_DEVICES; ++i) {
        status[i] = SlaveStatus(val & 0x3);
        val >>= 2;
    }
    handleSlaveStatus(status);
}

}  // namespace BigSurfAudio
