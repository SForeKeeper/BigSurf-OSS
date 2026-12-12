// SPDX-License-Identifier: BSD-3-Clause
// Audio A6: the first speaker output, a 2 s 1 kHz tone at a fixed attenuation,
// over SoundWire link 0 from an HDA playback stream to the RT1320's sink port
// DP1, DSP-less, in the order ASoC runs a playback stream on Linux (sof_sdw,
// SOF DSP-less DAI ops, rt1320-sdw.c), with these stage rules on top:
//   - nothing is written to the amplifier function (AF04) unless Audio A5's init
//     completed: every table write acknowledged, the MCU ready, FUNC_STATUS written back;
//   - FU21 is written at or below the ceiling in force (-30 dB at level 0) and read back before
//     PDE23 leaves PS3 and before the output switches unmute; no higher step can
//     be requested;
//   - the tone is generated here just under -20 dBFS (Spk::kToneAmplitude) and stops by
//     itself after Spk::kToneUs;
//   - every sample, the tone's and the engine's, reaches the DMA buffer through
//     the 100 Hz high-pass (Audio A6a, OutputStage.hpp); nothing else writes it
//     but zeros (before an engine start, and the engine's erase head): the
//     IOAudioStream's sample buffer is the engine's own, never the DMA buffer;
//   - every stop (the request, an underrun, a lost stream interrupt, a bus error,
//     a NAK, a detach, the driver's stop, a system shutdown) runs one path: the
//     output switches off (FU21 muted) first, PDE23 PS3, the stream stopped, the
//     ports deprepared.
// Audio A7 runs the same path for the IOAudioEngine (startEngine): the volume is
// the control's, the buffer the engine's, and the stream runs until macOS stops
// it or a fault does. After a fault the amplifier table's hash is verified
// before PDE23 leaves PS3 again.
// The stop path's own check (Audio A6): its last step reads both FU21 mutes and
// PDE23 back. Linux does not: its stop is the DAPM power-down and ends with the
// PDE23 wait. Here the read is what the report shows, and when it finds the
// amplifier not muted or not in PS3 (a NAKed or lost mute or PDE23 write) the
// mute and the PS3 request go out once more and the state is read again; a part
// still not silent after that is a fault, and the report counts it. A stop on a
// detach cannot write the part: its mute and PS3 go out when the part answers
// again (reattached), as Linux's regcache sync does on re-attach.
// The fault latch: a stop that is a fault (isFault: an underrun, a lost stream
// interrupt, a bus error, a NAK, a detach, a failed start) or that left the
// amplifier not silent latches. While latched nothing requests PDE23 PS0 and
// nothing writes an output switch on: the tone is refused, and the engine's
// start runs its stream (macOS gets its clock, and no restart loop) with the
// amplifier muted in PS3. Only clearFault, an administrator's command, ends it;
// the verification the fault left pending then runs in the next start.
// Audio A7a: the ceiling is the kext's, not a boot argument's. One level (Level,
// OutputStage.hpp), 0 at every kext start, sets the sample-path gain and the
// FU21 ceiling, each -30 dB at level 0. It rises only by raiseCeiling (an
// administrator's command), at most 3 dB a request, 10 s apart, never while a
// fault is pending and never above the cap Level::kMax (a raise that would
// pass the cap stops at it, a raise at the cap is refused); it falls freely, and every stop that is not a plain request
// (a fault, a detach, a shutdown, a power-down, the driver's stop) takes it back
// to level 0 before the stop path's first write.
// The watchdog off the work loop (Audio A6, HangWatchdog.hpp): armed while a
// stream runs, beaten by the period interrupt's handling, checked by a thread
// call that needs neither the gate nor the work loop. When the heartbeat stops
// it zeroes the DMA buffer and clears the stream's RUN bit; the stop path then
// runs for StopReason::Hang as soon as gated code runs again, and is a fault.
// Portable: the kext adds the buffers, the work loop and the watchdog's thread call.
#pragma once
#include "Capture.hpp"
#include "HangWatchdog.hpp"
#include "OutputStage.hpp"

