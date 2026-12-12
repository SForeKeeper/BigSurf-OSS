// SPDX-License-Identifier: BSD-3-Clause
// Audio A3: SoundWire link power-up, Cadence master start, interrupt handling,
// command transfers and enumeration of a fixed one-peripheral bus, following
// Linux v7.3:
//   sound/soc/sof/intel/hda-mlink.c       multi-link sublink power, SYNCPRD/SYNCPU, sync arm/go
//   drivers/soundwire/intel_ace2x.c        intel_link_power_up, intel_shim_vs_init
//   drivers/soundwire/intel_bus_common.c   intel_start_bus
//   drivers/soundwire/cadence_master.c     Cadence init, config update, IRQ, command FIFO
//   drivers/soundwire/bus.c                transfers, paging, device numbers, peripheral init
// Portable: hardware access goes through Mmio and Delay, waits and deferred work
// through Executor, so host tests run this code against a register double.
// Nothing here programs a data port, a stream or an SDCA control.
#pragma once
#include "HdaController.hpp"

namespace BigSurfAudio {

namespace Sdw {
// HDA controller interrupt control (sound/soc/sof/intel/hda.h:43-58)
constexpr uint32_t HDA_INTCTL = 0x20, HDA_INTSTS = 0x24;
constexpr uint32_t HDA_WAKEEN = 0x0c, HDA_STATESTS = 0x0e;   // 16-bit (hda_register.h)
constexpr uint32_t HDA_INT_GLOBAL_EN = 1u << 31, HDA_INT_CTRL_EN = 1u << 30, HDA_INT_ALL_STREAM = 0xff;
constexpr uint32_t HDA_INTSTS_GIS = 1u << 31;

// Multi-Link link registers (include/sound/hda_register.h:266-320)
constexpr uint32_t ML_LCTL = 0x04, ML_LSYNC = 0x1c;
constexpr uint32_t LCAP_INTC = 1u << 27, LCAP_LSS = 1u << 23;
constexpr uint32_t LCTL_INTSTS = 1u << 31, LCTL_INTEN = 1u << 5;
constexpr unsigned LCTL_CPA_SHIFT = 23, LCTL_SPA_SHIFT = 16;
constexpr unsigned LSYNC_CMDSYNC_SHIFT = 24;
constexpr uint32_t LSYNC_SYNCGO = 1u << 23, LSYNC_SYNCPU = 1u << 20, LSYNC_SYNCPRD = 0xfffff;
// HDAML_POLL_DELAY_* (hda-mlink.c:198-200)
constexpr uint32_t ML_POLL_MIN_US = 10, ML_POLL_SLACK_US = 5;
constexpr unsigned ML_POLL_RETRY = 100;

// Per-link blocks in BAR0 on ACE 2.x (include/linux/soundwire/sdw_intel.h:121-123,
// used by intel_init.c:75-78).
constexpr uint32_t shimBase(unsigned link) { return 0x00030000 + 0x8000 * link; }
constexpr uint32_t ipBase(unsigned link) { return 0x00030100 + 0x8000 * link; }
constexpr uint32_t vsBase(unsigned link) { return 0x00036000 + 0x8000 * link; }
// SHIM2 vendor-specific registers (sdw_intel.h:148-195)
constexpr uint32_t VS_LVSCTL = 0x04, VS_ACTMCTL = 0x0e;
constexpr unsigned LVSCTL_MLCS_SHIFT = 27;
constexpr uint32_t LVSCTL_MLCS_MASK = 0x7u << 27;
constexpr uint32_t MLCS_XTAL = 0, MLCS_CARDINAL = 1, MLCS_AUDIO_PLL = 2;
constexpr uint16_t ACTMCTL_DACTQE = 1u << 0, ACTMCTL_DODS = 1u << 1, ACTMCTL_DODSE = 1u << 2;
constexpr uint16_t ACTMCTL_DOAIS = 0x3u << 3, ACTMCTL_DOAISE = 1u << 5, ACTMCTL_CLSS = 1u << 6;
constexpr uint16_t ACTMCTL_CLDS = 0x1fu << 7, ACTMCTL_DODSE2 = 0x3u << 12, ACTMCTL_DOAISE2 = 1u << 14;
constexpr uint16_t ACTMCTL_CLDE = 1u << 15;
// SYNCPRD values (sdw_intel.h:43-46, SDW_CADENCE_GSYNC_KHZ 4 in cadence_master.h:9)
constexpr uint32_t GSYNC_KHZ = 4, GSYNC_HZ = 4000;
constexpr uint32_t SYNCPRD_24_576 = 24576 / GSYNC_KHZ - 1, SYNCPRD_38_4 = 38400 / GSYNC_KHZ - 1,
                   SYNCPRD_96 = 96000 / GSYNC_KHZ - 1;

// Cadence master (drivers/soundwire/cadence_master.c:30-200); IP registers sit
// at SDW_CADENCE_MCP_IP_OFFSET 0x4000 (cadence_master.h:18, intel_init.c:76).
constexpr uint32_t IP_OFFSET = 0x4000;
constexpr uint32_t MCP_CONFIG = 0x00, MCP_CONTROL = 0x04, MCP_FRAME_SHAPE_INIT = 0x14, MCP_CONFIG_UPDATE = 0x18;
constexpr uint32_t MCP_SSP_CTRL0 = 0x20, MCP_SSP_CTRL1 = 0x28, MCP_CLK_CTRL0 = 0x30, MCP_CLK_CTRL1 = 0x38;
constexpr uint32_t MCP_STAT = 0x40, MCP_INTSTAT = 0x44, MCP_INTMASK = 0x48, MCP_SLAVE_STAT = 0x50;
constexpr uint32_t MCP_SLAVE_INTSTAT0 = 0x54, MCP_SLAVE_INTSTAT1 = 0x58;
constexpr uint32_t MCP_SLAVE_INTMASK0 = 0x5c, MCP_SLAVE_INTMASK1 = 0x60;
constexpr uint32_t MCP_FIFOLEVEL = 0x78, MCP_FIFOSTAT = 0x7c;
constexpr uint32_t IP_MCP_CONFIG = 0x00, IP_MCP_CONTROL = 0x04, IP_MCP_CMD_BASE = 0x80;   // + IP_OFFSET
constexpr uint32_t MCP_CONFIG_BUS_REL = 1u << 6;
constexpr uint32_t IP_CONFIG_MMASTER = 1u << 7, IP_CONFIG_SNIFFER = 1u << 5, IP_CONFIG_CMD = 1u << 3,
                   IP_CONFIG_OP = 0x7, IP_CONFIG_OP_NORMAL = 0;
constexpr uint32_t CONTROL_CMD_RST = 1u << 7, CONTROL_SOFT_RST = 1u << 6, CONTROL_HW_RST = 1u << 4,
                   CONTROL_CLK_STOP_CLR = 1u << 2;
constexpr uint32_t IP_CONTROL_SW_RST = 1u << 5, IP_CONTROL_CMD_ACCEPT = 1u << 1, IP_CONTROL_BLOCK_WAKEUP = 1u << 0;
constexpr uint32_t CONFIG_UPDATE_BIT = 1u << 0;
constexpr uint32_t CLK_MCLKD_MASK = 0xff;
constexpr uint32_t STAT_CLK_STOP = 1u << 16;
constexpr unsigned FRAME_SHAPE_ROW_SHIFT = 3;
constexpr uint32_t INT_IRQ = 1u << 31, INT_RESERVED1 = 0x7ffe0000u, INT_WAKEUP = 1u << 16;
constexpr uint32_t INT_SLAVE_MASK = 0xfu << 12, INT_SLAVE_ATTACH = 1u << 13, INT_SLAVE_NATTACH = 1u << 12;
constexpr uint32_t INT_DPINT = 1u << 11, INT_CTRL_CLASH = 1u << 10, INT_DATA_CLASH = 1u << 9, INT_PARITY = 1u << 8;
constexpr uint32_t INT_CMD_ERR = 1u << 7, INT_RESERVED2 = 0x7u << 4, INT_RX_NE = 1u << 3, INT_RX_WL = 1u << 2;
constexpr uint32_t INT_RESERVED = INT_RESERVED1 | INT_RESERVED2;
constexpr uint32_t SLAVE_INTSTAT_NPRESENT = 1u << 0, SLAVE_INTSTAT_ATTACHED = 1u << 1,
                   SLAVE_INTSTAT_ALERT = 1u << 2, SLAVE_INTSTAT_RESERVED = 1u << 3;
constexpr unsigned SLAVE_STATUS_NUM = 4;
constexpr uint32_t SLAVE_STATUS_BITS = 0xf;
constexpr uint32_t SLAVE_INTMASK0_MASK = 0xffffffffu, SLAVE_INTMASK1_MASK = 0xffff;
constexpr uint32_t RX_FIFO_AVAIL = 0x3f;
constexpr unsigned CMD_LEN = 8;                 // CDNS_MCP_CMD_LEN
constexpr unsigned RESPONSE_BUF = 32 + 2;        // response_buf[CDNS_MCP_IP_MAX_CMD_LEN + 2] (cadence_master.h:135)
constexpr uint32_t CMD_WORD_LEN = 4;
constexpr unsigned CMD_SSP_TAG_SHIFT = 31, CMD_COMMAND_SHIFT = 28, CMD_DEV_ADDR_SHIFT = 24, CMD_REG_ADDR_SHIFT = 8;
constexpr uint32_t CMD_READ = 2, CMD_WRITE = 3;
constexpr uint32_t RESP_ACK = 1u << 0, RESP_NACK = 1u << 1;
constexpr unsigned RESP_RDATA_SHIFT = 8;
constexpr uint32_t TX_TIMEOUT_US = 500 * 1000;   // CDNS_TX_TIMEOUT 500 ms
constexpr unsigned SCP_RX_FIFOLEVEL = 2;
// cdns_set_wait: 10 polls 50-100 us apart (cadence_master.c:241-257)
constexpr unsigned SET_WAIT_POLLS = 10;
constexpr uint32_t SET_WAIT_MIN_US = 50, SET_WAIT_MAX_US = 100;
// intel.h:129-131
constexpr unsigned MASTER_RESET_ITERATIONS = 10;
constexpr uint32_t DELAYED_ENUMERATION_US = 100 * 1000;

// SoundWire registers (include/linux/soundwire/sdw_registers.h)
constexpr uint32_t REGADDR = 0x7fff, ADDRPAGE2_MASK = 0xffu << 15, ADDRPAGE1_MASK = 0xffu << 23;
constexpr unsigned ADDRPAGE2_SHIFT = 15, ADDRPAGE1_SHIFT = 23;
constexpr uint32_t REG_NO_PAGE = 0x00008000, REG_OPTIONAL_PAGE = 0x00010000, REG_MAX = 0x48000000;
constexpr uint32_t DP0_INTMASK = 0x01;
constexpr uint8_t DP0_INT_PORT_READY = 1u << 1, DP0_INT_BRA_FAILURE = 1u << 2;
constexpr uint32_t SCP_INT1 = 0x40, SCP_INTMASK1 = 0x41, SCP_DEVNUMBER = 0x46;
constexpr uint32_t SCP_ADDRPAGE1 = 0x48, SCP_ADDRPAGE2 = 0x49, SCP_BUS_CLOCK_BASE = 0x4d, SCP_DEVID_0 = 0x50;
constexpr uint32_t SCP_BUSCLOCK_SCALE_B0 = 0x62, SCP_BUSCLOCK_SCALE_B1 = 0x62 + 0x10;
constexpr uint8_t SCP_INT1_PARITY = 1u << 0, SCP_INT1_BUS_CLASH = 1u << 1;
// Clock stop (sdw_registers.h:89-105). 0x44 is SCP_Ctrl when written and SCP_Stat
// when read; ClockStop_NotFinished reads 1 while a peripheral that got
// ClockStopPrepare (or its removal) is still working on it.
constexpr uint32_t SCP_CTRL = 0x44, SCP_STAT = 0x44, SCP_SYSTEMCTRL = 0x45;
constexpr uint8_t SCP_CTRL_CLK_STP_NOW = 1u << 1, SCP_STAT_CLK_STP_NF = 1u << 0;
constexpr uint8_t SCP_SYSTEMCTRL_CLK_STP_PREP = 1u << 0, SCP_SYSTEMCTRL_WAKE_UP_EN = 1u << 3;
// sdw_bus_wait_for_clk_prep_deprep sleeps usleep_range(1000, 1500) between its
// SCP_Stat reads (bus.c:1039). The controller's own bound on the number of reads
// is 1 (bus->clk_stop_timeout, intel_auxdevice.c:337); a peripheral raises it.
constexpr uint32_t CLK_STOP_POLL_MIN_US = 1000, CLK_STOP_POLL_MAX_US = 1500;
constexpr uint32_t CLK_STOP_BUS_TIMEOUT = 1, CLK_STOP_DISCO_TIMEOUT = 300;
constexpr uint8_t SCP_BASE_CLOCK_19200000_HZ = 0x1, SCP_BASE_CLOCK_24000000_HZ = 0x2,
                  SCP_BASE_CLOCK_24576000_HZ = 0x3, SCP_BASE_CLOCK_22579200_HZ = 0x4,
                  SCP_BASE_CLOCK_32000000_HZ = 0x5;
constexpr unsigned NUM_DEV_ID_REGISTERS = 6;
// Device numbers (include/linux/soundwire/sdw.h:31-55, sdw_intel.h:458)
constexpr unsigned ENUM_DEV_NUM = 0, MAX_DEVICES = 11, INTEL_DEV_NUM_IDA_MIN = 6;
constexpr uint8_t IGNORED_UNIQUE_ID = 0xff;
constexpr unsigned DOUBLE_RATE_FACTOR = 2;       // bus.h:103

// SDW_SDCA_CTL (sdw_registers.h:335-342); SDW_SDCA_MBQ_CTL (:352) is bit 13.
constexpr uint32_t SDCA_MBQ = 1u << 13;
constexpr uint32_t sdcaCtl(uint32_t fun, uint32_t ent, uint32_t ctl, uint32_t ch) {
    return (1u << 30) | ((fun & 0x7) << 22) | ((ent & 0x40) << 15) | ((ent & 0x3f) << 7) | ((ctl & 0x30) << 15) |
           ((ctl & 0xf) << 3) | ((ch & 0x38) << 12) | (ch & 0x7);
}

// --- data ports and the bank switch (Audio A4) ----------------------------------
// SCP and DPn registers (sdw_registers.h:21, 217-218, 241-292). Bank 1 is bank 0 + 0x10.
constexpr uint32_t SCP_FRAMECTRL_B0 = 0x60, SCP_FRAMECTRL_B1 = 0x70, BANK1_OFFSET = 0x10;
constexpr uint8_t BROADCAST_DEV_NUM = 15;                     // SDW_BROADCAST_DEV_NUM (sdw.h:47)
constexpr uint32_t BANK_SWITCH_TIMEOUT_US = 3000 * 1000;      // DEFAULT_BANK_SWITCH_TIMEOUT (bus.h:7)
constexpr uint32_t DPN_PORTCTRL = 0x2, DPN_BLOCKCTRL1 = 0x3, DPN_PREPARESTATUS = 0x4, DPN_PREPARECTRL = 0x5;
constexpr uint32_t DPN_CHANNELEN = 0x20, DPN_BLOCKCTRL2 = 0x21, DPN_SAMPLECTRL1 = 0x22, DPN_SAMPLECTRL2 = 0x23,
                   DPN_OFFSETCTRL1 = 0x24, DPN_OFFSETCTRL2 = 0x25, DPN_HCTRL = 0x26, DPN_BLOCKCTRL3 = 0x27,
                   DPN_LANECTRL = 0x28;                       // the _B0 offsets
constexpr uint8_t DPN_PORTCTRL_MODE_MASK = 0xf;               // DATAMODE 3:2 | FLOWMODE 1:0
constexpr uint32_t dpn(unsigned port, uint32_t reg, unsigned bank = 0) {
    return reg + (bank ? BANK1_OFFSET : 0) + 0x100 * port;
}
// Cadence data ports and PDIs (cadence_master.c:152-195)
constexpr uint32_t CDNS_DP_SIZE = 128;
constexpr uint32_t CDNS_DPN_CONFIG = 0x0, CDNS_DPN_CH_EN = 0x4, CDNS_DPN_SAMPLE_CTRL = 0x8, CDNS_DPN_OFFSET_CTRL = 0xc,
                   CDNS_DPN_HCTRL = 0x10;
constexpr uint32_t cdnsDpn(unsigned port, uint32_t reg, unsigned bank) {
    return (bank ? 0x118u : 0x100u) + reg + CDNS_DP_SIZE * port;
}
constexpr uint32_t DPN_CONFIG_BPM = 1u << 18, DPN_CONFIG_BGC = 0x3u << 16, DPN_CONFIG_WL = 0x1fu << 8,
                   DPN_CONFIG_PORT_DAT = 0x3u << 2, DPN_CONFIG_PORT_FLOW = 0x3u;
constexpr uint32_t CDNS_PORTCTRL = 0x130, CDNS_PORT_OFFSET = 0x80;
constexpr uint32_t PORTCTRL_TEST_FAILED = 1u << 1, PORTCTRL_DIRN = 1u << 7, PORTCTRL_BULK_ENABLE = 1u << 16;
constexpr uint32_t cdnsPdiConfig(unsigned n) { return 0x1100 + n * 16; }
constexpr uint32_t PDI_CONFIG_SOFT_RESET = 1u << 24;
constexpr unsigned PDI_CONFIG_CHANNEL_SHIFT = 8;
// ACE2 shim (sdw_intel.h:146-176, hda-mlink.c:80): PCM capabilities and the PDI stream map.
constexpr uint32_t SHIM2_PCMSCAP = 0x10;
constexpr uint32_t shimPcmsycm(unsigned y) { return 0x16 + 0x4 * y; }
constexpr uint16_t PCMSYCM_LCHAN = 0xf, PCMSYCM_HCHAN = 0xf0, PCMSYCM_STREAM = 0x3f00, PCMSYCM_DIR = 0x8000;

// Index of ROW in sdw_rows and COL in sdw_cols (stream.c:29-35), -1 when absent.
int frameRowIndex(uint32_t row);
int frameColIndex(uint32_t col);
// sdw_slave_get_scale_index (bus.c:1290-1363): BASE and the SCP_BUSCLOCK_SCALE value
// for CURR_DR_FREQ from MCLK; false when Linux returns -EINVAL.
bool scaleIndex(uint32_t mclk, uint32_t currDrFreq, uint8_t &base, uint8_t &index);
}  // namespace Sdw

// One completion (struct completion) the link waits on.
struct Completion {
    bool done = false;
};

// Waits and deferred work. The kext implements wait/complete with its command
// gate (commandSleep releases the gate so the interrupt action can run) and
// scheduleStatusWork with a thread call that enters the gate; the host double
// runs the hardware model and the interrupt path inside wait.
struct Executor {
    // wait_for_completion_timeout: true when C completed within TIMEOUT_US.
    virtual bool wait(Completion &c, uint32_t timeoutUs) = 0;
    virtual void complete(Completion &c) = 0;
    // schedule_work(&cdns->work) (cadence_master.c:985-986)
    virtual void scheduleStatusWork() = 0;
protected:
    ~Executor() = default;
};

enum class SlaveStatus : uint8_t { Unattached = 0, Attached = 1, Alert = 2, Reserved = 3 };

// Transfer result as bus.c's find_response_code (bus.c:217-232) maps it.
enum class Xfer : uint8_t {
    Ok,        // SDW_CMD_OK
    Ignored,   // SDW_CMD_IGNORED -> -ENODATA (no ACK: no device answered)
    Nak,       // SDW_CMD_FAIL -> -EIO
    Timeout,   // SDW_CMD_TIMEOUT -> -ETIMEDOUT (no RX_WL within 500 ms)
    PageFail,  // the SCP_ADDRPAGE writes failed: SDW_CMD_FAIL_OTHER -> -EIO
    Invalid,   // sdw_fill_msg refused the address (-EINVAL)
};
const char *xferName(Xfer x);

enum class LinkStatus : uint8_t {
    NotRun,
    Ok,
    Layout,          // the SoundWire link is not where Linux's fixed ACE2 layout puts it
    Disabled,        // link 0 not enabled in ACPI (BUS_DISABLE or absent)
    PowerUp,         // CPA did not follow SPA (check_sublink_power, -EIO)
    SyncPu,          // SYNCPU did not clear (hdaml_wait_bit, -EAGAIN)
    ClockStop,       // MCP_STAT reports clock stop at a config update
    ConfigUpdate,    // CONFIG_UPDATE did not self-clear
    SoftReset,       // SOFT_RST did not self-clear
    FrameShape,      // default frame rate or row is 0 (cdns_init_clock_ctrl -EINVAL)
    PowerDown,       // Audio A8: CPA did not clear after SPA (check_sublink_power, -EIO)
    ClockStopPrepare,  // a ClockStopPrepare write or SCP_Stat read failed, or NotFinished never cleared
    ClockStopNow,      // the ClockStopNow broadcast was refused by an attached peripheral
    ClockStopEnter,    // MCP_STAT did not show the clock stopped after ClockStopNow
    ClockStopExit,     // CLK_STOP_CLR did not self-clear, or MCP_STAT kept showing clock stop
};
const char *statusName(LinkStatus s);

struct SlaveId {   // struct sdw_slave_id
    uint8_t version = 0, unique = 0, classId = 0;
    uint16_t mfg = 0, part = 0;
};
SlaveId slaveIdFromAddress(uint64_t addr);   // sdw_extract_slave_id (bus.c:797-811)

constexpr unsigned kMaxPeripherals = 2;

// The clock-stop part of struct sdw_slave_prop, as the bus core reads it in
// sdw_bus_prep_clk_stop and sdw_bus_exit_clk_stop (bus.c:1057-1256). Linux fills
// it from the peripheral's _DSD (sdw_slave_read_prop, mipi_disco.c:420-437) and
// then lets the codec driver overwrite fields (ops->read_prop). The bus core asks
// for clock stop mode 0 only, so "mipi-sdw-clock-stop-mode1-supported" has no
// reader.
struct ClockStopProps {
    // simple_clk_stop_capable: the peripheral needs no ClockStopPrepare, so it
    // gets no SCP_SystemCtrl write and nobody waits for ClockStop_NotFinished.
    bool simple = false;
    bool wakeCapable = false;   // wake_capable: WakeUpEnable goes out with ClockStopPrepare
    // clk_stop_timeout: the most SCP_Stat reads, one per 1 to 1.5 ms, a prepare
    // may take. 0 becomes the DisCo worst case 300 (bus_type.c:134-135).
    uint32_t timeout = 0;
};

// One ACPI-described peripheral (struct sdw_slave) and what the bus learnt about it.
struct Peripheral {
    SlaveId id;                       // from _ADR; unique IGNORED when no duplicate (slave.c:182-201)
    uint8_t devNum = 0, devNumSticky = 0;
    SlaveStatus status = SlaveStatus::Unattached;
    bool enumerated = false;          // enumeration_complete
    bool initialized = false;         // initialization_complete
    bool initFailed = false;          // sdw_initialize_slave returned an error
    Xfer initResult = Xfer::Ok;
    uint8_t clockBase = 0, clockScale = 0;   // written by sdw_slave_set_frequency, 0 when not
    uint8_t initialInt1 = 0;          // SCP_INT1 at initialisation
    ClockStopProps clockStop;         // set once by addPeripheral
};

// What the codec driver does on a status change (sdw_driver ops->update_status,
// bus.c:1856-1874). Runs inside the status work.
struct PeripheralDriver {
    virtual void updateStatus(Peripheral &p, SlaveStatus status) = 0;
protected:
    ~PeripheralDriver() = default;
};

// The stream user of the link (Audio A4). streamInterrupt runs first in thread(),
// as hda_dsp_stream_threaded_handler runs before the SoundWire check
// (hda.c:711-750); busError reports parity and clash interrupts.
struct LinkClient {
    virtual void streamInterrupt() = 0;
    virtual void busError(uint32_t intstat) = 0;
protected:
    ~LinkClient() = default;
};

// struct sdw_bus_params: the banks and what the bandwidth allocation chose.
struct BusParams {
    uint8_t currBank = 0, nextBank = 1;   // bus.c:162-163
    uint32_t currDrFreq = 0, row = 0, col = 0, bandwidth = 0;
};

struct LinkCounters {
    unsigned interrupts = 0;          // sdw_cdns_irq calls that found the IRQ bit
    unsigned rxWatermark = 0;
    unsigned parity = 0, controlClash = 0, dataClash = 0;
    unsigned slaveInterrupts = 0;     // SLAVE_MASK seen in INTSTAT
    unsigned statusWork = 0, attachCheck = 0;
    unsigned commands = 0;            // command words written to the FIFO
    unsigned acked = 0, nak = 0, ignored = 0, timeouts = 0;
    unsigned messageWaits = 0;        // transfers that waited for another thread's message to finish
    unsigned busYields = 0;           // yieldBus calls that let a waiting thread's message go first
    unsigned busLockWaits = 0;        // stream operations that waited for another thread's operation
    unsigned staleResponses = 0;      // RX FIFO words dropped before a command: responses served after a timeout
    unsigned deviceIdReads = 0;
    unsigned hwResetPolls = 0;
    uint32_t selfClearing = 0;        // bits still set: 0 SW_RST 1 CMD_RST 2 SOFT_RST 3 CLK_STOP_CLR 4 CONFIG_UPDATE 5 HW_RST
    unsigned alerts = 0, peripheralParity = 0, peripheralBusClash = 0, portAlerts = 0;
    unsigned powerPolls = 0, syncPolls = 0;
    unsigned bankSwitches = 0, bankSwitchTimeouts = 0;
    uint32_t bankSwitchResponse = 0;  // the deferred FRAMECTRL write's response word, last switch
};

// The last stopBus(true) and the resumeBusRuntime after it (report keys).
struct ClockStopReport {
    // sdw_cdns_clock_stop's result. Ok: MCP_STAT showed the clock stopped and
    // WAKEEN was armed. Anything else: the link was powered down with the clock
    // running, as intel_stop_bus does after a failed clock stop.
    LinkStatus status = LinkStatus::NotRun;
    bool peripheralPresent = false;   // a peripheral was ATTACHED or ALERT
    unsigned prepared = 0;            // peripherals sent ClockStopPrepare; 0 when all are simplified
    unsigned preparePolls = 0;        // broadcast SCP_Stat reads of the prepare
    Xfer prepare = Xfer::Ok;          // sdw_bus_prep_clk_stop's result; Timeout: NotFinished never cleared
    Xfer now = Xfer::Ok;              // the ClockStopNow broadcast
    // MCP_STAT still showed clock stop after the power-up: the IP kept its
    // context, and the resume left clock stop without a bus reset.
    bool contextKept = false;
    unsigned deprepared = 0;          // peripherals whose ClockStopPrepare the resume cleared
    Xfer deprepare = Xfer::Ok;        // the last failure of that, which Linux only logs
};

// The link as configured at start (report keys).
struct LinkConfig {
    uint32_t mclk = 0, maxClock = 0, currDrFreq = 0;
    uint32_t syncprd = 0, clockSource = 0;
    uint32_t divider = 0, row = 0, col = 0, frameShape = 0, sspInterval = 0;
    uint32_t lctl = 0, lsync = 0, lvsctl = 0;
    uint16_t actmctl = 0;
    uint32_t mcpConfig = 0, ipMcpConfig = 0, ipMcpControl = 0, mcpControl = 0, intMask = 0;
};

class SdwStream;

class SoundWireLink {
public:
    // LINK is the SoundWire sublink (0 here); PROPS its decoded ACPI properties.
    SoundWireLink(Mmio &mmio, Delay &delay, Executor &executor, const ControllerReport &controller, unsigned link,
                  const LinkProperties &props);

