// SPDX-License-Identifier: BSD-3-Clause
#include "Capture.hpp"

namespace BigSurfAudio {

using namespace Cap;

const char *statusName(CaptureStatus s) {
    switch (s) {
    case CaptureStatus::NotRun: return "not-run";
    case CaptureStatus::Running: return "running";
    case CaptureStatus::Stopped: return "stopped";
    case CaptureStatus::NoPeripheral: return "no-peripheral";
    case CaptureStatus::CodecParams: return "codec-params";
    case CaptureStatus::HdaParams: return "hda-params";
    case CaptureStatus::Prepare: return "prepare";
    case CaptureStatus::PowerUp: return "pde11-not-ps0";
    case CaptureStatus::Unmute: return "unmute";
    case CaptureStatus::HdaStart: return "hda-start";
    case CaptureStatus::Enable: return "enable";
    case CaptureStatus::Volume: return "volume";
    case CaptureStatus::Interrupted: return "interrupted";
    }
    return "unknown";
}

const char *reasonName(StopReason r) {
    switch (r) {
    case StopReason::None: return "none";
    case StopReason::Request: return "request";
    case StopReason::Detach: return "detach";
    case StopReason::BusError: return "bus-error";
    case StopReason::Stall: return "position-stall";
    case StopReason::StartFailed: return "start-failed";
    case StopReason::Underrun: return "underrun";
    case StopReason::IrqLost: return "stream-irq-lost";
    case StopReason::Shutdown: return "shutdown";
    case StopReason::Control: return "control";
    case StopReason::PowerDown: return "power-down";
    case StopReason::DriverStop: return "driver-stop";
    case StopReason::Hang: return "hang";
    }
    return "unknown";
}

const char *resultName(ControlResult r) {
    switch (r) {
    case ControlResult::Applied: return "applied";
    case ControlResult::Recorded: return "recorded";
    case ControlResult::OutOfRange: return "out-of-range";
    case ControlResult::Detached: return "detached";
    case ControlResult::Failed: return "failed";
    case ControlResult::RestoreClamped: return "restore-clamped";
    }
    return "unknown";
}

Capture::Capture(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props, Mmio &mmio, Delay &delay,
                 Executor &exec, const ControllerReport &hda, StopScheduler &stopper)
    : link_(link), codec_(codec), mmio_(mmio), delay_(delay), exec_(exec), stopper_(stopper),
      sdw_(link, props, kPdi, kRate, kChannels, kBps), hda_(mmio, delay, hda, kStreamIndex, kStreamTag) {
    // rt1320_sdw_hw_params, RT1320_DEV_ID capture: DP8 and DP10, ch_mask 0x3 each.
    sdw_.addSlavePort(Rt1320::kMicPortA, Rt1320::kMicPortMask);
    sdw_.addSlavePort(Rt1320::kMicPortB, Rt1320::kMicPortMask);
}

CaptureStatus Capture::failStart(CaptureStatus s, const char *step, Xfer r, uint32_t addr) {
    report_.status = s;
    report_.failedStep = step;
    report_.failedResult = r;
    report_.failedAddress = addr;
    starting_ = false;
    StopReason why = StopReason::StartFailed;
    if (startInterrupted()) {   // another thread's stop came during the start: its reason
        why = interrupted_;
        s = CaptureStatus::Interrupted;
    }
    stop(why);
    report_.status = s;
    exec_.complete(startEnded_);   // the stop that waits for this start's end
    return s;
}

void Capture::mapStream(uint8_t chMask, uint8_t tag) {
    const uint32_t o = Sdw::shimBase(link_.linkIndex()) + Sdw::shimPcmsycm(kPdi);
    unsigned lchan = 0, hchan = 0;
    if (chMask) {
        while (!(chMask & (1u << lchan))) ++lchan;               // __ffs
        for (hchan = 7; !(chMask & (1u << hchan)); --hchan) {}   // __fls
    }
    uint16_t v = mmio_.read16(o);
    v = uint16_t((v & ~(Sdw::PCMSYCM_LCHAN | Sdw::PCMSYCM_HCHAN | Sdw::PCMSYCM_STREAM | Sdw::PCMSYCM_DIR)) |
                 lchan | hchan << 4 | uint32_t(tag & 0x3f) << 8 | Sdw::PCMSYCM_DIR);   // dir 1: capture
    mmio_.write16(o, v);
}

// rt1320_pde_transition_delay (rt1320-sdw.c:1145-1167): read, compare, sleep.
bool Capture::pdeTransition(Peripheral &p, uint8_t ps, unsigned &polls, uint8_t &actual) {
    actual = 0xff;   // only a value read in this transition counts (the report keeps the last one)
    for (polls = 0; polls < Rt1320::kPdeRetry; ++polls) {
        uint8_t v = 0;
        if (read(p, Rt1320::kPde11Actual, v) == Xfer::Ok) actual = v;
        if (actual == ps) return true;
        if (starting_ && startInterrupted()) return false;   // the start's PS0 wait ends for a stop
        delay_.sleep(Rt1320::kPdeSleepMinUs, Rt1320::kPdeSleepMaxUs);
    }
    return false;
}

// FU113 CH1, CH2 then FU14 CH1, CH2. The mute is fu_dapm_mute || fu_mixer_mute[i]:
// the stage takes the mixer switches as on, as the capture use case sets them.
Xfer Capture::setMutes(Peripheral &p, uint8_t mute) {
    const uint32_t addrs[4] = {Rt1320::kFu113Mute1, Rt1320::kFu113Mute1 + 1, Rt1320::kFu14Mute1,
                               Rt1320::kFu14Mute1 + 1};
    for (uint32_t a : addrs) {
        const Xfer r = write(p, a, mute);
        if (r != Xfer::Ok) {
            report_.failedAddress = a;
            return r;
        }
    }
    return Xfer::Ok;
}

// The four channels, each a 16-bit control written and then read back as one
// bus sequence (SoundWireLink::writeMbq, readMbq).
Xfer Capture::writeVolume(Peripheral &p) {
    const uint32_t regs[4] = {Rt1320::kFu113Volume1, Rt1320::kFu113Volume1 + 1, Rt1320::kFu14Volume1,
                              Rt1320::kFu14Volume1 + 1};
    const uint16_t v = Rt1320::fu113Value(volumeStep_);
    for (uint32_t a : regs) {
        link_.yieldBus();
        const Xfer r = link_.writeMbq(p, a, v);
        if (r != Xfer::Ok) { report_.failedAddress = a; return r; }
    }
    for (unsigned c = 0; c < 4; ++c) {
        link_.yieldBus();
        const Xfer r = link_.readMbq(p, regs[c], report_.volumeRead[c]);
        if (r != Xfer::Ok) { report_.failedAddress = regs[c]; return r; }
        if (report_.volumeRead[c] != v) { report_.failedAddress = regs[c]; return Xfer::Invalid; }
    }
    return Xfer::Ok;
}

ControlResult Capture::setVolume(unsigned step) {
    ++report_.controls.requests;
    ControlResult res;
    if (step > Rt1320::kFu113MaxStep) {
        res = ControlResult::OutOfRange;
    } else if (!link_.attached() || !codec_.ready()) {
        res = ControlResult::Detached;
    } else {
        volumeStep_ = report_.volumeStep = step;
        res = ControlResult::Recorded;
        if (active_) res = writeVolume(*peripheral_) == Xfer::Ok ? ControlResult::Applied : ControlResult::Failed;
    }
    report_.controls.count(res);
    return res;
}

ControlResult Capture::setMute(bool mute) {
    ++report_.controls.requests;
    ControlResult res;
    if (!link_.attached() || !codec_.ready()) {
        res = ControlResult::Detached;
    } else {
        muted_ = report_.userMute = mute;
        res = ControlResult::Recorded;
        // While PDE11 is up the switches follow at once; before it, the start does.
        if (active_ && pdeUp_ && report_.pde11Actual == Rt1320::kPs0) {
            Peripheral &p = *peripheral_;
            res = ControlResult::Applied;
            if (setMutes(p, mute ? 1 : 0) != Xfer::Ok || read(p, Rt1320::kFu113Mute1, report_.muteRead) != Xfer::Ok ||
                report_.muteRead != (mute ? 1 : 0))
                res = ControlResult::Failed;
            if (!mute) unmuted_ = true;
        }
    }
    report_.controls.count(res);
    return res;
}

CaptureStatus Capture::start() {
    if (active_) return report_.status;
    ++report_.starts;
    report_.failedStep = "";
    report_.failedResult = Xfer::Ok;
    report_.stopReason = StopReason::None;
    pending_ = StopReason::None;
    Peripheral *p = link_.attached();
    if (!p || !codec_.ready() || codec_.mic().status != Rt1320::AmpStatus::Ok) {
        report_.status = CaptureStatus::NoPeripheral;
        return report_.status;
    }
    peripheral_ = p;
    active_ = true;
    starting_ = true;
    interrupted_ = StopReason::None;
    startUs_ = delay_.nowUs();
    report_.pcmscap = mmio_.read16(Sdw::shimBase(link_.linkIndex()) + Sdw::SHIM2_PCMSCAP);   // intel_pdi_init

    // hw_params, codec DAI: the rate of both clock sources (rt1320_sdw_hw_params :3340-3360).
    Xfer r = write(*p, Rt1320::kCs113Rate, Rt1320::kRate48000);
    if (r != Xfer::Ok) return failStart(CaptureStatus::CodecParams, "CS113", r, Rt1320::kCs113Rate);
    r = write(*p, Rt1320::kCs14Rate, Rt1320::kRate48000);
    if (r != Xfer::Ok) return failStart(CaptureStatus::CodecParams, "CS14", r, Rt1320::kCs14Rate);
    if (startInterrupted()) return failStart(CaptureStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    // hw_params, CPU DAI (intel_hw_params): PDI and Cadence port, then
    // sdw_hda_dai_hw_params (hda-dai.c:493-590): PCMSyCM cleared, then mapped.
    sdw_.configure();
    mapStream(0, 0);
    mapStream(uint8_t((1u << kChannels) - 1), hda_.tag());
    mapped_ = true;
    report_.pcmsycm = mmio_.read16(Sdw::shimBase(link_.linkIndex()) + Sdw::shimPcmsycm(kPdi));
    // hw_params, FE: the host DMA stream with the codec's format value.
    report_.hdaResult = hda_.hwParams(bdl_, data_, kBufferBytes, kPeriodBytes, kFormat);
    if (report_.hdaResult != StreamResult::Ok)
        return failStart(CaptureStatus::HdaParams, resultName(report_.hdaResult), Xfer::Ok, 0);
    // prepare: the dai link's prepare (asoc_sdw_prepare) runs sdw_prepare_stream.
    // Audio A7: the control's volume, as alsactl state would have set it (the
    // capture's ALSA control is written whenever it changes; PDE11 is still PS3).
    if (controlled_ && (r = writeVolume(*p)) != Xfer::Ok)
        return failStart(CaptureStatus::Volume, "FU113/FU14 volume", r, report_.failedAddress);
    if (startInterrupted()) return failStart(CaptureStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    r = sdw_.prepare(*p);
    if (r != Xfer::Ok)
        return failStart(CaptureStatus::Prepare, sdw_.report().failedStep, r, sdw_.report().failedAddress);
    if (startInterrupted()) return failStart(CaptureStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    // DAPM power-up: the PDE 11 supply (rt1320_pde11_event POST_PMU, :2554-2580),
    // then the FU widget (POST_PMU: fu_dapm_mute false, :2858-2875).
    pdeUp_ = true;
    if ((r = write(*p, Rt1320::kPde11Request, Rt1320::kPs0)) != Xfer::Ok)
        return failStart(CaptureStatus::PowerUp, "PDE11 request", r, Rt1320::kPde11Request);
    const uint64_t t0 = delay_.nowUs();
    const bool ps0 = pdeTransition(*p, Rt1320::kPs0, report_.pde11Polls, report_.pde11Actual);
    report_.pde11Us = delay_.nowUs() - t0;
    if (!ps0) return failStart(CaptureStatus::PowerUp, "PDE11 actual", Xfer::Ok, Rt1320::kPde11Actual);
    if (startInterrupted()) return failStart(CaptureStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    if (!(controlled_ && muted_)) {   // the user mute keeps the switches off
        unmuted_ = true;
        if ((r = setMutes(*p, 0)) != Xfer::Ok)
            return failStart(CaptureStatus::Unmute, "FU mute", r, report_.failedAddress);
    }
    if (startInterrupted()) return failStart(CaptureStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    // trigger START, TRIGGER_PRE: the FE (host DMA) first, then the BE (sdw_enable_stream).
    if ((report_.hdaResult = hda_.start()) != StreamResult::Ok)
        return failStart(CaptureStatus::HdaStart, resultName(report_.hdaResult), Xfer::Ok, 0);
    lastPos_ = watchPos_ = hda_.position();
    progressUs_ = delay_.nowUs();
    firstIrqUs_ = 0;
    report_.frames = 0;
    windowFrames_ = 0;
    for (unsigned c = 0; c < kChannels; ++c) { sumSq_[c] = 0; peak_[c] = 0; }
    streaming_ = true;
    if ((r = sdw_.enable(*p)) != Xfer::Ok)
        return failStart(CaptureStatus::Enable, sdw_.report().failedStep, r, sdw_.report().failedAddress);
    // The last wait is behind: a stop that came during any of them ends the start here.
    if (startInterrupted()) return failStart(CaptureStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    starting_ = false;
    exec_.complete(startEnded_);
    report_.status = CaptureStatus::Running;
    return report_.status;
}

void Capture::stop(StopReason why) {
    if (!active_) return;
    if (starting_) {
        // A start is waiting on a transfer in another thread. It sees the note at
        // its next step and runs the stop path itself, for this reason; this stop
        // returns when it has (or after kStartEndWaitUs).
        if (!startInterrupted()) interrupted_ = why;
        startEnded_.done = false;
        exec_.wait(startEnded_, Cap::kStartEndWaitUs);
        return;
    }
    streaming_ = false;
    report_.stopReason = why;
    report_.stopStep = "";
    report_.stopResult = Xfer::Ok;
    Peripheral &p = *peripheral_;
    auto note = [this](const char *step, Xfer r) {
        if (r != Xfer::Ok && report_.stopResult == Xfer::Ok) { report_.stopStep = step; report_.stopResult = r; }
    };
    report_.position = hda_.position();
    report_.lpib = hda_.lpib();
    // trigger STOP, FE first: the DMA stops before the ports.
    if (hda_.opened()) report_.stopHda = hda_.stop();
    if (sdw_.state() == SdwState::Enabled) note("sdw_disable_stream", sdw_.disable(p));
    // hw_free: FE (stream reset, SPIB off), then the BE's link (deprepare) and DAI (PCMSyCM).
    if (hda_.opened()) {
        const StreamResult h = hda_.hwFree();
        if (report_.stopHda == StreamResult::Ok) report_.stopHda = h;
    }
    if (sdw_.state() == SdwState::Prepared || sdw_.state() == SdwState::Disabled)
        note("sdw_deprepare_stream", sdw_.deprepare(p));
    if (sdw_.state() == SdwState::Enabled || sdw_.state() == SdwState::Prepared ||
        sdw_.state() == SdwState::Disabled) {
        // A disable or deprepare that failed (a detached peripheral): Linux leaves
        // the stream in its state; the manager port is switched off in both banks
        // and the bandwidth returned, so a later start begins from an idle bus.
        link_.cdnsWrite(Sdw::cdnsDpn(kPdi, Sdw::CDNS_DPN_CH_EN, 0), 0);
        link_.cdnsWrite(Sdw::cdnsDpn(kPdi, Sdw::CDNS_DPN_CH_EN, 1), 0);
        report_.forcedRelease = true;
    }
    sdw_.release();
    if (mapped_) {
        mapStream(0, 0);
        mapped_ = false;
        report_.pcmsycmAfterStop = mmio_.read16(Sdw::shimBase(link_.linkIndex()) + Sdw::shimPcmsycm(kPdi));
    }
    // DAPM power-down: FU (PRE_PMD mutes), then PDE 11 (PRE_PMD: PS3 and the wait).
    if (unmuted_) {
        note("FU mute", setMutes(p, 1));
        unmuted_ = false;
    }
    bool ps3 = true;   // never raised: PDE11 stayed in PS3
    if (pdeUp_) {
        const Xfer r = write(p, Rt1320::kPde11Request, Rt1320::kPs3);
        note("PDE11 PS3", r);
        // No device answered the request: there is no state change to wait for.
        ps3 = r == Xfer::Ok && pdeTransition(p, Rt1320::kPs3, report_.pde11StopPolls, report_.pde11AfterStop);
        pdeUp_ = false;
    }
    ++report_.stops;
    if (ps3) ++report_.stopsPs3;
    report_.runUs = delay_.nowUs() - startUs_;
    report_.status = CaptureStatus::Stopped;
    active_ = false;
}

void Capture::runFor(uint32_t us) {
    Completion never;
    const uint64_t end = delay_.nowUs() + us;
    while (streaming_) {
        const uint64_t now = delay_.nowUs();
        if (now >= end) break;
        exec_.wait(never, uint32_t(end - now < kWatchdogUs ? end - now : kWatchdogUs));
        watchdog();
        deferredStop();
    }
}

void Capture::watchdog() {
    if (!streaming_) return;
    const uint32_t pos = hda_.position();
    const uint64_t now = delay_.nowUs();
    if (pos != watchPos_) {
        watchPos_ = pos;
        progressUs_ = now;
        return;
    }
    if (now - progressUs_ < kStallUs) return;
    ++report_.stalls;
    pending_ = StopReason::Stall;
    stopper_.scheduleStop();
}

void Capture::deferredStop() {
    if (pending_ == StopReason::None) return;
    const StopReason why = pending_;
    pending_ = StopReason::None;
    stop(why);
}

void Capture::busError(uint32_t intstat) {
    if (!streaming_) return;
    if (intstat & Sdw::INT_PARITY) ++report_.parity;
    if (intstat & (Sdw::INT_CTRL_CLASH | Sdw::INT_DATA_CLASH)) ++report_.clash;
    if (pending_ == StopReason::None) {
        pending_ = StopReason::BusError;
        stopper_.scheduleStop();
    }
}

void Capture::detached() {
    if (!active_) return;
    pending_ = StopReason::Detach;
    stopper_.scheduleStop();
}

void Capture::streamInterrupt() {
    for (unsigned i = 0; i < 10; ++i) {   // "Loop 10 times to handle missed interrupts"
        bool complete = false;
        const bool active = hda_.check(mmio_.read32(HdaS::INTSTS), complete);
        if (active) ++report_.streamInterrupts;
        if (complete) periodElapsed();
        if (!active) break;
    }
}

// snd_sof_pcm_period_elapsed's work here: the samples up to the position are
// measured, a wrap is timestamped.
void Capture::periodElapsed() {
    ++report_.periods;
    const uint32_t pos = hda_.position();
    const uint64_t now = delay_.nowUs();
    const uint32_t from = lastPos_ / kFrameBytes, to = pos / kFrameBytes;
    uint32_t frames;
    if (pos < lastPos_) {
        consume(from, kBufferFrames);
        consume(0, to);
        frames = kBufferFrames - from + to;
        ++report_.wraps;
        if (hook_) hook_->wrapped();
    } else {
        consume(from, to);
        frames = to - from;
    }
    if (pos != lastPos_) { progressUs_ = now; watchPos_ = pos; }
    lastPos_ = pos;
    report_.frames += frames;
    report_.position = pos;
    if (!firstIrqUs_) {
        firstIrqUs_ = now;
        firstIrqFrames_ = report_.frames;
    } else if (now > firstIrqUs_) {
        report_.frameRateMilliHz =
            uint32_t((report_.frames - firstIrqFrames_) * 1000000000ull / (now - firstIrqUs_));
    }
}

namespace {
// round(32767 * cos(2 pi n / 48)): one cycle of 1 kHz at 48 kHz; sin(n) = cos(n + 36).
constexpr int32_t kCos48[48] = {32767, 32487, 31650, 30273, 28377, 25996, 23170, 19947, 16384, 12539, 8481, 4277,
                                0, -4277, -8481, -12539, -16383, -19947, -23170, -25996, -28377, -30273, -31650,
                                -32487, -32767, -32487, -31650, -30273, -28377, -25996, -23170, -19947, -16384,
                                -12539, -8481, -4277, 0, 4277, 8481, 12539, 16384, 19947, 23170, 25996, 28377, 30273,
                                31650, 32487};
uint32_t isqrt(uint64_t v) {
    uint64_t r = 0, bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    return uint32_t(r);
}
}  // namespace

// The amplitude of the 1 kHz bin: 2 |sum x cos, sum x sin| / (N * 32767).
void Capture::setToneWindow(ToneWindow w) {
    if (toneWindow_ != ToneWindow::Off && binFrames_) {
        uint32_t *level = report_.tone, *rms = report_.toneRms, *frames = &report_.toneFrames;
        if (toneWindow_ == ToneWindow::Startup) {
            level = report_.startupTone;
            rms = report_.startupRms;
            frames = &report_.startupToneFrames;
        } else if (toneWindow_ == ToneWindow::PreTone) {
            level = report_.preTone;
            rms = report_.preToneRms;
            frames = &report_.preToneFrames;
        }
        for (unsigned c = 0; c < kChannels; ++c) {
            const int64_t div = int64_t(binFrames_) * 32767;
            const int64_t i = 2 * binI_[c] / div, q = 2 * binQ_[c] / div;
            level[c] = isqrt(uint64_t(i * i + q * q));
            rms[c] = isqrt(binSumSq_[c] / binFrames_);
        }
        *frames = binFrames_;
    }
    toneWindow_ = w;
    binFrames_ = 0;
    for (unsigned c = 0; c < kChannels; ++c) {
        binI_[c] = binQ_[c] = 0;
        binSumSq_[c] = 0;
    }
    if (w == ToneWindow::Startup) {
        report_.startupToneFrames = report_.preToneFrames = report_.toneFrames = 0;
        for (unsigned c = 0; c < kChannels; ++c) {
            report_.startupTone[c] = report_.preTone[c] = report_.tone[c] = 0;
            report_.startupRms[c] = report_.preToneRms[c] = report_.toneRms[c] = 0;
        }
    }
}

// The level of each channel as 24-bit samples in the high bytes of their
// containers (the HDA layout of a 24-bit format); BitsSeen shows the layout used.
void Capture::consume(uint32_t fromFrame, uint32_t toFrame) {
    if (!data_.cpu) return;
    for (uint32_t f = fromFrame; f < toFrame; ++f) {
        const uint8_t *frame = data_.cpu + f * kFrameBytes;
        for (unsigned c = 0; c < kChannels; ++c) {
            const uint8_t *b = frame + c * kContainerBytes;
            const uint32_t raw = uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24;
            report_.bitsSeen |= raw;
            const int32_t s = int32_t(raw) >> 8;
            const uint32_t mag = uint32_t(s < 0 ? -int64_t(s) : s);
            const uint64_t sq = uint64_t(mag) * mag;
            sumSq_[c] += sq;
            if (mag > peak_[c]) peak_[c] = mag;
            if (toneWindow_ != ToneWindow::Off) {
                binSumSq_[c] += sq;
                binI_[c] += int64_t(s) * kCos48[binPhase_];
                binQ_[c] += int64_t(s) * kCos48[(binPhase_ + 36) % 48];
            }
        }
        binPhase_ = binPhase_ == 47 ? 0 : binPhase_ + 1;
        if (toneWindow_ != ToneWindow::Off) ++binFrames_;
        if (++windowFrames_ == kRate) {
            for (unsigned c = 0; c < kChannels; ++c) {
                report_.rms[c] = isqrt(sumSq_[c] / kRate);
                report_.peak[c] = peak_[c];
                sumSq_[c] = 0;
                peak_[c] = 0;
            }
            ++report_.rmsWindows;
            windowFrames_ = 0;
        }
    }
}

}  // namespace BigSurfAudio