namespace BigSurfAudio {

namespace Spk {
constexpr uint32_t kRate = 48000;
constexpr unsigned kChannels = 2;            // DP1, ch_mask 0x3 (snd_sdw_params_to_config)
constexpr unsigned kBps = 24;
constexpr unsigned kContainerBytes = 4;      // HDA 24-bit samples in 32-bit containers
constexpr unsigned kFrameBytes = kChannels * kContainerBytes;
constexpr unsigned kBufferFrames = 4096, kPeriods = 4, kPeriodFrames = kBufferFrames / kPeriods;
constexpr uint32_t kBufferBytes = kBufferFrames * kFrameBytes, kPeriodBytes = kPeriodFrames * kFrameBytes;
constexpr uint32_t kBdlBytes = 4096;
constexpr uint16_t kFormat = 0x0031;         // snd_hdac_stream_format(2 ch, 24 bits, 48 kHz)
constexpr unsigned kPdi = 2;                 // the first BIDIR PDI: the amplifier's playback link (sof_sdw.c:981-987)
constexpr uint8_t kStreamTag = 1;            // playback tags start at 1 (hda-stream.c:1012)
constexpr uint32_t kToneUs = 2000 * 1000;
constexpr uint32_t kToneFrames = kRate / 1000 * (kToneUs / 1000);
constexpr uint32_t kCaptureStartupUs = 1000 * 1000; // measure capture startup separately
constexpr uint32_t kPreToneUs = 1000 * 1000; // the settled capture window before the speaker starts
// The tone's peak in S24: 0.0995 x 8388607, -20.04 dBFS, so that what leaves the
// high-pass (gain 1.000000, 0.000 dB, at 1 kHz; +0.0004 dB above 5 kHz) stays at
// or below -20 dBFS (838861).
constexpr int32_t kToneAmplitude = 834666;
constexpr int32_t kToneCeiling = 838861;     // 0.1 x 8388607: -20 dBFS
// The tone rises and falls over 10 ms, so neither end is a step and the
// high-pass adds no start transient above the tone's own peak; after its last
// frame the stream carries silence for two periods before the stop path mutes.
constexpr uint32_t kToneRampFrames = 480;
constexpr uint32_t kToneTailUs = 40 * 1000;
// No stream interrupt for this long stops the tone: more than two periods
// (21.3 ms each), less than the 85 ms after which the DMA would replay a period
// that was not refilled.
constexpr uint32_t kIrqLostUs = 50 * 1000;
constexpr uint32_t kPollUs = 10 * 1000;
// The watchdog off the work loop (HangWatchdog.hpp): a heartbeat older than
// kHangUs at one of its checks, kHangCheckUs apart, silences the stream. A live
// gate has acted on a lost interrupt by kIrqLostUs + kPollUs; the fire comes at
// most a check later, before the DMA has read a whole buffer since the last
// served period (nothing is replayed).
constexpr uint32_t kHangUs = kIrqLostUs + kPollUs;
constexpr uint32_t kHangCheckUs = 20 * 1000;
static_assert(uint64_t(kHangUs + kHangCheckUs) * kRate / 1000000 < kBufferFrames, "the watchdog fires inside one buffer");
constexpr uint32_t kStartEndWaitUs = 1000 * 1000;      // a stop that found a start in progress waits this long for its end
// A stop that found another thread's stop in progress waits this long for its
// end: more than that stop's transfers take when each of them runs into the
// link's 500 ms timeout.
constexpr uint32_t kStopEndWaitUs = 10 * 1000 * 1000;
constexpr uint32_t kProtectionPollUs = 1000 * 1000;   // Audio A5a: SAPU 29 once a second while streaming
}  // namespace Spk

// The work loop's one timer serves both streams' checks (the kext arms it with
// this period): 10 ms while the output stream runs, for its kIrqLostUs bound,
// whatever the capture does; the capture's own period when it streams alone;
// stopped (0) only when neither streams.
constexpr uint32_t checkPeriodUs(bool captureStreams, bool speakerStreams) {
    return speakerStreams ? Spk::kPollUs : captureStreams ? Cap::kWatchdogUs : 0;
}

// The FU21 ceiling at level 0, in every stage: step 0x2f is -65.25 + 47 x 0.75 =
// -30.0 dB, register 0xe200 (-0x1e00 / 256 dB). The ceiling in force is
// Level::fu21Ceiling(level): no write above it reaches the part. It ends at step
// 0x51 (-4.5 dB) at the cap, level 74; Linux's maximum 0x57 = 0 dB
// (:3144-3147) is the step of level 80, which no level reaches.
constexpr unsigned kFu21CeilingStep = Level::kFu21Floor;
static_assert(Rt1320::fu21Value(kFu21CeilingStep) == 0xe200, "FU21 step 0x2f is -30 dB");
static_assert(Rt1320::fu21Value(Rt1320::kFu21MaxStep) == 0, "FU21 step 0x57 is 0 dB");
static_assert(Level::kFu21Top == Rt1320::kFu21MaxStep, "the level scale's 0 dB step is Linux's maximum");
static_assert(Rt1320::fu21Value(Level::fu21Ceiling(Level::kMax)) == 0xfb80 && Level::fu21Ceiling(Level::kMax) < Rt1320::kFu21MaxStep,
              "the ceiling ends at the cap's step, -4.5 dB, under Linux's maximum");
// Audio A7: the volume of a freshly published device is the lower of -24 dB
// (0xe800) and the ceiling; a restored value above -24 dB is not taken.
constexpr unsigned kFu21InitialStep = 0x37;
static_assert(Rt1320::fu21Value(kFu21InitialStep) == 0xe800, "FU21 step 0x37 is -24 dB");
static_assert(Rt1320::fu21Step(0xe800) == kFu21InitialStep && Rt1320::fu21Step(0) == 0x57, "fu21Step inverts");
static_assert(Rt1320::fu21DbFixed(0) == -65 * 65536 - 16384 && Rt1320::fu21DbFixed(0x57) == 0, "FU21 dB range");

enum class SpeakerStatus : uint8_t {
    NotRun,
    Running,
    Stopped,
    NoPeripheral,      // no initialised RT1320
    AmpNotReady,       // Audio A5's table write did not complete, or a verification withdrew the amplifier: it stays off
    VolumeRefused,     // a step above the FU21 ceiling in force was requested
    CodecParams,       // the CS21 rate write failed
    HdaParams,         // hda_dsp_stream_hw_params failed
    Volume,            // an FU21 volume write failed or read back another value
    Prepare,           // sdw_prepare_stream failed
    NotMuted,          // FU21 was not muted before PDE23 PS0
    Ps0Phase,          // Audio A6c: the PS0-phase entries could not be written at PS0; see the PS0 report
    McuNotReady,       // KR0_INT_READY not 0x1f before the first PS0 (VC silicon)
    PowerUp,           // PDE23 did not report PS0 within Linux's wait
    Unmute,            // an output switch write failed
    Enable,            // sdw_enable_stream failed
    ToneRoute,         // a codec transfer for the tone route readout failed
    HdaStart,          // DMA_START did not set
    Interrupted,       // another thread's stop (shutdown, power-down, a fault) ran during the start: the start ended there
    Busy,              // refused: a stream runs, or another thread's start or stop is in progress; nothing was started
    FaultLatched,      // refused: a fault stop latched and no administrator has cleared it (the tone; the engine starts muted)
};
const char *statusName(SpeakerStatus s);

// Audio A6c: Linux's preset for VC silicon writes the MCU parameter block and the
// last analog registers with PDE23 at PS0 and returns to PS3 (rt1320_vc_blind_write,
// rt1320-sdw.c:207-254; the wait and the transition in rt1320_vc_preset,
// :2340-2366). Audio A5's init keeps PDE23 at PS3 and ends before that part of
// the preset: the parameter block and 0xd540 (0x1000db00-0x1000db23 and 0xd540,
// 37 entries, Rt1320::kVcPs0Parameters) and the nine analog registers Linux
// writes next (:245-253, Rt1320::kVcAnalogTail; the SmartMic (AF02) ACPI table
// writes eight of them at PS3). Before the first start after every init the
// speaker writes the 37 entries and then the nine, in Linux's order: both FU21 mutes
// read 1, KR0_INT_READY reads 0x1f, PDE23 PS0 and its wait, the entries, their
// readback, both mutes read 1 again, PDE23 PS3 and
// its wait. No stream is configured yet and nothing is unmuted. Any failure ends
// the start: the amplifier is muted and requested to PS3 by the stop path. A
// compared address that reads back another value is not a failure: Linux reads
// none of them back, so the difference is listed in the report (the block's
// mismatch lists, Ps0Report::mismatches) and the phase is done.
enum class Ps0Status : uint8_t {
    NotRun,
    Ok,
    NotNeeded,         // VA/VB silicon: Linux's preset has no PS0 phase
    NotMuted,          // an FU21 mute did not read 1 before the PS0 request: the request is not made
    McuNotReady,       // KR0_INT_READY did not read 0x1f: the request is not made
    RequestFailed,     // the PDE23 PS0 request was NAKed or not answered
    NeverPs0,          // PDE23 did not report PS0 within Linux's wait
    WriteFailed,       // an entry's write was NAKed or not answered
    ReadbackFailed,    // a read of the readback was NAKed or not answered
    UnmutedAfter,      // an FU21 mute did not read 1 after the block
    NeverPs3,          // PDE23 did not report PS3 again
};
const char *ps0StatusName(Ps0Status s);
struct Ps0Report {
    Ps0Status status = Ps0Status::NotRun;
    unsigned runs = 0;
    size_t entries = 0, written = 0, readCount = 0, mismatches = 0;
    uint8_t muteBefore[2] = {0xff, 0xff}, muteAfter[2] = {0xff, 0xff};
    uint8_t kr0 = 0;
    uint8_t pde23During = 0xff, pde23After = 0xff;   // PDE23 actual after the block's readback, and after the PS3 request
    unsigned ps0Polls = 0, ps3Polls = 0;
    Xfer failedResult = Xfer::Ok;
    uint32_t failedAddress = 0;      // the access that failed; with status Ok and mismatches, the first address that
                                     // read back another value (mismatchValue)
    uint8_t mismatchValue = 0;
    uint64_t durationUs = 0;
};

// Audio A6: the PS0 phase alone, one administrator's command,
// so the amplifier can be watched powering up muted
// and down again before any tone. It is the tone's first start cut off after the
// phase: FU21's volume at the ceiling in force, written and read back; then
// ps0Phase (both FU21 mutes read 1, KR0_INT_READY, PDE23 PS0 and its wait, the
// table's PS0 entries and Linux's nine analog writes, their readback, both mutes
// read 1 again, PDE23 PS3 and its wait); then the stop path, which writes both
// mutes on once more and reads them and PDE23 back. No CS21 write, no stream on
// either side, no tone, and no write that takes a mute off. A compared address
// that reads back another value is listed in the report (Linux reads none of them
// back) and changes nothing: the result is Ok and the phase is done, as in a
// tone's start. A write or read the part does not answer, a mute that does not
// read 1 and a PDE23 state that is not reached end on the stop path with the
// fault latched.
enum class Ps0OnlyResult : uint8_t {
    NotRun,
    Ok,               // the phase ran; PDE23 reads PS3 and both FU21 mutes read 1 (readback differences are in the
                      // phase's keys and the block's lists)
    NotNeeded,        // refused: VA/VB silicon has no PS0 phase; nothing was written
    Busy,             // refused: a stream, a start, a stop or another command is running
    FaultLatched,     // refused: an earlier fault latched and no administrator has cleared it
    NoPeripheral,     // refused: no initialised RT1320
    AmpNotReady,      // refused: Audio A5's table write did not complete, or the verification after a fault or a
                      // detach withdrew the amplifier
    Failed,           // ended on the stop path: muted, PS3 requested, the fault latched (not latched when a
                      // shutdown or power-down ended it)
};
const char *ps0OnlyResultName(Ps0OnlyResult r);
struct Ps0OnlyReport {
    unsigned commands = 0, refused = 0;
    Ps0OnlyResult last = Ps0OnlyResult::NotRun;
    // The stop path's readback after the return to PS3: both FU21 mutes and PDE23 actual.
    uint8_t muteAfter[2] = {0xff, 0xff}, pde23After = 0xff;
};

// Audio A7a: what a ceiling request did.
enum class CeilingResult : uint8_t {
    None,
    Raised,
    Lowered,
    Unchanged,        // a lower request for the level in force
    TooLarge,         // refused: zero units, or more than Level::kMaxRaise (3 dB) in one request
    TooSoon,          // refused: less than Level::kRaiseIntervalUs since the last raise
    FaultPending,     // refused: a fault stopped the amplifier and it has not been verified since
    Detached,         // refused: no initialised peripheral with a verified amplifier table
    AtMaximum,        // refused: the level is the cap, Level::kMax
    NotLower,         // refused: a lower request above the level in force
    Failed,           // the FU21 write that follows a lowered ceiling failed (the stop path has run)
};
const char *ceilingResultName(CeilingResult r);

struct SpeakerReport {
    SpeakerStatus status = SpeakerStatus::NotRun;
    unsigned starts = 0;
    const char *failedStep = "";
    Xfer failedResult = Xfer::Ok;
    uint32_t failedAddress = 0;
    StreamResult hdaResult = StreamResult::Ok;
    uint16_t pcmsycm = 0, pcmsycmAfterStop = 0;
    uint16_t losidv = 0, losidvAfterStop = 0;
    unsigned volumeStep = 0;
    uint16_t volumeValue = 0, volumeRead[2] = {0, 0};
    uint8_t kr0 = 0;
    unsigned kr0Polls = 0;
    uint8_t muteBefore[2] = {0xff, 0xff}, muteAfterStop[2] = {0xff, 0xff};
    uint8_t pde23Actual = 0xff, pde23AfterStop = 0xff;
    unsigned pde23Polls = 0, pde23StopPolls = 0;
    uint64_t pde23Us = 0;
    // the stream
    unsigned streamInterrupts = 0, periods = 0, wraps = 0;
    uint64_t frames = 0, toneFramesWritten = 0;
    // One snapshot after the SoundWire bank switch, before starting tone DMA.
    uint32_t toneDmaPeak[Spk::kChannels] = {};
    uint32_t toneManagerChannels = 0;
    uint8_t toneBank = 0xff, toneDp1Channels = 0xff;
    uint8_t toneMutes[2] = {0xff, 0xff};
    uint32_t maxIrqGapUs = 0;
    unsigned underruns = 0, irqLost = 0, parity = 0, clash = 0;
    // stop
    StopReason stopReason = StopReason::None;
    const char *stopStep = "";
    Xfer stopResult = Xfer::Ok;
    StreamResult stopHda = StreamResult::Ok;
    bool forcedRelease = false;
    uint64_t toneUs = 0, runUs = 0;
    // Audio A7a: the output ceiling
    unsigned level = 0;                      // 0.75 dB units, 0..Level::kMax (74)
    unsigned raises = 0, raiseRefusals = 0, lowers = 0;
    unsigned resets = 0;                     // resets that took a raised level back to 0
    unsigned resetEvents = 0;                // every stop, detach or power-down that asked for level 0
    StopReason lastReset = StopReason::None;
    CeilingResult lastCeiling = CeilingResult::None;
    // Audio A7 (engine mode) and A8
    unsigned ceilingStep = 0;                // Level::fu21Ceiling(level)
    bool engine = false, userMute = false;
    uint8_t muteRead[2] = {0xff, 0xff};      // FU21 mutes after the last switch write
    uint32_t frameRateMilliHz = 0;           // from the position over the running time
    uint32_t position = 0, lpib = 0;
    unsigned stops = 0, stopsPs3 = 0;        // stops, and those after which PDE23 read PS3
    unsigned stopRetries = 0;                // stops whose readback sent mute and PS3 once more
    unsigned stopsNotSilent = 0;             // stops that ended with a mute not set or PDE23 not in PS3
    unsigned stopsFinishedOnAttach = 0;      // detach stops whose mute and PS3 went out at the re-attach
    // Audio A5a: SAPU 29 once a second while the stream runs and once after its
    // stop. Readout only: a failed read is counted and changes nothing else.
    Rt1320::SapuReading sapuStreaming, sapuAfterStop;
    unsigned sapuReads = 0, sapuFailures = 0;
    uint8_t sapuModeSeen = 0, sapuStatusSeen = 0;   // every value read since the kext started, ORed
    unsigned faults = 0, verifyRefusals = 0;
    bool verifyPending = false;              // a fault stopped the amplifier: verify before PS0
    Ps0Report ps0;                           // Audio A6c: the last PS0 phase
    Ps0OnlyReport ps0Only;                   // Audio A6: the PS0-only command
    unsigned startsInterrupted = 0;          // starts another thread's stop ended
    // The fault latch (see the file comment).
    bool faultLatched = false;
    StopReason latchReason = StopReason::None;   // the fault that set it; kept after a clear, as the last one's
    unsigned latches = 0, latchClears = 0;
    unsigned latchRefusals = 0;              // tone starts refused while latched
    unsigned silentStarts = 0;               // engine starts that ran with the amplifier muted in PS3
    bool silent = false;                     // the running (or last) stream is such a one
    unsigned startsBusy = 0;                // starts refused while a stream ran or another start or stop was in progress
    unsigned stopsJoined = 0;                // stops that found another thread's stop in progress and waited for it
    unsigned hangStops = 0;                  // stops that found the watchdog's fire latched (always faults)
    ControlCounters controls;
};

// Audio A7: told when the stream stopped under a running IOAudioEngine (a fault
// or a power-down), so the engine is stopped too and macOS starts it again.
struct EngineListener {
    virtual void engineStopped(StopReason why) = 0;
protected:
    ~EngineListener() = default;
};

class Speaker final : public LinkClient, public Rt1320::DetachListener {
public:
    // CAPTURE (Audio A4's stream, may be null) shares the link's interrupt and
    // detach notifications: Speaker passes them on.
    // The output ceiling starts at level 0 (both limits -30 dB) in stages 6-8;
    // stage 15's SOF output starts at Level::kZeroDb instead.
    Speaker(SoundWireLink &link, Rt1320::Driver &codec, const LinkProperties &props, Mmio &mmio, Delay &delay,
            Executor &exec, const ControllerReport &hda, StopScheduler &stopper, Capture *capture);