    // ACPI peripherals on this link (sdw_acpi_find_slaves, slave.c:166-218).
    // CLOCKSTOP is what Linux's sdw_drv_probe leaves in the peripheral's prop:
    // its _DSD's values with the codec driver's read_prop applied on top.
    void addPeripheral(uint64_t adr, const ClockStopProps &clockStop);
    void setDriver(PeripheralDriver *driver) { driver_ = driver; }

    // Clears INTSTS and enables CIE/GIE (hda-ctrl.c:262-270).
    void enableControllerInterrupts();
    // Audio A8b: off for the power-down; enableControllerInterrupts turns them on again.
    void disableControllerInterrupts();
    bool controllerInterruptsOff() const { return irqOff_; }
    // intel_link_startup's hardware part (intel_auxdevice.c:383-448): power up,
    // then start the bus. Schedules the 100 ms attach check.
    LinkStatus startup();
    // Waits for the first peripheral to finish initialisation, as
    // sdw_slave_wait_for_init with RT1320_PROBE_TIMEOUT (rt1320-sdw.c:3640, 3651),
    // running the attach check when its 100 ms deadline passes.
    bool waitForInitialization(uint32_t timeoutUs);

    // Interrupt path. primary(): hda_dsp_interrupt_handler (hda.c:688-708);
    // thread(): the SoundWire part of hda_dsp_interrupt_thread (hda.c:711-750).
    bool primary();
    void thread();
    // The alternate link's LOSIDV routes a playback stream tag to SoundWire.
    uint16_t setOutputStreamValid(uint8_t tag, bool enabled);
    // cdns_update_slave_status_work (cadence_master.c:1037-1113), guarded as by
    // status_update_lock.
    void statusWork();
    // cdns_check_attached_status_dwork (cadence_master.c:1006-1029).
    void attachCheck();
    bool attachCheckDue() const { return attachDue_ && delay_.nowUs() >= attachAt_; }

