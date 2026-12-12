// SPDX-License-Identifier: BSD-3-Clause
// RT1320 DP1 and the separate PCM2 HDA host/link DMA endpoints.
#pragma once
#include "Rt1320.hpp"
#include "SdwStream.hpp"
#include "SofDsp.hpp"
#include "SofMicDma.hpp"
#include "SofPlaybackTopology.hpp"
#include "AudioBuild.hpp"
#include "Speaker.hpp"
#if BIGSURF_AUDIO_DIAGNOSTICS
#include "SofTone.hpp"
#include "SofOutputMeter.hpp"
#endif

namespace BigSurfAudio {
struct StopScheduler;
struct WrapHook;
namespace Sof {

constexpr uint32_t kPcm2FrameBytes = kPcm2Channels * sizeof(int32_t);
constexpr uint32_t kPcm2RingFrames = kPcm4BufferBytes / kPcm2FrameBytes;

struct PlaybackReport {
    const char *status = "not-started";
    Pcm2Step ipcFailedStep = Pcm2Step::Count;
    IpcStatus ipcFailure = IpcStatus::Ok;
    uint32_t ipcFailedReply = 0, capReadReply = 0, capReadExtension = 0;
    uint32_t cap = 0, capRead[2] = {};
    uint16_t fu21Volume[2] = {};
    uint8_t muteBefore[2] = {0xff, 0xff}, muteAfter[2] = {0xff, 0xff};
    uint8_t pdeBefore = 0xff, pdeAfter = 0xff;
    Xfer transfer = Xfer::Ok;
    MicDmaStatus dma = MicDmaStatus::Layout;
    uint16_t mapping = 0, mappingAfter = 0, losidv = 0, losidvAfter = 0;
    uint64_t bytes = 0, durationUs = 0;
    uint32_t lpib = 0, position = 0, periods = 0, fifo = 0, descriptor = 0, wraps = 0;
    bool capVerified = false, hostStopped = true, linkStopped = true;
    bool busReleased = true, dmaReleased = true, graphReleased = true, ampQuiet = false;
#if BIGSURF_AUDIO_DIAGNOSTICS
    CueSpectrum baseline, tone;
    CueBins mutedBins[kCueBaselineWindows], toneBins[kCueToneWindows];
#endif