    void setBuffers(const DmaRegion &bdl, const DmaRegion &data) {
        bdl_ = bdl;
        data_ = data;
        hang_.setStream(HdaS::SD_BASE + HdaS::SD_INTERVAL * hda_.index(), data.cpu, Spk::kBufferBytes);
    }
    // Audio A6, the watchdog off the work loop: the kext's periodic check (started
    // at each stream start) and the watchdog itself, for that check and the report.
    void setHangTimer(HangTimer *timer) { hangTimer_ = timer; }
    HangWatchdog &hang() { return hang_; }
    const HangWatchdog &hang() const { return hang_; }
    // hw_params, the volume, prepare, DAPM up and trigger START; a failure runs the
    // stop path. The tone plays at the FU21 ceiling in force.
    SpeakerStatus start() { return start(ceiling()); }
    SpeakerStatus start(unsigned volumeStep);
    // Audio A7: the IOAudioEngine's start. As start() at the control's volume and
    // mute, with the buffer the engine fills (zeroed first) instead of the tone.
    // After a fault the amplifier table's hash is verified before anything is written.
    SpeakerStatus startEngine();
    // Audio A6: the muted PS0 phase alone (see Ps0OnlyResult). COMMAND_BUSY is the
    // caller's own reason to refuse (ToneCommand: a command or the capture runs).
    Ps0OnlyResult ps0Only(bool commandBusy = false);
    // The one stop path (see the file comment); a no-op when nothing runs. The
    // path has one owner: a stop that finds another thread's stop in progress
    // adds its reason and returns when that stop has ended.
    void stop(StopReason why);
    // A shutdown, a power-down or the driver's stop: the stop path when a stream
    // runs, and the ceiling back at level 0 either way.
    void powerOff(StopReason why);
    // Audio A7a: the ceiling requests (see the file comment). UNITS is 1..4 levels
    // (0.75 dB each). lowerCeiling takes the new level; when the volume in the part
    // (the control's, or the one a tone started at) is above the new FU21 ceiling,
    // the ceiling is written and read back at once while a stream of either kind runs.
    CeilingResult raiseCeiling(unsigned units);
    CeilingResult lowerCeiling(unsigned level);
    void resetCeiling(StopReason why);
    unsigned level() const { return level_; }
    // Audio A7: the engine's wrap hook (IOAudioEngine::takeTimeStamp) and stop listener.
    void setEngine(WrapHook *hook, EngineListener *listener) { hook_ = hook; listener_ = listener; }
    // Audio A7 controls. requestVolume is macOS's: the first value after the device
    // is published, before the engine first ran, is its restore and is not taken
    // above kFu21InitialStep. setVolume refuses a step above the ceiling and any
    // write while the peripheral is detached; while the stream runs it writes L, R
    // and reads both back, and a failure runs the stop path.
    ControlResult requestVolume(unsigned step);
    ControlResult setVolume(unsigned step);
    ControlResult setMute(bool mute);
    // The engine's 10 ms check: no stream interrupt for Spk::kIrqLostUs schedules the stop.
    void watchdog();
    // The fault latch: the administrator's clear; true when it was set.
    bool clearFault();
    bool faultLatched() const { return latched_; }
    // Audio A8: the amplifier was re-initialised and read back after a restore.
    void amplifierReinitialised() { report_.verifyPending = verifyPending_ = false; }
    // Audio A8a: the restore has ended, whatever its result.
    void restored();
    unsigned ceiling() const { return Level::fu21Ceiling(level_); }   // the FU21 step no write may exceed
    unsigned volumeStep() const { return volumeStep_; }
    bool userMute() const { return muted_; }
    uint32_t currentFrame() { return hda_.position() / Spk::kFrameBytes; }
    // Audio A6a/A7: the engine's clipped samples (FRAMES interleaved 2-channel
    // frames, S24 high-aligned in 32 bits) for the buffer's frame FIRSTFRAME on;
    // they reach the DMA buffer through the high-pass only. Called from the
    // engine's clip thread; a range outside the buffer is dropped.
    void writeOutput(const int32_t *samples, uint32_t firstFrame, uint32_t frames);
    // Audio A6a: the engine's erase head (IOAudioEngine::eraseOutputSamples) for
    // the buffer's frames FIRSTFRAME on: zeros in the DMA buffer. Called under the
    // IOAudioStream's I/O lock, as writeOutput is; a range past the buffer's end
    // is cut at the end.
    void eraseOutput(uint32_t firstFrame, uint32_t frames);
    const OutputStageReport &output() const { return stage_.report(); }
    // The tone: refills from the period interrupts, stops on its own after
    // Spk::kToneUs or at once on a fault.
    void runTone();
    void deferredStop();   // the stop an interrupt or a detach scheduled