    // Register access as sdw_read_no_pm / sdw_write_no_pm with paging (bus.c:361-567).
    // True while a message (its page program included) is on the bus. The host
    // executor runs no other thread's work then; see transfer.
    bool messageBusy() const { return msgBusy_; }
    const Completion &messageFree() const { return msgFree_; }
    Xfer read(Peripheral &p, uint32_t addr, uint8_t &value);
    Xfer write(Peripheral &p, uint32_t addr, uint8_t value);
    Xfer update(Peripheral &p, uint32_t addr, uint8_t mask, uint8_t value);   // sdw_update_no_pm
    // A 16-bit SDCA control (a multi-byte quantity; the rt1320's mbq_regmap,
    // rt1320-sdw.c:1057-1068, 2649-2651). The write sends the high byte to the
    // control's MBQ address, where the part holds it until the low byte's write
    // commits both; the read takes the low byte, then the held high byte. The
    // two messages go out under one hold of the message lock, as regmap holds
    // its lock over both, so no other thread's message (another control's high
    // byte) comes between them. The write stops after a failed high byte.
    Xfer writeMbq(Peripheral &p, uint32_t reg, uint16_t value);
    Xfer readMbq(Peripheral &p, uint32_t reg, uint16_t &value);
    // The message lock is not handed to a waiter between two back-to-back
    // messages of one thread: a sequence of messages with no wait in between
    // stays together. A sequence that another thread's message may split calls
    // yieldBus between its messages: when a thread waits for the bus, the
    // caller sleeps until that thread has taken it and then waits its turn
    // behind it. Linux takes msg_lock for each message (bus.c:298-302), so any
    // message can come between two of a stream operation's; here that is how a
    // fault stop's FU21 mute and PDE23 request get out during another stream's
    // start or stop.
    void yieldBus();
    // bus->bus_lock: one stream operation at a time (sdw_acquire_bus_lock around
    // prepare, enable, disable and deprepare, stream.c:1440-1471, 1564-1592,
    // 1649-1667, 1737-1754, 1842-1860; the stream list, :2022-2086, 2104-2119).
    // An operation reads the next bank, programs every stream's ports for it
    // and ends with the bank switch, and it releases the gate at each message,
    // so another stream's operation in between would flip the banks under it.
    // A second thread sleeps until the holder hands the lock over; waiters get
    // it in order. Single messages do not take it.
    void acquireBus();
    void releaseBus();

