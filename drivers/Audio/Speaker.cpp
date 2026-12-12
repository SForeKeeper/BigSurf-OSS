// SPDX-License-Identifier: BSD-3-Clause
#include "Speaker.hpp"

namespace BigSurfAudio {

using namespace Spk;

namespace {
// round(kToneAmplitude * sin(2 pi n / 48)): one cycle of the 1 kHz tone at 48 kHz.
constexpr int32_t kTone[48] = {
    0, 108946, 216027, 319413, 417333, 508112, 590198, 662185, 722842, 771131, 806225, 827525,
    834666, 827525, 806225, 771131, 722842, 662185, 590198, 508112, 417333, 319413, 216027, 108946,
    0, -108946, -216027, -319413, -417333, -508112, -590198, -662185, -722842, -771131, -806225, -827525,
    -834666, -827525, -806225, -771131, -722842, -662185, -590198, -508112, -417333, -319413, -216027, -108946};
static_assert(kTone[12] == kToneAmplitude && kTone[36] == -kToneAmplitude && kToneAmplitude < kToneCeiling,
              "the tone's peak is under -20 dBFS");
}  // namespace

const char *statusName(SpeakerStatus s) {
    switch (s) {
    case SpeakerStatus::NotRun: return "not-run";
    case SpeakerStatus::Running: return "running";
    case SpeakerStatus::Stopped: return "stopped";
    case SpeakerStatus::NoPeripheral: return "no-peripheral";
    case SpeakerStatus::AmpNotReady: return "amp-not-initialised";
    case SpeakerStatus::VolumeRefused: return "volume-above-ceiling";
    case SpeakerStatus::CodecParams: return "codec-params";
    case SpeakerStatus::HdaParams: return "hda-params";
    case SpeakerStatus::Volume: return "volume";
    case SpeakerStatus::Prepare: return "prepare";
    case SpeakerStatus::NotMuted: return "not-muted";
    case SpeakerStatus::McuNotReady: return "mcu-not-ready";
    case SpeakerStatus::PowerUp: return "pde23-not-ps0";
    case SpeakerStatus::Unmute: return "unmute";
    case SpeakerStatus::Enable: return "enable";
    case SpeakerStatus::ToneRoute: return "tone-route";
    case SpeakerStatus::HdaStart: return "hda-start";
    case SpeakerStatus::Ps0Phase: return "ps0-phase";
    case SpeakerStatus::Interrupted: return "interrupted";
    case SpeakerStatus::Busy: return "busy";
    case SpeakerStatus::FaultLatched: return "fault-latched";
    }
    return "unknown";
}

// The playback stream is the first output stream: index ISS, tag 1 (hda-stream.c:1008-1012).
Speaker::Speaker(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props, Mmio &mmio, Delay &delay,
                 Executor &exec, const ControllerReport &hda, StopScheduler &stopper, Capture *capture)
    : link_(link), codec_(codec), mmio_(mmio), delay_(delay), exec_(exec), stopper_(stopper), capture_(capture),
      sdw_(link, props, kPdi, kRate, kChannels, kBps, SdwDir::Tx), hda_(mmio, delay, hda, hda.inputStreams, kStreamTag),
      volumeStep_(kFu21InitialStep < kFu21CeilingStep ? kFu21InitialStep : kFu21CeilingStep) {
    // rt1320_sdw_hw_params, playback on RT1320_AIF1: DP1 (:3281-3285), ch_mask 0x3.
    sdw_.addSlavePort(Rt1320::kSpkPort, Rt1320::kSpkPortMask);
    setLevel(0);   // Audio A7a: both limits at -30 dB until an administrator raises them
    report_.volumeStep = volumeStep_;
}

const char *ceilingResultName(CeilingResult r) {
    switch (r) {
    case CeilingResult::None: return "none";
    case CeilingResult::Raised: return "raised";
    case CeilingResult::Lowered: return "lowered";
    case CeilingResult::Unchanged: return "unchanged";
    case CeilingResult::TooLarge: return "refused-more-than-3-db";
    case CeilingResult::TooSoon: return "refused-too-soon";
    case CeilingResult::FaultPending: return "refused-fault-pending";
    case CeilingResult::Detached: return "refused-no-amplifier";
    case CeilingResult::AtMaximum: return "refused-at-maximum";
    case CeilingResult::NotLower: return "refused-not-lower";
    case CeilingResult::Failed: return "failed";
    }
    return "unknown";
}

// The level in force: the sample-path gain at once (the next range the stage
// writes), the FU21 ceiling for every later write, and a stored volume above the
// new ceiling brought down to it. No level above the cap is held.
void Speaker::setLevel(unsigned level) {
    level_ = level > Level::kMax ? Level::kMax : level;
    stage_.setSampleLevel(Level::sampleLevel(level_));
    report_.level = level_;
    report_.ceilingStep = ceiling();
    if (volumeStep_ > ceiling()) volumeStep_ = report_.volumeStep = ceiling();
}

CeilingResult Speaker::refuseRaise(CeilingResult r) {
    ++report_.raiseRefusals;
    report_.lastCeiling = r;
    return r;
}

CeilingResult Speaker::raiseCeiling(unsigned units) {
    if (!units || units > Level::kMaxRaise) return refuseRaise(CeilingResult::TooLarge);
    if (verifyPending_ || latched_ || pending_ != StopReason::None) return refuseRaise(CeilingResult::FaultPending);
    if (!link_.attached() || !codec_.ready() || !codec_.amplifierReady()) return refuseRaise(CeilingResult::Detached);
    if (level_ >= Level::kMax) return refuseRaise(CeilingResult::AtMaximum);
    const uint64_t now = delay_.nowUs();
    if (!raiseWindow_.ready(now)) return refuseRaise(CeilingResult::TooSoon);
    raiseWindow_.consume(now);
    // "At most 3 dB a request": a raise that would pass the cap stops at the cap
    // (setLevel), less than was asked for and never more.
    setLevel(Level::raisedLevel(level_, units));
    ++report_.raises;
    report_.lastCeiling = CeilingResult::Raised;
    return CeilingResult::Raised;
}

CeilingResult Speaker::lowerCeiling(unsigned level) {
    CeilingResult res = CeilingResult::Lowered;
    if (level > level_) {
        res = CeilingResult::NotLower;
    } else if (level == level_) {
        res = CeilingResult::Unchanged;
    } else {
        setLevel(level);
        ++report_.lowers;
        // The part still holds the volume last written to it, the control's (the
        // engine) or the ceiling the tone started at: when that is above the new
        // ceiling, the ceiling goes into the part now.
        if (active_ && partStep_ > ceiling() && writeVolumes(*peripheral_, ceiling()) != Xfer::Ok) {
            res = CeilingResult::Failed;
            stop(StopReason::Control);
        }
    }
    report_.lastCeiling = res;
    return res;
}

void Speaker::resetCeiling(StopReason why) {
    ++report_.resetEvents;
    report_.lastReset = why;
    if (level_) ++report_.resets;
    setLevel(0);
}

void Speaker::powerOff(StopReason why) {
    if (active_) stop(why);
    else resetCeiling(why);
}

SpeakerStatus Speaker::failStart(SpeakerStatus s, const char *step, Xfer r, uint32_t addr) {
    report_.status = s;
    report_.failedStep = step;
    report_.failedResult = r;
    report_.failedAddress = addr;
    starting_ = false;
    StopReason why = StopReason::StartFailed;
    if (startInterrupted()) {
        // Another thread's stop came during the start and sent the mute and the PS3
        // request: the stop path runs here, for its reason, and waits for PS3.
        why = interrupted_;
        s = SpeakerStatus::Interrupted;
        ++report_.startsInterrupted;
        pdeUp_ = true;
    }
    stop(why);
    report_.status = s;
    exec_.complete(startEnded_);   // the stop that waits for this start's end
    return s;
}

const char *ps0StatusName(Ps0Status s) {
    switch (s) {
    case Ps0Status::NotRun: return "not-run";
    case Ps0Status::Ok: return "ok";
    case Ps0Status::NotNeeded: return "not-needed";
    case Ps0Status::NotMuted: return "not-muted";
    case Ps0Status::McuNotReady: return "mcu-not-ready";
    case Ps0Status::RequestFailed: return "request-failed";
    case Ps0Status::NeverPs0: return "never-ps0";
    case Ps0Status::WriteFailed: return "write-failed";
    case Ps0Status::ReadbackFailed: return "readback-failed";
    case Ps0Status::UnmutedAfter: return "unmuted-after";
    case Ps0Status::NeverPs3: return "never-ps3";
    }
    return "unknown";
}

SpeakerStatus Speaker::failPs0(Ps0Status s, const char *step, Xfer r, uint32_t addr) {
    report_.ps0.status = s;
    report_.ps0.failedResult = r;
    report_.ps0.failedAddress = addr;
    report_.ps0.durationUs = delay_.nowUs() - startUs_;
    // The stop path: FU21 muted, PDE23 PS3 when the request went out, read back.
    return failStart(SpeakerStatus::Ps0Phase, step, r, addr);
}

// Audio A6c (see Speaker.hpp). The caller has set active_ and ampTouched_, so a
// failure's stop path mutes and requests PS3.
SpeakerStatus Speaker::ps0Phase(Peripheral &p) {
    Ps0Report &s = report_.ps0;
    const unsigned runs = s.runs;
    s = Ps0Report();
    s.runs = runs + 1;
    if (!codec_.ps0PhaseNeeded()) {
        s.status = Ps0Status::NotNeeded;
        codec_.setPs0Done();
        return SpeakerStatus::Running;
    }
    Xfer r = Xfer::Ok;
    for (unsigned c = 0; c < 2; ++c) {
        const uint32_t m = c ? Rt1320::kFu21Mute2 : Rt1320::kFu21Mute1;
        if ((r = link_.read(p, m, s.muteBefore[c])) != Xfer::Ok) return failPs0(Ps0Status::NotMuted, "FU21 mute read", r, m);
        if (s.muteBefore[c] != 1) return failPs0(Ps0Status::NotMuted, "FU21 mute", Xfer::Ok, m);
    }
    // rt1320_vc_preset waits for the MCU before its PS0 request (:2353-2362).
    bool ready = false;
    for (unsigned polls = 0; polls < Rt1320::kKr0Retry && !ready; ++polls) {
        if (link_.read(p, Rt1320::kKr0IntReady, s.kr0) == Xfer::Ok && s.kr0 == Rt1320::kKr0Ready) ready = true;
        else delay_.sleep(Rt1320::kKr0SleepMinUs, Rt1320::kKr0SleepMaxUs);
    }
    if (!ready) return failPs0(Ps0Status::McuNotReady, "KR0_INT_READY", Xfer::Ok, Rt1320::kKr0IntReady);
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    pdeUp_ = true;   // from here the stop path requests PS3
    if ((r = link_.write(p, Rt1320::kPde23Request, Rt1320::kPs0)) != Xfer::Ok)
        return failPs0(Ps0Status::RequestFailed, "PDE23 request", r, Rt1320::kPde23Request);
    if (!pdeTransition(p, Rt1320::kPs0, s.ps0Polls, s.pde23During))
        return failPs0(Ps0Status::NeverPs0, "PDE23 actual", Xfer::Ok, Rt1320::kPde23Actual);
    const Rt1320::Ps0Block b = codec_.writePs0Block(p);
    s.entries = b.entries;
    s.written = b.written;
    s.readCount = b.readCount;
    s.mismatches = b.mismatches;
    s.mismatchValue = b.mismatchValue;
    if (b.written != b.entries || !b.entries) return failPs0(Ps0Status::WriteFailed, "PS0 block write", b.result, b.failedAddress);
    // A read of the readback that was not answered is a bus error. A compared
    // address that read back another value is a reading (the block's lists): Linux
    // writes these registers and reads none back (rt1320_vc_blind_write, :208-253;
    // its cache answers for them), so it decides nothing here either.
    if (b.result != Xfer::Ok) return failPs0(Ps0Status::ReadbackFailed, "PS0 block readback", b.result, b.failedAddress);
    // Still muted and still at PS0 once the block is in.
    for (unsigned c = 0; c < 2; ++c) {
        const uint32_t m = c ? Rt1320::kFu21Mute2 : Rt1320::kFu21Mute1;
        if ((r = link_.read(p, m, s.muteAfter[c])) != Xfer::Ok || s.muteAfter[c] != 1)
            return failPs0(Ps0Status::UnmutedAfter, "FU21 mute", r, m);
    }
    s.pde23During = 0xff;
    link_.read(p, Rt1320::kPde23Actual, s.pde23During);
    // Back to PS3 (:253-254), as the normal start sequence expects it.
    r = link_.write(p, Rt1320::kPde23Request, Rt1320::kPs3);
    if (r != Xfer::Ok) return failPs0(Ps0Status::NeverPs3, "PDE23 PS3", r, Rt1320::kPde23Request);
    if (!pdeTransition(p, Rt1320::kPs3, s.ps3Polls, s.pde23After))
        return failPs0(Ps0Status::NeverPs3, "PDE23 PS3", Xfer::Ok, Rt1320::kPde23Actual);
    pdeUp_ = false;
    s.status = Ps0Status::Ok;
    if (b.mismatches) s.failedAddress = b.failedAddress;   // the first address that read back another value
    s.durationUs = delay_.nowUs() - startUs_;
    codec_.finishPs0(p);   // done; reads the analog registers for the report
    return SpeakerStatus::Running;
}

const char *ps0OnlyResultName(Ps0OnlyResult r) {
    switch (r) {
    case Ps0OnlyResult::NotRun: return "not-run";
    case Ps0OnlyResult::Ok: return "ok";
    case Ps0OnlyResult::NotNeeded: return "refused-not-needed";
    case Ps0OnlyResult::Busy: return "refused-busy";
    case Ps0OnlyResult::FaultLatched: return "refused-fault-latched";
    case Ps0OnlyResult::NoPeripheral: return "refused-no-peripheral";
    case Ps0OnlyResult::AmpNotReady: return "refused-amp-not-initialised";
    case Ps0OnlyResult::Failed: return "failed";
    }
    return "unknown";
}

// Audio A6: the PS0-only command (see Speaker.hpp). The admission is begin's for
// a tone; what runs is begin's volume write and ps0Phase, and then the stop path.
Ps0OnlyResult Speaker::ps0Only(bool commandBusy) {
    Ps0OnlyReport &o = report_.ps0Only;
    ++o.commands;
    const auto refuse = [&o](Ps0OnlyResult r) {
        ++o.refused;
        return o.last = r;
    };
    if (commandBusy || active_ || starting_) return refuse(Ps0OnlyResult::Busy);
    if (latched_) return refuse(Ps0OnlyResult::FaultLatched);
    Peripheral *p = link_.attached();
    if (!p || !codec_.ready()) return refuse(Ps0OnlyResult::NoPeripheral);
    if (!codec_.amplifierReady()) return refuse(Ps0OnlyResult::AmpNotReady);
    if (!codec_.ps0PhaseNeeded()) return refuse(Ps0OnlyResult::NotNeeded);
    if (codec_.identity().detaches != detachesSeen_) {   // as begin: a detach nobody was told of
        detachesSeen_ = codec_.identity().detaches;
        report_.verifyPending = verifyPending_ = true;
    }
    if (!verified(*p)) return refuse(Ps0OnlyResult::AmpNotReady);
    report_.failedStep = "";
    report_.failedResult = Xfer::Ok;
    report_.stopReason = StopReason::None;
    report_.volumeStep = ceiling();
    report_.engine = report_.userMute = false;
    report_.muteAfterStop[0] = report_.muteAfterStop[1] = report_.pde23AfterStop = 0xff;
    pending_ = StopReason::None;
    silent_ = report_.silent = false;
    engine_ = false;
    peripheral_ = p;
    active_ = true;
    starting_ = true;
    interrupted_ = StopReason::None;
    startUs_ = delay_.nowUs();
    ampTouched_ = true;
    finishOnAttach_ = false;
    // FU21's volume before the PS0 request, read back (as begin).
    SpeakerStatus s = SpeakerStatus::Running;
    const Xfer v = writeVolumes(*p, report_.volumeStep);
    if (v != Xfer::Ok)
        s = failStart(SpeakerStatus::Volume, v == Xfer::Invalid ? "FU21 volume readback" : "FU21 volume", v,
                      report_.failedAddress);
    else if (startInterrupted())
        s = failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    else
        s = ps0Phase(*p);
    if (s == SpeakerStatus::Running && startInterrupted())
        s = failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    if (s == SpeakerStatus::Running) {
        // PDE23 is back in PS3 by the phase's own wait. The stop path ends the
        // command: both mutes written on again, then they and PDE23 read back. A
        // detach or bus error noted meanwhile is its reason.
        const StopReason why = pending_ == StopReason::None ? StopReason::Request : pending_;
        pending_ = StopReason::None;
        starting_ = false;
        stop(why);
        exec_.complete(startEnded_);
        // A mute write of that stop the part did not answer is a fault here even
        // when the readback then showed the amplifier silent.
        if (report_.stopResult != Xfer::Ok && !latched_) {
            resetCeiling(StopReason::BusError);
            latchFault(StopReason::BusError);
        }
    }
    o.muteAfter[0] = report_.muteAfterStop[0];
    o.muteAfter[1] = report_.muteAfterStop[1];
    o.pde23After = report_.pde23AfterStop;
    const bool off = o.muteAfter[0] == 1 && o.muteAfter[1] == 1 && o.pde23After == Rt1320::kPs3;
    if (s != SpeakerStatus::Running || latched_ || !off) return o.last = Ps0OnlyResult::Failed;
    return o.last = Ps0OnlyResult::Ok;
}

// The verification a fault or a detach left pending, before the amplifier powers
// (reads only). Its reads release the gate: a second start is refused meanwhile.
bool Speaker::verified(Peripheral &p) {
    if (!verifyPending_) return true;
    starting_ = true;
    const bool same = codec_.verifyAmplifier(p);
    starting_ = false;
    if (!same) {
        ++report_.verifyRefusals;
        return false;
    }
    report_.verifyPending = verifyPending_ = false;
    return true;
}

// hdac_bus_eml_sdw_map_stream_ch (hda-mlink.c:850-884), direction 0: playback.
void Speaker::mapStream(uint8_t chMask, uint8_t tag) {
    const uint32_t o = Sdw::shimBase(link_.linkIndex()) + Sdw::shimPcmsycm(kPdi);
    unsigned lchan = 0, hchan = 0;
    if (chMask) {
        while (!(chMask & (1u << lchan))) ++lchan;
        for (hchan = 7; !(chMask & (1u << hchan)); --hchan) {}
    }
    uint16_t v = mmio_.read16(o);
    v = uint16_t((v & ~(Sdw::PCMSYCM_LCHAN | Sdw::PCMSYCM_HCHAN | Sdw::PCMSYCM_STREAM | Sdw::PCMSYCM_DIR)) | lchan |
                 hchan << 4 | uint32_t(tag & 0x3f) << 8);
    mmio_.write16(o, v);
}

SpeakerStatus Speaker::snapshotToneRoute(Peripheral &p) {
    // The initial ring has settled past the ramp. Read one cycle of the packed
    // PCM from the DMA buffer itself.
    if (data_.cpu) {
        const uint32_t frame = 2 * kToneRampFrames;
        for (unsigned i = frame; i < frame + 48; ++i) {
            for (unsigned ch = 0; ch < kChannels; ++ch) {
                const uint8_t *b = data_.cpu + i * kFrameBytes + ch * kContainerBytes;
                const int32_t sample = int32_t(uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24) >> 8;
                const uint32_t peak = uint32_t(sample < 0 ? -sample : sample);
                if (peak > report_.toneDmaPeak[ch]) report_.toneDmaPeak[ch] = peak;
            }
        }
    }
    const uint8_t bank = link_.busParams().currBank;
    report_.toneBank = bank;
    report_.toneManagerChannels = link_.cdnsRead(Sdw::cdnsDpn(kPdi, Sdw::CDNS_DPN_CH_EN, bank));
    const struct Readout { uint32_t address; uint8_t &value; const char *step; } reads[] = {
        {Sdw::dpn(Rt1320::kSpkPort, Sdw::DPN_CHANNELEN, bank), report_.toneDp1Channels, "tone DP1 channel enable"},
        {Rt1320::kFu21Mute1, report_.toneMutes[0], "tone FU21 mute L"},
        {Rt1320::kFu21Mute2, report_.toneMutes[1], "tone FU21 mute R"},
    };
    for (const Readout &read : reads) {
        const Xfer result = link_.read(p, read.address, read.value);
        if (result != Xfer::Ok) return failStart(SpeakerStatus::ToneRoute, read.step, result, read.address);
        if (startInterrupted())
            return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    }
    return SpeakerStatus::Running;
}

// The MBQ write of regmap-sdw-mbq: the high byte to SDW_SDCA_MBQ_CTL(reg), then
// the low byte to reg, which commits the value.
Xfer Speaker::writeVolume(Peripheral &p, uint32_t reg, uint16_t value) {
    return link_.writeMbq(p, reg, value);   // both bytes under one hold of the message lock
}

Xfer Speaker::readVolume(Peripheral &p, uint32_t reg, uint16_t &value) {
    return link_.readMbq(p, reg, value);
}

// OT23 L then R: the FU21 mute controls of CH_01 and CH_02 (inverted switches).
Xfer Speaker::setSwitches(Peripheral &p, uint8_t mute, uint32_t &failed) {
    Xfer first = Xfer::Ok;
    const uint32_t addrs[2] = {Rt1320::kFu21Mute1, Rt1320::kFu21Mute2};
    for (uint32_t a : addrs) {
        const Xfer r = link_.write(p, a, mute);
        if (r != Xfer::Ok && first == Xfer::Ok) { first = r; failed = a; }
        if (r != Xfer::Ok && !mute) return r;   // unmuting stops at the first failure; muting tries both
    }
    return first;
}

// rt1320_pde_transition_delay (rt1320-sdw.c:1145-1167) on PDE23. Only a state
// read here counts: ACTUAL starts unread (0xff), whatever an earlier transition
// left in it, so reads that all fail end in "not reached".
bool Speaker::pdeTransition(Peripheral &p, uint8_t ps, unsigned &polls, uint8_t &actual) {
    actual = 0xff;
    for (polls = 0; polls < Rt1320::kPdeRetry; ++polls) {
        uint8_t v = 0;
        if (link_.read(p, Rt1320::kPde23Actual, v) == Xfer::Ok) actual = v;
        if (actual == ps) return true;
        delay_.sleep(Rt1320::kPdeSleepMinUs, Rt1320::kPdeSleepMaxUs);
    }
    return false;
}

// Both FU21 mutes and PDE23 as the part holds them, into the report; true when
// the amplifier is silent: both muted and PDE23 in PS3. A read that fails counts
// as not silent.
bool Speaker::readSilent(Peripheral &p) {
    report_.muteAfterStop[0] = report_.muteAfterStop[1] = report_.pde23AfterStop = 0xff;
    link_.read(p, Rt1320::kFu21Mute1, report_.muteAfterStop[0]);
    link_.read(p, Rt1320::kFu21Mute2, report_.muteAfterStop[1]);
    link_.read(p, Rt1320::kPde23Actual, report_.pde23AfterStop);
    return report_.muteAfterStop[0] == 1 && report_.muteAfterStop[1] == 1 && report_.pde23AfterStop == Rt1320::kPs3;
}

// The stop path's first two steps again: mute L and R, PDE23 PS3 and its wait.
void Speaker::muteAndPowerDown(Peripheral &p) {
    uint32_t failed = 0;
    setSwitches(p, 1, failed);
    if (link_.write(p, Rt1320::kPde23Request, Rt1320::kPs3) == Xfer::Ok)
        pdeTransition(p, Rt1320::kPs3, report_.pde23StopPolls, report_.pde23AfterStop);
}

// FU21 Playback Volume, L then R (rt1320_set_gain_put :2610-2650), then both read
// back. Audio A7a: the one place FU21's volume is written; a step above the
// ceiling in force is not sent, whatever the caller checked.
// The transfers release the gate, so the ceiling can fall (lowerCeiling, a
// fault's reset) while a value checked against the old one is on its way: the
// ceiling is checked again when they are done, and a step now above it is
// replaced in the part by the ceiling itself before anything is returned.
Xfer Speaker::writeVolumes(Peripheral &p, unsigned step) {
    const uint32_t vols[2] = {Rt1320::kFu21Volume1, Rt1320::kFu21Volume2};
    for (;;) {
        if (step > ceiling()) {
            report_.failedAddress = vols[0];
            return Xfer::Invalid;
        }
        const uint16_t value = Rt1320::fu21Value(step);
        report_.volumeValue = value;
        if (step > partStep_) partStep_ = step;   // what the part may hold from the first byte on
        for (uint32_t v : vols) {
            const Xfer r = writeVolume(p, v, value);
            if (r != Xfer::Ok) { report_.failedAddress = v; return r; }
        }
        Xfer read = Xfer::Ok;
        for (unsigned c = 0; c < 2 && read == Xfer::Ok; ++c)
            if ((read = readVolume(p, vols[c], report_.volumeRead[c])) != Xfer::Ok) report_.failedAddress = vols[c];
        if (step > ceiling()) {   // lowered meanwhile: the lower value wins, whatever was read back
            step = ceiling();
            continue;
        }
        if (read != Xfer::Ok) return read;
        for (unsigned c = 0; c < 2; ++c)
            if (report_.volumeRead[c] != value) { report_.failedAddress = vols[c]; return Xfer::Invalid; }
        partStep_ = step;
        return Xfer::Ok;
    }
}

Xfer Speaker::readMutes(Peripheral &p) {
    Xfer r = link_.read(p, Rt1320::kFu21Mute1, report_.muteRead[0]);
    if (r == Xfer::Ok) r = link_.read(p, Rt1320::kFu21Mute2, report_.muteRead[1]);
    return r;
}

SpeakerStatus Speaker::start(unsigned volumeStep) { return begin(volumeStep, false); }

SpeakerStatus Speaker::startEngine() {
    restoreOpen_ = false;   // a value after the first start is the user's
    return begin(volumeStep_, true);
}

SpeakerStatus Speaker::begin(unsigned volumeStep, bool engine) {
    // A stream runs, or another thread's start or stop is waiting on a transfer:
    // nothing starts and the caller is told so. The report keeps describing the
    // stream that is there.
    if (active_ || starting_) {
        ++report_.startsBusy;
        return SpeakerStatus::Busy;
    }
    ++report_.starts;
    report_.toneDmaPeak[0] = report_.toneDmaPeak[1] = report_.toneManagerChannels = 0;
    report_.toneBank = report_.toneDp1Channels = report_.toneMutes[0] = report_.toneMutes[1] = 0xff;
    report_.failedStep = "";
    report_.failedResult = Xfer::Ok;
    report_.stopReason = StopReason::None;
    report_.volumeStep = volumeStep;
    report_.engine = engine;
    report_.userMute = engine && muted_;
    pending_ = StopReason::None;
    // The fault latch: no tone until an administrator has cleared it; the engine
    // starts, with the amplifier left muted in PS3 (below).
    if (latched_ && !engine) {
        ++report_.latchRefusals;
        report_.status = SpeakerStatus::FaultLatched;
        return report_.status;
    }
    // The ceiling holds before anything is written.
    if (volumeStep > ceiling()) {
        report_.status = SpeakerStatus::VolumeRefused;
        return report_.status;
    }
    Peripheral *p = link_.attached();
    if (!p || !codec_.ready()) {
        report_.status = SpeakerStatus::NoPeripheral;
        return report_.status;
    }
    // Audio A5 must have written the class's whole table (Rt1320::Driver::amplifierReady).
    const Rt1320::AmpReport &a = codec_.amp();
    if (!codec_.amplifierReady()) {
        report_.status = SpeakerStatus::AmpNotReady;
        return report_.status;
    }
    // Audio A7: a fault stopped the amplifier: the state the table left must still
    // be there before it powers again (reads only).
    // A detach this listener was never told of: the kext makes the speaker after
    // the amplifier's init has ended, and a detach in between reaches nobody. The
    // codec counts every one, so the part may be back from its reset values: the
    // table is verified first, as after a detach the speaker saw.
    if (codec_.identity().detaches != detachesSeen_) {
        detachesSeen_ = codec_.identity().detaches;
        report_.verifyPending = verifyPending_ = true;
    }
    silent_ = report_.silent = latched_;
    if (silent_) ++report_.silentStarts;
    // The verification belongs to the start that powers the amplifier: a latched
    // start leaves it pending for the first start after the latch is cleared.
    if (!silent_ && !verified(*p)) {
        report_.status = SpeakerStatus::AmpNotReady;
        return report_.status;
    }
    engine_ = engine;
    peripheral_ = p;
    active_ = true;
    starting_ = true;
    interrupted_ = StopReason::None;
    startUs_ = delay_.nowUs();
    ampTouched_ = true;
    finishOnAttach_ = false;

    // Audio A6c: once after every amplifier init, before anything of the stream.
    if (!silent_ && !codec_.ps0Done()) {
        // The phase requests PDE23 PS0, and FU21's volume is still the part's reset
        // value, 0 dB: the start's volume goes in first, read back. Linux writes it
        // where the stream's own start does (below); it is written there again.
        if (codec_.ps0PhaseNeeded()) {
            const Xfer v = writeVolumes(*p, volumeStep);
            if (v != Xfer::Ok)
                return failStart(SpeakerStatus::Volume, v == Xfer::Invalid ? "FU21 volume readback" : "FU21 volume", v,
                                 report_.failedAddress);
            if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
        }
        const SpeakerStatus s = ps0Phase(*p);
        if (s != SpeakerStatus::Running) return s;
    }

    // hw_params, codec DAI: the rate of CS21 (rt1320_sdw_hw_params :3351-3355).
    Xfer r = link_.write(*p, Rt1320::kCs21Rate, Rt1320::kRate48000);
    if (r != Xfer::Ok) return failStart(SpeakerStatus::CodecParams, "CS21", r, Rt1320::kCs21Rate);
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    // hw_params, CPU DAI: PDI 2 for TX (sdw_cdns_config_stream), PCMSyCM cleared, then mapped.
    if (!sdw_.configure()) return failStart(SpeakerStatus::Prepare, "sdw_stream_add_master", Xfer::Invalid, 0);
    mapStream(0, 0);
    // DSP-less SoundWire still sets LOSIDV in hda_link_dma_hw_params before the shim map.
    report_.losidv = link_.setOutputStreamValid(hda_.tag(), true);
    mapStream(Rt1320::kSpkPortMask, hda_.tag());
    mapped_ = true;
    report_.pcmsycm = mmio_.read16(Sdw::shimBase(link_.linkIndex()) + Sdw::shimPcmsycm(kPdi));
    // hw_params, FE: the host DMA stream.
    report_.hdaResult = hda_.hwParams(bdl_, data_, kBufferBytes, kPeriodBytes, kFormat);
    if (report_.hdaResult != StreamResult::Ok)
        return failStart(SpeakerStatus::HdaParams, resultName(report_.hdaResult), Xfer::Ok, 0);
    // FU21 Playback Volume, L then R (rt1320_set_gain_put :2610-2650), read back:
    // PDE23 is still PS3 and both output switches are off.
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    if ((r = writeVolumes(*p, volumeStep)) != Xfer::Ok)
        return failStart(SpeakerStatus::Volume, r == Xfer::Invalid ? "FU21 volume readback" : "FU21 volume", r,
                         report_.failedAddress);
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    // prepare: sdw_prepare_stream, every stream on the bus in the next bank.
    if ((r = sdw_.prepare(*p)) != Xfer::Ok)
        return failStart(SpeakerStatus::Prepare, sdw_.report().failedStep, r, sdw_.report().failedAddress);
    // The output switches are still off (A5 left FU21 muted).
    for (unsigned c = 0; c < 2; ++c) {
        const uint32_t m = c ? Rt1320::kFu21Mute2 : Rt1320::kFu21Mute1;
        if ((r = link_.read(*p, m, report_.muteBefore[c])) != Xfer::Ok)
            return failStart(SpeakerStatus::NotMuted, "FU21 mute read", r, m);
        if (report_.muteBefore[c] != 1) return failStart(SpeakerStatus::NotMuted, "FU21 mute", Xfer::Ok, m);
    }
    // DAPM power-up, "PDE 23" first (POST_PMU, rt1320_pde23_event :2582-2606). On VC
    // silicon the first PS0 waits for KR0_INT_READY as rt1320_vc_preset does before
    // its PS0 request (:2353-2366); A5 left that request out.
    // Latched: the stream runs for the engine's clock; PDE23 stays in PS3 and both
    // switches stay off (as on Linux with the OT23 switches off: the DAPM path is
    // not powered while the PCM runs).
    if (a.vc && !silent_) {
        bool ready = false;
        for (report_.kr0Polls = 0; report_.kr0Polls < Rt1320::kKr0Retry; ++report_.kr0Polls) {
            if (link_.read(*p, Rt1320::kKr0IntReady, report_.kr0) == Xfer::Ok && report_.kr0 == Rt1320::kKr0Ready) {
                ready = true;
                break;
            }
            delay_.sleep(Rt1320::kKr0SleepMinUs, Rt1320::kKr0SleepMaxUs);
        }
        if (!ready) return failStart(SpeakerStatus::McuNotReady, "KR0_INT_READY", Xfer::Ok, Rt1320::kKr0IntReady);
    }
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    if (!silent_) {
        pdeUp_ = true;
        if ((r = link_.write(*p, Rt1320::kPde23Request, Rt1320::kPs0)) != Xfer::Ok)
            return failStart(SpeakerStatus::PowerUp, "PDE23 request", r, Rt1320::kPde23Request);
        const uint64_t t0 = delay_.nowUs();
        const bool ps0 = pdeTransition(*p, Rt1320::kPs0, report_.pde23Polls, report_.pde23Actual);
        report_.pde23Us = delay_.nowUs() - t0;
        if (!ps0) return failStart(SpeakerStatus::PowerUp, "PDE23 actual", Xfer::Ok, Rt1320::kPde23Actual);
    }
    // Then the OT23 L/R switches (the autodisable kcontrols power up last); in
    // engine mode the user's mute keeps them off.
    uint32_t failed = 0;
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    const bool userMuted = engine_ && muted_;
    if (!userMuted && !silent_ && (r = setSwitches(*p, 0, failed)) != Xfer::Ok)
        return failStart(SpeakerStatus::Unmute, "OT23 switch", r, failed);
    if (engine_ && (r = readMutes(*p)) != Xfer::Ok)
        return failStart(SpeakerStatus::Unmute, "OT23 switch read", r, Rt1320::kFu21Mute1);
    // The buffer holds the first kBufferFrames of the tone (A6) or silence for the
    // engine to write over (A7), then trigger START, TRIGGER_POST for playback
    // (ipc4-topology.c:4218): the BE, then the FE.
    generated_ = 0;
    stage_.streamStart();   // the high-pass starts from silence
    hang_.takeFired();      // a fire that landed after the last stop took the latch: the buffer is this start's
    if (engine_) {
        if (data_.cpu)
            for (uint32_t i = 0; i < kBufferBytes; ++i) data_.cpu[i] = 0;
    } else {
        fill(0, kBufferFrames);
    }
    lastPos_ = 0;
    firstIrqUs_ = 0;
    report_.frames = 0;
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    if ((r = sdw_.enable(*p)) != Xfer::Ok)
        return failStart(SpeakerStatus::Enable, sdw_.report().failedStep, r, sdw_.report().failedAddress);
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    if (!engine_) {
        const SpeakerStatus route = snapshotToneRoute(*p);
        if (route != SpeakerStatus::Running) return route;
    }
    if ((report_.hdaResult = hda_.start()) != StreamResult::Ok)
        return failStart(SpeakerStatus::HdaStart, resultName(report_.hdaResult), Xfer::Ok, 0);
    // The last wait is behind: a stop that ran during any of them ends the start here.
    if (startInterrupted()) return failStart(SpeakerStatus::Interrupted, "stopped during the start", Xfer::Ok, 0);
    starting_ = false;
    exec_.complete(startEnded_);
    streaming_ = true;
    lastIrqUs_ = toneStartUs_ = lastSapuUs_ = delay_.nowUs();
    hang_.arm(lastIrqUs_);   // Audio A6: the watchdog off the work loop, until the stop path begins
    if (hangTimer_) hangTimer_->startChecks();
    report_.sapuStreaming = report_.sapuAfterStop = Rt1320::SapuReading();
    report_.status = SpeakerStatus::Running;
    // A user unmute that came after the switch step was only recorded (setMute
    // writes the switches while the stream runs, not during a start): it goes out
    // now, as the control's write; its failure has run the stop path.
    if (userMuted && !muted_ && !silent_) applyMute(false);
    return report_.status;
}

// The reason of a stop that several threads asked for. A plain request never
// replaces another reason (a fault stays a fault); a fault replaces a request; a
// detach replaces a fault (nothing answers: the path ends at the re-attach); a
// shutdown, a power-down and the driver's stop replace all of them (their stop
// queues no engine stop).
namespace {
unsigned rank(StopReason r) {
    switch (r) {
    case StopReason::None: return 0;
    case StopReason::Request: return 1;
    case StopReason::Detach: return 3;
    case StopReason::Shutdown:
    case StopReason::PowerDown:
    case StopReason::DriverStop: return 4;
    default: return 2;
    }
}
StopReason stronger(StopReason held, StopReason later) { return rank(later) > rank(held) ? later : held; }
}  // namespace

void Speaker::stop(StopReason why) {
    if (!active_) return;
    if (stopping_) {
        // Another thread's stop is waiting on a transfer. It owns the path and
        // every flag the path's end clears: this stop adds its reason, takes the
        // ceiling back when its reason does (no bus access), and returns when the
        // owner has ended (or after kStopEndWaitUs).
        ++report_.stopsJoined;
        report_.stopReason = stopWhy_ = stronger(stopWhy_, why);
        if (resetsCeiling(why) && !resetScheduled_) resetCeiling(why);
        resetScheduled_ = false;
        exec_.wait(stopEnded_, kStopEndWaitUs);
        return;
    }
    if (starting_) {
        // A start is waiting on a transfer in another thread; its stream objects
        // are its own. The amplifier is muted and requested to PS3 at once, the
        // start sees the note at its next step and runs the stop path itself, and
        // this stop returns when it has (or after kStartEndWaitUs).
        interrupted_ = stronger(interrupted_, why);
        if (resetsCeiling(why) && !resetScheduled_) {
            resetCeiling(why);
            resetScheduled_ = true;
        }
        startEnded_.done = false;   // before the mute's waits: the start can end during them
        muteAndPowerDown(*peripheral_);
        exec_.wait(startEnded_, kStartEndWaitUs);
        return;
    }
    stopping_ = true;
    stopEnded_.done = false;
    stopWhy_ = why;
    if (streaming_) report_.toneUs = delay_.nowUs() - toneStartUs_;   // how long the tone played
    streaming_ = false;
    // Audio A6: the watchdog off the work loop hands the stream back. A fire it
    // latched (the buffer zeroed, perhaps RUN cleared, while nothing gated ran)
    // makes this stop a fault whatever asked for it.
    hang_.disarm();
    const bool hung = hang_.takeFired();
    if (hung) {
        ++report_.hangStops;
        stopWhy_ = why = stronger(why, StopReason::Hang);
    }
    report_.stopReason = why;
    report_.stopStep = "";
    report_.stopResult = Xfer::Ok;
    // Audio A7a: any stop but a plain request first takes the ceiling back to level
    // 0 (the sample-path gain falls to -30 dB with no bus access).
    if (resetsCeiling(why) && !resetScheduled_) resetCeiling(why);
    resetScheduled_ = false;
    Peripheral &p = *peripheral_;
    auto note = [this](const char *step, Xfer r) {
        if (r != Xfer::Ok && report_.stopResult == Xfer::Ok) { report_.stopStep = step; report_.stopResult = r; }
    };
    // 1. The output switches off (FU21 muted), L then R, whatever stopped the
    // tone. A write the part does not acknowledge (a dead bus: this transfer and
    // those that follow can each run into the link's 500 ms timeout) leaves the
    // amplifier playing what the host DMA feeds it: the stream's RUN bit is then
    // cleared at once, by MMIO, before the next transfer. With the mute in, the
    // FE stops after the BE as on Linux (step 3).
    if (ampTouched_) {
        const uint32_t mutes[2] = {Rt1320::kFu21Mute1, Rt1320::kFu21Mute2};
        for (const uint32_t m : mutes) {
            const Xfer r = link_.write(p, m, 1);
            note("FU21 mute", r);
            if (r != Xfer::Ok && hda_.opened()) report_.stopHda = hda_.stop();
        }
    }
    if (hda_.opened()) {   // the stream's last position, for the report
        report_.position = hda_.position();
        report_.lpib = hda_.lpib();
    }
    // 2. PDE23 PS3 (PRE_PMD) and its wait; no answer means no change to wait for.
    if (pdeUp_) {
        const Xfer r = link_.write(p, Rt1320::kPde23Request, Rt1320::kPs3);
        note("PDE23 PS3", r);
        if (r == Xfer::Ok) pdeTransition(p, Rt1320::kPs3, report_.pde23StopPolls, report_.pde23AfterStop);
        pdeUp_ = false;
    }
    // 3. trigger STOP, TRIGGER_POST: the BE (sdw_disable_stream), then the FE.
    if (sdw_.state() == SdwState::Enabled) note("sdw_disable_stream", sdw_.disable(p));
    if (hda_.opened()) report_.stopHda = hda_.stop();
    // 4. hw_free: the FE (stream reset, SPIB off), then the BE (deprepare, PCMSyCM).
    if (hda_.opened()) {
        const StreamResult h = hda_.hwFree();
        if (report_.stopHda == StreamResult::Ok) report_.stopHda = h;
    }
    if (sdw_.state() == SdwState::Prepared || sdw_.state() == SdwState::Disabled)
        note("sdw_deprepare_stream", sdw_.deprepare(p));
    if (sdw_.state() == SdwState::Enabled || sdw_.state() == SdwState::Prepared ||
        sdw_.state() == SdwState::Disabled) {
        // As Capture::stop: the manager port off in both banks and the bandwidth returned.
        link_.cdnsWrite(Sdw::cdnsDpn(kPdi, Sdw::CDNS_DPN_CH_EN, 0), 0);
        link_.cdnsWrite(Sdw::cdnsDpn(kPdi, Sdw::CDNS_DPN_CH_EN, 1), 0);
        report_.forcedRelease = true;
    }
    sdw_.release();
    if (mapped_) {
        report_.losidvAfterStop = link_.setOutputStreamValid(hda_.tag(), false);
        mapStream(0, 0);
        mapped_ = false;
        report_.pcmsycmAfterStop = mmio_.read16(Sdw::shimBase(link_.linkIndex()) + Sdw::shimPcmsycm(kPdi));
    }
    // From here the reason is the path's (stopWhy_): a stop that joined during the
    // waits above may have added its own.
    bool notSilent = false, ps3 = false;
    if (ampTouched_ && stopWhy_ != StopReason::Detach) {
        // The stream is down. The amplifier must now read muted and in PS3; when it
        // does not, the mute and the PS3 request go out once more (see Speaker.hpp).
        if (!readSilent(p)) {
            ++report_.stopRetries;
            muteAndPowerDown(p);
            notSilent = !readSilent(p);
            if (notSilent) ++report_.stopsNotSilent;
        }
        ps3 = report_.pde23AfterStop == Rt1320::kPs3;
        noteProtection(report_.sapuAfterStop);   // Audio A5a: the protection readout after the stop
    } else if (ampTouched_) {
        finishOnAttach_ = true;   // nothing answers: the mute and PS3 go out at the re-attach
    }
    ++report_.stops;
    if (ps3) ++report_.stopsPs3;
    // Audio A7: after a fault the amplifier is verified before it powers again.
    why = stopWhy_;   // the readback's waits are behind
    if ((isFault(why) || notSilent || hung) && ampTouched_) latchFault(why);
    ampTouched_ = false;
    report_.runUs = delay_.nowUs() - startUs_;
    report_.status = SpeakerStatus::Stopped;
    active_ = false;
    // The IOAudioEngine still runs after a stop it did not ask for; a failed start
    // returns its error to performAudioEngineStart instead. Audio A8a: a power-down,
    // a shutdown and the driver's stop queue nothing (the listener's thread call
    // would stop the engine in the middle of the sleep); an engine IOAudioFamily
    // had not paused before a power-down is told after the restore (restored()).
    const bool quiet = why == StopReason::Request || why == StopReason::StartFailed || why == StopReason::PowerDown ||
                       why == StopReason::Shutdown || why == StopReason::DriverStop;
    if (engine_ && listener_ && !quiet) listener_->engineStopped(why);
    if (engine_ && why == StopReason::PowerDown) engineLeftRunning_ = true;
    engine_ = false;
    stopping_ = false;
    exec_.complete(stopEnded_);   // the stops that joined this one
}

// A fault: the amplifier is verified before it powers again, and the fault
// latch: from here no PS0 request and no unmute until an administrator's
// clearFault. The reason kept is the first one's.
void Speaker::latchFault(StopReason why) {
    ++report_.faults;
    report_.verifyPending = verifyPending_ = true;
    if (!latched_) {
        latched_ = report_.faultLatched = true;
        report_.latchReason = why;
        ++report_.latches;
    }
}

// The administrator's command. Only the latch goes: a verification a fault left
// pending runs in the next start, and a stream the engine started while latched
// stays muted in PS3 until the engine starts again.
bool Speaker::clearFault() {
    const bool was = latched_;
    latched_ = report_.faultLatched = false;
    if (was) ++report_.latchClears;
    return was;
}

// Audio A8a: the restore is over. An IOAudioEngine that was running when the
// power-down stopped its stream still believes it runs: it is told now.
void Speaker::restored() {
    if (!engineLeftRunning_) return;
    engineLeftRunning_ = false;
    if (listener_ && !active_) listener_->engineStopped(StopReason::PowerDown);
}

ControlResult Speaker::requestVolume(unsigned step) {
    // IOAudioFamily also pushes a control's current value (flushValue); that one
    // is not the restore and leaves the window open.
    if (restoreOpen_ && step != volumeStep_) {
        restoreOpen_ = false;
        if (step > kFu21InitialStep) {
            ++report_.controls.requests;
            report_.controls.count(ControlResult::RestoreClamped);
            return ControlResult::RestoreClamped;
        }
    }
    return setVolume(step);
}

ControlResult Speaker::setVolume(unsigned step) {
    ++report_.controls.requests;
    ControlResult res;
    if (step > ceiling()) {
        res = ControlResult::OutOfRange;
    } else if (!link_.attached() || !codec_.ready()) {
        res = ControlResult::Detached;
    } else {
        volumeStep_ = report_.volumeStep = step;
        res = ControlResult::Recorded;   // the next start writes it before PDE23 PS0
        if (active_) {
            res = ControlResult::Applied;
            if (writeVolumes(*peripheral_, step) != Xfer::Ok) {
                res = ControlResult::Failed;
                report_.controls.count(res);
                stop(StopReason::Control);
                return res;
            }
        }
    }
    report_.controls.count(res);
    return res;
}

ControlResult Speaker::setMute(bool mute) {
    ++report_.controls.requests;
    ControlResult res;
    if (!link_.attached() || !codec_.ready()) {
        res = ControlResult::Detached;
    } else {
        muted_ = report_.userMute = mute;
        res = ControlResult::Recorded;
        // Mute at once while the amplifier is up. Unmute only while the stream
        // runs: a start in progress takes the recorded value at its switch step
        // or when it has ended, and a stop in progress has muted for good.
        if (mute ? (active_ && ampTouched_) : (streaming_ && !starting_ && !stopping_ && !silent_)) {
            res = ControlResult::Applied;
            if (!applyMute(mute)) {
                res = ControlResult::Failed;
                report_.controls.count(res);
                return res;
            }
        }
    }
    report_.controls.count(res);
    return res;
}

// The control's switch write: L, R, both read back; a failure runs the stop
// path. The writes release the gate: when a stop began during an unmute, the
// switches go off again here (the stop's own mute may have gone out first).
bool Speaker::applyMute(bool mute) {
    Peripheral &p = *peripheral_;
    const uint8_t want = mute ? 1 : 0;
    uint32_t failed = 0;
    const Xfer r = setSwitches(p, want, failed);
    if (!mute && !streaming_) {
        setSwitches(p, 1, failed);
        return true;
    }
    if (r != Xfer::Ok || readMutes(p) != Xfer::Ok || report_.muteRead[0] != want || report_.muteRead[1] != want) {
        stop(StopReason::Control);
        return false;
    }
    return true;
}

void Speaker::noteProtection(Rt1320::SapuReading &into) {
    into = Rt1320::readProtection(link_, *peripheral_);
    ++report_.sapuReads;
    if (!into.valid) {
        ++report_.sapuFailures;
        return;
    }
    report_.sapuModeSeen |= into.mode;
    report_.sapuStatusSeen |= into.status;
}

// The timer's side: a time check, no bus access. The read itself runs in
// deferredStop, on the stop thread call or in the tone's loop.
void Speaker::pollProtection() {
    if (!streaming_ || pending_ != StopReason::None || sapuDue_) return;
    const uint64_t now = delay_.nowUs();
    if (now - lastSapuUs_ < kProtectionPollUs) return;
    lastSapuUs_ = now;
    sapuDue_ = true;
}

void Speaker::watchdog() {
    // Audio A6: the watchdog off the work loop fired and the gate lives again.
    if (hang_.fired() && streaming_ && pending_ == StopReason::None) schedule(StopReason::Hang);
    pollProtection();
    if (sapuDue_) stopper_.scheduleStop();
    if (!streaming_ || !engine_ || pending_ != StopReason::None) return;
    if (delay_.nowUs() - lastIrqUs_ <= kIrqLostUs) return;
    ++report_.irqLost;
    schedule(StopReason::IrqLost);
}

void Speaker::schedule(StopReason why) {
    // Audio A7a: the sample-path gain falls to -30 dB as the fault is seen, ahead
    // of the deferred stop's first write.
    if (pending_ == StopReason::None && resetsCeiling(why)) {
        resetCeiling(why);
        resetScheduled_ = true;
    }
    if (pending_ == StopReason::None) pending_ = why;
    exec_.complete(wake_);       // runTone's wait returns at once
    stopper_.scheduleStop();     // and the deferred stop runs when no tone loop waits
}

void Speaker::deferredStop() {
    // Audio A6: the stop the watchdog off the work loop queued when it fired.
    if (hang_.fired() && streaming_ && pending_ == StopReason::None) schedule(StopReason::Hang);
    if (pending_ == StopReason::None) {
        // Audio A5a: the once-a-second protection readout, when nothing is to stop.
        if (sapuDue_) {
            sapuDue_ = false;
            if (streaming_) noteProtection(report_.sapuStreaming);
        }
        return;
    }
    sapuDue_ = false;   // the stop reads it once itself
    const StopReason why = pending_;
    pending_ = StopReason::None;
    stop(why);
}

void Speaker::runTone() {
    const uint64_t end = toneStartUs_ + kToneUs + kToneTailUs;   // the tone, then its tail of silence
    while (streaming_) {
        const uint64_t now = delay_.nowUs();
        if (now >= end) break;
        wake_.done = false;
        exec_.wait(wake_, uint32_t(end - now < kPollUs ? end - now : kPollUs));
        deferredStop();
        if (!streaming_) break;
        if (capture_) {
            capture_->watchdog();
            capture_->deferredStop();
        }
        if (delay_.nowUs() - lastIrqUs_ > kIrqLostUs) {
            ++report_.irqLost;
            stop(StopReason::IrqLost);
        }
        pollProtection();
    }
    deferredStop();
    stop(StopReason::Request);
}

void Speaker::busError(uint32_t intstat) {
    if (capture_) capture_->busError(intstat);
    if (!streaming_) return;
    if (intstat & Sdw::INT_PARITY) ++report_.parity;
    if (intstat & (Sdw::INT_CTRL_CLASH | Sdw::INT_DATA_CLASH)) ++report_.clash;
    schedule(StopReason::BusError);
}

void Speaker::detached() {
    detachesSeen_ = codec_.identity().detaches;
    if (capture_) capture_->detached();
    if (active_) {
        schedule(StopReason::Detach);
    } else {
        resetCeiling(StopReason::Detach);   // Audio A7a: legacy Speaker resets its ceiling on detach
        // Rt1320::Driver::updateStatus rewrites or verifies the preset on re-attach.
        // verifyPending checks FUNC_STATUS and the analog tail again before
        // legacy Speaker requests PS0.
        if (ampTouched_ || codec_.amplifierReady()) report_.verifyPending = verifyPending_ = true;
    }
}

// The part answers again after a detach that stopped the stream: the stop
// path's mute and PS3, which had nobody to go to. A part that came back from its
// reset values holds both already.
void Speaker::reattached(Peripheral &p) {
    if (!finishOnAttach_ || active_) return;
    finishOnAttach_ = false;
    ++report_.stopsFinishedOnAttach;
    muteAndPowerDown(p);
    if (!readSilent(p)) ++report_.stopsNotSilent;
}

void Speaker::streamInterrupt() {
    if (capture_) capture_->streamInterrupt();
    if (!hda_.opened()) return;
    // The status is acknowledged while the stream is open, also between the stop's
    // first step and the stream reset; only a streaming tone acts on it.
    for (unsigned i = 0; i < 10; ++i) {   // hda_dsp_stream_threaded_handler's loop
        bool complete = false;
        const unsigned fifo = hda_.counters().fifoErrors;
        const bool active = hda_.check(mmio_.read32(HdaS::INTSTS), complete);
        if (!active) break;
        ++report_.streamInterrupts;
        if (!streaming_) continue;
        if (hda_.counters().fifoErrors != fifo) {   // an output FIFO error is an underrun
            ++report_.underruns;
            schedule(StopReason::Underrun);
        }
        if (complete) periodElapsed();
    }
}

void Speaker::writeOutput(const int32_t *samples, uint32_t firstFrame, uint32_t frames) {
    if (!data_.cpu || firstFrame >= kBufferFrames || frames > kBufferFrames - firstFrame) return;
    if (hang_.fired()) return;   // Audio A6: the watchdog zeroed the buffer; it stays zeros until the stop path has run
    stage_.write(samples, data_.cpu + firstFrame * kFrameBytes, firstFrame, frames);
}

void Speaker::eraseOutput(uint32_t firstFrame, uint32_t frames) {
    if (!data_.cpu || firstFrame >= kBufferFrames) return;
    if (frames > kBufferFrames - firstFrame) frames = kBufferFrames - firstFrame;
    stage_.erase(data_.cpu + firstFrame * kFrameBytes, firstFrame, frames);
}

// The next frames of the tone (silence after kToneFrames) into [FROM, TO).
void Speaker::fill(uint32_t fromFrame, uint32_t toFrame) {
    if (!data_.cpu || hang_.fired()) return;   // as writeOutput
    int32_t chunk[48 * kChannels];
    for (uint32_t f = fromFrame; f < toFrame;) {
        const uint32_t n = toFrame - f < 48 ? toFrame - f : 48;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t g = generated_++;
            // The linear rise and fall of the first and last kToneRampFrames.
            const uint64_t ramp = g >= kToneFrames ? 0
                                  : g < kToneRampFrames ? g
                                  : kToneFrames - 1 - g < kToneRampFrames ? kToneFrames - 1 - g : kToneRampFrames;
            const int32_t c = kTone[g % 48] * int32_t(ramp) / int32_t(kToneRampFrames) * 256;   // 24 bits, high-aligned
            for (unsigned ch = 0; ch < kChannels; ++ch) chunk[i * kChannels + ch] = c;
        }
        stage_.write(chunk, data_.cpu + f * kFrameBytes, f, n);   // Audio A6a: through the high-pass
        f += n;
    }
    report_.toneFramesWritten = generated_ < kToneFrames ? generated_ : kToneFrames;
}

