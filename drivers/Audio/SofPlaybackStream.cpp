// SPDX-License-Identifier: BSD-3-Clause
#include "SofPlaybackStream.hpp"
#include "Capture.hpp"

namespace BigSurfAudio {
namespace Sof {
namespace {
constexpr uint16_t MappingMask = Sdw::PCMSYCM_LCHAN | Sdw::PCMSYCM_HCHAN | Sdw::PCMSYCM_STREAM | Sdw::PCMSYCM_DIR;
constexpr uint32_t VolumeRegisters[] = {Rt1320::kFu21Volume1, Rt1320::kFu21Volume2};
constexpr uint32_t MuteRegisters[] = {Rt1320::kFu21Mute1, Rt1320::kFu21Mute2};
#if BIGSURF_AUDIO_DIAGNOSTICS
constexpr uint32_t RunUs = 200000, PollUs = 20000;
#endif
}

PlaybackStream::PlaybackStream(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props,
                               Mmio &io, Delay &delay, const ControllerReport &controller, MicDmaEndpoints endpoints)
    : link_(link), codec_(codec), io_(io), delay_(delay),
      stream_(link, props, kPcm2Pdi, kPcm2Rate, kPcm2Channels, 24, SdwDir::Tx),
      dma_(io, delay, controller, endpoints),
      hostSd_(HdaS::SD_BASE + HdaS::SD_INTERVAL * (controller.inputStreams + endpoints.host)),
      shim_(Sdw::shimBase(link.linkIndex()) + Sdw::shimPcmsycm(kPcm2Pdi)) {
    stream_.addSlavePort(Rt1320::kSpkPort, Rt1320::kSpkPortMask);
}

PlaybackStream::~PlaybackStream() {
    if (ampClaimed_) link_.setClient(nullptr);
    if (ampClaimed_ || finishOnAttach_) codec_.setDetachListener(nullptr);
}

bool PlaybackStream::quiet(uint8_t &power, uint8_t (&mute)[2]) {
    if (!peripheral_ || link_.attached() != peripheral_) return false;
    const auto p = link_.read(*peripheral_, Rt1320::kPde23Actual, power);
    const auto l = link_.read(*peripheral_, Rt1320::kFu21Mute1, mute[0]);
    const auto r = link_.read(*peripheral_, Rt1320::kFu21Mute2, mute[1]);
    return p == Xfer::Ok && l == Xfer::Ok && r == Xfer::Ok && power == Rt1320::kPs3 && mute[0] == 1 && mute[1] == 1;
}

bool PlaybackStream::power(uint8_t state, uint8_t &actual) {
    if (link_.attached() != peripheral_ ||
        link_.write(*peripheral_, Rt1320::kPde23Request, state) != Xfer::Ok) return false;
    actual = 0xff;
    for (unsigned poll = 0; poll < Rt1320::kPdeRetry && link_.attached() == peripheral_; ++poll) {
        if (link_.read(*peripheral_, Rt1320::kPde23Actual, actual) == Xfer::Ok && actual == state) return true;
        if (state == Rt1320::kPs0 && faulted_) return false;
        delay_.sleep(Rt1320::kPdeSleepMinUs, Rt1320::kPdeSleepMaxUs);
    }
    return false;
}

bool PlaybackStream::switches(uint8_t mute, uint8_t *actual) {
    bool ok = true;
    for (unsigned c = 0; c < 2; ++c) {
        const uint32_t reg = MuteRegisters[c];
        uint8_t readback = 0xff;
        if (link_.attached() != peripheral_) return false;
        const bool set = link_.write(*peripheral_, reg, mute) == Xfer::Ok &&
                         link_.read(*peripheral_, reg, readback) == Xfer::Ok && readback == mute;
        if (actual) actual[c] = readback;
        if (!set && !mute) return false;
        ok &= set;
    }
    return ok;
}

bool PlaybackStream::mcuReady() {
    if (!codec_.amp().vc) return true;
    for (unsigned i = 0; i < Rt1320::kKr0Retry && !faulted() && link_.attached() == peripheral_; ++i) {
        uint8_t kr0 = 0;
        if (link_.read(*peripheral_, Rt1320::kKr0IntReady, kr0) == Xfer::Ok && kr0 == Rt1320::kKr0Ready)
            return true;
        delay_.sleep(Rt1320::kKr0SleepMinUs, Rt1320::kKr0SleepMaxUs);
    }
    return false;
}

bool PlaybackStream::primeMuted(unsigned fu21Step, const bool &cancel, const volatile bool &stopping) {
    if (cancel || stopping || peripheral_ || fu21Step > Sof::fu21Ceiling(0)) return false;
    // Nothing is written here. The preset's PS0 phase (the MCU parameter block,
    // 0xd540 and the analog registers) is the amplifier init's, as in Linux, whose
    // rt1320_io_init writes the whole preset and whose stream start only powers
    // PDE23 up (rt1320_pde23_event). A VC amplifier whose init did not end with
    // that phase is not started: Rt1320::Driver::amplifierReady is false for it
    // as well, so no later step would claim it either.
    if (codec_.ps0PhaseNeeded() && !codec_.ps0Done()) {
        report_.primeStatus = "amp-unavailable";
        return false;
    }
    report_.primeStatus = codec_.ps0Done() ? "already-primed" : "not-needed";
    return true;
}

bool PlaybackStream::prepareCueAmp(unsigned fu21Step) {
    if ((!codec_.ps0Done() && codec_.ps0PhaseNeeded()) || !mcuReady() ||
        !power(Rt1320::kPs0, report_.pdeDuring)) return false;
    // The initial volume readback precedes the codec table and power
    // transitions. Enforce the same attenuation in final PS0, while muted.
    if (faulted() || !switches(1) || writeVolume(fu21Step)) return false;
    report_.transfer = link_.read(*peripheral_, Rt1320::kPpu21Posture, report_.postureActive);
    if (report_.transfer != Xfer::Ok || report_.postureActive != Rt1320::kPpu21Stereo) return false;
    // The last check before every unmute, taken at PS0 with both FU21 mutes still
    // set (switches(1) above). A failed read or a status
    // Rt1320::protectionPlayable does not accept refuses: the reading stays in
    // report_.sapu and the callers' failure paths return PDE23 to PS3 without a
    // mute write of 0.
    report_.sapu = Rt1320::readProtection(link_, *peripheral_);
    return Rt1320::protectionPlayable(report_.sapu) && !faulted_;
}

const char *PlaybackStream::claimMutedAmp() {
    if (link_.linkIndex() != kPcm2Link || !codec_.amplifierReady() || codec_.identity().devId != Rt1320::kDevId)
        return "amp-unavailable";
    peripheral_ = link_.attached();
    if (!peripheral_) return "amp-unavailable";
    if (!quiet(report_.pdeBefore, report_.muteBefore)) return "amp-not-muted-ps3";
    report_.ampQuiet = true;
    finishOnAttach_ = false;
    link_.setClient(this);
    codec_.setDetachListener(this);
    ampClaimed_ = true;
    return nullptr;
}

void PlaybackStream::unclaimAmp() {
    if (ampClaimed_) {
        link_.setClient(nullptr);
        if (!finishOnAttach_) codec_.setDetachListener(nullptr);
        ampClaimed_ = false;
    }
    peripheral_ = nullptr;
}

const char *PlaybackStream::prepare(const DmaRegion &bdl, const DmaRegion &samples, unsigned fu21Step) {
    if (const char *error = claimMutedAmp()) return error;
    if (const char *error = writeVolume(fu21Step)) return error;
    report_.transfer = link_.write(*peripheral_, Rt1320::kCs21Rate, Rt1320::kRate48000);
    if (report_.transfer != Xfer::Ok) return "codec-rate";
    report_.transfer = link_.write(*peripheral_, Rt1320::kPpu21Posture, Rt1320::kPpu21Stereo);
    if (report_.transfer != Xfer::Ok) return "codec-posture-write";
    report_.transfer = link_.read(*peripheral_, Rt1320::kPpu21Posture, report_.posturePrepared);
    if (report_.transfer != Xfer::Ok || report_.posturePrepared != Rt1320::kPpu21Stereo)
        return "codec-posture-readback";
    if (!stream_.configure()) return "bus-configure";
    originalMapping_ = io_.read16(shim_);
    if (originalMapping_ == UINT16_MAX) return "pcmsycm";
    const uint16_t cleared = originalMapping_ & ~MappingMask;
    io_.write16(shim_, cleared);
    mapped_ = true;
    // Linux sdw_hda_dai_hw_params goes through hda_link_dma_hw_params,
    // which assigns LOSIDV for the link DMA tag before setting up PPC.
    linkIdSet_ = true;
    report_.losidv = link_.setOutputStreamValid(dma_.linkTag(), true);
    if (report_.losidv == UINT16_MAX || !(report_.losidv & (1u << dma_.linkTag()))) return "losidv";
    report_.dma = dma_.prepare(bdl, samples);
    if (report_.dma != MicDmaStatus::Ready) return "dma-prepare";
    report_.mapping = uint16_t(cleared | 0x10u | uint16_t(dma_.linkTag() << 8));
    io_.write16(shim_, report_.mapping);
    if (io_.read16(shim_) != report_.mapping) return "pcmsycm";
    report_.transfer = stream_.prepare(*peripheral_);
    if (report_.transfer != Xfer::Ok) return "bus-prepare";
    return nullptr;
}

const char *PlaybackStream::writeVolume(unsigned fu21Step) {
    const uint16_t target = Rt1320::fu21Value(fu21Step);
    for (unsigned channel = 0; channel < 2; ++channel) {
        report_.transfer = link_.writeMbq(*peripheral_, VolumeRegisters[channel], target);
        if (report_.transfer != Xfer::Ok) return "fu21-set";
        report_.transfer = link_.readMbq(*peripheral_, VolumeRegisters[channel], report_.fu21Volume[channel]);
        if (report_.transfer != Xfer::Ok || report_.fu21Volume[channel] != target) return "fu21-readback";
    }
    return nullptr;
}

void PlaybackStream::fault(StopReason reason) {
    if (faulted_) return;
    faulted_ = true;
    ceiling_ = 0;
    faultReason_ = reason;
#if BIGSURF_AUDIO_DIAGNOSTICS
    outputMeter_.setActive(false);
#endif
    __atomic_store_n(&ring_, nullptr, __ATOMIC_RELEASE);
    if (stopper_) stopper_->scheduleStop();
}

void PlaybackStream::streamInterrupt() {
    dma_.hostInterrupt();
    const auto &counters = dma_.counters();
    if (counters.fifoErrors != fifoBaseline_) fault(StopReason::Underrun);
    else if (counters.descErrors != descriptorBaseline_) fault(StopReason::BusError);
    if (!running() || faulted() || counters.completes == lastPeriod_) return;
    lastPeriod_ = counters.completes;
    report_.periods = counters.completes - periodBaseline_;
    lastProgressUs_ = delay_.nowUs();
    hang_.beat(lastProgressUs_);
    const uint32_t position = dma_.hostPosition();
    if (position >= kPcm4BufferBytes || position % kPcm2FrameBytes) {
        fault();
        return;
    }
    const bool wrapped = position < lastPosition_;
    lastPosition_ = position;
    report_.position = position;
    if (wrapped) {
        ++report_.wraps;
        if (wrap_) wrap_->wrapped();
    }
}
void PlaybackStream::busError(uint32_t) { fault(StopReason::BusError); }
void PlaybackStream::detached() {
    finishOnAttach_ = true;
    fault(StopReason::Detach);
}

void PlaybackStream::reattached(Peripheral &p) {
    if (!finishOnAttach_) return;
    finishOnAttach_ = false;
    link_.write(p, Rt1320::kFu21Mute1, 1);
    link_.write(p, Rt1320::kFu21Mute2, 1);
    link_.write(p, Rt1320::kPde23Request, Rt1320::kPs3);
    uint8_t pde = 0xff, mute[2] = {0xff, 0xff};
    if (link_.read(p, Rt1320::kPde23Actual, pde) == Xfer::Ok &&
        link_.read(p, Rt1320::kFu21Mute1, mute[0]) == Xfer::Ok &&
        link_.read(p, Rt1320::kFu21Mute2, mute[1]) == Xfer::Ok) {
        report_.pdeAfter = pde;
        report_.muteAfter[0] = mute[0];
        report_.muteAfter[1] = mute[1];
        report_.ampQuiet = pde == Rt1320::kPs3 && mute[0] == 1 && mute[1] == 1;
    }
    if (!ampClaimed_) codec_.setDetachListener(nullptr);
}

void PlaybackStream::release() {
    if (!peripheral_) return;
    // Confirm physical silence independently of the DSP command path.
    if (link_.attached() == peripheral_) {
        report_.ampQuiet = quiet(report_.pdeAfter, report_.muteAfter);
        if (!report_.ampQuiet) {
            // The one repeat of the stop's mute and PS3. power() writes the
            // request and polls PDE23's actual state as it does after the first
            // request, which is what Linux does after its PS3 write
            // (rt1320_pde23_event PRE_PMD, then rt1320_pde_transition_delay):
            // PS0 to PS3 takes longer than one read, so a readback right after
            // the request shows PS3 only on a part that was already there.
            // The wait has Linux's bound, Rt1320::kPdeRetry polls 1 to 1.5 ms
            // apart, and ends at the first poll that reads PS3. It is spent in
            // full only on a part that acknowledges the request and never shows
            // PS3; a request that is not acknowledged is not waited for.
            // power()'s result is not used: quiet() is the judge.
            link_.write(*peripheral_, Rt1320::kFu21Mute1, 1);
            link_.write(*peripheral_, Rt1320::kFu21Mute2, 1);
            power(Rt1320::kPs3, report_.pdeAfter);
            report_.ampQuiet = quiet(report_.pdeAfter, report_.muteAfter);
        }
        finishOnAttach_ = false;
    } else {
        report_.ampQuiet = false;
    }
    if (stream_.state() == SdwState::Enabled && stream_.disable(*peripheral_) != Xfer::Ok)
        report_.busReleased = false;
    if (stream_.state() == SdwState::Prepared || stream_.state() == SdwState::Disabled)
        report_.busReleased = stream_.deprepare(*peripheral_) == Xfer::Ok;
    if (stream_.state() == SdwState::Enabled || stream_.state() == SdwState::Prepared ||
        stream_.state() == SdwState::Disabled) {
        link_.cdnsWrite(Sdw::cdnsDpn(kPcm2Pdi, Sdw::CDNS_DPN_CH_EN, 0), 0);
        link_.cdnsWrite(Sdw::cdnsDpn(kPcm2Pdi, Sdw::CDNS_DPN_CH_EN, 1), 0);
    }
    if (stream_.state() != SdwState::Allocated) stream_.release();
    if (mapped_) {
        io_.write16(shim_, originalMapping_);
        report_.mappingAfter = io_.read16(shim_);
        report_.busReleased &= report_.mappingAfter == originalMapping_;
    }
    if (linkIdSet_) {
        report_.losidvAfter = link_.setOutputStreamValid(dma_.linkTag(), false);
        report_.busReleased &= !(report_.losidvAfter & (1u << dma_.linkTag()));
    }
    report_.dmaReleased = dma_.release();
    unclaimAmp();
}

IpcReply PlaybackStream::send(IpcTransport &ipc, const Pcm2Request &request, Pcm2Step step,
                              uint8_t *response, size_t bytes) {
    const auto r = ipc.send(request.primary, request.extension, request.payload, request.payloadBytes, response, bytes);
    if (r.status != IpcStatus::Ok && report_.ipcFailure == IpcStatus::Ok) {
        report_.ipcFailedStep = step;
        report_.ipcFailure = r.status;
        report_.ipcFailedReply = r.primary;
    }
    return r;
}

bool PlaybackStream::command(IpcTransport &ipc, Pcm2Step step) {
    Pcm2Resources resources;
    resources.hostStreamTag = dma_.hostTag();
    resources.linkStreamTag = dma_.linkTag();
    Pcm2Request request;
    return buildPcm2Request(topology_, resources, step, request) &&
           send(ipc, request, step).status == IpcStatus::Ok;
}

const char *PlaybackStream::applyCeiling(IpcTransport &ipc, unsigned level) {
    Pcm2Request request;
    unsigned unusedFu21;
    report_.capVerified = false;
    if (!buildPcm2Ceiling(level, request, unusedFu21)) return "invalid-ceiling";
    report_.cap = request.words[1];
    if (send(ipc, request, Pcm2Step::Count).status != IpcStatus::Ok) return "ceiling-set";
    uint8_t reply[kPcm2CeilingReadBytes] = {};
    buildPcm2CeilingRead(request);
    const auto r = send(ipc, request, Pcm2Step::Count, reply, sizeof(reply));
    report_.capReadReply = r.primary;
    report_.capReadExtension = r.extension;
    report_.capVerified = r.status == IpcStatus::Ok &&
                          checkPcm2CeilingRead(reply, r.bytes, report_.cap, report_.capRead);
    return report_.capVerified ? nullptr : "ceiling-readback";
}

bool PlaybackStream::interrupted(const bool &cancel, const volatile bool &stopping, CueCapture *capture) {
#if BIGSURF_AUDIO_DIAGNOSTICS
    if (capture && !capture->healthy()) return true;
#else
    (void)capture;
#endif
    return cancel || stopping || faulted_;
}

const char *PlaybackStream::startGraph(const DmaRegion &bdl, const DmaRegion &ring, IpcTransport &ipc, unsigned ceiling,
                                       unsigned fu21Step, const bool &cancel, const volatile bool &stopping,
                                       CueCapture *capture) {
    using Step = Pcm2Step;
    if (!ring.cpu || ring.size != kPcm4BufferBytes || !topology_.valid() ||
        ceiling > Level::kZeroDb || fu21Step > Sof::fu21Ceiling(ceiling))
        return "invalid-input";
    const auto &counters = dma_.counters();
    periodBaseline_ = counters.completes;
    fifoBaseline_ = counters.fifoErrors;
    descriptorBaseline_ = counters.descErrors;
    for (uint32_t i = 0; i < ring.size; ++i) ring.cpu[i] = 0;
    if (const char *error = prepare(bdl, ring, fu21Step)) return error;
    for (unsigned i = 0; i < unsigned(Step::OpenHostGate); ++i) {
        if (interrupted(cancel, stopping, capture)) return "interrupted";
        const auto step = Step(i);
        if (!command(ipc, step)) return "graph-setup";
        host_ |= step == Step::CreateHost;
        linkGraph_ |= step == Step::CreateLink;
        crossing_ |= step == Step::BindMixInMixOut;
    }
    report_.transfer = stream_.enable(*peripheral_);
    if (report_.transfer != Xfer::Ok) return "bus-enable";
    report_.dma = dma_.startLink();
    if (report_.dma != MicDmaStatus::Ready) return "link-dma-start";
    if (!command(ipc, Step::PauseLink) || !command(ipc, Step::RunLink)) return "link-run";
    runLink_ = true;
    // Verify both channel targets after link RUN initialized the module.
    if (const char *error = applyCeiling(ipc, ceiling)) return error;
    return interrupted(cancel, stopping, capture) ? "interrupted" : nullptr;
}

const char *PlaybackStream::startHost(IpcTransport &ipc) {
    report_.dma = dma_.startHost();
    if (report_.dma != MicDmaStatus::Ready) return "host-dma-start";
    if (!command(ipc, Pcm2Step::PauseHost) || !command(ipc, Pcm2Step::RunHost)) return "host-run";
    runHost_ = true;
    return nullptr;
}

bool PlaybackStream::stopGraph(IpcTransport &ipc) {
#if BIGSURF_AUDIO_DIAGNOSTICS
    outputMeter_.setActive(false);
#endif
    using Step = Pcm2Step;
    const bool hadAmp = peripheral_ != nullptr;
    // A mute or a PS3 request that fails here is counted and is not a fault.
    // Linux's rt1320_pde23_event (PRE_PMD) discards the result of the PS3 write
    // and of rt1320_pde_transition_delay, whose timeout is one warning, and it
    // writes no FU21 mute at a stop. The judge of this stop is release() below:
    // it reads PDE23 and both mutes, sends mute and PS3 once more when they are
    // not there, waits for PS3 as power() does, reads again, and its ampQuiet
    // decides whether the stop is clean. A fault here would refuse every later
    // start for one transfer that was not acknowledged, or for a PS3 transition
    // slower than the wait, on an amplifier that release() then reads back
    // silent.
    if (touchedPower_ && !switches(1)) ++report_.stopRetries;
    report_.hostStopped = dma_.stopHost();
    if (gateOpen_) report_.graphReleased &= command(ipc, Step::CloseHostGate);
    if (touchedPower_ && !power(Rt1320::kPs3, report_.pdeAfter)) ++report_.stopRetries;
    if (runHost_) report_.graphReleased &= command(ipc, Step::PauseHost);
    if (runLink_) report_.graphReleased &= command(ipc, Step::PauseLink);
    report_.linkStopped = dma_.stopLink();
    if (linkGraph_ && host_) report_.graphReleased &= command(ipc, Step::ResetBoth);
    if (crossing_) report_.graphReleased &= command(ipc, Step::UnbindMix);
    if (host_) report_.graphReleased &= command(ipc, Step::DeleteHost);
    if (linkGraph_) report_.graphReleased &= command(ipc, Step::DeleteLink);
    if (report_.ipcFailure == IpcStatus::Timeout || report_.ipcFailure == IpcStatus::UnexpectedReply ||
        report_.ipcFailure == IpcStatus::Offline) report_.graphReleased = false;
    release();
    host_ = linkGraph_ = crossing_ = runHost_ = runLink_ = touchedPower_ = gateOpen_ = false;
    const auto &counters = dma_.counters();
    report_.periods = counters.completes - periodBaseline_;
    report_.fifo = counters.fifoErrors - fifoBaseline_;
    report_.descriptor = counters.descErrors - descriptorBaseline_;
    return report_.graphReleased && report_.busReleased && report_.dmaReleased && report_.hostStopped &&
           report_.linkStopped && (!hadAmp || report_.ampQuiet);
}

bool PlaybackStream::silence(IpcTransport &ipc) {
#if BIGSURF_AUDIO_DIAGNOSTICS
    outputMeter_.setActive(false);
#endif
    bool ok = !touchedPower_ || switches(1);
    if (gateOpen_) {
        const bool closed = command(ipc, Pcm2Step::CloseHostGate);
        gateOpen_ = !closed;
        ok &= closed;
    }
    if (touchedPower_) {
        const bool down = power(Rt1320::kPs3, report_.pdeAfter);
        touchedPower_ = !down || !ok;
        ok &= down;
    }
    return ok;
}

bool PlaybackStream::setHostGain(IpcTransport &ipc, uint32_t gain) {
    report_.hostGainVerified = false;
    if (!runHost_) return false;
    Pcm2Resources resources;
    resources.hostStreamTag = dma_.hostTag();
    resources.linkStreamTag = dma_.linkTag();
    Pcm2Request request;
    if (!buildPcm2Request(topology_, resources, Pcm2Step::OpenHostGate, request, gain)) return false;
    gateOpen_ = true; // An unacknowledged SET may still have opened it.
    if (send(ipc, request, Pcm2Step::OpenHostGate).status != IpcStatus::Ok) return false;
    if (!buildPcm2Request(topology_, resources, Pcm2Step::ReadHostGate, request)) return false;
    uint8_t reply[kPcm2CeilingReadBytes] = {};
    const auto result = send(ipc, request, Pcm2Step::ReadHostGate, reply, sizeof(reply));
    report_.hostGainVerified = result.status == IpcStatus::Ok &&
        checkPcm2CeilingRead(reply, result.bytes, gain, report_.hostGain);
    return report_.hostGainVerified;
}

bool PlaybackStream::activate(IpcTransport &ipc, unsigned volumeStep) {
    if (faulted() || cancelStart_ || !report_.capVerified) return false;
    touchedPower_ = true;
    const unsigned ceilingStep = Sof::fu21Ceiling(ceiling_);
    if (!prepareCueAmp(ceilingStep) || faulted() || cancelStart_) return false;
    lastProtectionUs_ = delay_.nowUs();
    if (applyCeiling(ipc, ceiling_) || !setHostGain(ipc, pcm2HostVolumeGain(volumeStep, ceilingStep)) ||
        faulted() || cancelStart_) return false;
    const bool active = switches(0, report_.muteActive) && !faulted() && !cancelStart_;
#if BIGSURF_AUDIO_DIAGNOSTICS
    outputMeter_.setActive(active);
#endif
    return active;
}

bool PlaybackStream::startPlayback(const DmaRegion &bdl, const DmaRegion &ring, const Pcm2Topology &topology,
                                    IpcTransport &ipc, WrapHook *wrap, StopScheduler &stopper,
                                    unsigned ceiling, unsigned volumeStep, bool muted) {
    const unsigned ceilingStep = Sof::fu21Ceiling(ceiling);
    if (phase_ != Phase::Idle || ceiling > Level::kZeroDb || volumeStep > ceilingStep) return false;
    constexpr bool notStopping = false;
    phase_ = Phase::Starting;
    faulted_ = cancelStart_ = false;
    const unsigned stopRetries = report_.stopRetries;
    report_ = {};
    report_.stopRetries = stopRetries;
    faultReason_ = StopReason::None;
#if BIGSURF_AUDIO_DIAGNOSTICS
    outputMeter_.reset();
    firstPollPending_ = false;
#endif
    topology_ = topology;
    ceiling_ = ceiling;
    const bool primed = primeMuted(Level::kFu21Floor, cancelStart_, notStopping);
    const char *error = primed ? startGraph(bdl, ring, ipc, ceiling, ceilingStep, cancelStart_, notStopping, nullptr)
                               : report_.primeStatus;
    if (!error) error = startHost(ipc);
    if (!error && !muted && !activate(ipc, volumeStep)) error = "amp-activate";
    if (!error && (cancelStart_ || faulted_)) error = "interrupted";
    if (error) {
        report_.status = error;
        fault(StopReason::StartFailed);
        phase_ = Phase::Stopping;
        const bool clean = stopGraph(ipc) && (primed || report_.ampQuiet);
        phase_ = clean ? Phase::FaultStopped : Phase::NeedsReset;
        return false;
    }
    volume_ = volumeStep;
    muted_ = muted;
    wrap_ = wrap;
    stopper_ = &stopper;
    lastPosition_ = dma_.hostPosition();
    lastPeriod_ = dma_.counters().completes;
    lastProgressUs_ = delay_.nowUs();
    hang_.setStream(hostSd_, ring.cpu, ring.size);
    hang_.arm(lastProgressUs_);
    phase_ = Phase::Running;
    __atomic_store_n(&ring_, ring.cpu, __ATOMIC_RELEASE);
    report_.status = "running";
    return true;
}

bool PlaybackStream::stopPlayback(IpcTransport &ipc) {
    if (phase_ == Phase::Starting || controlRunning_) {
        cancelStart_ = true;
        return false;
    }
    if (phase_ == Phase::Idle || phase_ == Phase::FaultStopped) return true;
    if (!running()) return false;
    phase_ = Phase::Stopping;
    hang_.disarm();
    stopper_ = nullptr;
    if (hang_.takeFired()) fault(StopReason::Hang);
    __atomic_store_n(&ring_, nullptr, __ATOMIC_RELEASE);
    wrap_ = nullptr;
    const bool clean = stopGraph(ipc);
    phase_ = !clean ? Phase::NeedsReset : faulted_ ? Phase::FaultStopped : Phase::Idle;
    report_.status = !clean ? "cleanup" : faulted_ ? "fault-stopped" : "stopped";
    return clean;
}

bool PlaybackStream::setOutputLevel(IpcTransport &ipc, unsigned volumeStep) {
    const unsigned ceilingStep = Sof::fu21Ceiling(ceiling_);
    if (!running() || controlRunning_ || faulted() || volumeStep > ceilingStep) return false;
    if (volumeStep == volume_) return true;
    controlRunning_ = true;
    // Like Linux's PipeWire mixer, attenuate before the speaker compressor.
    bool ok = muted_ || setHostGain(ipc, pcm2HostVolumeGain(volumeStep, ceilingStep));
    if (ok && !cancelStart_ && !faulted_) volume_ = volumeStep;
    else {
        fault();
        silence(ipc);
        ok = false;
    }
    controlRunning_ = false;
    return ok;
}

bool PlaybackStream::setOutputMute(IpcTransport &ipc, bool muted) {
    if (!running() || controlRunning_ || faulted()) return false;
    if (muted_ == muted) return true;
    controlRunning_ = true;
    bool ok = muted ? silence(ipc) : activate(ipc, volume_);
    if (ok && !cancelStart_ && !faulted_) muted_ = muted;
    else {
        fault();
        silence(ipc);
        ok = false;
    }
    controlRunning_ = false;
    return ok;
}

bool PlaybackStream::calibrate(IpcTransport &ipc, unsigned level, unsigned volume) {
    if (!running() || controlRunning_ || faulted() || level > Level::kZeroDb ||
        volume > Sof::fu21Ceiling(level) ||
        (level > ceiling_ && (!muted_ || level - ceiling_ > Level::kMaxRaise)))
        return false;
    controlRunning_ = true;
    bool ok = (muted_ || silence(ipc)) && !faulted() && !cancelStart_;
    if (ok) {
        ceiling_ = level;
        ok = muted_ ? !writeVolume(Sof::fu21Ceiling(level)) && !applyCeiling(ipc, level) : activate(ipc, volume);
    }
    if (ok && !faulted() && !cancelStart_) volume_ = volume;
    else {
        ceiling_ = 0;
        fault();
        silence(ipc);
        ok = false;
    }
    controlRunning_ = false;
    return ok;
}

void PlaybackStream::servicePlayback() {
    if (!running() || faulted_) return;
    const uint64_t now = delay_.nowUs();
    if (hang_.fired() || now - lastProgressUs_ >= Spk::kIrqLostUs) {
        fault(hang_.fired() ? StopReason::Hang : StopReason::IrqLost);
    } else if (!muted_ && !controlRunning_ && now - lastProtectionUs_ >= Spk::kProtectionPollUs) {
        lastProtectionUs_ = now;
        controlRunning_ = true;
        report_.sapu = Rt1320::readProtection(link_, *peripheral_);
        const bool firstPoll = !report_.sapuPolls++;
        if (report_.sapu.valid) {
            report_.sapuModeSeen |= report_.sapu.mode;
            report_.sapuStatusSeen |= report_.sapu.status;
        }
        // The codec's passive readout, once per start, in the state Linux's values
        // were read in: PDE23 at PS0, FU21 unmuted, the stream running. It
        // follows the protection read, so that read is never later for it.
        if (firstPoll && report_.sapu.valid) codec_.readoutWhilePlaying(*peripheral_);
#if BIGSURF_AUDIO_DIAGNOSTICS
        firstPollPending_ |= firstPoll;
#endif
        controlRunning_ = false;
        // A status Rt1320::protectionPlayable does not accept stops the stream
        // like a read that was not answered: the scheduled stop mutes FU21 and
        // returns PDE23 to PS3.
        if (!Rt1320::protectionPlayable(report_.sapu) || cancelStart_) fault();
    } else if (BIGSURF_AUDIO_DIAGNOSTICS && !muted_ && !controlRunning_ && codec_.playingDump().pending()) {
        // The codec's register dump of this stream, a few reads on each
        // run that has no protection poll to make, so a poll is never later for
        // it and no run holds the gate longer than the passive readout does.
        controlRunning_ = true;
        codec_.dumpWhilePlaying(*peripheral_);
        controlRunning_ = false;
    }
}

bool PlaybackStream::checkPlaybackHang() {
    return hang_.check(delay_.nowUs());
}

uint32_t PlaybackStream::currentFrame() {
    if (!running() || faulted()) return 0;
    const auto position = dma_.hostPosition();
    return position < kPcm4BufferBytes && !(position % kPcm2FrameBytes) ? position / kPcm2FrameBytes : 0;
}

void PlaybackStream::writeOutput(const int32_t *samples, uint32_t first, uint32_t frames) {
    constexpr uint32_t count = kPcm2RingFrames;
    auto *ring = reinterpret_cast<int32_t *>(__atomic_load_n(&ring_, __ATOMIC_ACQUIRE));
    if (!ring || hang_.fired() || !samples || first >= count || frames > count) return;
#if BIGSURF_AUDIO_DIAGNOSTICS
    const uint32_t meterState = outputMeter_.beginWrite();
    OutputMeterBlock block;
#endif
    for (uint32_t f = 0; f < frames; ++f) {
        const uint32_t offset = ((first + f) % count) * 2;
        const int32_t left = samples[2 * f], right = samples[2 * f + 1];
        ring[offset] = left;
        ring[offset + 1] = right;
#if BIGSURF_AUDIO_DIAGNOSTICS
        block.sample(left, right);
#endif
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
#if BIGSURF_AUDIO_DIAGNOSTICS
    outputMeter_.commit(frames, block, hang_.fired() ? 0 : meterState);
#endif
}

void PlaybackStream::eraseOutput(uint32_t first, uint32_t frames) {
    constexpr uint32_t count = kPcm2RingFrames;
    auto *ring = reinterpret_cast<int32_t *>(__atomic_load_n(&ring_, __ATOMIC_ACQUIRE));
    if (!ring || first >= count || frames > count) return;
    for (uint32_t f = 0; f < frames; ++f) {
        const uint32_t offset = ((first + f) % count) * 2;
        ring[offset] = ring[offset + 1] = 0;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
}

#if BIGSURF_AUDIO_DIAGNOSTICS
const PlaybackReport &PlaybackStream::probeMuted(const DmaRegion &bdl, const DmaRegion &samples,
                                                  const Pcm2Topology &topology, IpcTransport &ipc, Executor &executor,
                                                  const bool &cancel, const volatile bool &driverStopping) {
    return probe(bdl, samples, topology, ipc, executor, cancel, driverStopping, nullptr, 0);
}

const PlaybackReport &PlaybackStream::probeCue(const DmaRegion &bdl, const DmaRegion &samples,
                                                const Pcm2Topology &topology, IpcTransport &ipc, Executor &executor,
                                                const bool &cancel, const volatile bool &driverStopping,
                                                CueCapture &capture) {
    return probe(bdl, samples, topology, ipc, executor, cancel, driverStopping, &capture, kCueLevel);
}

const PlaybackReport &PlaybackStream::probe(const DmaRegion &bdl, const DmaRegion &samples,
                                             const Pcm2Topology &topology, IpcTransport &ipc, Executor &executor,
                                             const bool &cancel, const volatile bool &driverStopping,
                                             CueCapture *capture, unsigned level) {
    bool completed = false;
    topology_ = topology;
    const unsigned volume = Sof::fu21Ceiling(level);
    report_.status = [&]() -> const char * {
        if (const char *error = startGraph(bdl, samples, ipc, level, volume, cancel, driverStopping, capture))
            return error;
        const uint32_t ringFrames = samples.size / kCueFrameBytes;
        if (capture) {
            touchedPower_ = true;
            if (!prepareCueAmp(volume)) return "amp-ps0";
            report_.baseline = capture->spectrum();
            if (!report_.baseline.frames || interrupted(cancel, driverStopping, capture)) return "capture-baseline";
            capture->readBins(report_.mutedBins, kCueBaselineWindows, kCueBaselineBinFrames);
            fillCue(samples.cpu, ringFrames, 0, ringFrames);
        }
        if (const char *error = startHost(ipc)) return error;
        if (capture) {
            if (const char *error = applyCeiling(ipc, level)) return error;
            if (!setHostGain(ipc, 0x7fffffff)) return "host-gate";
            if (interrupted(cancel, driverStopping, capture)) return "interrupted";
            if (!switches(0)) return "amp-unmute";
        }

        const uint64_t begin = delay_.nowUs();
        uint64_t progressedAt = begin;
        report_.position = capture ? 0 : dma_.hostPosition();
        const uint32_t duration = capture ? Spk::kToneUs + Spk::kToneTailUs : RunUs;
        constexpr uint32_t binUs[kCueToneWindows] = {250000, 750000, 1250000, 1750000};
        unsigned binIndex = 0;
        while ((report_.durationUs = delay_.nowUs() - begin) < duration) {
            if (interrupted(cancel, driverStopping, capture)) return "interrupted";
            Completion timeout;
            executor.wait(timeout, PollUs);
            const uint32_t next = dma_.hostPosition();
            if (next >= samples.size || report_.position >= samples.size) return "invalid-position";
            const uint32_t advanced = (next + samples.size - report_.position) % samples.size;
            if (capture) {
                if (advanced % kCueFrameBytes || advanced > samples.size / 2) return "tone-position";
                if (advanced) {
                    progressedAt = delay_.nowUs();
                    fillCue(samples.cpu, ringFrames, ringFrames + uint32_t(report_.bytes / kCueFrameBytes),
                            advanced / kCueFrameBytes);
                } else if (delay_.nowUs() - progressedAt >= Spk::kIrqLostUs) {
                    return "tone-no-progress";
                }
                if (!report_.tone.frames && report_.durationUs >= Spk::kToneUs / 2) {
                    report_.tone = capture->spectrum();
                    if (!report_.tone.frames) return "capture-tone";
                    report_.sapu = Rt1320::readProtection(link_, *peripheral_);
                    if (!report_.sapu.valid) return "sapu-read";
                    if (!Rt1320::protectionPlayable(report_.sapu)) return "sapu-status";
                }
                if (binIndex < kCueToneWindows && report_.durationUs >= binUs[binIndex]) {
                    const uint64_t elapsed = delay_.nowUs() - begin;
                    if (elapsed < binUs[binIndex] + 100000) {
                        auto &window = report_.toneBins[binIndex];
                        capture->readBins(&window, 1, kCueWindowFrames);
                        if (window.frames) window.elapsedUs = uint32_t(elapsed);
                    }
                    ++binIndex;
                }
            }
            report_.bytes += advanced;
            report_.position = next;
        }
        report_.lpib = dma_.hostLpib();
        if (interrupted(cancel, driverStopping, capture)) return "interrupted";
        if (capture) {
            completed = report_.bytes >= uint64_t(Spk::kToneFrames) * kCueFrameBytes;
            report_.toneDetected = cueDetected(report_.baseline, report_.tone);
            return !completed ? "tone-short" : report_.toneDetected ? "tone-detected" : "tone-not-detected";
        }
        completed = report_.bytes != 0;
        return completed ? "muted-ran" : "no-host-progress";
    }();

    if (!stopGraph(ipc) && completed) report_.status = "cleanup";
    return report_;
}

#endif

} // namespace Sof
} // namespace BigSurfAudio