    Peripheral *peripheral(unsigned i) { return i < peripheralCount_ ? &peripherals_[i] : nullptr; }
    unsigned peripheralCount() const { return peripheralCount_; }
    Peripheral *attached();           // the peripheral that completed initialisation
    const LinkCounters &counters() const { return counters_; }
    const LinkConfig &config() const { return config_; }
    LinkStatus status() const { return status_; }
    SlaveId lastDeviceId() const { return lastId_; }
    bool unmatchedDevice() const { return unmatched_; }
    uint32_t slaveStat() { return readl(Sdw::MCP_SLAVE_STAT); }
    uint64_t attachUs() const { return attachUs_; }   // start_bus to first initialisation, 0 if none
    uint64_t lastAttachUs() const { return lastAttachUs_; }   // the last start_bus to the initialisation after it

    // --- Audio A8: power-down and restore ----------------------------------------
    // intel_stop_bus (intel_bus_common.c:205-237): the attach check cancelled, the
    // bus put into clock stop when CLOCKSTOP is set, the Cadence interrupts off,
    // the link powered down, the shim wake armed after a clock stop and disabled
    // otherwise. A system suspend passes false (intel_suspend,
    // intel_auxdevice.c:673), a runtime suspend true (intel_suspend_runtime,
    // :705-706; SOF's quirk default is SDW_INTEL_CLK_STOP_BUS_RESET).
    //
    // Runs under the caller's gate and sleeps (the clock stop sends bus messages).
    // No stream may be prepared: the clock stop is not coordinated with the
    // streams' bank switches. The result is the power-down's; the clock stop's
    // own is in clockStop(), and a clock stop that fails does not stop the
    // power-down, which is what Linux does (:216-219).
    LinkStatus stopBus(bool clockStop);
    const ClockStopReport &clockStop() const { return clockStop_; }
    // intel_resume_runtime for SDW_INTEL_CLK_STOP_BUS_RESET (intel_auxdevice.c:776-828)
    // after stopBus(true): the shim wake off, link power-up, then
    // intel_start_bus_after_reset (intel_bus_common.c:75-167). When the IP lost its
    // context to the power-down (MCP_STAT shows no clock stop), every peripheral
    // becomes UNATTACHED and the bus starts with sdw_cdns_clock_restart and a bus
    // reset, so waitForInitialization follows as after resumeBus. When the IP kept
    // it, the bus leaves clock stop mode 0 without a reset and the peripherals stay
    // attached (clockStop().contextKept). A failed start powers the link down again.
    LinkStatus resumeBusRuntime();
    // intel_resume (intel_auxdevice.c:721-775) after the controller re-init: link
    // power-up, every peripheral UNATTACHED (sdw_clear_slave_status, bus.c:2029-2056),
    // then the bus started, which re-enumerates. waitForInitialization follows.
    LinkStatus resumeBus();