// snd_sof_pcm_period_elapsed's work here: the frames the DMA has read are
// refilled with the frames that follow the buffer's.
void Speaker::periodElapsed() {
    ++report_.periods;
    // Audio A7: LPIB, what the link has taken from the buffer, drives the engine's
    // clock; the tone (A6) refills from the DMA position as A6 verified.
    const uint32_t pos = engine_ ? hda_.lpib() : hda_.position();
    const uint64_t now = delay_.nowUs();
    const uint32_t from = lastPos_ / kFrameBytes, to = pos / kFrameBytes;
    uint32_t frames;
    if (engine_) {
        // The engine fills the buffer; the period interrupt only moves the clock:
        // the wrap timestamps the engine, LPIB gives the running rate.
        frames = pos < lastPos_ ? kBufferFrames - from + to : to - from;
        if (pos < lastPos_) {
            ++report_.wraps;
            if (hook_) hook_->wrapped();
        }
        lastPos_ = pos;
        report_.frames += frames;
        report_.position = pos;
        if (!firstIrqUs_) {
            firstIrqUs_ = now;
            firstIrqFrames_ = report_.frames;
        } else if (now > firstIrqUs_) {
            report_.frameRateMilliHz = uint32_t((report_.frames - firstIrqFrames_) * 1000000000ull / (now - firstIrqUs_));
        }
        const uint64_t gap = now - lastIrqUs_;
        if (gap > report_.maxIrqGapUs) report_.maxIrqGapUs = uint32_t(gap);
        lastIrqUs_ = now;
        hang_.beat(now);
        return;
    }
    if (pos < lastPos_) {
        fill(from, kBufferFrames);
        fill(0, to);
        frames = kBufferFrames - from + to;
        ++report_.wraps;
    } else {
        fill(from, to);
        frames = to - from;
    }
    lastPos_ = pos;
    report_.frames += frames;
    const uint64_t gap = now - lastIrqUs_;
    if (gap > report_.maxIrqGapUs) report_.maxIrqGapUs = uint32_t(gap);
    lastIrqUs_ = now;
    hang_.beat(now);
    // More than a buffer less a period since the last refill: the DMA has read a
    // period that was not refilled.
    if (frames > kBufferFrames - kPeriodFrames) {
        ++report_.underruns;
        schedule(StopReason::Underrun);
    }
}

