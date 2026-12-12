// SPDX-License-Identifier: BSD-3-Clause
// Audio A2: HDA controller reset, capability walk and Multi-Link / SoundWire link
// discovery for the Lunar Lake controller in DSP-less mode, following Linux v7.3
// sound/soc/sof/intel (hda.c hda_init and hda_init_caps, hda-ctrl.c, hda-stream.c,
// hda-mlink.c, hda-dsp.c). Portable: hardware access goes through Mmio, PciConfig
// and Delay so host tests run this code against a register double. No stream is
// set up, no interrupt enabled, no SoundWire traffic sent.
#pragma once
#include "AcpiProperties.hpp"

namespace BigSurfAudio {

namespace Hda {
// include/sound/hda_register.h and sound/soc/sof/intel/hda.h
constexpr uint32_t GCAP = 0x00, VMIN = 0x02, VMAJ = 0x03, GCTL = 0x08, WAKESTS = 0x0e, LLCH = 0x14;
constexpr uint32_t GCTL_CRST = 1u << 0;            // SOF_HDA_GCTL_RESET (hda.h:50)
constexpr uint32_t GCTL_UNSOL = 1u << 8;           // AZX_GCTL_UNSOL (hda_register.h:27)
constexpr uint16_t WAKESTS_INT_MASK = 0xff;        // SOF_HDA_WAKESTS_INT_MASK (hda.h:46)
constexpr uint32_t RESET_TIMEOUT_US = 100000;      // HDA_DSP_CTRL_RESET_TIMEOUT 100 ms (hda.h:285)
constexpr unsigned MAX_CAPS = 10;                  // SOF_HDA_MAX_CAPS (hda.h:60)
constexpr uint32_t CAP_ID_SHIFT = 16, CAP_ID_MASK = 0xfffu << 16, CAP_NEXT_MASK = 0xffff;   // hda.h:61-64
constexpr uint32_t CAP_GTS = 0x1, CAP_ML = 0x2, CAP_PP = 0x3, CAP_SPIB = 0x4, CAP_DRSM = 0x5;   // hda.h:66-87
constexpr uint8_t PCI_CGCTL = 0x48;                // hda.h:27
constexpr uint32_t PCI_CGCTL_MISCBDCGE = 1u << 6;  // hda.h:34
// Audio A8: PCI_TCSEL / PCI_PGCTL (one register, hda.h:25-31), the interrupt and
// stream registers hda_dsp_ctrl_stop_chip clears (hda.h, hda_register.h).
constexpr uint8_t PCI_TCSEL = 0x44;
// The power-management capability's control/status word and the transition
// delays of PCI PM 1.2 (include/uapi/linux/pci_regs.h, drivers/pci/pci.h).
constexpr uint8_t PCI_PM_CTRL = 4, PCI_BAR0 = 0x10;
constexpr uint32_t PCI_PM_CTRL_STATE_MASK = 0x3, PCI_PM_CTRL_NO_SOFT_RESET = 0x8;
constexpr uint32_t PCI_PM_D3HOT_WAIT_US = 10 * 1000, PCI_PM_D2_DELAY_US = 200;
constexpr uint32_t PCI_TCSEL_MASK = 0x07, PCI_PGCTL_LSRMD = 1u << 4;
constexpr uint32_t INTCTL = 0x20, INTSTS = 0x24, INT_ALL_STREAM = 0xff, INT_CTRL_EN = 1u << 30,
                   INT_GLOBAL_EN = 1u << 31;
constexpr uint32_t SD_BASE = 0x80, SD_INTERVAL = 0x20, SD_STS = 0x03;
constexpr uint32_t SD_INT_MASK = 0x1c;            // SOF_HDA_CL_DMA_SD_INT_MASK
// Multi-Link (hda_register.h:261-320)
constexpr uint32_t ML_MLCD = 0x04, ML_BASE = 0x40, ML_INTERVAL = 0x40;
constexpr uint32_t ML_LCAP = 0x00, ML_LOSIDV = 0x08, ML_LSDIID = 0x0c, ML_LEPTR = 0x20;
constexpr uint32_t ML_LCAP_ALT = 1u << 28, ML_LCAP_SLCOUNT_SHIFT = 20, ML_LCAP_SLCOUNT_MASK = 0x7u << 20;
constexpr uint32_t ML_LEPTR_ID_SHIFT = 24, ML_LEPTR_PTR_MASK = 0xfffff;
constexpr uint8_t ML_ID_SDW = 0x00, ML_ID_SSP = 0xc0, ML_ID_DMIC = 0xc1, ML_ID_UAOL = 0xc2;
// The SoundWire instance stride (AZX_REG_SDW_INSTANCE_OFFSET, hda-mlink.c:76, 155).
constexpr uint32_t SDW_INSTANCE_OFFSET = 0x8000;
}  // namespace Hda

struct Mmio {
    virtual uint32_t read32(uint32_t offset) = 0;
    virtual uint16_t read16(uint32_t offset) = 0;
    virtual uint8_t read8(uint32_t offset) = 0;
    virtual void write32(uint32_t offset, uint32_t value) = 0;
    virtual void write16(uint32_t offset, uint16_t value) = 0;
    virtual void write8(uint32_t offset, uint8_t value) = 0;
protected:
    ~Mmio() = default;
};

struct PciConfig {
    virtual uint32_t read32(uint8_t offset) = 0;
    virtual void write32(uint8_t offset, uint32_t value) = 0;
protected:
    ~PciConfig() = default;
};

struct Delay {
    // Sleeps at least MIN microseconds (usleep_range(min, max)).
    virtual void sleep(uint32_t minUs, uint32_t maxUs) = 0;
    virtual uint64_t nowUs() = 0;
protected:
    ~Delay() = default;
};

enum class HdaStatus : uint8_t {
    Ok,
    ResetEnterTimeout,      // CRST did not read 0 within 100 ms
    ResetExitTimeout,       // CRST did not read 1 within 100 ms
    UnsupportedLink,        // an alternate link with an unknown LEPTR ID (hda-mlink.c:182-186)
    NoSoundWireLink,        // no ML capability or no SoundWire alternate link
    SublinkCount,           // ACPI names more links than the hardware has (hda-dsp.c:1300-1306)
    BarTooSmall,            // the SoundWire instances lie outside BAR0
    Acpi,                   // the SNDW _DSD did not decode; see acpiStatus
    LayoutChanged,          // Audio A8: after a restore the SoundWire link is not where start found it
};
const char *statusName(HdaStatus status);

constexpr unsigned kMaxMultiLinks = 8;
constexpr unsigned kMaxSublinks = 8;

struct MultiLink {
    uint32_t lcap = 0;
    bool alt = false;
    uint8_t sublinks = 0;   // slcount (1 for an HDA link)
    uint8_t elid = 0;       // LEPTR ID, alternate links only
    uint32_t leptr = 0;
    uint32_t offset = 0;    // LEPTR bits 19:0, the link's registers in BAR0
    uint16_t lsdiid[kMaxSublinks] = {};
};

struct ControllerReport {
    HdaStatus status = HdaStatus::Ok;
    AcpiStatus acpiStatus = AcpiStatus::Ok;
    uint32_t gcap = 0;
    uint8_t vmaj = 0, vmin = 0;
    uint8_t outputStreams = 0, inputStreams = 0;
    uint32_t capPP = 0, capSPIB = 0, capDRSM = 0, capGTS = 0, capML = 0;   // offsets, 0 when absent
    uint8_t capabilityCount = 0;
    uint32_t gctl = 0;                  // after init
    unsigned resetPolls = 0;            // GCTL reads across the four reset waits
    uint32_t multiLinkCount = 0;
    MultiLink links[kMaxMultiLinks];
    int soundWire = -1;                 // index of the SoundWire alternate link
    uint8_t soundWireSublinks = 0;
    ControllerProperties acpi;          // the evaluated SNDW properties (Audio A0 decoder)
};

// Discovers the controller as Linux does on the DSP-less probe path:
//   hda_dsp_ctrl_get_caps   (hda-ctrl.c:58-131)  one reset cycle, then the capability walk
//   hda_dsp_stream_init     (hda-stream.c:918-939) stream counts from GCAP
//   hda_dsp_ctrl_init_chip  (hda-ctrl.c:186-292) reset, UNSOL, Multi-Link enumeration, LOSIDV
//   hda_sdw_check_lcount_ext (hda-dsp.c:1286-1309) hardware sublinks cover the ACPI count
// ACPI is the SNDW _DSD and its scope, decoded here with the A0 decoder
// (hda.c:652 hda_sdw_acpi_scan). BAR_LENGTH is the size of the BAR0 mapping.
ControllerReport discoverController(Mmio &mmio, PciConfig &pci, Delay &delay, uint64_t barLength, AcpiNode sndwDsd,
                                    const AcpiScope &sndwScope);

// Audio A8, the controller part of hda_suspend on the DSP-less path (hda-dsp.c:809-852):
//   hda_dsp_ctrl_stop_chip (hda-ctrl.c:294-350) stream interrupt enables and status,
//                          SIE, CIE and GIE off, WAKESTS and INTSTS cleared
//   PCI_PGCTL LSRMD set    (hda-dsp.c:843-844)
//   controller reset       (hda-dsp.c:847, hda_dsp_ctrl_link_reset(true))
HdaStatus suspendController(Mmio &mmio, PciConfig &pci, Delay &delay, const ControllerReport &r);
// Audio A8, hda_resume (hda-dsp.c:860-899) after the controller lost its state:
// PCI TCSEL cleared (:871), then hda_dsp_ctrl_init_chip (:874; hda-ctrl.c:186-292)
// as at start. The multi-link enumeration must find the SoundWire link where
// discovery found it (R), since the SoundWire code addresses it there.
HdaStatus resumeController(Mmio &mmio, PciConfig &pci, Delay &delay, const ControllerReport &r);

// --- Audio A2, what A1 read on the controller's PCI function -------------
// HDAS@1F,3 is 8086:a828 (subsystem 10ec:3070), class 0x040100, revision 0x10.
// BAR0 is 64-bit memory of 0x80000 bytes; BAR4 (the DSP BAR, never mapped in
// DSP-less mode) 64-bit memory of 0x200000. Capabilities: power management at
// 0x50, MSI at 0x60 (64-bit, one message, not enabled), vendor-specific at 0xc0.
constexpr uint32_t kPciClassAudioDsp = 0x040100;   // not 0x040300 (HD Audio without a DSP)
constexpr uint64_t kBar0LengthA1 = 0x80000;

// The PCI function's power state before the first MMIO access, as Linux's PCI
// core leaves it for a driver's probe (pci_enable_device -> pci_set_power_state
// (D0) -> pci_power_up, drivers/pci/pci.c): PMCSR is read; a function already in
// D0 is not written. Otherwise the whole PMCSR word is written 0 (D0, PME_En
// off, PME_Status untouched), the transition delay passes (10 ms from D3hot,
// 200 us from D2), PMCSR is read again and must show D0. A function that left
// D3hot without No_Soft_Reset lost its configuration: Linux restores every BAR
// (pci_restore_bars); here BAR0, the only BAR this driver maps, gets the
// address the system assigned back when it no longer reads it.
enum class PciPower : uint8_t {
    NotRun,
    AlreadyD0,      // nothing written
    PoweredUp,      // was D1, D2 or D3hot; now D0
    NoCapability,   // no power-management capability: the function has no D-states to leave
    Absent,         // PMCSR reads all ones: no function answers
    Refused,        // PMCSR still shows a D-state other than D0
};
const char *pciPowerName(PciPower p);
struct PciPowerReport {
    PciPower result = PciPower::NotRun;
    uint16_t pmcsrBefore = 0, pmcsrAfter = 0;
    bool barRestored = false;
};
// PMCAP is the capability's offset (0 when the function has none); BAR0ADDRESS
// the memory address assigned to BAR0.
PciPowerReport pciPowerUp(PciConfig &pci, Delay &delay, uint8_t pmCap, uint64_t bar0Address);

// The interrupt this driver registers, as hda_dsp_probe chooses it
// (sound/soc/sof/intel/hda.c:864-888): the MSI vector when the function has one,
// otherwise the legacy line (shared; the filter claims only its own interrupts).
// TYPES are the provider's interrupt sources in index order, as
// IOService::getInterruptType reports them.
constexpr uint32_t kInterruptTypeMessaged = 0x00010000;   // kIOInterruptTypePCIMessaged
enum class InterruptKind : uint8_t { None, Msi, Legacy };
const char *interruptKindName(InterruptKind k);
struct InterruptChoice {
    InterruptKind kind = InterruptKind::None;
    int index = -1;
};
InterruptChoice chooseInterrupt(const uint32_t *types, unsigned count);

}  // namespace BigSurfAudio