    // --- streams (Audio A4) ------------------------------------------------------
    void setClient(LinkClient *client) { client_ = client; }
    void setCaptureClient(LinkClient *client) { captureClient_ = client; }
    // bus->m_rt_list: the streams on this bus in the order their hw_params added
    // them (sdw_stream_add_master, stream.c:1312-1330); sdw_stream_remove_master
    // takes a stream off at hw_free. The bandwidth allocation and sdw_program_params
    // walk this list. Audio A6 runs the capture and the speaker stream together.
    static constexpr unsigned kMaxStreams = 2;
    bool addStream(SdwStream *s) {
        for (unsigned i = 0; i < streamCount_; ++i) if (streams_[i] == s) return true;
        if (streamCount_ == kMaxStreams) return false;
        streams_[streamCount_++] = s;
        return true;
    }
    void removeStream(SdwStream *s) {
        for (unsigned i = 0; i < streamCount_; ++i)
            if (streams_[i] == s) {
                for (unsigned k = i + 1; k < streamCount_; ++k) streams_[k - 1] = streams_[k];
                --streamCount_;
                return;
            }
    }
    unsigned streamCount() const { return streamCount_; }
    SdwStream *stream(unsigned i) const { return streams_[i]; }
    BusParams &busParams() { return bus_; }
    // The bank switch of do_bank_switch (stream.c:857-966) on an Intel bus, which
    // is multi-link with hw_sync_min_links 1 (intel_auxdevice.c:405-413): sync arm,
    // FRAMECTRL of the next bank as a deferred broadcast write with the SSP tag,
    // sync go when CMDSYNC is armed, then the wait for the deferred response
    // (sdw_ml_sync_bank_switch, :829-855) and the bank flip, all under the
    // message lock (:872-874, 931-939).
    Xfer bankSwitch(uint8_t frameCtrl, uint32_t timeoutUs = Sdw::BANK_SWITCH_TIMEOUT_US);
    uint32_t cdnsRead(uint32_t o) { return readl(o); }
    void cdnsWrite(uint32_t o, uint32_t v) { writel(o, v); }
    void cdnsUpdate(uint32_t o, uint32_t mask, uint32_t v) { updatel(o, mask, v); }
    unsigned linkIndex() const { return link_; }

private:
    Mmio &mmio_;
    Delay &delay_;
    Executor &exec_;
    const ControllerReport &hda_;
    unsigned link_;
    const LinkProperties &props_;
    PeripheralDriver *driver_ = nullptr;
    Peripheral peripherals_[kMaxPeripherals];
    unsigned peripheralCount_ = 0;
    uint16_t assigned_ = 0;           // bus->assigned, device numbers 0..15
    uint32_t mlBase_ = 0, cdns_ = 0, vs_ = 0;
    bool linkUp_ = false, interruptEnabled_ = false;
    unsigned msgCount_ = 0;
    uint32_t response_[Sdw::RESPONSE_BUF] = {};
    Completion tx_;
    bool rxStale_ = false;            // a command timed out: its response may still come
    bool msgBusy_ = false;            // bus->msg_lock
    Completion msgFree_;
    unsigned msgWaiters_ = 0;         // threads asleep on msgFree_
    Completion msgTaken_;             // a waiter took the bus (yieldBus sleeps on it)
    struct BusWaiter {
        Completion turn;
        BusWaiter *next = nullptr;
    };
    bool busLocked_ = false;          // bus->bus_lock
    BusWaiter *busHead_ = nullptr, *busTail_ = nullptr;   // its waiters, oldest first, on their stacks
    Completion initialized_;
    bool statusRunning_ = false, statusAgain_ = false, attachPending_ = false;
    bool attachDue_ = false;
    // sdw_cdns_clock_stop's cancel_work_sync(&cdns->work): from the clock stop to
    // the next enableInterrupt a queued status work returns without running.
    bool statusCancelled_ = false;
    ClockStopReport clockStop_;
    bool irqOff_ = false;   // Audio A8b: between disableControllerInterrupts and enableControllerInterrupts
    uint64_t attachAt_ = 0, startUs_ = 0, attachUs_ = 0, lastAttachUs_ = 0;
    SlaveId lastId_;
    bool unmatched_ = false;
    LinkStatus status_ = LinkStatus::NotRun;
    LinkCounters counters_;
    LinkConfig config_;
    LinkClient *client_ = nullptr;
    LinkClient *captureClient_ = nullptr;
    SdwStream *streams_[kMaxStreams] = {nullptr, nullptr};
    unsigned streamCount_ = 0;
    BusParams bus_;
    Completion deferred_;             // bus->defer_msg.complete
    bool deferring_ = false;          // bus->defer_msg.msg set

