// SPDX-License-Identifier: BSD-3-Clause
// Audio A4/A6: the SoundWire side of an RT1320 stream on link 0, as
// drivers/soundwire does it for a stream with one manager port (a Cadence PDI)
// and the peripheral's ports (A4 capture: source DP8 and DP10; A6 speaker: sink
// DP1). Every stream on the bus (SoundWireLink::stream, bus->m_rt_list) shares the
// bandwidth allocation and is reprogrammed in the next bank by each prepare,
// enable, disable and deprepare, as sdw_program_params does: stream configuration
// (sdw_cdns_config_stream), prepare, enable, disable and deprepare (stream.c), the
// generic bandwidth allocation (generic_bandwidth_allocation.c), the port and
// transport registers of both sides, the bus clock (cdns_bus_conf, SCP
// BUSCLOCK_SCALE, rt1320_bus_config) and the bank switch.
#pragma once
#include "SoundWire.hpp"

namespace BigSurfAudio {

enum class SdwState : uint8_t { Allocated, Configured, Prepared, Enabled, Disabled, Deprepared };   // sdw_stream_state
// The manager's data direction (enum sdw_data_direction): Rx is a capture into
// the host (the peripheral's source ports), Tx a playback (its sink ports).
enum class SdwDir : uint8_t { Rx, Tx };
const char *stateName(SdwState s);

// struct sdw_transport_params and sdw_port_params of one port.
struct SdwPortParams {
    unsigned num = 0;
    uint8_t chMask = 0;
    uint32_t sampleInterval = 0, offset1 = 0, offset2 = 0, hstart = 0, hstop = 0;
    uint8_t blkGrpCtrl = 0, blkPkgMode = 0, laneCtrl = 0;   // SDW_BLK_GRP_CNT_1, SDW_BLK_PKG_PER_PORT, lane 0
    uint8_t flowMode = 0, dataMode = 0;                       // SDW_PORT_FLOW_MODE_ISOCH, SDW_PORT_DATA_MODE_NORMAL
    uint32_t bps = 0;
};

struct SdwStreamReport {
    Xfer result = Xfer::Ok;          // the first failed transfer of the last operation
    const char *failedStep = "";     // which write of that operation
    uint32_t failedAddress = 0;
    bool computeFailed = false;      // sdw_compute_params returned -EINVAL
    bool busConfigFailed = false;    // rt1320_bus_config returned -EINVAL (clock base not 19.2/24/24.576/22.5792)
    uint32_t currDrFreq = 0, row = 0, col = 0, bandwidth = 0, hwidth = 0;
    uint8_t frameCtrl = 0, scale = 0, clockBase = 0xff;
    bool scaleWritten = false;
    uint32_t divider = 0;
    unsigned bankSwitches = 0;
    unsigned slaveWrites = 0, masterWrites = 0;
};

class SdwStream {
public:
    // MASTER_PORT is the PDI (cdns_find_pdi by the DAI id), the manager port of
    // the stream (intel_hw_params, intel_ace2x.c:719-787). CHANNELS is the
    // manager's channel count, bps the stream's.
    SdwStream(SoundWireLink &link, const LinkProperties &props, unsigned masterPort, uint32_t rate,
              unsigned channels, unsigned bps, SdwDir dir = SdwDir::Rx);

    // The peripheral's ports (sdw_stream_add_slave's port_config).
    void addSlavePort(unsigned num, uint8_t chMask);
    // sdw_stream_add_master (the stream joins the bus list) and sdw_cdns_config_stream
    // (cadence_master.c:1926-1953) for its direction; the stream is CONFIGURED.
    // False when the bus already carries kMaxStreams streams.
    bool configure();
    Xfer prepare(Peripheral &p);     // _sdw_prepare_stream (stream.c:1474-1553)
    Xfer enable(Peripheral &p);      // _sdw_enable_stream (:1597-1638)
    Xfer disable(Peripheral &p);     // _sdw_disable_stream (:1672-1727)
    Xfer deprepare(Peripheral &p);   // _sdw_deprepare_stream (:1759-1832)
    // sdw_stream_remove_master/slave: the stream leaves the bus (state Allocated).
    void release();
    SdwDir direction() const { return dir_; }

    SdwState state() const { return state_; }
    const SdwStreamReport &report() const { return report_; }
    const SdwPortParams &masterPort() const { return master_; }
    const SdwPortParams &slavePort(unsigned i) const { return slaves_[i]; }
    unsigned slavePortCount() const { return slaveCount_; }

private:
    static constexpr unsigned kMaxPorts = 2;
    SoundWireLink &link_;
    const LinkProperties &props_;
    uint32_t rate_;
    unsigned channels_, bps_;
    SdwDir dir_;
    uint32_t defaultCol_;            // prop->default_col, rewritten by the bandwidth allocation
    SdwState state_ = SdwState::Allocated;
    SdwPortParams master_;
    SdwPortParams slaves_[kMaxPorts];
    unsigned slaveCount_ = 0, slaveChannels_ = 0;
    SdwStreamReport report_;

    bool fail(Xfer r, const char *step, uint32_t addr);
    // A stream operation's write to the peripheral. A thread that waits for the
    // bus (a fault stop's mute) sends its messages first.
    Xfer write(Peripheral &p, uint32_t addr, uint8_t value) {
        link_.yieldBus();
        return link_.write(p, addr, value);
    }
    unsigned reservedBits() const {
        return bps_ * (slaveChannels_ > channels_ ? slaveChannels_ : channels_);
    }
    bool computeParams();                        // sdw_compute_params (generic_bandwidth_allocation.c:663-692)
    // sdw_compute_group_params + _sdw_compute_port_params for every stream on the
    // bus; false when the group needs more columns than the frame has (-EINVAL).
    bool computePortParams();
    Xfer programParams(Peripheral &p, bool prepare);   // sdw_program_params (stream.c:666-752), every stream
    Xfer programStream(Peripheral &p, SdwStream &s);    // sdw_program_port_params + sdw_notify_config of S
    Xfer programSlavePort(Peripheral &p, const SdwPortParams &port);   // :131-253
    void programMasterPort(const SdwPortParams &port);                 // :255-280, cdns_transport/port_params
    Xfer notifyConfig(Peripheral &p);            // sdw_notify_config (:619-658)
    Xfer enableDisablePorts(Peripheral &p, bool enable);   // :319-415
    Xfer doBankSwitch();                         // do_bank_switch (:857-966)
};

}  // namespace BigSurfAudio