const char *toneResultName(ToneResult r) {
    switch (r) {
    case ToneResult::NotRun: return "not-run";
    case ToneResult::Played: return "played";
    case ToneResult::Busy: return "refused-busy";
    case ToneResult::NoPeripheral: return "refused-no-peripheral";
    case ToneResult::AmpNotReady: return "refused-amp-not-initialised";
    case ToneResult::CaptureFailed: return "capture-failed";
    case ToneResult::SpeakerFailed: return "speaker-start-failed";
    case ToneResult::Fault: return "fault";
    case ToneResult::FaultLatched: return "refused-fault-latched";
    }
    return "unknown";
}

Ps0OnlyResult ToneCommand::runPs0() {
    if (busy_ || cap_.streaming()) return spk_.ps0Only(true);
    busy_ = true;
    const Ps0OnlyResult r = spk_.ps0Only();
    busy_ = false;
    return r;
}

ToneResult ToneCommand::refuse(ToneResult r) {
    ++report_.refused;
    report_.last = r;
    return r;
}

// Audio A6b: measure capture startup, the settled baseline and the tone in
// separate windows. The waits release the kext's
// command gate, so a second command can arrive while this one runs: it is refused.
ToneResult ToneCommand::run() {
    ++report_.commands;
    if (busy_ || spk_.active() || cap_.streaming()) return refuse(ToneResult::Busy);
    if (spk_.faultLatched()) return refuse(ToneResult::FaultLatched);
    if (!link_.attached() || !codec_.ready()) return refuse(ToneResult::NoPeripheral);
    if (!codec_.amplifierReady()) return refuse(ToneResult::AmpNotReady);
    busy_ = true;
    ToneResult res = ToneResult::CaptureFailed;
    if (cap_.start() == CaptureStatus::Running) {
        cap_.setToneWindow(ToneWindow::Startup);
        cap_.runFor(kCaptureStartupUs);
        cap_.setToneWindow(ToneWindow::PreTone);
        cap_.runFor(kPreToneUs);
        cap_.setToneWindow(ToneWindow::Off);
        if (cap_.streaming()) {
            if (spk_.start() != SpeakerStatus::Running) {
                res = ToneResult::SpeakerFailed;
            } else {
                cap_.setToneWindow(ToneWindow::Tone);
                spk_.runTone();
                res = spk_.report().stopReason == StopReason::Request ? ToneResult::Played : ToneResult::Fault;
            }
        }
        cap_.setToneWindow(ToneWindow::Off);
        cap_.stop(StopReason::Request);
    }
    busy_ = false;
    if (res == ToneResult::Played) ++report_.played;
    report_.last = res;
    return res;
}

}  // namespace BigSurfAudio
