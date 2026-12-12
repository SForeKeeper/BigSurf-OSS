// SPDX-License-Identifier: BSD-3-Clause
#include "SdwStream.hpp"

namespace BigSurfAudio {

using namespace Sdw;

const char *stateName(SdwState s) {
    switch (s) {
    case SdwState::Allocated: return "allocated";
    case SdwState::Configured: return "configured";
    case SdwState::Prepared: return "prepared";
    case SdwState::Enabled: return "enabled";
    case SdwState::Disabled: return "disabled";
    case SdwState::Deprepared: return "deprepared";
    }
    return "unknown";
}

namespace {
// rt1320_bus_config (rt1320-sdw.c:3380-3405): RT1320_CLK_FREQ_* are the SCP base values.
struct ClockWrite { uint32_t addr; uint8_t value; };
constexpr ClockWrite kClock19M2[] = {{0xc600, 0x04}, {0xc601, 0x83}, {0xc602, 0x1f}, {0xc603, 0x40}};
constexpr ClockWrite kClock24M576[] = {{0xc600, 0x07}, {0xc601, 0x80}, {0xc602, 0x0f}, {0xc603, 0x40}};
unsigned popcount(uint32_t v) { unsigned n = 0; for (; v; v &= v - 1) ++n; return n; }
// bus->bus_lock for one stream operation (sdw_acquire_bus_lock, stream.c:1440-1471).
struct BusLock {
    SoundWireLink &link;
    explicit BusLock(SoundWireLink &l) : link(l) { link.acquireBus(); }
    ~BusLock() { link.releaseBus(); }
};
}  // namespace

SdwStream::SdwStream(SoundWireLink &link, const LinkProperties &props, unsigned masterPort, uint32_t rate,
                     unsigned channels, unsigned bps, SdwDir dir)
    : link_(link), props_(props), rate_(rate), channels_(channels), bps_(bps), dir_(dir), defaultCol_(0) {
    master_.num = masterPort;
    master_.chMask = uint8_t((1u << channels) - 1);   // pconfig->ch_mask (intel_ace2x.c:779)
    master_.bps = bps;
}

void SdwStream::addSlavePort(unsigned num, uint8_t chMask) {
    if (slaveCount_ >= kMaxPorts) return;
    slaves_[slaveCount_].num = num;
    slaves_[slaveCount_].chMask = chMask;
    slaves_[slaveCount_].bps = bps_;
    ++slaveCount_;
    slaveChannels_ += popcount(chMask);
}

bool SdwStream::fail(Xfer r, const char *step, uint32_t addr) {
    if (r == Xfer::Ok) return false;
    if (report_.result == Xfer::Ok) {
        report_.result = r;
        report_.failedStep = step;
        report_.failedAddress = addr;
    }
    return true;
}

bool SdwStream::configure() {
    const BusLock lock(link_);   // sdw_stream_add_master (:2022)
    if (!link_.addStream(this)) return false;
    // RX: DIRN, TEST_FAILED only outside normal data mode, no BULK_ENABLE.
    // TX: none of them; BULK_ENABLE only on PDI 0 and 1 (cadence_master.c:1931-1937).
    const uint32_t portctrl = CDNS_PORTCTRL + master_.num * CDNS_PORT_OFFSET;
    const uint32_t value = dir_ == SdwDir::Rx ? PORTCTRL_DIRN : (master_.num <= 1 ? PORTCTRL_BULK_ENABLE : 0);
    link_.cdnsUpdate(portctrl, PORTCTRL_DIRN | PORTCTRL_TEST_FAILED | PORTCTRL_BULK_ENABLE, value);
    const uint32_t pdi = (master_.num == 1 ? 0 : master_.num) | PDI_CONFIG_SOFT_RESET |
                         ((1u << channels_) - 1) << PDI_CONFIG_CHANNEL_SHIFT;
    link_.cdnsWrite(cdnsPdiConfig(master_.num), pdi);
    report_.masterWrites += 2;
    state_ = SdwState::Configured;
    return true;
}

// sdw_compute_bus_params (generic_bandwidth_allocation.c:540-660). Clock scaling
// needs every peripheral of the stream to support it (class non-zero or
// clock_reg_supported, bus.c:814-825); without it only clk_freq[0] is tried.
bool SdwStream::computeParams() {
    if (!defaultCol_) defaultCol_ = link_.config().col;   // set by cdns_init_clock_ctrl at start
    BusParams &b = link_.busParams();
    Peripheral *p = link_.attached();
    const bool scaling = p && p->id.classId != 0;
    const unsigned values = (props_.clockFreqCount && scaling) ? props_.clockFreqCount : 1;
    uint32_t dr = 0;
    unsigned i = 0;
    for (; i < values; ++i) {
        dr = props_.clockFreqCount ? props_.clockFreqs[i] * DOUBLE_RATE_FACTOR : props_.maxClockFreq * DOUBLE_RATE_FACTOR;
        if (uint64_t(dr) * (defaultCol_ - 1) >= uint64_t(b.bandwidth) * defaultCol_) break;
    }
    if (i == values) return false;
    if (!props_.defaultFrameRate || !props_.defaultRow) return false;
    defaultCol_ = dr / props_.defaultFrameRate / props_.defaultRow;
    // sdw_select_row_col (:422-444)
    if (frameRowIndex(props_.defaultRow) < 0 || frameColIndex(defaultCol_) < 0) return false;
    if (uint64_t(dr) * (defaultCol_ - 1) < uint64_t(b.bandwidth) * defaultCol_) return false;
    b.row = props_.defaultRow;
    b.col = defaultCol_;
    b.currDrFreq = dr;
    return true;
}

// sdw_compute_group_params (:224-293) for the one rate group (every stream here
// runs at 48 kHz on lane 0): the payload of the manager ports of the stream being
// prepared (CONFIGURED) and of the running ones (PREPARED, ENABLED, DISABLED).
// Then _sdw_compute_port_params / sdw_compute_master_ports / sdw_compute_slave_ports
// (:31-222): the streams in CONFIGURED..DISABLED in bus-list order share one block
// offset counter from 1 and the group's columns, right-aligned in the frame.
bool SdwStream::computePortParams() {
    const BusParams &b = link_.busParams();
    const uint32_t fullBw = b.currDrFreq / rate_;
    uint32_t payload = 0;
    for (unsigned i = 0; i < link_.streamCount(); ++i) {
        const SdwStream &s = *link_.stream(i);
        const bool counted = &s == this ? s.state_ == SdwState::Configured
                                        : (s.state_ == SdwState::Enabled || s.state_ == SdwState::Prepared ||
                                           s.state_ == SdwState::Disabled);
        if (counted && s.rate_ == rate_) payload += s.reservedBits();
    }
    const uint32_t hwidth = (b.col * payload + fullBw - 1) / fullBw;
    if (hwidth > b.col - 1) return false;   // column 0 is the control column on lane 0
    const uint32_t hstop = b.col - 1;
    const uint32_t hstart = hstop - hwidth + 1;
    const uint32_t sampleInt = b.currDrFreq / rate_;
    uint32_t portBo = 1;
    for (unsigned i = 0; i < link_.streamCount(); ++i) {
        SdwStream &s = *link_.stream(i);
        if (s.state_ < SdwState::Configured || s.state_ > SdwState::Disabled || s.rate_ != rate_) continue;
        s.report_.hwidth = hwidth;
        SdwPortParams &m = s.master_;
        m.sampleInterval = sampleInt;
        m.offset1 = portBo;
        m.offset2 = portBo >> 8;
        m.hstart = hstart;
        m.hstop = hstop;
        uint32_t slaveBo = portBo;   // t_data.block_offset: the manager port's offset
        // Keep the Linux port masks and contiguous per-port offsets. RT1320
        // AIF2 enables two stereo source ports even for a stereo manager PDI.
        // Reserve both wire blocks without changing the manager/ALH channels.
        portBo += s.reservedBits();
        for (unsigned k = 0; k < s.slaveCount_; ++k) {
            SdwPortParams &q = s.slaves_[k];
            q.sampleInterval = sampleInt;
            q.offset1 = slaveBo;
            q.offset2 = slaveBo >> 8;
            q.hstart = hstart;
            q.hstop = hstop;
            slaveBo += s.bps_ * popcount(q.chMask);
        }
    }
    return true;
}

Xfer SdwStream::programSlavePort(Peripheral &p, const SdwPortParams &t) {
    const unsigned bank = link_.busParams().nextBank;
    Xfer r;
    ++report_.slaveWrites;
    const uint8_t mode = uint8_t((t.dataMode & 0x3) << 2 | (t.flowMode & 0x3));
    link_.yieldBus();
    if (fail(r = link_.update(p, dpn(t.num, DPN_PORTCTRL), DPN_PORTCTRL_MODE_MASK, mode), "DPN_PortCtrl",
             dpn(t.num, DPN_PORTCTRL)))
        return r;
    struct W { uint32_t reg; unsigned bank; uint8_t value; const char *name; };
    // read_only_wordlength is false and blk_grp_ctrl_valid false; lane_control_support
    // is set (rt1320-sdw.c:1086); the ports are SDW_DPN_FULL, so the second group follows.
    const W writes[] = {
        {DPN_BLOCKCTRL1, 0, uint8_t(t.bps - 1), "DPN_BlockCtrl1"},
        {DPN_SAMPLECTRL1, bank, uint8_t((t.sampleInterval - 1) & 0xff), "DPN_SampleCtrl1"},
        {DPN_OFFSETCTRL1, bank, uint8_t(t.offset1), "DPN_OffsetCtrl1"},
        {DPN_LANECTRL, bank, t.laneCtrl, "DPN_LaneCtrl"},
        {DPN_OFFSETCTRL2, bank, uint8_t(t.offset2), "DPN_OffsetCtrl2"},
        {DPN_BLOCKCTRL3, bank, t.blkPkgMode, "DPN_BlockCtrl3"},
        {DPN_SAMPLECTRL2, bank, uint8_t(((t.sampleInterval - 1) >> 8) & 0xff), "DPN_SampleCtrl2"},
        {DPN_HCTRL, bank, uint8_t(t.hstart << 4 | (t.hstop & 0xf)), "DPN_HCtrl"},
    };
    for (const W &w : writes) {
        const uint32_t a = dpn(t.num, w.reg, w.bank);
        ++report_.slaveWrites;
        if (fail(r = write(p, a, w.value), w.name, a)) return r;
    }
    return Xfer::Ok;
}

void SdwStream::programMasterPort(const SdwPortParams &t) {
    const unsigned bank = link_.busParams().nextBank;
    // cdns_transport_params (cadence_master.c:1560-1648)
    uint32_t cfg = link_.cdnsRead(cdnsDpn(t.num, CDNS_DPN_CONFIG, bank));
    cfg = (cfg & ~(DPN_CONFIG_BGC | DPN_CONFIG_BPM)) | uint32_t(t.blkGrpCtrl) << 16 | uint32_t(t.blkPkgMode) << 18;
    link_.cdnsWrite(cdnsDpn(t.num, CDNS_DPN_CONFIG, bank), cfg);
    link_.cdnsWrite(cdnsDpn(t.num, CDNS_DPN_OFFSET_CTRL, bank), (t.offset1 & 0xff) | (t.offset2 & 0xff) << 8);
    link_.cdnsWrite(cdnsDpn(t.num, CDNS_DPN_HCTRL, bank),
                    (t.hstop & 0xf) | (t.hstart & 0xf) << 4 | uint32_t(t.laneCtrl & 0x7) << 8);
    link_.cdnsWrite(cdnsDpn(t.num, CDNS_DPN_SAMPLE_CTRL, bank), t.sampleInterval - 1);
    // cdns_port_params (:1521-1558)
    cfg = link_.cdnsRead(cdnsDpn(t.num, CDNS_DPN_CONFIG, bank));
    cfg = (cfg & ~(DPN_CONFIG_WL | DPN_CONFIG_PORT_FLOW | DPN_CONFIG_PORT_DAT)) | ((t.bps - 1) & 0x1f) << 8 |
          (t.flowMode & 0x3) | uint32_t(t.dataMode & 0x3) << 2;
    link_.cdnsWrite(cdnsDpn(t.num, CDNS_DPN_CONFIG, bank), cfg);
    report_.masterWrites += 5;
}

Xfer SdwStream::notifyConfig(Peripheral &p) {
    // cdns_bus_conf (cadence_master.c:1494-1519)
    const BusParams &b = link_.busParams();
    report_.divider = props_.mclkFreq * DOUBLE_RATE_FACTOR / b.currDrFreq - 1;
    link_.cdnsUpdate(b.nextBank ? MCP_CLK_CTRL1 : MCP_CLK_CTRL0, CLK_MCLKD_MASK, report_.divider);
    ++report_.masterWrites;
    // rt1320_bus_config: regmap results are not checked; an unknown base is -EINVAL.
    uint8_t base = 0;
    link_.yieldBus();
    const Xfer r = link_.read(p, SCP_BUS_CLOCK_BASE, base);
    report_.clockBase = r == Xfer::Ok ? base : 0xff;
    const ClockWrite *table = nullptr;
    if (base == 1 || base == 2) table = kClock19M2;            // RT1320_CLK_FREQ_19_2_MHZ, _24MHZ
    else if (base == 3 || base == 4) table = kClock24M576;     // _24_576MHZ, _22_5792MHZ
    if (!table) {
        report_.busConfigFailed = true;
        if (report_.result == Xfer::Ok) {
            report_.result = Xfer::Invalid;
            report_.failedStep = "rt1320_bus_config";
            report_.failedAddress = SCP_BUS_CLOCK_BASE;
        }
        return Xfer::Invalid;
    }
    for (unsigned i = 0; i < 4; ++i) {
        write(p, table[i].addr, table[i].value);
        ++report_.slaveWrites;
    }
    return Xfer::Ok;
}

Xfer SdwStream::programParams(Peripheral &p, bool prepare) {
    BusParams &b = link_.busParams();
    // SCP_BUSCLOCK_SCALE of the next bank when every peripheral with a sticky
    // device number supports clock scaling (SDCA: class non-zero).
    bool all = true;
    for (unsigned i = 0; i < link_.peripheralCount(); ++i) {
        Peripheral *q = link_.peripheral(i);
        if (q->devNumSticky && !q->id.classId) all = false;
    }
    if (all) {
        const uint32_t addr = b.nextBank ? SCP_BUSCLOCK_SCALE_B1 : SCP_BUSCLOCK_SCALE_B0;
        for (unsigned i = 0; i < link_.peripheralCount(); ++i) {
            Peripheral *q = link_.peripheral(i);
            if (!q->devNumSticky) continue;
            uint8_t base = 0, index = 0;
            if (!scaleIndex(props_.mclkFreq, b.currDrFreq, base, index)) {
                fail(Xfer::Invalid, "sdw_slave_get_scale_index", addr);
                return Xfer::Invalid;
            }
            if (!q->enumerated) continue;   // "Not enumerated, skip programming BUSCLOCK_SCALE"
            ++report_.slaveWrites;
            const Xfer r = write(*q, addr, index);
            if (fail(r, "SCP_BusClock_Scale", addr)) return r;
            report_.scale = index;
            report_.scaleWritten = true;
        }
    }
    // The manager runtimes in bus-list order: a CONFIGURED stream is skipped unless
    // preparing; the ports of every ENABLED stream are enabled in the next bank.
    for (unsigned i = 0; i < link_.streamCount(); ++i) {
        SdwStream &s = *link_.stream(i);
        if (!prepare && s.state_ == SdwState::Configured) continue;
        Xfer r = programStream(p, s);
        if (r != Xfer::Ok) return r;
        if (s.state_ != SdwState::Enabled) continue;
        if ((r = s.enableDisablePorts(p, true)) != Xfer::Ok) {
            fail(r, s.report_.failedStep, s.report_.failedAddress);
            return r;
        }
    }
    return Xfer::Ok;
}

// sdw_program_port_params (stream.c:282-317: the peripheral's ports, then the
// manager's) and sdw_notify_config (:619-658) for stream S.
// A failure while programming another stream is recorded in that stream's report
// and copied into this one's (the operation that ran).
Xfer SdwStream::programStream(Peripheral &p, SdwStream &s) {
    if (&s != this) s.report_.result = Xfer::Ok;
    Xfer r = Xfer::Ok;
    for (unsigned i = 0; i < s.slaveCount_ && r == Xfer::Ok; ++i) r = s.programSlavePort(p, s.slaves_[i]);
    if (r == Xfer::Ok) {
        s.programMasterPort(s.master_);
        r = s.notifyConfig(p);
    }
    if (r != Xfer::Ok && &s != this) {
        report_.busConfigFailed = report_.busConfigFailed || s.report_.busConfigFailed;
        fail(r, s.report_.failedStep, s.report_.failedAddress);
    }
    return r;
}

Xfer SdwStream::enableDisablePorts(Peripheral &p, bool enable) {
    const unsigned bank = link_.busParams().nextBank;
    for (unsigned i = 0; i < slaveCount_; ++i) {
        const uint32_t a = dpn(slaves_[i].num, DPN_CHANNELEN, bank);
        ++report_.slaveWrites;
        const Xfer r = write(p, a, enable ? slaves_[i].chMask : 0);
        if (fail(r, "DPN_ChannelEn", a)) return r;
    }
    // cdns_port_enable (cadence_master.c:1650-1665)
    link_.cdnsWrite(cdnsDpn(master_.num, CDNS_DPN_CH_EN, bank), enable ? master_.chMask : 0);
    ++report_.masterWrites;
    return Xfer::Ok;
}

Xfer SdwStream::doBankSwitch() {
    const BusParams &b = link_.busParams();
    report_.frameCtrl = uint8_t(frameColIndex(b.col) | frameRowIndex(b.row) << 3);   // sdw_bank_switch (:766-776)
    link_.yieldBus();
    const Xfer r = link_.bankSwitch(report_.frameCtrl);
    if (fail(r, "bank switch", b.nextBank ? SCP_FRAMECTRL_B1 : SCP_FRAMECTRL_B0)) return r;
    ++report_.bankSwitches;
    return Xfer::Ok;
}

Xfer SdwStream::prepare(Peripheral &p) {
    const BusLock lock(link_);
    report_.result = Xfer::Ok;
    BusParams &b = link_.busParams();
    // restore_params (:1487, 1549-1552) puts back what this function changed: the
    // stream's bandwidth and the clock and frame shape computed for it. The banks
    // are left as they are: they change only in a bank switch that succeeded,
    // and then the operation does not fail.
    const BusParams saved = b;
    const auto restore = [&] {
        b.bandwidth -= rate_ * reservedBits();
        b.currDrFreq = saved.currDrFreq;
        b.row = saved.row;
        b.col = saved.col;
    };
    if (props_.maxClockFreq % rate_) return Xfer::Invalid;   // ":1490-1494 rate not supported"
    b.bandwidth += rate_ * reservedBits();
    if (!computeParams()) {
        restore();
        report_.computeFailed = true;
        fail(Xfer::Invalid, "sdw_compute_params", 0);
        return Xfer::Invalid;
    }
    if (!computePortParams()) {
        restore();
        report_.computeFailed = true;
        fail(Xfer::Invalid, "sdw_compute_group_params", 0);
        return Xfer::Invalid;
    }
    report_.currDrFreq = b.currDrFreq;
    report_.row = b.row;
    report_.col = b.col;
    report_.bandwidth = b.bandwidth;
    Xfer r = programParams(p, true);
    if (r == Xfer::Ok) r = doBankSwitch();
    if (r != Xfer::Ok) {
        restore();
        return r;
    }
    // sdw_prep_deprep_ports (:483-512): the RT1320's ports use the simplified
    // channel-prepare state machine in normal data mode and the Intel manager has
    // no dpn_port_prep, so nothing is written or polled.
    state_ = SdwState::Prepared;
    return Xfer::Ok;
}

Xfer SdwStream::enable(Peripheral &p) {
    const BusLock lock(link_);
    report_.result = Xfer::Ok;
    Xfer r = programParams(p, false);
    if (r != Xfer::Ok) return r;
    if ((r = enableDisablePorts(p, true)) != Xfer::Ok) return r;
    if ((r = doBankSwitch()) != Xfer::Ok) return r;
    state_ = SdwState::Enabled;
    return Xfer::Ok;
}

Xfer SdwStream::disable(Peripheral &p) {
    const BusLock lock(link_);
    report_.result = Xfer::Ok;
    Xfer r = enableDisablePorts(p, false);
    if (r != Xfer::Ok) return r;
    state_ = SdwState::Disabled;
    if ((r = programParams(p, false)) != Xfer::Ok) return r;
    if ((r = doBankSwitch()) != Xfer::Ok) return r;
    return enableDisablePorts(p, false);   // the ports in the bank that is now the next one
}

Xfer SdwStream::deprepare(Peripheral &p) {
    const BusLock lock(link_);
    report_.result = Xfer::Ok;
    const SdwState was = state_;
    BusParams &b = link_.busParams();
    const BusParams saved = b;
    const auto restore = [&] {
        b = saved;
        state_ = was;
    };
    state_ = SdwState::Deprepared;
    b.bandwidth -= rate_ * reservedBits();
    // The streams remaining on the bus are recomputed without this stream.
    if (!computeParams() || !computePortParams()) {
        restore();
        report_.computeFailed = true;
        fail(Xfer::Invalid, "sdw_compute_params", 0);
        return Xfer::Invalid;
    }
    Xfer r = programParams(p, false);
    if (r == Xfer::Ok) r = doBankSwitch();
    if (r != Xfer::Ok) { restore(); return r; }
    report_.currDrFreq = b.currDrFreq;
    return Xfer::Ok;
}

void SdwStream::release() {
    const BusLock lock(link_);
    if (state_ >= SdwState::Prepared && state_ <= SdwState::Disabled)
        link_.busParams().bandwidth -= rate_ * reservedBits();
    link_.removeStream(this);
    state_ = SdwState::Allocated;
}

}  // namespace BigSurfAudio
