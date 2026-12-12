// SPDX-License-Identifier: BSD-3-Clause
// Audio A8; see Power.hpp. Line references are to Linux v7.3.
#include "Power.hpp"

namespace BigSurfAudio {

const char *resumeName(ResumeResult r) {
    switch (r) {
    case ResumeResult::NotRun: return "not-run";
    case ResumeResult::Ok: return "ok";
    case ResumeResult::Controller: return "controller";
    case ResumeResult::Link: return "link";
    case ResumeResult::PeripheralAbsent: return "peripheral-absent";
    case ResumeResult::AmpInit: return "amp-init";
    case ResumeResult::MicInit: return "mic-init";
    case ResumeResult::PciPower: return "pci-power";
    }
    return "unknown";
}

void Power::stopStreams(StopReason why) {
    if (report_.down || streamsDown_) return;
    streamsDown_ = true;
    ++report_.powerDowns;
    report_.lastReason = why;
    // The card suspend stops every stream (SNDRV_PCM_TRIGGER_SUSPEND) and DAPM
    // powers its widgets down before the devices suspend; here each stream's one
    // stop path: the speaker mutes FU21 first, then PDE23 PS3.
    // Audio A7a: the output ceiling goes back to level 0 whether or not a stream runs.
    if (speaker_) {
        if (speaker_->active()) ++report_.streamsStopped;
        speaker_->powerOff(why);
    }
    if (capture_ && capture_->streaming()) {
        ++report_.streamsStopped;
        capture_->stop(why);
    }
    // The acceptance reading: both power domains in PS3 before the bus stops.
    // rt1320_dev_suspend (rt1320-sdw.c:3628-3638) only marks the regmaps cache-only.
    if (Peripheral *p = link_.attached()) {
        link_.read(*p, Rt1320::kPde23Actual, report_.pde23AtDown);
        link_.read(*p, Rt1320::kPde11Actual, report_.pde11AtDown);
    }
}

void Power::busDown() {
    if (!streamsDown_) return;
    streamsDown_ = false;
    // Audio A8b: hda_dsp_suspend stops the chip's interrupts before anything else
    // goes down; from here the link's handlers leave the controller alone.
    link_.disableControllerInterrupts();
    // intel_suspend (intel_auxdevice.c:634-680) on an active link: sdw_intel_stop_bus(false).
    report_.linkDown = link_.stopBus(false);
    // hda_dsp_suspend (hda-dsp.c:1010-1068) to D3: hda_suspend (:780-858). The DSP
    // interrupts (:809, lnl_dsp_disable_interrupts) live in the DSP BAR, which
    // DSP-less mode never maps; hda_bus_ml_suspend (:819) powers down the HDA
    // (non-alternate) link, which this driver never powered.
    report_.controllerDown = suspendController(mmio_, pci_, delay_, hda_);
    report_.intctlAtDown = mmio_.read32(Hda::INTCTL);
    report_.down = true;
}

ResumeResult Power::restore(uint32_t timeoutUs) {
    if (!report_.down) return report_.lastResume;
    ++report_.resumes;
    report_.down = false;
    const uint64_t t0 = delay_.nowUs();
    ResumeResult res = ResumeResult::Ok;
    // The PCI core has the function in D0 before a driver's resume callback runs
    // (pci_pm_resume -> pci_pm_default_resume_early); nothing here touches the
    // controller's registers while PMCSR shows another state.
    report_.pciAtResume = pciPowerUp(pci_, delay_, pmCap_, bar0Address_);
    if (report_.pciAtResume.result == PciPower::Absent || report_.pciAtResume.result == PciPower::Refused) {
        res = ResumeResult::PciPower;
    } else if ((report_.controllerUp = resumeController(mmio_, pci_, delay_, hda_)) != HdaStatus::Ok) {
        // hda_dsp_resume (hda-dsp.c:901-951), not from D0I3: hda_resume (:860-899).
        res = ResumeResult::Controller;
    } else {
        // hda_dsp_ctrl_init_chip's interrupt enables (hda-ctrl.c:262-270).
        link_.enableControllerInterrupts();
        // intel_resume (intel_auxdevice.c:721-775); the attach that follows runs
        // Rt1320::Driver::updateStatus (rt1320_update_status, :2535-2552).
        report_.linkUp = link_.resumeBus();
        if (report_.linkUp != LinkStatus::Ok) {
            res = ResumeResult::Link;
        } else if (!link_.waitForInitialization(timeoutUs)) {   // rt1320_dev_resume (:3642-3653)
            res = ResumeResult::PeripheralAbsent;
            ++report_.absentAfterResume;
        } else {
            report_.reenumerationUs = link_.lastAttachUs();
            if (report_.reenumerationUs > report_.maxReenumerationUs) report_.maxReenumerationUs = report_.reenumerationUs;
            const Rt1320::AmpReport &a = codec_.amp();
            report_.amp = a.status;
            report_.mic = codec_.mic().status;
            report_.ampRewritten = a.rewritten;
            report_.hashMatch = codec_.amplifierReady();
            if (report_.mic != Rt1320::AmpStatus::Ok) res = ResumeResult::MicInit;
            if (!report_.hashMatch) res = ResumeResult::AmpInit;
            // The fresh init is the verification a fault before the power-down asked for.
            if (report_.hashMatch && speaker_) speaker_->amplifierReinitialised();
        }
    }
    if (res != ResumeResult::Ok) ++report_.resumeFailures;
    report_.lastResume = res;
    report_.restoreUs = delay_.nowUs() - t0;
    // Audio A8a: an engine the power-down stopped under IOAudioFamily is told now, not during the sleep.
    if (speaker_) speaker_->restored();
    return res;
}

}  // namespace BigSurfAudio