    // SAPU 29 as last read since this start: before the first protection poll the
    // reading activate takes at PS0 with FU21 still muted, then servicePlayback's
    // polls, all taken while the speakers play. A reading that is not answered, or
    // whose status Rt1320::protectionPlayable does not accept, stays here (the failed
    // transfer, or the raw value) and refuses the unmute or stops the stream.
    Rt1320::SapuReading sapu;
    unsigned sapuPolls = 0;                         // servicePlayback's polls since this start
    uint8_t sapuModeSeen = 0, sapuStatusSeen = 0;   // the answered polls' values, ORed
    uint8_t pdeDuring = 0xff;
    uint8_t muteActive[2] = {0xff, 0xff};
    uint8_t posturePrepared = 0xff, postureActive = 0xff;
    // primeMuted's outcome for this start: "already-primed" (the amplifier's init
    // wrote its preset's PS0 phase), "not-needed" (VA/VB silicon has no PS0
    // phase), or "amp-unavailable" (a VC init that did not end with that phase).
    const char *primeStatus = "not-needed";
#if BIGSURF_AUDIO_DIAGNOSTICS
    bool toneDetected = false;
#endif
    bool hostGainVerified = false;
    uint32_t hostGain[2] = {};
    // Stops' first attempts that failed: one for a stop whose FU21 mute writes or
    // readbacks did not both succeed, one for a stop whose PDE23 PS3 request was
    // not acknowledged or did not show PS3 within Rt1320::kPdeRetry polls. Neither
    // is a fault: the stop's last step (PlaybackStream::release) reads the
    // amplifier back, repeats mute and PS3 once and sets ampQuiet. Counted over
    // the stream object's life: startPlayback's reset of the report keeps it.
    unsigned stopRetries = 0;
};

class CueCapture;
#if BIGSURF_AUDIO_DIAGNOSTICS
// The level (Level, OutputStage.hpp) of the cue, PlaybackStream::probeCue's test
// tone: the lowest, with the gain after the DRC at -30 dB and FU21 at step 0x2f
// (-30 dB). The cue is not the user's playback and does not follow
// Sof::OutputControls, which start at unity: the tone stays 60 dB under it.
constexpr unsigned kCueLevel = 0;

class CueCapture {
public:
    virtual bool healthy() = 0;
    virtual CueSpectrum spectrum() = 0;
    virtual void readBins(CueBins *, unsigned, unsigned) = 0;
};

#endif

class PlaybackStream final : public LinkClient, public Rt1320::DetachListener {
public:
    PlaybackStream(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props,
                   Mmio &io, Delay &delay, const ControllerReport &controller, MicDmaEndpoints endpoints);
    ~PlaybackStream();
#if BIGSURF_AUDIO_DIAGNOSTICS
    const PlaybackReport &probeMuted(const DmaRegion &bdl, const DmaRegion &samples, const Pcm2Topology &topology,
                                      IpcTransport &ipc, Executor &executor, const bool &cancel,
                                      const volatile bool &driverStopping);
    // The cue: a 2 s 1 kHz tone (fillCue) through the PCM2 graph and the
    // amplifier, measured by CAPTURE. An administrator's command starts it. It
    // plays at kCueLevel whatever level the output controls hold.
    const PlaybackReport &probeCue(const DmaRegion &bdl, const DmaRegion &samples, const Pcm2Topology &topology,
                                   IpcTransport &ipc, Executor &executor, const bool &cancel,
                                   const volatile bool &driverStopping, CueCapture &capture);
#endif

    // The check before either cue graph or a playback start: the amplifier holds
    // its whole preset. It reads the codec driver's state and puts nothing on the
    // bus; the result is in the report's primeStatus.
    bool primeMuted(unsigned fu21Step, const bool &cancel, const volatile bool &driverStopping);
    // The owner serializes start, stop, controls and service on the driver
    // gate. Keep the DMA mapping and callbacks live until they are quiesced.
    bool startPlayback(const DmaRegion &bdl, const DmaRegion &ring, const Pcm2Topology &topology,
                       IpcTransport &ipc, WrapHook *wrap, StopScheduler &stopper,
                       unsigned ceilingLevel, unsigned volumeStep, bool muted);
    bool stopPlayback(IpcTransport &ipc);
    bool setOutputLevel(IpcTransport &ipc, unsigned volumeStep);
    bool setOutputMute(IpcTransport &ipc, bool muted);
    bool calibrate(IpcTransport &ipc, unsigned level, unsigned volume);
    void servicePlayback();
    // Independent thread, outside the gate. On true, queue the usual stop.
    bool checkPlaybackHang();
    bool playbackHangActive() const { return hang_.active(); }
    bool running() const { return phase_ == Phase::Running; }
    bool faulted() const { return faulted_ || hang_.fired(); }
    StopReason faultReason() const { return hang_.fired() ? StopReason::Hang : faultReason_; }
    bool outputActive() const {
        return running() && !muted_ && gateOpen_ && !controlRunning_ && !faulted() && report_.hostGainVerified;
    }
    uint32_t currentFrame();
    const PlaybackReport &report() const { return report_; }
#if BIGSURF_AUDIO_DIAGNOSTICS
    OutputMeterReading outputMeterReading() const { return outputMeter_.reading(); }
#endif
#if BIGSURF_AUDIO_DIAGNOSTICS
    bool takeFirstActiveOutputReading() { return outputMeter_.takeFirstActive(); }
    // True once per start, after servicePlayback's first protection poll: from then
    // on report() and the codec's report hold readings taken while the speakers
    // play, and the owner publishes them. Called under the driver gate.
    bool takeFirstProtectionPoll() {
        const bool first = firstPollPending_;
        firstPollPending_ = false;
        return first;
    }
#endif
    // Called with the frontend's I/O lock. The owner pins the ring through
    // removal of both I/O callbacks and completion of stop.
    void writeOutput(const int32_t *samples, uint32_t first, uint32_t frames);
    void eraseOutput(uint32_t first, uint32_t frames);
    void streamInterrupt() override;
    void busError(uint32_t status) override;
    void detached() override;
    void reattached(Peripheral &p) override;
private:
    SoundWireLink &link_;
    Rt1320::Driver &codec_;
    Mmio &io_;
    Delay &delay_;
    SdwStream stream_;
    MicDma dma_;
    HangWatchdog hang_{io_, Spk::kHangUs};
    uint32_t hostSd_;
    Peripheral *peripheral_ = nullptr;
    uint32_t shim_;
    uint16_t originalMapping_ = 0;
    bool mapped_ = false, linkIdSet_ = false, faulted_ = false, ampClaimed_ = false, finishOnAttach_ = false;
    PlaybackReport report_;
#if BIGSURF_AUDIO_DIAGNOSTICS
    OutputMeter outputMeter_;
    bool firstPollPending_ = false;   // takeFirstProtectionPoll has not yet returned this start's poll
#endif
    enum class Phase : uint8_t { Idle, Starting, Running, Stopping, FaultStopped, NeedsReset };
    Phase phase_ = Phase::Idle;
    StopReason faultReason_ = StopReason::None;
    bool cancelStart_ = false, controlRunning_ = false, muted_ = true;
    bool host_ = false, linkGraph_ = false, crossing_ = false, runHost_ = false, runLink_ = false;
    bool touchedPower_ = false, gateOpen_ = false;
    unsigned ceiling_ = 0, volume_ = 0;
    uint32_t lastPosition_ = 0, lastPeriod_ = 0, periodBaseline_ = 0, fifoBaseline_ = 0, descriptorBaseline_ = 0;
    uint64_t lastProgressUs_ = 0, lastProtectionUs_ = 0;
    uint8_t *ring_ = nullptr;
    WrapHook *wrap_ = nullptr;
    StopScheduler *stopper_ = nullptr;
    Pcm2Topology topology_;

