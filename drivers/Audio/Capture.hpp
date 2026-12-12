// SPDX-License-Identifier: BSD-3-Clause
// Audio A4: microphone capture from the RT1320's SmartMic function over
// SoundWire link 0 into an HDA host DMA stream, DSP-less, in the order ASoC runs
// a capture stream on Linux (sof_sdw machine driver, SOF DSP-less DAI ops,
// rt1320-sdw.c codec):
//   hw_params  codec (CS113/CS14 rate), CPU DAI (Cadence PDI and port, PCMSyCM),
//              FE (HDA stream: BDL, reset, format, SPIB off)
//   prepare    sdw_prepare_stream; DAPM up: PDE11 PS0 with its wait, FU113/FU14 unmuted
//   trigger    START: HDA run, then sdw_enable_stream (capture is TRIGGER_PRE)
//   stop       HDA stop, sdw_disable_stream; hw_free: HDA reset and SPIB off,
//              sdw_deprepare_stream, PCMSyCM cleared; DAPM down: FU muted, PDE11 PS3
// The stop path also runs on a detach, a bus error and a stalled position.
// Portable: the kext adds the buffers, the work loop and the IOAudioFamily engine.
#pragma once
#include "HdaStream.hpp"
#include "Rt1320.hpp"
#include "SdwStream.hpp"