    void streamInterrupt() override;
    void busError(uint32_t intstat) override;
    void detached() override;
    void reattached(Peripheral &p) override;

    bool active() const { return active_; }
    bool streaming() const { return streaming_; }
    const SpeakerReport &report() const { return report_; }
    const SdwStream &sdw() const { return sdw_; }
    const HdaHostStream &hda() const { return hda_; }

private:
    SoundWireLink &link_;
    Rt1320::Driver &codec_;
    Mmio &mmio_;
    Delay &delay_;
    Executor &exec_;
    StopScheduler &stopper_;
    Capture *capture_;
    SdwStream sdw_;
    HdaHostStream hda_;
    DmaRegion bdl_, data_;
    OutputStage stage_{Spk::kBufferFrames};
    HangWatchdog hang_{mmio_, Spk::kHangUs};
    HangTimer *hangTimer_ = nullptr;
    Peripheral *peripheral_ = nullptr;
    SpeakerReport report_;
    Completion wake_;
    bool active_ = false, streaming_ = false, mapped_ = false, ampTouched_ = false, pdeUp_ = false;
    unsigned level_ = 0;                 // Audio A7a: the output ceiling's level
    Level::RaiseWindow raiseWindow_;
    bool resetScheduled_ = false;        // schedule() already took the ceiling back for the stop to come
    bool engine_ = false, muted_ = false, restoreOpen_ = true, verifyPending_ = false;
    unsigned volumeStep_;
    unsigned partStep_ = 0;              // the highest FU21 step the part can hold from the writes of this driver
    WrapHook *hook_ = nullptr;
    EngineListener *listener_ = nullptr;
    uint64_t firstIrqUs_ = 0, firstIrqFrames_ = 0;
    StopReason pending_ = StopReason::None;
    uint32_t lastPos_ = 0;
    uint64_t generated_ = 0;   // frames written into the buffer since the start
    uint64_t startUs_ = 0, lastIrqUs_ = 0, toneStartUs_ = 0;
    uint64_t lastSapuUs_ = 0;
    bool sapuDue_ = false;                       // a second of stream has passed: deferredStop reads SAPU 29
    void pollProtection();                       // the time check, from the timer or the tone's loop
    void noteProtection(Rt1320::SapuReading &into);