    bool quiet(uint8_t &power, uint8_t (&mute)[2]);
    bool power(uint8_t state, uint8_t &actual);
    bool switches(uint8_t mute, uint8_t *actual = nullptr);
    bool mcuReady();
    const char *claimMutedAmp();
    void unclaimAmp();
    bool prepareCueAmp(unsigned fu21Step);
    const char *writeVolume(unsigned fu21Step);
    const char *applyCeiling(IpcTransport &ipc, unsigned level);
    IpcReply send(IpcTransport &ipc, const Pcm2Request &request, Pcm2Step step,
                  uint8_t *response = nullptr, size_t bytes = 0);
    bool command(IpcTransport &ipc, Pcm2Step step);
    bool interrupted(const bool &cancel, const volatile bool &stopping, CueCapture *capture);
    const char *startGraph(const DmaRegion &bdl, const DmaRegion &ring, IpcTransport &ipc, unsigned ceilingLevel,
                           unsigned fu21Step, const bool &cancel, const volatile bool &stopping, CueCapture *capture);
    const char *startHost(IpcTransport &ipc);
    bool stopGraph(IpcTransport &ipc);
    bool silence(IpcTransport &ipc);
    bool setHostGain(IpcTransport &ipc, uint32_t gain);
    bool activate(IpcTransport &ipc, unsigned volumeStep);
    void fault(StopReason reason = StopReason::Control);
    const PlaybackReport &probe(const DmaRegion &bdl, const DmaRegion &samples, const Pcm2Topology &topology,
                                 IpcTransport &ipc, Executor &executor, const bool &cancel,
                                 const volatile bool &driverStopping, CueCapture *capture, unsigned level);
    const char *prepare(const DmaRegion &bdl, const DmaRegion &samples, unsigned fu21Step);
    void release();
};

} // namespace Sof
} // namespace BigSurfAudio