namespace BigSurfAudio {

namespace Cap {
constexpr uint32_t kRate = 48000;
constexpr unsigned kChannels = 4;            // DP8 + DP10, two channels each (rt1320_sdw_hw_params)
constexpr unsigned kBps = 24;                // S24_LE: snd_pcm_format_width
constexpr unsigned kContainerBytes = 4;      // HDA 24-bit samples in 32-bit containers
constexpr unsigned kFrameBytes = kChannels * kContainerBytes;
constexpr unsigned kBufferFrames = 4096, kPeriods = 4, kPeriodFrames = kBufferFrames / kPeriods;
constexpr uint32_t kBufferBytes = kBufferFrames * kFrameBytes, kPeriodBytes = kPeriodFrames * kFrameBytes;
constexpr uint32_t kBdlBytes = 4096;
constexpr uint16_t kFormat = 0x0033;         // snd_hdac_stream_format(4 ch, 24 bits, 48 kHz)
constexpr uint32_t kStartEndWaitUs = 1000 * 1000;   // a stop that found a start in progress waits this long for its end
constexpr unsigned kPdi = 3;                 // the BIDIR PDI of the capture DAI (sof_sdw.c pin 3)
constexpr unsigned kStreamIndex = 0;         // first capture stream
constexpr uint8_t kStreamTag = 1;            // capture tags start at 1
constexpr uint32_t kStallUs = 1000 * 1000;   // a running stream whose position does not move for 1 s
constexpr uint32_t kWatchdogUs = 250 * 1000;
constexpr uint32_t kSelfTestUs = 2000 * 1000;
// Audio A7: the input volume a published device starts at, 0 dB (0x1e00 - 40 x 0xc0 = 0).
constexpr unsigned kFu113InitialStep = 0x17;
}  // namespace Cap
static_assert(Rt1320::fu113Value(Cap::kFu113InitialStep) == 0, "FU113 step 0x17 is 0 dB");
static_assert(Rt1320::fu113Value(Rt1320::kFu113MaxStep) == 0x1e00, "FU113 step 0x3f is +30 dB");

// Audio A7: what a volume or mute control write did.
enum class ControlResult : uint8_t {
    Applied,          // written to the part and read back
    Recorded,         // the part is attached but the stream is stopped: the next start writes it
    OutOfRange,       // above the control's ceiling (FU21) or range (FU113): nothing written
    Detached,         // no initialised peripheral: refused, nothing written
    Failed,           // a write or its readback failed (the speaker's stop path has run)
    RestoreClamped,   // the restore of a published device asked for more than the initial volume
};
const char *resultName(ControlResult r);

struct ControlCounters {
    unsigned requests = 0, applied = 0, recorded = 0, outOfRange = 0, detached = 0, failed = 0, clamped = 0;
    ControlResult last = ControlResult::Recorded;
    void count(ControlResult r) {
        last = r;
        switch (r) {
        case ControlResult::Applied: ++applied; break;
        case ControlResult::Recorded: ++recorded; break;
        case ControlResult::OutOfRange: ++outOfRange; break;
        case ControlResult::Detached: ++detached; break;
        case ControlResult::Failed: ++failed; break;
        case ControlResult::RestoreClamped: ++clamped; break;
        }
    }
};

enum class CaptureStatus : uint8_t {
    NotRun,
    Running,
    Stopped,
    NoPeripheral,   // no initialised RT1320, or its SmartMic table failed
    CodecParams,    // the CS113/CS14 rate writes failed
    HdaParams,      // hda_dsp_stream_hw_params failed
    Prepare,        // sdw_prepare_stream failed (port prepare)
    PowerUp,        // PDE11 did not report PS0 within Linux's wait
    Unmute,         // an FU113/FU14 mute write failed
    HdaStart,       // DMA_START did not set
    Enable,         // sdw_enable_stream failed
    Volume,         // Audio A7: an FU113/FU14 volume write failed or read back another value
    Interrupted,    // another thread's stop came during the start; the start ended through the stop path
};
const char *statusName(CaptureStatus s);

// Underrun, IrqLost and Shutdown are the speaker's (Audio A6): an HDA FIFO error or a
// refill that fell a buffer behind, no stream interrupt for Spk::kIrqLostUs, and the
// driver's stop or the system's shutdown or restart.
// Control is Audio A7's: a control write or its readback failed while the stream ran.
// PowerDown is Audio A8's: the power-down of a hibernation (or a shutdown in stage 8).
// DriverStop is the kext's stop routine.
enum class StopReason : uint8_t {
    None, Request, Detach, BusError, Stall, StartFailed, Underrun, IrqLost, Shutdown, Control, PowerDown, DriverStop,
    Hang    // Audio A6 (speaker): the watchdog off the work loop silenced the stream (HangWatchdog.hpp)
};
// A stop other than a request, a shutdown, a power-down or the driver's stop is a fault.
inline bool isFault(StopReason r) {
    return r != StopReason::None && r != StopReason::Request && r != StopReason::Shutdown &&
           r != StopReason::PowerDown && r != StopReason::DriverStop;
}
// Audio A7a: every stop but the one macOS (or the tone's own end) asks for takes
// the output ceiling back to level 0.
inline bool resetsCeiling(StopReason r) { return r != StopReason::None && r != StopReason::Request; }
const char *reasonName(StopReason r);

struct CaptureReport {
    CaptureStatus status = CaptureStatus::NotRun;
    unsigned starts = 0;
    const char *failedStep = "";
    Xfer failedResult = Xfer::Ok;
    uint32_t failedAddress = 0;
    StreamResult hdaResult = StreamResult::Ok;
    uint16_t pcmscap = 0, pcmsycm = 0, pcmsycmAfterStop = 0;
    // DAPM
    uint8_t pde11Actual = 0xff, pde11AfterStop = 0xff;
    unsigned pde11Polls = 0, pde11StopPolls = 0;
    uint64_t pde11Us = 0;
    // stream
    unsigned streamInterrupts = 0, periods = 0, wraps = 0, stalls = 0;
    uint32_t position = 0, lpib = 0;
    uint64_t frames = 0;                    // frames the position advanced while running
    uint32_t frameRateMilliHz = 0;          // from the DPIB position over the running time
    uint32_t rms[Cap::kChannels] = {}, peak[Cap::kChannels] = {};   // 24-bit units, last full second
    unsigned rmsWindows = 0;
    uint32_t bitsSeen = 0;                  // OR of every 32-bit container: shows the 24-bit alignment
    unsigned parity = 0, clash = 0;         // bus errors while streaming
    // Audio A6: 1 kHz amplitude and RMS, both in signed-24-bit sample units, for
    // capture startup, the settled capture-only baseline, and the tone.
    uint32_t startupTone[Cap::kChannels] = {}, startupRms[Cap::kChannels] = {};
    uint32_t preTone[Cap::kChannels] = {}, tone[Cap::kChannels] = {};
    uint32_t preToneRms[Cap::kChannels] = {}, toneRms[Cap::kChannels] = {};
    uint32_t startupToneFrames = 0, preToneFrames = 0, toneFrames = 0;
    // stop
    StopReason stopReason = StopReason::None;
    const char *stopStep = "";
    Xfer stopResult = Xfer::Ok;
    StreamResult stopHda = StreamResult::Ok;
    bool forcedRelease = false;
    uint64_t runUs = 0;
    unsigned stops = 0, stopsPs3 = 0;      // stops, and those after which PDE11 read PS3 (Audio A8)
    // Audio A7: the controls (FU113 CH1/CH2, FU14 CH1/CH2)
    unsigned volumeStep = Cap::kFu113InitialStep;
    uint16_t volumeRead[4] = {0, 0, 0, 0};
    bool userMute = false;
    uint8_t muteRead = 0xff;               // FU113 CH1 after the last mute write
    ControlCounters controls;
};

// Runs Capture::deferredStop outside the interrupt path (a thread call that
// enters the command gate in the kext).
struct StopScheduler {
    virtual void scheduleStop() = 0;
protected:
    ~StopScheduler() = default;
};

// Told when the DMA position wraps to the buffer start (IOAudioEngine::takeTimeStamp).
struct WrapHook {
    virtual void wrapped() = 0;
protected:
    ~WrapHook() = default;
};

// Audio A6: which 1 kHz window the captured samples go to.
enum class ToneWindow : uint8_t { Off, Startup, PreTone, Tone };

class Capture final : public LinkClient, public Rt1320::DetachListener {
public:
    Capture(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props, Mmio &mmio, Delay &delay,
            Executor &exec, const ControllerReport &hda, StopScheduler &stopper);

