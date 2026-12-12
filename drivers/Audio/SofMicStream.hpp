// SPDX-License-Identifier: BSD-3-Clause
// The PCM4 physical capture path. The caller owns the DSP graph and its IPC.
#pragma once
#include "AudioBuild.hpp"
#include "Rt1320.hpp"
#include "SdwStream.hpp"
#include "SofDsp.hpp"
#include "SofMicDma.hpp"

namespace BigSurfAudio {
struct StopScheduler;
struct WrapHook;

namespace Sof {
constexpr uint32_t kPcm4FrameBytes = kPcm4Channels * sizeof(int32_t);
constexpr uint32_t kPcm4RingFrames = kPcm4BufferBytes / kPcm4FrameBytes;

enum class MicStreamStatus : uint8_t {
    Ready, NoMic, AmplifierUnsafe, CodecParams, BusConfigure, DmaPrepare, BusPrepare,
    MicPower, MicMute, HostStart, LinkStart, BusEnable,
    Busy, GraphSetup, HostPipeline, LinkPipeline, Interrupted
};
const char *statusName(MicStreamStatus status);

enum class MicFault : uint8_t { None, Bus, Detached, Fifo, Descriptor, Stall };

#if BIGSURF_AUDIO_DIAGNOSTICS
struct MicLevels {
    uint32_t frames = 0;
    uint32_t rms[kPcm4Channels] = {}, peak[kPcm4Channels] = {}, varying[kPcm4Channels] = {};
};
// Measure the stopped S32 stereo ring in signed 24-bit units.
MicLevels measureMic(const uint8_t *samples, uint32_t frames, uint32_t firstFrame = 0);

#endif

struct MicStreamReport {
    MicDmaStatus dma = MicDmaStatus::Layout;
    Xfer transfer = Xfer::Ok;
    uint16_t mapping = 0, mappingAfter = 0;
    uint8_t pde11 = 0xff, pde23 = 0xff, fu21[2] = {0xff, 0xff};
    bool hostStopped = true, linkStopped = true, dmaReleased = true;
    bool busReleased = true, micMuted = true, micPs3 = true;
    Pcm4Step ipcFailedStep = Pcm4Step::Count;
    IpcStatus ipcStatus = IpcStatus::Ok;
    uint32_t ipcReply = 0, periods = 0, wraps = 0;
    MicFault fault = MicFault::None;
    bool graphReleased = true;
#if BIGSURF_AUDIO_DIAGNOSTICS
    MicLevels levels;
#endif
};

// Runs under the existing driver gate. On prepare/start failure, run the
// same stop path before recycling hardware or releasing the PCM buffers.
class MicStream final : public LinkClient, public Rt1320::DetachListener {
public:
    MicStream(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props,
              Mmio &io, Delay &delay, const ControllerReport &controller, MicDmaEndpoints endpoints);
    MicStreamStatus prepare(const DmaRegion &bdl, const DmaRegion &samples);
    MicStreamStatus startHost();
    MicStreamStatus startLink();
    void stopHost();
    void stopLink();
    bool release();
    // Continuous graph lifecycle. The owner holds the command gate and pins
    // the ring/BDL through stop. WrapHook stays live until stop completes.
    // StopScheduler queues work outside the IRQ path and re-enters the gate.
    MicStreamStatus startCapture(const Pcm4Topology &topology, IpcTransport &ipc,
                                 const DmaRegion &bdl, const DmaRegion &samples,
                                 WrapHook *wrap, StopScheduler &stopper,
                                 bool verifiedPlayback = false, bool muted = false);
    // A false return requires the owner to preserve the DMA allocation until
    // the controller is quiesced. If start is in flight, its own stop handles
    // cleanup. The owner drains it before freeing the stream or callbacks.
    bool stopCapture(IpcTransport &ipc);
    bool running() const { return phase_ == Phase::Running; }
    void serviceCapture();
    uint32_t currentFrame();
    bool setCaptureVolume(unsigned step);
    bool setCaptureMute(bool muted);
    void streamInterrupt() override;
    void busError(uint32_t status) override;
    void detached() override;

    const MicStreamReport &report() const { return report_; }
    uint32_t position() { return dma_.hostPosition(); }
    uint32_t lpib() { return dma_.hostLpib(); }
    bool faulted() const {
        return report_.fault != MicFault::None || busFault_ || detached_ ||
               dma_.counters().fifoErrors != fifoBaseline_ || dma_.counters().descErrors != descriptorBaseline_;
    }
    const StreamCounters &counters() const { return dma_.counters(); }
private:
    SoundWireLink &link_;
    Rt1320::Driver &codec_;
    Mmio &io_;
    Delay &delay_;
    SdwStream stream_;
    MicDma dma_;
    Peripheral *peripheral_ = nullptr;
    uint32_t shim_;
    bool mapped_ = false, raised_ = false, unmuted_ = false;
    bool busFault_ = false, detached_ = false;
    unsigned fifoBaseline_ = 0, descriptorBaseline_ = 0;
    MicStreamReport report_;
    enum class Phase : uint8_t { Idle, Starting, Running, Stopping, NeedsReset };
    Phase phase_ = Phase::Idle;
    bool cancel_ = false, createHost_ = false, createLink_ = false, crossing_ = false;
    bool runHost_ = false, runLink_ = false;
    uint32_t lastPosition_ = 0;
    uint32_t watchdogPosition_ = 0;
    uint64_t watchdogCheckedUs_ = 0, watchdogProgressUs_ = 0;
#if BIGSURF_AUDIO_DIAGNOSTICS
    const uint8_t *captureSamples_ = nullptr;
#endif
    WrapHook *wrap_ = nullptr;
    StopScheduler *stopper_ = nullptr;

    uint16_t setMapping(uint8_t tag);
    bool waitPower(uint8_t state);
    Xfer setMutes(uint8_t value);
    MicStreamStatus prepare(const DmaRegion &bdl, const DmaRegion &samples, bool playback, bool muted);
    bool command(IpcTransport &ipc, Pcm4Step step);
    bool stopGraph(IpcTransport &ipc);
    void queueFault(MicFault fault);
    Pcm4Topology topology_;
};
} // namespace Sof
} // namespace BigSurfAudio
