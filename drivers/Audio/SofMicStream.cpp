// SPDX-License-Identifier: BSD-3-Clause
#include "SofMicStream.hpp"
#include "Capture.hpp"

namespace BigSurfAudio {
namespace Sof {

#if BIGSURF_AUDIO_DIAGNOSTICS
MicLevels measureMic(const uint8_t *samples, uint32_t frames, uint32_t firstFrame) {
    MicLevels report;
    if (!samples || !frames || frames > kPcm4RingFrames || firstFrame >= kPcm4RingFrames) return report;
    report.frames = frames;
    int32_t previous[kPcm4Channels] = {};
    uint64_t squared[kPcm4Channels] = {};
    for (uint32_t i = 0; i < frames; ++i) {
        const auto *frame = samples + ((firstFrame + i) % kPcm4RingFrames) * kPcm4FrameBytes;
        for (unsigned channel = 0; channel < kPcm4Channels; ++channel) {
            const uint8_t *p = frame + channel * sizeof(int32_t);
            const uint32_t raw = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
            const int32_t sample = int32_t(raw) >> 8;
            const uint32_t abs = uint32_t(sample < 0 ? -sample : sample);
            if (abs > report.peak[channel]) report.peak[channel] = abs;
            if (i && sample != previous[channel]) ++report.varying[channel];
            previous[channel] = sample;
            squared[channel] += uint64_t(abs) * abs;
        }
    }
    for (unsigned channel = 0; channel < kPcm4Channels; ++channel) {
        const uint64_t power = squared[channel] / frames;
        uint32_t result = 0;
        for (uint32_t bit = 1u << 23; bit; bit >>= 1) {
            const uint32_t candidate = result | bit;
            if (uint64_t(candidate) * candidate <= power) result = candidate;
        }
        report.rms[channel] = result;
    }
    return report;
}

#endif

const char *statusName(MicStreamStatus s) {
    switch (s) {
    case MicStreamStatus::Ready: return "ready";
    case MicStreamStatus::NoMic: return "no-mic";
    case MicStreamStatus::AmplifierUnsafe: return "amplifier-not-muted-ps3";
    case MicStreamStatus::CodecParams: return "codec-params";
    case MicStreamStatus::BusConfigure: return "bus-configure";
    case MicStreamStatus::DmaPrepare: return "dma-prepare";
    case MicStreamStatus::BusPrepare: return "bus-prepare";
    case MicStreamStatus::MicPower: return "pde11";
    case MicStreamStatus::MicMute: return "mic-mute";
    case MicStreamStatus::HostStart: return "host-start";
    case MicStreamStatus::LinkStart: return "link-start";
    case MicStreamStatus::BusEnable: return "bus-enable";
    case MicStreamStatus::Busy: return "busy";
    case MicStreamStatus::GraphSetup: return "graph-setup";
    case MicStreamStatus::HostPipeline: return "host-pipeline";
    case MicStreamStatus::LinkPipeline: return "link-pipeline";
    case MicStreamStatus::Interrupted: return "interrupted";
    }
    return "unknown";
}

MicStream::MicStream(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props, Mmio &io,
                     Delay &delay, const ControllerReport &controller, MicDmaEndpoints endpoints)
    : link_(link), codec_(codec), io_(io), delay_(delay),
      stream_(link, props, kPcm4Pdi, kPcm4Rate, kPcm4Channels, kPcm4LinkValidBits),
      dma_(io, delay, controller, endpoints),
      shim_(Sdw::shimBase(link.linkIndex()) + Sdw::shimPcmsycm(kPcm4Pdi)) {
    stream_.addSlavePort(Rt1320::kMicPortA, Rt1320::kMicPortMask);
    stream_.addSlavePort(Rt1320::kMicPortB, Rt1320::kMicPortMask);
}

uint16_t MicStream::setMapping(uint8_t tag) {
    constexpr uint16_t mask = Sdw::PCMSYCM_LCHAN | Sdw::PCMSYCM_HCHAN | Sdw::PCMSYCM_STREAM | Sdw::PCMSYCM_DIR;
    const uint16_t value = (io_.read16(shim_) & ~mask) | Sdw::PCMSYCM_DIR |
                           (tag ? uint16_t(0x10u | (uint32_t(tag) << 8)) : 0);
    io_.write16(shim_, value);
    return value;
}

bool MicStream::waitPower(uint8_t state) {
    for (unsigned i = 0; i < Rt1320::kPdeRetry; ++i) {
        uint8_t actual = 0xff;
        if (link_.read(*peripheral_, Rt1320::kPde11Actual, actual) == Xfer::Ok) {
            report_.pde11 = actual;
            if (actual == state) return true;
        }
        delay_.sleep(Rt1320::kPdeSleepMinUs, Rt1320::kPdeSleepMaxUs);
    }
    return false;
}

Xfer MicStream::setMutes(uint8_t value) {
    constexpr uint32_t registers[] = {Rt1320::kFu113Mute1, Rt1320::kFu113Mute1 + 1,
                                      Rt1320::kFu14Mute1, Rt1320::kFu14Mute1 + 1};
    Xfer first = Xfer::Ok;
    for (uint32_t reg : registers) {
        const Xfer result = link_.write(*peripheral_, reg, value);
        if (first == Xfer::Ok) first = result;
        if (result != Xfer::Ok && !value) break;
    }
    return first;
}

MicStreamStatus MicStream::prepare(const DmaRegion &bdl, const DmaRegion &samples) {
    return prepare(bdl, samples, false, false);
}

MicStreamStatus MicStream::prepare(const DmaRegion &bdl, const DmaRegion &samples, bool playback, bool muted) {
    if (peripheral_) return MicStreamStatus::Busy;
    report_ = {};
    busFault_ = detached_ = false;
    fifoBaseline_ = dma_.counters().fifoErrors;
    descriptorBaseline_ = dma_.counters().descErrors;
    if (link_.linkIndex() != kPcm4Link || !codec_.ready() ||
        codec_.mic().status != Rt1320::AmpStatus::Ok) return MicStreamStatus::NoMic;
    Peripheral *p = link_.attached();
    if (!p || codec_.identity().devId != Rt1320::kDevId) return MicStreamStatus::NoMic;

    // The only amplifier accesses in the capture path are these readbacks.
    // The gated owner supplies true only for its verified, unmuted PCM2
    // backend. Otherwise require the amplifier's quiet state.
    const uint8_t amplifierPower = playback ? Rt1320::kPs0 : Rt1320::kPs3;
    const uint8_t amplifierMute = playback ? 0 : 1;
    if (link_.read(*p, Rt1320::kPde23Actual, report_.pde23) != Xfer::Ok || report_.pde23 != amplifierPower ||
        link_.read(*p, Rt1320::kFu21Mute1, report_.fu21[0]) != Xfer::Ok || report_.fu21[0] != amplifierMute ||
        link_.read(*p, Rt1320::kFu21Mute2, report_.fu21[1]) != Xfer::Ok || report_.fu21[1] != amplifierMute)
        return MicStreamStatus::AmplifierUnsafe;
    peripheral_ = p;
    link_.setCaptureClient(this);
    codec_.setCaptureDetachListener(this);

    constexpr uint32_t rates[] = {Rt1320::kCs113Rate, Rt1320::kCs14Rate};
    for (uint32_t rate : rates) {
        report_.transfer = link_.write(*p, rate, Rt1320::kRate48000);
        if (report_.transfer != Xfer::Ok) return MicStreamStatus::CodecParams;
    }
    if (!stream_.configure()) return MicStreamStatus::BusConfigure;
    setMapping(0);
    report_.mapping = setMapping(dma_.linkTag());
    mapped_ = true;
    report_.dma = dma_.prepare(bdl, samples);
    report_.dmaReleased = !dma_.owned();
    if (report_.dma != MicDmaStatus::Ready) return MicStreamStatus::DmaPrepare;
    report_.transfer = stream_.prepare(*p);
    if (report_.transfer != Xfer::Ok) return MicStreamStatus::BusPrepare;

    raised_ = true;
    report_.micPs3 = false;
    report_.transfer = link_.write(*p, Rt1320::kPde11Request, Rt1320::kPs0);
    if (report_.transfer != Xfer::Ok || !waitPower(Rt1320::kPs0)) return MicStreamStatus::MicPower;
    unmuted_ = !muted;
    report_.micMuted = muted;
    report_.transfer = setMutes(muted ? 1 : 0);
    return report_.transfer == Xfer::Ok ? MicStreamStatus::Ready : MicStreamStatus::MicMute;
}

MicStreamStatus MicStream::startHost() {
    if (faulted()) return MicStreamStatus::HostStart;
    report_.dma = dma_.startHost();
    report_.hostStopped = false;
    return report_.dma == MicDmaStatus::Ready ? MicStreamStatus::Ready : MicStreamStatus::HostStart;
}

MicStreamStatus MicStream::startLink() {
    if (!peripheral_ || faulted() || stream_.state() != SdwState::Prepared) return MicStreamStatus::LinkStart;
    report_.transfer = stream_.enable(*peripheral_);
    if (report_.transfer != Xfer::Ok) return MicStreamStatus::BusEnable;
    report_.dma = dma_.startLink();
    report_.linkStopped = false;
    return report_.dma == MicDmaStatus::Ready ? MicStreamStatus::Ready : MicStreamStatus::LinkStart;
}

void MicStream::stopHost() {
    report_.hostStopped = dma_.stopHost();
}

void MicStream::stopLink() {
    report_.linkStopped = dma_.stopLink();
    if (stream_.state() == SdwState::Enabled && stream_.disable(*peripheral_) != Xfer::Ok)
        report_.busReleased = false;
}

void MicStream::streamInterrupt() {
    const unsigned before = dma_.counters().completes;
    dma_.hostInterrupt();
    if (dma_.counters().descErrors != descriptorBaseline_) queueFault(MicFault::Descriptor);
    else if (dma_.counters().fifoErrors != fifoBaseline_) queueFault(MicFault::Fifo);
    if (phase_ != Phase::Running || report_.fault != MicFault::None || before == dma_.counters().completes) return;
    ++report_.periods;
    const uint32_t next = dma_.hostPosition();
    const bool wrapped = next < lastPosition_;
    lastPosition_ = next;
    if (wrapped) {
        ++report_.wraps;
        if (wrap_) wrap_->wrapped();
    }
}

void MicStream::busError(uint32_t) {
    busFault_ = true;
    queueFault(MicFault::Bus);
}

void MicStream::detached() {
    detached_ = true;
    queueFault(MicFault::Detached);
}

void MicStream::queueFault(MicFault fault) {
    if (report_.fault != MicFault::None) return;
    report_.fault = fault;
    if (phase_ == Phase::Running && stopper_) stopper_->scheduleStop();
}

void MicStream::serviceCapture() {
    if (!running() || faulted()) return;
    const uint64_t now = delay_.nowUs();
    if (now - watchdogCheckedUs_ < Cap::kWatchdogUs) return;
    watchdogCheckedUs_ = now;
    const uint32_t position = dma_.hostPosition();
    if (position != watchdogPosition_) {
        watchdogPosition_ = position;
        watchdogProgressUs_ = now;
    } else if (now - watchdogProgressUs_ >= Cap::kStallUs) {
        queueFault(MicFault::Stall);
    }
}

bool MicStream::release() {
    if (!peripheral_) return true;
    link_.setCaptureClient(nullptr);
    codec_.setCaptureDetachListener(nullptr);
    Peripheral &p = *peripheral_;
    report_.dmaReleased = dma_.release();
    // Retry closing the SoundWire side even if HDA could not release a
    // descriptor. Leave DMA ownership marked for controller-level recovery.
    if (stream_.state() == SdwState::Prepared || stream_.state() == SdwState::Disabled)
        report_.busReleased = stream_.deprepare(p) == Xfer::Ok;
    if (stream_.state() == SdwState::Enabled || stream_.state() == SdwState::Prepared ||
        stream_.state() == SdwState::Disabled) {
        report_.busReleased = false;
        // Detached or failed peripheral: isolate the manager in both banks.
        link_.cdnsWrite(Sdw::cdnsDpn(kPcm4Pdi, Sdw::CDNS_DPN_CH_EN, 0), 0);
        link_.cdnsWrite(Sdw::cdnsDpn(kPcm4Pdi, Sdw::CDNS_DPN_CH_EN, 1), 0);
    }
    if (stream_.state() != SdwState::Allocated) stream_.release();
    if (mapped_) {
        report_.mappingAfter = setMapping(0);
        mapped_ = false;
    }
    if (unmuted_) {
        report_.micMuted = setMutes(1) == Xfer::Ok;
        unmuted_ = !report_.micMuted;
    }
    if (raised_) {
        report_.micPs3 = link_.write(p, Rt1320::kPde11Request, Rt1320::kPs3) == Xfer::Ok && waitPower(Rt1320::kPs3);
        raised_ = !report_.micPs3;
    }
    const bool released = report_.dmaReleased && report_.busReleased && report_.micMuted && report_.micPs3;
    if (released) peripheral_ = nullptr;
    return released;
}

bool MicStream::command(IpcTransport &ipc, Pcm4Step step) {
    Pcm4Resources resources;
    resources.hostStreamTag = dma_.hostTag();
    resources.linkStreamTag = dma_.linkTag();
    Pcm4Request request;
    IpcReply reply{IpcStatus::Invalid};
    if (buildPcm4Request(topology_, resources, step, request))
        reply = ipc.send(request.primary, request.extension, request.payload, request.payloadBytes, nullptr, 0);
    if (reply.status != IpcStatus::Ok && report_.ipcFailedStep == Pcm4Step::Count) {
        report_.ipcFailedStep = step;
        report_.ipcStatus = reply.status;
        report_.ipcReply = reply.primary;
    }
    if (reply.status == IpcStatus::Timeout || reply.status == IpcStatus::UnexpectedReply ||
        reply.status == IpcStatus::Offline) report_.graphReleased = false;
    return reply.status == IpcStatus::Ok;
}

MicStreamStatus MicStream::startCapture(const Pcm4Topology &topology, IpcTransport &ipc,
                                       const DmaRegion &bdl, const DmaRegion &samples,
                                       WrapHook *wrap, StopScheduler &stopper, bool playback, bool muted) {
    if (phase_ != Phase::Idle || peripheral_) return MicStreamStatus::Busy;
#if BIGSURF_AUDIO_DIAGNOSTICS
    report_.levels = {};
#endif
    if (!topology.valid()) return MicStreamStatus::GraphSetup;
    if (!samples.cpu || samples.size < kPcm4BufferBytes) return MicStreamStatus::DmaPrepare;
    phase_ = Phase::Starting;
    cancel_ = false;
    topology_ = topology;
    stopper_ = &stopper;
    wrap_ = wrap;
    for (uint32_t i = 0; i < kPcm4BufferBytes; ++i) samples.cpu[i] = 0;

    using Step = Pcm4Step;
    const auto interrupted = [&] { return cancel_ || faulted(); };
    const auto start = [&]() -> MicStreamStatus {
        auto physical = prepare(bdl, samples, playback, muted);
        if (physical != MicStreamStatus::Ready) return physical;
        for (unsigned i = 0; i < unsigned(Step::PauseHost); ++i) {
            if (interrupted()) return MicStreamStatus::Interrupted;
            const auto step = Step(i);
            if (!command(ipc, step)) return MicStreamStatus::GraphSetup;
            createLink_ |= step == Step::CreateLink;
            createHost_ |= step == Step::CreateHost;
            crossing_ |= step == Step::BindBridgeTdfb;
        }
        physical = startHost();
        if (physical != MicStreamStatus::Ready) return physical;
        if (!command(ipc, Step::PauseHost) || !command(ipc, Step::RunHost)) return MicStreamStatus::HostPipeline;
        runHost_ = true;
        if (interrupted()) return MicStreamStatus::Interrupted;
        physical = startLink();
        if (physical != MicStreamStatus::Ready) return physical;
        if (interrupted()) return MicStreamStatus::Interrupted;
        if (!command(ipc, Step::PauseLink) || !command(ipc, Step::RunLink)) return MicStreamStatus::LinkPipeline;
        runLink_ = true;
        return interrupted() ? MicStreamStatus::Interrupted : MicStreamStatus::Ready;
    };
    const auto status = start();
    if (status == MicStreamStatus::Ready) {
        lastPosition_ = dma_.hostPosition();
        watchdogPosition_ = lastPosition_;
        watchdogCheckedUs_ = watchdogProgressUs_ = delay_.nowUs();
#if BIGSURF_AUDIO_DIAGNOSTICS
        captureSamples_ = samples.cpu;
#endif
        phase_ = Phase::Running;
    } else {
        stopGraph(ipc);
    }
    return status;
}

bool MicStream::stopGraph(IpcTransport &ipc) {
    using Step = Pcm4Step;
    phase_ = Phase::Stopping;
    wrap_ = nullptr;
    stopper_ = nullptr;
    stopHost();
    if (runHost_) report_.graphReleased &= command(ipc, Step::PauseHost);
    if (runLink_) report_.graphReleased &= command(ipc, Step::PauseLink);
    stopLink();
#if BIGSURF_AUDIO_DIAGNOSTICS
    if (captureSamples_ && report_.hostStopped && report_.linkStopped && !faulted() && report_.periods) {
        constexpr uint32_t periodFrames = kPcm4PeriodBytes / kPcm4FrameBytes;
        constexpr uint32_t ringPeriods = kPcm4RingFrames / periodFrames;
        constexpr uint32_t windowFrames = 8 * periodFrames;
        // The stopped DPIB is still valid until hwFree. Exclude the partial
        // period and, before the first wrap, limit reads to confirmed periods.
        uint32_t end = dma_.hostPosition() / kPcm4PeriodBytes * periodFrames;
        uint32_t available = kPcm4RingFrames;
        if (!report_.wraps && report_.periods < ringPeriods) {
            const uint32_t completed = report_.periods * periodFrames;
            if (end > completed) end = completed;
            available = end;
        }
        const uint32_t frames = available < windowFrames ? available : windowFrames;
        const uint32_t first = (kPcm4RingFrames + end - frames) % kPcm4RingFrames;
        report_.levels = measureMic(captureSamples_, frames, first);
    }
    captureSamples_ = nullptr;
#endif
    if (!report_.hostStopped) {
        // Leave SoundWire IRQs available to mute the microphone and request PS3.
        const uint32_t bit = 1u << (dma_.hostTag() - 1);
        io_.write32(Hda::INTCTL, io_.read32(Hda::INTCTL) & ~bit);
    }
    if (createHost_ && createLink_) report_.graphReleased &= command(ipc, Step::ResetBoth);
    if (crossing_) report_.graphReleased &= command(ipc, Step::UnbindBridgeTdfb);
    if (createLink_) report_.graphReleased &= command(ipc, Step::DeleteLink);
    if (createHost_) report_.graphReleased &= command(ipc, Step::DeleteHost);
    createHost_ = createLink_ = crossing_ = runHost_ = runLink_ = false;
    const bool physical = release();
    const bool clean = physical && report_.graphReleased;
    phase_ = clean ? Phase::Idle : Phase::NeedsReset;
    return clean;
}

bool MicStream::stopCapture(IpcTransport &ipc) {
    if (phase_ == Phase::Starting) {
        cancel_ = true;
        wrap_ = nullptr;
        stopper_ = nullptr;
        return false;
    }
    if (phase_ == Phase::Idle) return !peripheral_;
    return phase_ == Phase::Running && stopGraph(ipc);
}

uint32_t MicStream::currentFrame() {
    return phase_ == Phase::Running && report_.fault == MicFault::None ? dma_.hostPosition() / kPcm4FrameBytes : 0;
}

bool MicStream::setCaptureVolume(unsigned step) {
    if (!running() || faulted() || step > Rt1320::kFu113MaxStep) return false;
    const uint16_t value = Rt1320::fu113Value(step);
    constexpr uint32_t registers[] = {Rt1320::kFu113Volume1, Rt1320::kFu113Volume1 + 1};
    for (auto reg : registers) {
        uint16_t actual = 0;
        if (link_.writeMbq(*peripheral_, reg, value) != Xfer::Ok ||
            link_.readMbq(*peripheral_, reg, actual) != Xfer::Ok || actual != value) {
            queueFault(MicFault::Bus);
            return false;
        }
    }
    return true;
}

bool MicStream::setCaptureMute(bool muted) {
    if (!running() || faulted()) return false;
    if (!muted) unmuted_ = true; // Even a partial failure may have unmuted a channel.
    if (setMutes(muted ? 1 : 0) != Xfer::Ok) {
        queueFault(MicFault::Bus);
        return false;
    }
    unmuted_ = !muted;
    report_.micMuted = muted;
    return true;
}

} // namespace Sof
} // namespace BigSurfAudio