    void setBuffers(const DmaRegion &bdl, const DmaRegion &data) { bdl_ = bdl; data_ = data; }
    void setWrapHook(WrapHook *hook) { hook_ = hook; }
    // Audio A7: the published device's volume and mute. With controls enabled the
    // start writes the volume (read back) before PDE11 PS0 and unmutes only when
    // the user mute is off (fu_dapm_mute || fu_mixer_mute, :2770-2800).
    void enableControls() { controlled_ = true; }
    ControlResult setVolume(unsigned step);
    ControlResult setMute(bool mute);
    // Ends the current 1 kHz window (its levels go to the report) and starts W.
    void setToneWindow(ToneWindow w);
    // hw_params, prepare and trigger START; on a failure the stop path undoes what ran.
    CaptureStatus start();
    // trigger STOP, hw_free and DAPM down for what start set up.
    void stop(StopReason why = StopReason::Request);
    // Streams for US, checking the position every 250 ms (the self-test capture).
    void runFor(uint32_t us);
    // A running stream whose position has not moved for kStallUs is stopped.
    void watchdog();
    // The stop a detach, a bus error or the watchdog scheduled.
    void deferredStop();

    void streamInterrupt() override;   // hda_dsp_stream_threaded_handler (hda-stream.c:877-906)
    void busError(uint32_t intstat) override;
    void detached() override;

    uint32_t currentFrame() { return hda_.position() / Cap::kFrameBytes; }
    bool streaming() const { return streaming_; }
    const CaptureReport &report() const { return report_; }
    const SdwStream &sdw() const { return sdw_; }
    const HdaHostStream &hda() const { return hda_; }

private:
    SoundWireLink &link_;
    Rt1320::Driver &codec_;
    Mmio &mmio_;
    Delay &delay_;
    Executor &exec_;
    StopScheduler &stopper_;
    SdwStream sdw_;
    HdaHostStream hda_;
    DmaRegion bdl_, data_;
    WrapHook *hook_ = nullptr;
    Peripheral *peripheral_ = nullptr;
    CaptureReport report_;
    bool active_ = false, streaming_ = false, mapped_ = false, pdeUp_ = false, unmuted_ = false;
    bool controlled_ = false, muted_ = false;
    unsigned volumeStep_ = Cap::kFu113InitialStep;
    StopReason pending_ = StopReason::None;
    // A start waits on its transfers with the gate released, so a stop from another
    // thread (the stop thread call after a detach or a bus error, a power-down, the
    // engine's stop) can come in the middle of it. That stop only leaves its reason
    // here and waits for the start's end; the start checks the note before each
    // step that builds on the previous one and ends through the stop path on its
    // own thread, as Speaker's does. Linux serializes the two with the PCM stream
    // lock and the DAPM mutex.
    bool starting_ = false;
    StopReason interrupted_ = StopReason::None;
    Completion startEnded_;
    bool startInterrupted() const { return interrupted_ != StopReason::None; }
    uint32_t lastPos_ = 0, watchPos_ = 0;
    uint64_t startUs_ = 0, progressUs_ = 0, firstIrqUs_ = 0, firstIrqFrames_ = 0;
    uint64_t sumSq_[Cap::kChannels] = {};
    uint32_t peak_[Cap::kChannels] = {};
    uint32_t windowFrames_ = 0;
    ToneWindow toneWindow_ = ToneWindow::Off;
    int64_t binI_[Cap::kChannels] = {}, binQ_[Cap::kChannels] = {};
    uint64_t binSumSq_[Cap::kChannels] = {};
    uint32_t binFrames_ = 0;
    unsigned binPhase_ = 0;

    CaptureStatus failStart(CaptureStatus s, const char *step, Xfer r, uint32_t addr);
    void mapStream(uint8_t chMask, uint8_t tag);   // hdac_bus_eml_sdw_map_stream_ch (hda-mlink.c:850-884)
    bool pdeTransition(Peripheral &p, uint8_t ps, unsigned &polls, uint8_t &actual);
    Xfer setMutes(Peripheral &p, uint8_t mute);   // rt1320_set_fu_capture_ctl (rt1320-sdw.c:2770-2800)
    Xfer writeVolume(Peripheral &p);              // rt1320_set_gain_put's capture branch (:2655-2705)
    // The capture's messages. None has to follow the one before it at once (a
    // 16-bit volume's two bytes are one sequence in the link), so a thread that
    // waits for the bus, such as a speaker fault stop with its mute, goes first.
    Xfer read(Peripheral &p, uint32_t addr, uint8_t &value) {
        link_.yieldBus();
        return link_.read(p, addr, value);
    }
    Xfer write(Peripheral &p, uint32_t addr, uint8_t value) {
        link_.yieldBus();
        return link_.write(p, addr, value);
    }
    void periodElapsed();
    void consume(uint32_t fromFrame, uint32_t toFrame);
};

}  // namespace BigSurfAudio