    uint32_t readl(uint32_t o) { return mmio_.read32(cdns_ + o); }
    void writel(uint32_t o, uint32_t v) { mmio_.write32(cdns_ + o, v); }
    void updatel(uint32_t o, uint32_t mask, uint32_t v) { writel(o, (readl(o) & ~mask) | v); }
    uint32_t mlRead(uint32_t o) { return mmio_.read32(mlBase_ + o); }
    void mlWrite(uint32_t o, uint32_t v) { mmio_.write32(mlBase_ + o, v); }

    bool powerUp();
    bool powerDown();
    void disableInterrupt();
    void shimWake(bool enable);
    void clearSlaveStatus();
    LinkStatus startBus();
    LinkStatus startBusAfterReset();
    LinkStatus cdnsInit();
    LinkStatus commitAndExitReset();
    void scheduleAttachCheck();
    LinkStatus enterClockStop();
    Xfer prepareClockStop();
    Xfer waitClockStopPrepare(unsigned &polls);
    void exitClockStop();
    LinkStatus clockRestart(bool busReset);
    uint32_t clockStopTimeout() const;
    void shimVsInit();
    bool setWait(uint32_t offset, uint32_t mask, uint32_t value);
    LinkStatus configUpdate();
    void checkSelfClearingBits(bool initialDelay, unsigned resetIterations);
    void syncArm();
    void syncGo();
    void enableInterrupt();
    void cdnsIrq();
    void readResponse();
    Xfer fillResponse(unsigned count, uint8_t *buf, bool isRead);
    Xfer xferWords(uint8_t devNum, uint32_t cmd, uint16_t addr, unsigned count, const uint8_t *wbuf, uint8_t *rbuf);
    Xfer programScpAddr(uint8_t devNum, uint8_t page1, uint8_t page2);
    Xfer transfer(Peripheral *p, uint8_t devNum, uint32_t addr, bool isRead, unsigned count, uint8_t *buf);
    Xfer transferLocked(Peripheral *p, uint8_t devNum, uint32_t addr, bool isRead, unsigned count, uint8_t *buf);
    void beginCommand();
    void lockMessages();      // mutex_lock(&bus->msg_lock)
    void unlockMessages();
    Xfer bankSwitchLocked(uint8_t frameCtrl, uint32_t timeoutUs);
    void attachCheckLocked();
    void updateSlaveStatus(uint64_t slaveIntstat);
    void handleSlaveStatus(const SlaveStatus *status);
    void programDeviceNumber(bool &programmed);
    bool initializeSlave(Peripheral &p);
    void modifyStatus(Peripheral &p, SlaveStatus s);
    Peripheral *byDevNum(unsigned n);
};

}  // namespace BigSurfAudio