    SpeakerStatus failStart(SpeakerStatus s, const char *step, Xfer r, uint32_t addr);
    SpeakerStatus begin(unsigned volumeStep, bool engine);
    Xfer writeVolumes(Peripheral &p, unsigned step);
    void setLevel(unsigned level);
    CeilingResult refuseRaise(CeilingResult r);
    Xfer readMutes(Peripheral &p);
    void schedule(StopReason why);
    void mapStream(uint8_t chMask, uint8_t tag);
    SpeakerStatus snapshotToneRoute(Peripheral &p);
    Xfer writeVolume(Peripheral &p, uint32_t reg, uint16_t value);
    Xfer readVolume(Peripheral &p, uint32_t reg, uint16_t &value);
    Xfer setSwitches(Peripheral &p, uint8_t mute, uint32_t &failed);
    bool applyMute(bool mute);
    bool pdeTransition(Peripheral &p, uint8_t ps, unsigned &polls, uint8_t &actual);
    // Audio A6c; Running when it is done.
    SpeakerStatus ps0Phase(Peripheral &p);
    bool verified(Peripheral &p);                // a verification a fault or a detach left pending; false refuses the start
    void latchFault(StopReason why);
    SpeakerStatus failPs0(Ps0Status s, const char *step, Xfer r, uint32_t addr);
    bool readSilent(Peripheral &p);
    void muteAndPowerDown(Peripheral &p);
    bool finishOnAttach_ = false;        // a detach stop left the part's mute and PS3 unwritten
    unsigned detachesSeen_ = 0;          // the codec's detach count at the last detach this listener was told of
    // A start waits on its transfers with the gate released, so another thread's
    // stop (shutdown, power-down, a fault's stop thread call) can come in the
    // middle of it. That stop mutes and requests PS3 at once and is noted here;
    // the start then powers and unmutes nothing more and ends through the stop
    // path, on its own thread, for that stop's reason.
    bool starting_ = false;
    StopReason interrupted_ = StopReason::None;
    Completion startEnded_;
    bool startInterrupted() const { return interrupted_ != StopReason::None; }
    // The stop path waits on its transfers with the gate released too, so a second
    // stop (a fault's thread call, a shutdown, the tone's own end) or a start can
    // come in the middle of it. The first stop owns the path until its last line:
    // a later one leaves its reason here and waits for stopEnded_, and a start is
    // refused (SpeakerStatus::Busy) until the owner has cleared active_.
    bool latched_ = false;               // the fault latch
    bool silent_ = false;                // this stream was started latched: no PS0, no switch on, for its whole run
    bool stopping_ = false;
    StopReason stopWhy_ = StopReason::None;
    Completion stopEnded_;
    bool engineLeftRunning_ = false;     // a power-down stopped the stream under a running IOAudioEngine
    void fill(uint32_t fromFrame, uint32_t toFrame);
    void periodElapsed();
};

// Audio A6b: the tone test of one explicit command. Nothing in the kext runs it at
// start: a bigsurfaudio=6 boot leaves the amplifier muted in PS3, and the tone
// plays only when an administrator's setProperties asks.
// One command, one tone: CAP starts and records 1 s
// (the pre-tone window), SPK plays its tone into the tone window and stops, then
// CAP stops. Refused before any transfer: a command while a stream or another
// command runs, no initialised peripheral, and an amplifier whose A5 table
// write did not complete. The speaker does not start when the capture is not
// streaming (nothing would measure it).
enum class ToneResult : uint8_t {
    NotRun,
    Played,           // the tone ran to its own end and the stop path ran on request
    Busy,             // refused: a tone command or a stream is running
    NoPeripheral,     // refused: no initialised RT1320
    AmpNotReady,      // refused: Audio A5's table write did not complete
    CaptureFailed,    // the capture did not start or stopped before the tone: no speaker start
    SpeakerFailed,    // the speaker's start failed (its stop path has run)
    Fault,            // the tone started and a fault stopped it (its stop path has run)
    FaultLatched,     // refused: an earlier fault latched and no administrator has cleared it
};
const char *toneResultName(ToneResult r);

struct ToneReport {
    unsigned commands = 0, played = 0, refused = 0;
    ToneResult last = ToneResult::NotRun;
};

// The driver's setProperties commands and what admits one, before anything
// runs: every command needs an administrator and stands alone in its
// dictionary; the tone, the fault clear and the PS0-only command take the value
// true, the ceiling commands a level number.
enum class Command : uint8_t { Tone, CeilingRaise, CeilingLower, FaultClear, Ps0 };
constexpr const char *kCommandKeys[] = {"BigSurfAudioTone", "BigSurfAudioCeilingRaise", "BigSurfAudioCeilingLower",
                                        "BigSurfAudioFaultClear", "BigSurfAudioPS0"};
enum class Admission : uint8_t { Run, NotPrivileged, BadArgument };
constexpr Admission admitCommand(Command c, bool administrator, unsigned keys, bool isTrue, bool isNumber, uint64_t number) {
    if (!administrator) return Admission::NotPrivileged;
    if (keys != 1) return Admission::BadArgument;
    const bool flag = c == Command::Tone || c == Command::FaultClear || c == Command::Ps0;
    if (flag ? !isTrue : (!isNumber || number > Level::kMax)) return Admission::BadArgument;
    return Admission::Run;
}

class ToneCommand {
public:
    ToneCommand(SoundWireLink &link, Rt1320::Driver &codec, Capture &cap, Speaker &spk)
        : link_(link), codec_(codec), cap_(cap), spk_(spk) {}
    ToneResult run();
    // Audio A6: the PS0-only command (Speaker::ps0Only), refused as busy while a
    // tone command or the capture runs; a tone command is refused while it runs.
    Ps0OnlyResult runPs0();
    const ToneReport &report() const { return report_; }

private:
    SoundWireLink &link_;
    Rt1320::Driver &codec_;
    Capture &cap_;
    Speaker &spk_;
    ToneReport report_;
    bool busy_ = false;
    ToneResult refuse(ToneResult r);
};

}  // namespace BigSurfAudio
