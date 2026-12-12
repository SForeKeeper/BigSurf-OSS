// SPDX-License-Identifier: BSD-3-Clause
// Audio A8: the power-down before a hibernation (and a shutdown in stage 8) and
// the restore after it, in the order of Linux's system suspend and resume for
// this machine in DSP-less mode (device children first on suspend, parents first
// on resume):
//   power-down  the streams' one stop paths (speaker: FU21 muted, PDE23 PS3;
//               capture: FU mute, PDE11 PS3), as the card suspend stops them;
//               the SoundWire bus (intel_suspend -> sdw_intel_stop_bus);
//               the controller (hda_dsp_suspend -> hda_suspend)
//   restore     the controller (hda_dsp_resume -> hda_resume: TCSEL,
//               hda_dsp_ctrl_init_chip), its interrupts; the codec told to
//               re-initialise; the SoundWire bus (intel_resume: link power-up,
//               peripherals UNATTACHED, start bus); the wait for the peripheral's
//               initialisation (rt1320_dev_resume, RT1320_PROBE_TIMEOUT), in
//               which the attach re-runs rt1320_io_init: the amplifier table
//               and its readback, then the SmartMic table
// No stream restarts here: the amplifier stays muted in PS3 until macOS starts
// the output engine again. A peripheral that does not come back leaves the
// device published and every engine start refused (NoPeripheral).
// Portable: the kext calls these under its command gate from setPowerState.
#pragma once
#include "Speaker.hpp"

namespace BigSurfAudio {

enum class ResumeResult : uint8_t {
    NotRun,
    Ok,                 // re-enumerated, SmartMic and amplifier re-initialised, hash matched
    Controller,         // the controller reset or its multi-link layout failed
    PciPower,           // the PCI function did not reach D0; no register was touched
    Link,               // link power-up or start bus failed
    PeripheralAbsent,   // nothing attached within RT1320_PROBE_TIMEOUT
    AmpInit,            // the peripheral attached; the amplifier init or its verification failed
    MicInit,            // the SmartMic table failed
};
const char *resumeName(ResumeResult r);

struct PowerReport {
    unsigned powerDowns = 0, resumes = 0, resumeFailures = 0, absentAfterResume = 0;
    unsigned streamsStopped = 0;          // streams the power-downs found running
    bool down = false;                    // between a power-down and its restore
    // the last power-down
    StopReason lastReason = StopReason::None;
    LinkStatus linkDown = LinkStatus::NotRun;
    HdaStatus controllerDown = HdaStatus::Ok;
    uint8_t pde23AtDown = 0xff, pde11AtDown = 0xff;   // read before the bus stops
    uint32_t intctlAtDown = 0xffffffffu;              // Audio A8b: INTCTL after the controller's suspend
    PciPowerReport pciAtResume;                       // the function's D-state before the restore's first MMIO
    // the last restore
    ResumeResult lastResume = ResumeResult::NotRun;
    HdaStatus controllerUp = HdaStatus::Ok;
    LinkStatus linkUp = LinkStatus::NotRun;
    uint64_t reenumerationUs = 0, maxReenumerationUs = 0;   // start bus to the peripheral's initialisation
    uint64_t restoreUs = 0;
    Rt1320::AmpStatus amp = Rt1320::AmpStatus::NotRun, mic = Rt1320::AmpStatus::NotRun;
    bool ampRewritten = false, hashMatch = false;
};

class Power {
public:
    Power(SoundWireLink &link, Rt1320::Driver &codec, Capture *capture, Speaker *speaker, Mmio &mmio, PciConfig &pci,
          Delay &delay, const ControllerReport &hda)
        : link_(link), codec_(codec), capture_(capture), speaker_(speaker), mmio_(mmio), pci_(pci), delay_(delay),
          hda_(hda) {}
    // The power-down, in two steps (Audio A8b). WHY is PowerDown (sleep,
    // hibernation) or Shutdown.
    //   stopStreams: each stream's one stop path (FU21 mute and PDE23 PS3 first),
    //     which needs the controller interrupt for its transfers;
    //   the kext then disables its interrupt source;
    //   busDown: the controller interrupts off, the bus, the controller. Nothing in
    //     it waits for an interrupt.
    void stopStreams(StopReason why);
    void busDown();
    // The function's power-management capability and the address assigned to
    // BAR0: the restore brings the function to D0 before its first MMIO access,
    // as the start does (pciPowerUp).
    void setPci(uint8_t pmCap, uint64_t bar0Address) { pmCap_ = pmCap; bar0Address_ = bar0Address; }
    // TIMEOUTUS bounds the wait for the peripheral (RT1320_PROBE_TIMEOUT).
    ResumeResult restore(uint32_t timeoutUs);
    const PowerReport &report() const { return report_; }

private:
    SoundWireLink &link_;
    Rt1320::Driver &codec_;
    Capture *capture_;
    Speaker *speaker_;
    Mmio &mmio_;
    PciConfig &pci_;
    Delay &delay_;
    const ControllerReport &hda_;
    PowerReport report_;
    bool streamsDown_ = false;   // stopStreams has run and busDown has not
    uint8_t pmCap_ = 0;
    uint64_t bar0Address_ = 0;
};

}  // namespace BigSurfAudio
