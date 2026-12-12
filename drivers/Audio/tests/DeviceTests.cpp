// SPDX-License-Identifier: BSD-3-Clause
// Audio A7 host tests: the production output-engine path (Speaker::startEngine,
// the control setters, the one stop path and the fault re-verify) and the
// capture controls, against the SoundWire double, at the output ceiling's level 0
// and at its top (FU21 0 dB).
// Faults: a volume above the ceiling, a restored volume above the initial one,
// a control write while detached, an underrun and a lost stream interrupt
// mid-playback with the restart's hash re-verify (and a mismatch refused),
// rapid start/stop.
#include "Check.hpp"
#include "SpeakerRig.hpp"
#include "../Stages.hpp"
#include <functional>
#include <string>

using namespace BigSurfAudio;
using namespace SdwModel;
using namespace SpeakerRig;

namespace {

struct Listener final : EngineListener {
    std::vector<StopReason> stops;
    void engineStopped(StopReason why) override { stops.push_back(why); }
};
struct Hook final : WrapHook {
    unsigned wraps = 0;
    void wrapped() override { ++wraps; }
};

struct A7 : A6 {
    Listener listener;
    Hook hook;
    A7() { spk.setEngine(&hook, &listener); }
    void fill() { fillOutput(); }
    // The kext's 10 ms work-loop check while the engine runs.
    void play(uint32_t us) {
        Completion never;
        for (uint32_t d = 0; d < us && spk.streaming(); d += Spk::kPollUs) {
            x.wait(never, Spk::kPollUs);
            spk.watchdog();
            x.pump();
        }
    }
};

}  // namespace

TEST(stages_7_and_8_publish_the_device) {
    const StageEntry *a7 = stageFor(7), *a8 = stageFor(8);
    CHECK(a7 && std::string(a7->name) == "A7" && a8 && std::string(a8->name) == "A8");
    const uint32_t a6 = stageFor(6)->steps;
    CHECK(a7->steps == (a6 | kStepDevice) && a8->steps == (a6 | kStepDevice | kStepPower));
    CHECK(!(a6 & kStepDevice) && !(stageFor(4)->steps & kStepDevice));
}

// Audit B-D5: a step above Linux's maximum is 0 dB, never a positive gain (the
// subtraction wrapped: step 0x58 gave 0x00c0, +0.75 dB).
TEST(fu21_value_above_the_range_is_0_db) {
    for (unsigned step : {0x58u, 0x59u, 0xffu, 0x100u, 0x7fffffffu, 0x80000000u, 0xffffffffu})
        CHECK(Rt1320::fu21Value(step) == 0);
    for (unsigned step = 0; step <= 0x400; ++step) {
        const int16_t value = int16_t(Rt1320::fu21Value(step));
        CHECK(value <= 0 && (step > Rt1320::kFu21MaxStep || value == (int(step) - 0x57) * 0xc0));
    }
}

TEST(fu21_range_is_linux_tlv_up_to_0_db) {
    // rt1320-sdw.c:2894: -65.25 dB to 0 dB in 0.75 dB steps, 0x57 steps.
    CHECK(Rt1320::fu21Value(0) == uint16_t(-65 * 256 - 64) && Rt1320::fu21Value(Rt1320::kFu21MaxStep) == 0);
    CHECK(Rt1320::fu21DbFixed(0) == -4276224 && Rt1320::fu21DbFixed(Rt1320::kFu21MaxStep) == 0);
    CHECK(Rt1320::fu21Step(Rt1320::fu21Value(0x37)) == 0x37 && Rt1320::fu21Value(kFu21InitialStep) == 0xe800);
    CHECK(Level::fu21Ceiling(0) == 0x2f && Level::fu21Ceiling(Level::kMax) == 0x51);   // -30 dB to the cap's -4.5 dB
    // FU113/FU14: -17.25 dB to +30 dB, 0 dB at 0x17.
    CHECK(Rt1320::fu113Value(Cap::kFu113InitialStep) == 0 && Rt1320::fu113Value(Rt1320::kFu113MaxStep) == 0x1e00);
    CHECK(Rt1320::fu113DbFixed(0) == -1130496 && Rt1320::fu113DbFixed(Rt1320::kFu113MaxStep) == 30 * 65536);
}

TEST(engine_start_and_stop_in_linux_order_within_budget) {
    A7 t;
    t.bringUp();
    // A fresh kext: level 0, so the FU21 ceiling and the first volume are -30 dB.
    CHECK(t.spk.level() == 0 && t.spk.ceiling() == kFu21CeilingStep && t.spk.volumeStep() == kFu21CeilingStep);
    t.m.events.clear();
    const unsigned c0 = t.m.commandCount, o0 = t.m.operations;
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    const unsigned c1 = t.m.commandCount, o1 = t.m.operations;
    const SpeakerReport &r = t.spk.report();
    CHECK(r.engine && r.volumeValue == 0xe200 && r.volumeRead[0] == 0xe200 && r.volumeRead[1] == 0xe200);
    CHECK(r.muteRead[0] == 0 && r.muteRead[1] == 0 && r.pde23Actual == Rt1320::kPs0);
    // The preset's PS0 phase was the amplifier init's: the start has the stream's
    // volume and then its one PS0 request, and no PS3 request.
    const size_t volRl = t.find('P', kVolR, 0x00), ps0 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0, volRl);
    const size_t unL = t.find('P', Rt1320::kFu21Mute1, 0), run = t.find('M', kOutSd, 2, 0, 2);
    CHECK(r.ps0.runs == 0 && t.find('P', Rt1320::kPde23Request, Rt1320::kPs3) == SIZE_MAX &&
          t.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == ps0);
    CHECK(volRl < ps0 && ps0 < unL && unL < run && run != SIZE_MAX);
    t.fill();
    t.play(500 * 1000);
    const unsigned c2 = t.m.commandCount, o2 = t.m.operations;
    CHECK(t.spk.streaming() && r.underruns == 0 && r.irqLost == 0 && t.hook.wraps >= 5 && t.hook.wraps == r.wraps);
    CHECK(r.frameRateMilliHz > 47500000 && r.frameRateMilliHz < 48500000);
    // The client's -18 dBFS sine reached the speaker 30 dB lower, at FU21 -30 dB.
    CHECK(t.m.playedFrames > 20000 && t.m.maxPlayedDb == -30.0 && t.m.unsafeFrames == 0);
    CHECK(t.m.maxPlayedPeak >= 33100 && t.m.maxPlayedPeak <= 37500);   // 33,157 and the filter's start transient
    const size_t from = t.m.events.size();
    t.spk.stop(StopReason::Request);
    const unsigned c3 = t.m.commandCount, o3 = t.m.operations;
    CHECK(t.nextPeripheralWrite(from) == t.find('P', Rt1320::kFu21Mute1, 1, from));
    CHECK(t.find('P', Rt1320::kFu21Mute1, 1, from) < t.find('P', Rt1320::kPde23Request, Rt1320::kPs3, from));
    CHECK(t.speakerOff() && r.stops == 1 && r.stopsPs3 == 1 && t.link.streamCount() == 0);
    CHECK(t.listener.stops.empty() && !r.verifyPending);   // a requested stop is the engine's own
    // Start: A6's 99 commands and the 2 switch readbacks with their page writes
    // (105); the engine sends none while it plays and a period interrupt costs 12
    // register operations (INTSTS, the stream status, LPIB); the stop is A6's.
    // Start and stop each read, write and read back LOSIDV.
    // This is the first start after the init: Audio A6c's PS0 phase adds its 369 commands
    // (SpeakerTests speaker_operation_budget) and the volume written and read back ahead of it 24 (8 accesses).
    CHECK(c1 - c0 <= 105 + 369 + 24 && o1 - o0 <= 1282 + 3690 + 240);
    CHECK(c2 == c1 && o2 - o1 <= 12 * r.periods);
    CHECK(c3 - c2 <= 79 && o3 - o2 <= 957);
}

// Audio A6a: the engine's samples reach the DMA buffer only through the
// high-pass: a client that plays full-scale DC leaves the blob's DC floor in the
// buffer, and the speaker gets nothing above it once the filter has settled.
// Audio A5a with the engine: the work loop's timer only notes that a second has
// passed (no bus access there); the read goes out on the stop thread call.
TEST(a5a_sapu29_once_a_second_off_the_timer) {
    A7 t;
    t.bringUp();
    t.m.part.regs[Rt1320::kSapuProtectionMode] = 0x02;
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    Completion never;
    unsigned timerCommands = 0;
    for (uint32_t d = 0; d < 2500 * 1000 && t.spk.streaming(); d += Spk::kPollUs) {
        t.fill();
        t.x.wait(never, Spk::kPollUs);
        const unsigned c = t.m.commandCount;
        t.spk.watchdog();                         // the timer
        timerCommands += t.m.commandCount - c;
        t.x.pump();                               // the thread call
    }
    const SpeakerReport &r = t.spk.report();
    CHECK(t.spk.streaming() && timerCommands == 0);
    CHECK(r.sapuReads == 2 && r.sapuFailures == 0 && r.sapuStreaming.valid && r.sapuStreaming.mode == 0x02);
    CHECK(t.listener.stops.empty() && r.underruns == 0);
    t.spk.stop(StopReason::Request);
    CHECK(r.sapuReads == 3 && r.sapuAfterStop.valid && t.speakerOff());
}

TEST(engine_dc_never_reaches_the_speaker) {
    A7 t;
    t.bringUp();
    t.raiseTo(Level::kSampleTop);   // the sample path at 0 dB: the filter alone
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    std::vector<int32_t> dc(Spk::kBufferFrames * Spk::kChannels);
    for (uint32_t f = 0; f < Spk::kBufferFrames; ++f) {
        dc[2 * f] = Hp::kS24Max * 256;
        dc[2 * f + 1] = Hp::kS24Min * 256;
    }
    // Four buffers of it, contiguous, as the HAL writes ahead of the hardware.
    for (unsigned pass = 0; pass < 4; ++pass)
        for (uint32_t f = 0; f < Spk::kBufferFrames; f += 512) t.spk.writeOutput(dc.data() + 2 * f, f, 512);
    const int32_t floor = Hp::kS24Max / Hp::kDcDivisor + Hp::kDeadBand;
    bool quiet = true;
    for (uint32_t f = 0; f < Spk::kBufferFrames; ++f)
        quiet = quiet && std::abs(t.outSample(f, 0)) <= floor && std::abs(t.outSample(f, 1)) <= floor;
    const OutputStageReport &o = t.spk.output();
    CHECK(quiet && o.restarts == 0 && o.frames == 4 * Spk::kBufferFrames);
    CHECK(o.inputMean(0) == Hp::kS24Max && std::abs(o.outputMean(0)) <= floor && std::abs(o.outputMean(1)) <= floor);
    t.m.maxPlayedPeak = 0;
    t.play(200 * 1000);
    CHECK(t.m.playedFrames > 0 && t.m.maxPlayedPeak <= floor);
    // A range outside the buffer is dropped, not written.
    const uint64_t frames = o.frames;
    t.spk.writeOutput(dc.data(), Spk::kBufferFrames - 100, 101);
    t.spk.writeOutput(dc.data(), Spk::kBufferFrames, 1);
    CHECK(o.frames == frames);
    t.spk.stop(StopReason::Request);
}

TEST(a_volume_above_the_ceiling_is_refused) {
    A7 t;
    t.bringUp();
    t.m.events.clear();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    const size_t from = t.m.events.size();
    // Level 0: nothing above -30 dB, whatever macOS asks for.
    for (unsigned step : {kFu21CeilingStep + 1, kFu21InitialStep, Rt1320::kFu21MaxStep, 0xffu, 0x10000u})
        CHECK(t.spk.setVolume(step) == ControlResult::OutOfRange);
    CHECK(t.m.events.size() == from && t.spk.volumeStep() == kFu21CeilingStep);
    CHECK(t.spk.setVolume(0x20) == ControlResult::Applied && t.spk.setVolume(kFu21CeilingStep) == ControlResult::Applied);
    CHECK(t.spk.report().volumeRead[0] == 0xe200 && t.spk.report().volumeRead[1] == 0xe200);
    t.spk.stop(StopReason::Request);
    CHECK(t.spk.report().controls.outOfRange == 5 && t.spk.report().controls.applied == 2);
    // The ceiling at its top: the cap's step 0x51 (-4.5 dB), and nothing above it.
    CHECK(t.raiseTo(Level::kMax) == 19 && t.spk.level() == 74 && t.spk.ceiling() == 0x51);
    CHECK(t.spk.volumeStep() == kFu21CeilingStep);   // a raise moves the limit, not the volume
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    for (unsigned step : {0x52u, Rt1320::kFu21MaxStep, Rt1320::kFu21MaxStep + 1})
        CHECK(t.spk.setVolume(step) == ControlResult::OutOfRange);
    CHECK(t.spk.setVolume(0x51) == ControlResult::Applied);
    CHECK(t.spk.report().volumeRead[0] == 0xfb80 && t.spk.report().volumeRead[1] == 0xfb80);
    t.fill();
    t.play(100 * 1000);
    CHECK(t.m.maxPlayedDb == -4.5 && t.m.unsafeFrames == 0);
    t.spk.stop(StopReason::Request);
}

TEST(a_restored_volume_above_the_initial_one_is_clamped) {
    A7 t;
    t.bringUp();
    t.raiseTo(Level::kMax);
    // IOAudioFamily's flush of the control's own value leaves the window open.
    CHECK(t.spk.requestVolume(kFu21CeilingStep) == ControlResult::Recorded);
    CHECK(t.spk.requestVolume(0x50) == ControlResult::RestoreClamped && t.spk.volumeStep() == kFu21CeilingStep);
    CHECK(t.spk.requestVolume(0x50) == ControlResult::Recorded && t.spk.volumeStep() == 0x50);   // the user's
    // At level 0 a restored value under -24 dB is above the ceiling all the same.
    A7 zero;
    zero.bringUp();
    CHECK(zero.spk.requestVolume(0x35) == ControlResult::OutOfRange && zero.spk.volumeStep() == kFu21CeilingStep);
    A7 low;
    low.bringUp();
    CHECK(low.spk.requestVolume(0x20) == ControlResult::Recorded);
    CHECK(low.spk.startEngine() == SpeakerStatus::Running && low.spk.report().volumeRead[0] == Rt1320::fu21Value(0x20));
    low.spk.stop(StopReason::Request);
    // After the first start every value is the user's, also one above the initial step.
    A7 late;
    late.bringUp();
    late.raiseTo(Level::kMax);
    CHECK(late.spk.startEngine() == SpeakerStatus::Running);
    CHECK(late.spk.requestVolume(0x50) == ControlResult::Applied && late.spk.report().volumeRead[1] == Rt1320::fu21Value(0x50));
    late.spk.stop(StopReason::Request);
}

TEST(a_control_write_while_detached_is_refused) {
    A7 t;   // not brought up: nothing attached
    CHECK(t.spk.setVolume(0x20) == ControlResult::Detached && t.spk.setMute(true) == ControlResult::Detached);
    CHECK(t.cap.setVolume(0x20) == ControlResult::Detached && t.cap.setMute(true) == ControlResult::Detached);
    CHECK(t.m.events.empty() && t.spk.volumeStep() == kFu21CeilingStep && !t.spk.userMute());
    CHECK(t.spk.startEngine() == SpeakerStatus::NoPeripheral && t.listener.stops.empty());
    // Detached mid-playback: the stream stops, the engine is told, the write is refused.
    A7 u;
    u.bringUp();
    CHECK(u.spk.startEngine() == SpeakerStatus::Running);
    u.fill();
    u.m.detachAtUs = u.m.clock + 100 * 1000;
    u.play(300 * 1000);
    CHECK(!u.spk.active() && u.spk.report().stopReason == StopReason::Detach);
    CHECK(u.listener.stops.size() == 1 && u.listener.stops[0] == StopReason::Detach);
    const size_t from = u.m.events.size();
    CHECK(u.spk.setVolume(0x20) == ControlResult::Detached && u.m.events.size() == from);
    CHECK(u.spk.report().controls.detached == 1 && u.spk.volumeStep() == kFu21CeilingStep);
}

TEST(fault_mid_playback_then_restart_reverifies_the_amplifier) {
    A7 t;
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fill();
    t.m.outFifoAtUs = t.m.clock + 200 * 1000;
    t.play(400 * 1000);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::Underrun && r.underruns == 1 && t.speakerOff());
    CHECK(t.listener.stops.size() == 1 && t.listener.stops[0] == StopReason::Underrun);
    CHECK(r.verifyPending && r.faults == 1);
    // The engine stays stopped until macOS starts it; the restart reads the
    // table's state back before any amplifier write.
    t.m.outFifoAtUs = UINT64_MAX;
    t.m.events.clear();
    const unsigned verifies = t.codec.amp().verifies;
    CHECK(t.spk.clearFault());   // the administrator's command: the fault latched
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    CHECK(t.codec.amp().verifies == verifies + 1 && t.codec.amp().verifyHash == t.codec.amp().comparedHash);
    CHECK(!r.verifyPending && r.verifyRefusals == 0);
    t.spk.stop(StopReason::Request);
    // A lost stream interrupt is a fault too.
    t.fill();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fill();
    t.m.outIocLostAtUs = t.m.clock + 100 * 1000;
    t.play(400 * 1000);
    CHECK(r.stopReason == StopReason::IrqLost && r.irqLost == 1 && r.verifyPending && t.speakerOff());
    CHECK(t.listener.stops.size() == 2 && t.listener.stops[1] == StopReason::IrqLost);
}

// Audio A6's one stop path, reason by reason: whatever stops the stream, the first
// write to the part is the left mute, then the right one, then the PDE23 PS3
// request, all before the DMA stops; the part reads back muted in PS3 and nothing
// plays afterwards.
TEST(every_stop_reason_mutes_first_then_requests_ps3_then_stops_the_stream) {
    struct Case {
        const char *name;
        StopReason why;
        std::function<void(A7 &)> cause;
    };
    const Case cases[] = {
        {"request", StopReason::Request, [](A7 &t) { t.spk.stop(StopReason::Request); }},
        {"underrun", StopReason::Underrun, [](A7 &t) { t.m.outFifoAtUs = t.m.clock + 50 * 1000; t.play(300 * 1000); }},
        {"irq-lost", StopReason::IrqLost, [](A7 &t) { t.m.outIocLostAtUs = t.m.clock + 50 * 1000; t.play(400 * 1000); }},
        {"bus-error", StopReason::BusError, [](A7 &t) { t.m.intstat |= Sdw::INT_PARITY; t.play(100 * 1000); }},
        {"control", StopReason::Control, [](A7 &t) {
             t.m.nakAddress = kVolR;
             CHECK(t.spk.setVolume(0x10) == ControlResult::Failed);
         }},
        {"shutdown", StopReason::Shutdown, [](A7 &t) { t.spk.powerOff(StopReason::Shutdown); }},
        {"power-down", StopReason::PowerDown, [](A7 &t) { t.spk.powerOff(StopReason::PowerDown); }},
        {"driver-stop", StopReason::DriverStop, [](A7 &t) { t.spk.powerOff(StopReason::DriverStop); }},
    };
    for (const Case &c : cases) {
        A7 t;
        t.bringUp();
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fill();
        t.play(200 * 1000);
        CHECK(t.m.playedFrames > 0 && t.m.part.reg(Rt1320::kFu21Mute1) == 0 && t.m.part.reg(Rt1320::kPde23Actual) == 0);
        const size_t from = t.m.events.size();
        const unsigned c0 = t.m.commandCount;
        c.cause(t);
        const SpeakerReport &r = t.spk.report();
        const size_t muteL = t.find('P', Rt1320::kFu21Mute1, 1, from), muteR = t.find('P', Rt1320::kFu21Mute2, 1, from);
        const size_t ps3 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs3, from), halt = t.find('M', kOutSd, 0, from, 2);
        const bool ok = !t.spk.active() && r.stopReason == c.why && muteL < muteR && muteR < ps3 && ps3 < halt && halt != SIZE_MAX;
        if (!ok) std::printf("  %s: stopped %s, mute %zu %zu ps3 %zu halt %zu\n", c.name, reasonName(r.stopReason), muteL, muteR, ps3, halt);
        CHECK(ok);
        // The control's own writes precede its failure; every other stop starts at the mute.
        if (c.why != StopReason::Control) CHECK(t.nextPeripheralWrite(from) == muteL);
        CHECK(t.speakerOff() && r.muteAfterStop[0] == 1 && r.muteAfterStop[1] == 1 && r.pde23AfterStop == Rt1320::kPs3);
        CHECK(r.stops == 1 && r.stopsPs3 == 1 && r.stopRetries == 0 && r.stopsNotSilent == 0);
        CHECK(r.verifyPending == isFault(c.why));
        // Budget: the stop's 79 commands (73 and the two SAPU 29 reads; and the control's own volume transfers before its failure).
        CHECK(t.m.commandCount - c0 <= 79 + (c.why == StopReason::Control ? 12u : 0u));
        const unsigned played = t.m.playedFrames;
        Completion never;
        t.x.wait(never, 200 * 1000);
        CHECK(t.m.playedFrames == played && !t.m.out.running);
    }
}

// A detach leaves nobody to write: the stream stops at once, and the mute and PS3
// go out when the part answers again. A part that only lost sync still holds
// PS0 and open switches then.
TEST(a_detach_stop_is_finished_when_the_part_answers_again) {
    for (bool keeps : {true, false}) {
        A7 t;
        t.bringUp();
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fill();
        t.play(100 * 1000);
        const uint64_t written = t.codec.amp().written;
        t.m.reattachDelayUs = 500 * 1000;
        t.m.reattachKeepsState = keeps;
        t.m.detachAtUs = t.m.clock + 50 * 1000;
        t.play(300 * 1000);
        const SpeakerReport &r = t.spk.report();
        CHECK(!t.spk.active() && r.stopReason == StopReason::Detach && !t.m.out.running && r.stopsFinishedOnAttach == 0);
        CHECK(t.m.part.reg(Rt1320::kFu21Mute1) == 0 && t.m.part.reg(Rt1320::kPde23Actual) == 0);   // nobody could tell it
        const size_t from = t.m.events.size();
        const unsigned played = t.m.playedFrames;
        Completion never;
        t.x.wait(never, 1000 * 1000);
        const size_t muteL = t.find('P', Rt1320::kFu21Mute1, 1, from), muteR = t.find('P', Rt1320::kFu21Mute2, 1, from);
        const size_t ps3 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs3, from);
        CHECK(muteL < muteR && muteR < ps3 && ps3 != SIZE_MAX);
        CHECK(r.stopsFinishedOnAttach == 1 && r.stopsNotSilent == 0 && t.speakerOff() && t.m.playedFrames == played);
        CHECK(r.muteAfterStop[0] == 1 && r.muteAfterStop[1] == 1 && r.pde23AfterStop == Rt1320::kPs3);
        if (keeps) CHECK(t.codec.amp().written == written && !t.codec.amp().rewritten && t.af04Writes() > 0);
        else CHECK(t.codec.amp().rewritten && t.codec.amp().attempts == 2);
        // the next start verifies first; both a kept part and one whose
        // preset updateStatus rewrote on attach play again once the fault is cleared.
        CHECK(r.verifyPending && t.spk.clearFault());
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.spk.stop(StopReason::Request);
        CHECK(t.speakerOff() && r.stopsFinishedOnAttach == 1);
    }
}

// The stop path's readback: a mute or PS3 write the part did not take goes out
// once more; a part still not silent after that is a fault.
TEST(a_lost_mute_or_ps3_at_the_stop_is_sent_once_more) {
    A7 t;
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fill();
    t.play(100 * 1000);
    unsigned c0 = t.m.commandCount;
    t.m.nakCommand = int(c0) + 1;   // the stop's first command: one NAK
    t.spk.stop(StopReason::Request);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopResult != Xfer::Ok && std::string(r.stopStep) == "FU21 mute");
    CHECK(r.stopRetries == 1 && r.stopsNotSilent == 0 && t.speakerOff() && !r.verifyPending && r.faults == 0);
    CHECK(t.m.commandCount - c0 <= 79 + 21);   // budget: the stop and one repeat of mute, PS3 and the readback (7 accesses)
    // The left mute NAKs every time: the right one and PS3 still land, the stream
    // is down, and the amplifier is verified before it powers again.
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fill();
    t.play(100 * 1000);
    t.m.nakAddress = Rt1320::kFu21Mute1;
    c0 = t.m.commandCount;
    t.spk.stop(StopReason::Request);
    CHECK(r.stopRetries == 2 && r.stopsNotSilent == 1 && r.verifyPending && r.faults == 1 && !t.m.out.running);
    CHECK(t.m.part.reg(Rt1320::kFu21Mute2) == 1 && t.m.part.reg(Rt1320::kPde23Actual) == 3 && r.muteAfterStop[0] != 1);
    CHECK(t.m.commandCount - c0 <= 79 + 21);
    // PDE23 never reports PS3: both waits are bounded and the stop still ends.
    A7 u;
    u.bringUp();
    CHECK(u.spk.startEngine() == SpeakerStatus::Running);
    u.fill();
    u.play(100 * 1000);
    u.m.pde23DelayUs = UINT64_MAX;
    const uint64_t at = u.m.clock;
    u.spk.stop(StopReason::Request);
    const SpeakerReport &s = u.spk.report();
    CHECK(s.stopRetries == 1 && s.stopsNotSilent == 1 && s.stopsPs3 == 0 && s.verifyPending && !u.m.out.running);
    CHECK(u.m.part.reg(Rt1320::kFu21Mute1) == 1 && u.m.part.reg(Rt1320::kFu21Mute2) == 1);
    CHECK(u.m.clock - at <= 2 * uint64_t(Rt1320::kPdeRetry) * Rt1320::kPdeSleepMaxUs + 100 * 1000);
}

// The part drops off the bus at any moment of a start and answers again a few
// milliseconds later with its state kept (it only lost sync). The detach's stop
// runs on the stop thread call while the start waits on a transfer. Whatever the
// moment, the amplifier is never left powered or unmuted without a running
// stream that a later stop would take down.
TEST(a_detach_at_any_moment_of_a_start_leaves_no_amplifier_on) {
    unsigned interrupted = 0, completed = 0;
    for (uint32_t at = 0; at <= 60 * 1000; at += 250) {
        A7 t;
        t.bringUp();
        t.m.reattachDelayUs = 3 * 1000;
        t.m.reattachKeepsState = true;
        t.m.detachAtUs = t.m.clock + at;
        const SpeakerStatus s = t.spk.startEngine();
        t.fill();
        t.play(200 * 1000);   // the re-attach, the stop thread call, the watchdog
        if (s == SpeakerStatus::Running && t.spk.streaming()) {
            ++completed;      // the detach came after the start: the stream runs or was stopped by the fault
            t.spk.stop(StopReason::Request);
        } else {
            ++interrupted;
        }
        Completion never;
        t.x.wait(never, 100 * 1000);
        const bool off = t.speakerOff() && !t.spk.streaming() && t.link.streamCount() == 0;
        CHECK(off);
        if (!off) {
            std::printf("  detach at %u us: status %s mute %u/%u PDE23 %u stream %d\n", at, statusName(t.spk.report().status),
                        t.m.part.reg(Rt1320::kFu21Mute1), t.m.part.reg(Rt1320::kFu21Mute2),
                        t.m.part.reg(Rt1320::kPde23Actual), t.spk.streaming());
            break;
        }
    }
    CHECK(interrupted > 20);   // the sweep covers the start sequence
    (void)completed;
}

// The same for a stop another thread runs between two messages of a start (the
// shutdown or power-down stop): the start does not go on to power or unmute the
// amplifier, and ends with the stop path's state.
TEST(a_stop_from_another_thread_at_any_message_of_a_start_wins) {
    unsigned starts = 0;
    for (const bool first : {true, false}) {              // with and without Audio A6c's PS0 phase
        for (unsigned target = 1; target < 200; ++target) {
            A7 t;
            t.bringUp();
            if (!first) {
                CHECK(t.spk.startEngine() == SpeakerStatus::Running);
                t.spk.stop(StopReason::Request);
            }
            const unsigned c0 = t.m.commandCount;
            bool fired = false;
            t.x.betweenMessages = [&] {
                if (fired || t.m.commandCount - c0 < target) return;
                fired = true;
                t.spk.stop(StopReason::Shutdown);
            };
            const SpeakerStatus s = t.spk.startEngine();
            t.x.betweenMessages = nullptr;
            if (!fired) {                                 // past the start's last message
                CHECK(s == SpeakerStatus::Running);
                t.spk.stop(StopReason::Request);
                CHECK(t.speakerOff());
                break;
            }
            ++starts;
            const bool off = s != SpeakerStatus::Running && t.speakerOff() && !t.spk.streaming() && t.link.streamCount() == 0;
            CHECK(off);
            if (!off) {
                std::printf("  stop after %u commands (first %d): status %s mute %u/%u PDE23 %u streaming %d\n", target, first,
                            statusName(s), t.m.part.reg(Rt1320::kFu21Mute1), t.m.part.reg(Rt1320::kFu21Mute2),
                            t.m.part.reg(Rt1320::kPde23Actual), t.spk.streaming());
                break;
            }
            // And the next start works.
            const SpeakerStatus again = t.spk.startEngine();
            CHECK(again == SpeakerStatus::Running);
            if (again != SpeakerStatus::Running)
                std::printf("  after a stop at %u (first %d): %s step %s %s\n", target, first, statusName(again),
                            t.spk.report().failedStep, xferName(t.spk.report().failedResult));
            t.spk.stop(StopReason::Request);
        }
    }
    CHECK(starts > 150);
}

// The stop path has one owner (its transfers release the gate). A second stop
// that arrives at any message of a running stop (here the shutdown's) adds its
// reason and waits; a start that arrives there is refused as busy; and the
// owner's last lines clear only its own stream. Afterwards the amplifier is off,
// the reason is the shutdown's, and the next start works.
TEST(a_stop_and_a_start_at_any_message_of_a_stop_leave_the_path_to_its_owner) {
    unsigned swept = 0;
    for (unsigned target = 1; target < 200; ++target) {
        A7 t;
        t.bringUp();
        t.raiseTo(8);
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fill();
        t.play(50 * 1000);
        const unsigned c0 = t.m.commandCount;
        bool fired = false;
        SpeakerStatus nested = SpeakerStatus::NotRun;
        t.x.betweenMessages = [&] {
            if (fired || t.m.commandCount - c0 < target) return;
            fired = true;
            t.spk.stop(StopReason::Shutdown);
            nested = t.spk.startEngine();   // macOS starting the engine again
        };
        t.spk.stop(StopReason::Request);
        t.x.betweenMessages = nullptr;
        if (!fired) break;                  // past the stop's last message
        ++swept;
        t.spk.powerOff(StopReason::Shutdown);   // what a later shutdown would still do
        const SpeakerReport &r = t.spk.report();
        const bool off = nested == SpeakerStatus::Busy && t.speakerOff() && !t.spk.active() && !t.spk.streaming() &&
                         t.link.streamCount() == 0;
        CHECK(off);
        if (!off) {
            std::printf("  second stop after %u commands: nested start %s mute %u/%u PDE23 %u streaming %d active %d\n", target,
                        statusName(nested), t.m.part.reg(Rt1320::kFu21Mute1), t.m.part.reg(Rt1320::kFu21Mute2),
                        t.m.part.reg(Rt1320::kPde23Actual), t.spk.streaming(), t.spk.active());
            break;
        }
        CHECK(r.stops == 1 && r.stopsJoined == 1 && r.startsBusy == 1 && r.stopReason == StopReason::Shutdown);
        CHECK(t.spk.level() == 0 && t.listener.stops.empty() && t.m.unsafeFrames == 0);
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.spk.stop(StopReason::Request);
        CHECK(t.speakerOff() && r.stops == 2);
    }
    CHECK(swept > 20);
}

// A start is refused as busy, not answered with the running stream's status:
// while a tone or the engine's stream runs, and while another start's amplifier
// verification waits on its reads.
TEST(a_start_while_a_stream_or_another_start_runs_is_busy) {
    A7 t;
    t.bringUp();
    CHECK(t.spk.start() == SpeakerStatus::Running);               // the tone's stream
    CHECK(t.spk.startEngine() == SpeakerStatus::Busy && t.spk.start() == SpeakerStatus::Busy);
    CHECK(t.spk.report().status == SpeakerStatus::Running && t.spk.report().startsBusy == 2 && t.spk.streaming());
    t.m.outFifoAtUs = t.m.clock + 20 * 1000;                      // an underrun: the next start verifies the table
    t.spk.runTone();
    CHECK(t.spk.report().verifyPending && t.speakerOff() && t.spk.clearFault());
    SpeakerStatus nested = SpeakerStatus::NotRun;
    bool fired = false;
    t.x.betweenMessages = [&] {
        if (fired) return;
        fired = true;
        nested = t.spk.startEngine();
    };
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.x.betweenMessages = nullptr;
    CHECK(fired && nested == SpeakerStatus::Busy && t.spk.report().starts == 2 && t.spk.report().startsBusy == 3);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff() && t.link.streamCount() == 0);
}

// PDE23's state counts only when it was read in the transition that waits for
// it. The report still holds the last start's PS0 and the last stop's PS3 when
// the part stops answering the state read (NAK): the start does not take PS0 as
// reached and unmutes nothing, and its stop waits out the PS3 it cannot read.
TEST(pde23_is_reached_only_by_a_read_of_this_transition) {
    A7 t;
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.spk.report().pde23Actual == Rt1320::kPs0);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff() && t.spk.report().pde23AfterStop == Rt1320::kPs3);
    t.m.nakAddress = Rt1320::kPde23Actual;
    t.m.events.clear();
    CHECK(t.spk.startEngine() == SpeakerStatus::PowerUp);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.pde23Polls == Rt1320::kPdeRetry && r.pde23Actual == 0xff && r.pde23StopPolls == Rt1320::kPdeRetry);
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute2, 0) == SIZE_MAX);
    CHECK(t.find('P', Rt1320::kPde23Request, Rt1320::kPs3) != SIZE_MAX && !t.spk.active());
    t.m.nakAddress = UINT32_MAX;
    CHECK(t.speakerOff() && r.stopsNotSilent == 1 && r.verifyPending);
}

TEST(mute_follows_the_ps0_rule) {
    A7 t;
    t.bringUp();
    CHECK(t.spk.setMute(true) == ControlResult::Recorded);
    t.m.events.clear();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    CHECK(t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX && t.spk.report().muteRead[0] == 1);
    t.fill();
    t.play(100 * 1000);
    CHECK(t.m.playedFrames == 0);
    CHECK(t.spk.setMute(false) == ControlResult::Applied && t.spk.report().muteRead[0] == 0);
    t.play(100 * 1000);
    CHECK(t.m.playedFrames > 0);
    CHECK(t.spk.setMute(true) == ControlResult::Applied && t.spk.report().muteRead[1] == 1);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff());
}

// The user's unmute is written only while the stream runs. One that arrives at
// any message of a start (the report still holds the last start's PS0) or of a
// stop is recorded: the switches stay off until this start's own switch step or
// its end, and a stop's mute stays.
TEST(an_unmute_at_any_message_of_a_start_or_a_stop_is_only_recorded) {
    for (const bool stopping : {false, true}) {
        unsigned swept = 0;
        for (unsigned target = 1; target < 200; ++target) {
            A7 t;
            t.bringUp();
            t.m.pde23DelayUs = 3000;                       // PS0 and PS3 show after a few reads
            CHECK(t.spk.startEngine() == SpeakerStatus::Running);
            t.spk.stop(StopReason::Request);
            CHECK(t.spk.setMute(true) == ControlResult::Recorded);
            if (stopping) {
                CHECK(t.spk.startEngine() == SpeakerStatus::Running);
                t.fill();
                t.play(50 * 1000);
            }
            const unsigned c0 = t.m.commandCount;
            bool fired = false, early = false;
            t.x.betweenMessages = [&] {
                if (fired || t.m.commandCount - c0 < target) return;
                fired = true;
                t.spk.setMute(false);
                // What that call did by itself: no switch is on outside a running stream.
                early = !t.spk.streaming() &&
                        (t.m.part.reg(Rt1320::kFu21Mute1) != 1 || t.m.part.reg(Rt1320::kFu21Mute2) != 1);
            };
            SpeakerStatus s = SpeakerStatus::Running;
            if (stopping) t.spk.stop(StopReason::Request);
            else s = t.spk.startEngine();
            t.x.betweenMessages = nullptr;
            if (!fired) break;                             // past the last message
            ++swept;
            bool ok = !early && !t.spk.userMute() && t.m.playedFrames == 0;
            if (stopping) {
                ok = ok && t.speakerOff();
            } else {
                // The start took the recorded value: the stream runs with both switches on.
                ok = ok && s == SpeakerStatus::Running && t.m.part.reg(Rt1320::kFu21Mute1) == 0 &&
                     t.m.part.reg(Rt1320::kFu21Mute2) == 0 && t.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0;
                t.spk.stop(StopReason::Request);
                ok = ok && t.speakerOff();
            }
            CHECK(ok);
            if (!ok) {
                std::printf("  unmute after %u commands of a %s: early %d status %s mute %u/%u\n", target,
                            stopping ? "stop" : "start", early, statusName(s), t.m.part.reg(Rt1320::kFu21Mute1),
                            t.m.part.reg(Rt1320::kFu21Mute2));
                break;
            }
        }
        CHECK(swept > 20);
    }
}

// A stop that runs inside the unmute's own writes: the switches end off, and the
// next start finds the amplifier muted.
TEST(a_stop_inside_an_unmute_leaves_the_switches_off) {
    for (unsigned target = 1; target < 8; ++target) {
        A7 t;
        t.bringUp();
        CHECK(t.spk.setMute(true) == ControlResult::Recorded && t.spk.startEngine() == SpeakerStatus::Running);
        const unsigned c0 = t.m.commandCount;
        bool fired = false;
        t.x.betweenMessages = [&] {
            if (fired || t.m.commandCount - c0 < target) return;
            fired = true;
            t.spk.stop(StopReason::Request);
        };
        t.spk.setMute(false);
        t.x.betweenMessages = nullptr;
        if (!fired) break;
        CHECK(t.speakerOff() && !t.spk.active());
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.spk.stop(StopReason::Request);
        CHECK(t.speakerOff());
    }
}

// The part's reset value of FU21's volume is 0 dB. A start requests PDE23 PS0
// once, for the stream: the start's volume is in the part, read back, when that
// request goes out. (The amplifier init's own PS0 request, for the preset's PS0
// phase, goes out earlier with FU21 muted and its volume at the reset value, as
// in Linux's rt1320_vc_preset; AmpTests holds that it needs both mutes set.)
TEST(fu21_volume_is_written_before_the_starts_ps0_request) {
    A7 t;
    t.bringUp();
    t.m.events.clear();
    bool checked = false, lowAtPs0 = false;
    const uint16_t want = Rt1320::fu21Value(kFu21CeilingStep);
    t.x.betweenMessages = [&] {   // what the part holds when the start's PS0 request has gone out
        if (checked || t.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == SIZE_MAX) return;
        checked = true;
        auto inPart = [&](uint32_t reg) { return uint16_t(t.m.part.reg(Rt1320::mbq(reg)) << 8 | t.m.part.reg(reg)); };
        lowAtPs0 = inPart(kVolL) == want && inPart(kVolR) == want;
    };
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.spk.report().ps0.runs == 0);
    t.x.betweenMessages = nullptr;
    const size_t ps0 = t.find('P', Rt1320::kPde23Request, Rt1320::kPs0);
    CHECK(checked && lowAtPs0 && ps0 != SIZE_MAX && t.find('P', Rt1320::kPde23Request, Rt1320::kPs0, ps0 + 1) == SIZE_MAX);
    CHECK(t.find('P', kVolL) < ps0 && t.find('P', kVolR) < ps0);
    t.spk.stop(StopReason::Request);
    // A volume the part does not take: no PS0 request at all.
    A7 u;
    u.bringUp();
    u.m.nakAddress = kVolR;
    u.m.events.clear();
    CHECK(u.spk.startEngine() == SpeakerStatus::Volume);
    CHECK(u.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == SIZE_MAX && u.speakerOff());
}

// The part does not answer the stop's mute write (the transfer runs into the
// link's 500 ms timeout, and those that follow can too). The host DMA, which
// feeds the still unmuted amplifier, is stopped by MMIO before the next bus
// transfer; the stop path then goes on and ends the stream as always.
TEST(a_mute_write_that_is_not_answered_stops_the_dma_before_the_next_transfer) {
    for (const uint32_t dead : {Rt1320::kFu21Mute1, Rt1320::kFu21Mute2}) {
        A7 t;
        t.bringUp();
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fill();
        t.play(100 * 1000);
        CHECK(t.m.out.running && t.m.playedFrames > 0);
        t.m.hangAddress = dead;
        t.m.events.clear();
        // Each message that completes after the unanswered one: was the DMA still running?
        unsigned after = 0, running = 0;
        bool failed = false;
        const unsigned timeouts = t.link.counters().timeouts;
        t.x.betweenMessages = [&] {
            if (!failed) {   // the unanswered write itself ends here; the stop has not seen its result yet
                failed = t.link.counters().timeouts != timeouts;
                return;
            }
            ++after;
            running += t.m.out.running;
        };
        const uint64_t t0 = t.m.clock;
        t.spk.stop(StopReason::Request);
        t.x.betweenMessages = nullptr;
        t.m.hangAddress = UINT32_MAX;
        const SpeakerReport &r = t.spk.report();
        CHECK(r.stopResult == Xfer::Timeout && std::string(r.stopStep) == "FU21 mute" && t.m.clock - t0 >= 500 * 1000);
        CHECK(after > 3 && running == 0 && !t.m.out.running && r.stopHda == StreamResult::Ok);
        // The DMA's stop comes before the next peripheral write (PDE23 PS3, or the other channel's mute).
        const size_t dma = t.find('M', kOutSd, 0, 0, 2);
        CHECK(dma != SIZE_MAX && dma < t.find('P', Rt1320::kPde23Request, Rt1320::kPs3));
        if (dead == Rt1320::kFu21Mute1) CHECK(dma < t.find('P', Rt1320::kFu21Mute2, 1));
        // The part never took that mute (the retry is not answered either): PS3 silences it, and the fault latches.
        CHECK(t.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 && !t.spk.active() && t.link.streamCount() == 0);
        CHECK(r.stopRetries == 1 && r.stopsNotSilent == 1 && r.faultLatched);
        const unsigned played = t.m.playedFrames;
        Completion never;
        t.x.wait(never, 200 * 1000);
        CHECK(t.m.playedFrames == played);
    }
}

// The capture engine stops while the output engine streams (gated action 7):
// the shared timer keeps the output's 10 ms period, and a stream interrupt lost
// after that still stops the output within its bound. The timer stops only when
// no stream is left.
TEST(the_check_timer_keeps_running_for_the_output_when_the_capture_stops) {
    A7 t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running && t.spk.startEngine() == SpeakerStatus::Running);
    t.fill();
    CHECK(checkPeriodUs(t.cap.streaming(), t.spk.streaming()) == Spk::kPollUs);
    t.cap.stop(StopReason::Request);
    const uint32_t period = checkPeriodUs(t.cap.streaming(), t.spk.streaming());
    CHECK(period == Spk::kPollUs && t.spk.streaming());
    t.m.outIocLostAtUs = t.m.clock;
    const uint64_t t0 = t.m.clock;
    Completion never;
    for (uint32_t d = 0; period && d < 500 * 1000 && t.spk.streaming(); d += period) {   // the timer, at that period
        t.x.wait(never, period);
        t.spk.watchdog();
        t.x.pump();
    }
    const SpeakerReport &r = t.spk.report();
    CHECK(!t.spk.streaming() && r.stopReason == StopReason::IrqLost && r.irqLost == 1 && t.speakerOff());
    CHECK(t.m.clock - t0 <= Spk::kIrqLostUs + 25 * 1000 + 2 * Spk::kPollUs + 20 * 1000);
    CHECK(checkPeriodUs(t.cap.streaming(), t.spk.streaming()) == 0 && checkPeriodUs(true, false) == Cap::kWatchdogUs);
}

// The fault latch. A fault under the running engine latches; macOS starts the
// engine again and every start succeeds with its stream running (the engine's
// clock), but PDE23 stays in PS3 and both switches off: no PS0 request and no
// switch-on write until the administrator's clear, an unmute is only recorded,
// the tone is refused and the ceiling does not rise. After the clear the next
// start verifies the amplifier and plays.
TEST(a_fault_latches_ps0_and_unmute_until_the_administrators_clear) {
    A7 t;
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fill();
    t.m.outFifoAtUs = t.m.clock + 50 * 1000;
    t.play(200 * 1000);
    t.m.outFifoAtUs = UINT64_MAX;
    const SpeakerReport &r = t.spk.report();
    CHECK(!t.spk.streaming() && r.stopReason == StopReason::Underrun && t.speakerOff() && t.listener.stops.size() == 1);
    CHECK(r.faultLatched && t.spk.faultLatched() && r.latchReason == StopReason::Underrun && r.latches == 1);
    t.m.events.clear();
    const unsigned played = t.m.playedFrames, verifies = t.codec.amp().verifies;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned periods = r.periods;
        CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.spk.streaming() && r.silent && t.m.out.running);
        t.fill();
        CHECK(t.spk.setMute(false) == ControlResult::Recorded);
        t.play(100 * 1000);
        CHECK(t.spk.streaming() && r.periods > periods + 2 && t.m.playedFrames == played);
        CHECK(t.m.part.reg(Rt1320::kFu21Mute1) == 1 && t.m.part.reg(Rt1320::kFu21Mute2) == 1 &&
              t.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3);
        if (i == 1) {   // a fault in such a run: its stop path, the first reason kept
            t.m.outIocLostAtUs = t.m.clock;
            t.play(200 * 1000);
            t.m.outIocLostAtUs = UINT64_MAX;
            CHECK(!t.spk.streaming() && r.stopReason == StopReason::IrqLost);
        } else {
            t.spk.stop(StopReason::Request);
        }
        CHECK(t.speakerOff() && r.latchReason == StopReason::Underrun && r.latches == 1);
    }
    CHECK(t.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == SIZE_MAX && t.find('P', Rt1320::kFu21Mute1, 0) == SIZE_MAX &&
          t.find('P', Rt1320::kFu21Mute2, 0) == SIZE_MAX);
    CHECK(r.silentStarts == 3 && r.verifyPending && t.codec.amp().verifies == verifies);
    CHECK(t.spk.raiseCeiling(1) == CeilingResult::FaultPending);
    CHECK(t.tone.run() == ToneResult::FaultLatched && t.spk.start() == SpeakerStatus::FaultLatched && r.latchRefusals == 1);
    CHECK(t.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == SIZE_MAX && t.speakerOff());
    // The clear while a latched stream runs: that stream stays muted in PS3.
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && r.silent);
    CHECK(t.spk.clearFault() && !r.faultLatched && r.latchClears == 1 && !t.spk.clearFault());
    CHECK(t.spk.setMute(false) == ControlResult::Recorded);
    t.play(50 * 1000);
    CHECK(t.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs3 && t.m.part.reg(Rt1320::kFu21Mute1) == 1 &&
          t.find('P', Rt1320::kPde23Request, Rt1320::kPs0) == SIZE_MAX && t.m.playedFrames == played);
    t.spk.stop(StopReason::Request);
    // The next start: the pending verification first, then PS0 and the switches.
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && !r.silent && t.codec.amp().verifies == verifies + 1);
    CHECK(!r.verifyPending && t.m.part.reg(Rt1320::kPde23Actual) == Rt1320::kPs0 && t.m.part.reg(Rt1320::kFu21Mute1) == 0);
    t.fill();
    t.play(100 * 1000);
    CHECK(t.m.playedFrames > played && t.m.unsafeFrames == 0);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff() && !r.faultLatched);
}

// A plain request, a shutdown, a power-down and the driver's stop do not latch.
TEST(a_stop_that_is_no_fault_does_not_latch) {
    for (StopReason why : {StopReason::Request, StopReason::Shutdown, StopReason::PowerDown, StopReason::DriverStop}) {
        A7 t;
        t.bringUp();
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.spk.stop(why);
        CHECK(!t.spk.faultLatched() && t.spk.report().latches == 0 && t.speakerOff());
        CHECK(t.spk.startEngine() == SpeakerStatus::Running && !t.spk.report().silent);
        t.spk.stop(StopReason::Request);
    }
}

// The driver's commands, the fault clear among them, need an administrator.
TEST(every_command_needs_an_administrator) {
    for (Command c : {Command::Tone, Command::CeilingRaise, Command::CeilingLower, Command::FaultClear, Command::Ps0})
        CHECK(admitCommand(c, false, 1, true, true, 1) == Admission::NotPrivileged);
    CHECK(admitCommand(Command::Ps0, true, 1, true, false, 0) == Admission::Run);
    CHECK(admitCommand(Command::Ps0, true, 1, false, true, 1) == Admission::BadArgument);
    CHECK(admitCommand(Command::Ps0, true, 2, true, false, 0) == Admission::BadArgument);
    CHECK(std::string(kCommandKeys[size_t(Command::Ps0)]) == "BigSurfAudioPS0");
    CHECK(admitCommand(Command::FaultClear, true, 1, true, false, 0) == Admission::Run);
    CHECK(admitCommand(Command::FaultClear, true, 1, false, true, 1) == Admission::BadArgument);
    CHECK(admitCommand(Command::FaultClear, true, 2, true, false, 0) == Admission::BadArgument);
    CHECK(admitCommand(Command::Tone, true, 1, true, false, 0) == Admission::Run);
    CHECK(admitCommand(Command::CeilingRaise, true, 1, false, true, 4) == Admission::Run);
    CHECK(admitCommand(Command::CeilingLower, true, 1, false, false, 0) == Admission::BadArgument);
    CHECK(std::string(kCommandKeys[size_t(Command::FaultClear)]) == "BigSurfAudioFaultClear");
}

// --- two threads on the bus (Exec::second: each really asleep while the other runs) ---

namespace {

// The part's registers of the bank in use hold what the stream computed: the
// channel enable, the block offset and the horizontal window of each port.
bool portsMatch(const A7 &t, const SdwStream &s, bool enabled, bool transport = true) {
    const unsigned bank = t.m.masterBank;
    for (unsigned i = 0; i < s.slavePortCount(); ++i) {
        const SdwPortParams &q = s.slavePort(i);
        if (t.m.part.reg(Sdw::dpn(q.num, Sdw::DPN_CHANNELEN, bank)) != (enabled ? q.chMask : 0)) return false;
        if (!enabled || !transport) continue;
        if (t.m.part.reg(Sdw::dpn(q.num, Sdw::DPN_OFFSETCTRL1, bank)) != uint8_t(q.offset1) ||
            t.m.part.reg(Sdw::dpn(q.num, Sdw::DPN_HCTRL, bank)) != uint8_t(q.hstart << 4 | (q.hstop & 0xf)))
            return false;
    }
    return true;
}
bool speakerPortOff(const A7 &t) {
    return t.m.part.reg(Sdw::dpn(Rt1320::kSpkPort, Sdw::DPN_CHANNELEN, 0)) == 0 &&
           t.m.part.reg(Sdw::dpn(Rt1320::kSpkPort, Sdw::DPN_CHANNELEN, 1)) == 0;
}
constexpr uint32_t kCapBandwidth = Cap::kRate * Cap::kChannels * Cap::kBps;
constexpr uint32_t kSpkBandwidth = Spk::kRate * Spk::kChannels * Spk::kBps;

}  // namespace

// A speaker fault stop on another thread arrives at any message of a capture
// start or stop. Its FU21 mute does not wait for the capture's sequence: the
// capture lets a waiting message through between its own, so at most the
// message on the bus (a 16-bit control's two) goes out first. The stop's
// stream teardown then waits for the capture's stream operation in progress
// (the bus lock), and both streams end as their owners left them.
TEST(a_speaker_fault_stop_at_any_message_of_a_capture_start_or_stop_mutes_at_once) {
    unsigned arrivals = 0, most = 0;
    for (const bool starting : {true, false}) {
        for (unsigned target = 1; target < 400; ++target) {
            A7 t;
            t.bringUp();
            CHECK(t.spk.startEngine() == SpeakerStatus::Running);
            if (!starting) CHECK(t.cap.start() == CaptureStatus::Running);
            const unsigned c0 = t.m.commandCount;
            size_t at = SIZE_MAX;
            t.x.second([&] {
                at = t.m.accesses.size();
                t.spk.stop(StopReason::Underrun);
            }, [&] { return t.m.commandCount - c0 >= target; });
            CaptureStatus cs = CaptureStatus::Stopped;
            if (starting) cs = t.cap.start();
            else t.cap.stop(StopReason::Request);
            const bool during = at != SIZE_MAX;
            t.x.join();
            if (!during) {   // past the capture's last message
                CHECK(t.speakerOff());
                break;
            }
            ++arrivals;
            // The data commands (past the page programs) the part saw before the mute.
            unsigned before = 0;
            size_t i = at;
            for (; i < t.m.accesses.size(); ++i) {
                const Model::Access &a = t.m.accesses[i];
                if (!a.read && a.addr == Rt1320::kFu21Mute1) break;
                before += a.addr != Sdw::SCP_ADDRPAGE1 && a.addr != Sdw::SCP_ADDRPAGE2;
            }
            if (before > most) most = before;
            const bool prompt = i < t.m.accesses.size() && before <= 2;
            const bool off = t.speakerOff() && !t.spk.streaming() && !t.spk.active() && speakerPortOff(t);
            const BusParams &b = t.link.busParams();
            const bool bus = b.currBank == t.m.masterBank && t.link.streamCount() == (starting ? 1u : 0u) &&
                             b.bandwidth == (starting ? kCapBandwidth : 0u) &&
                             (starting ? cs == CaptureStatus::Running && t.cap.streaming() && portsMatch(t, t.cap.sdw(), true)
                                       : t.cap.report().status == CaptureStatus::Stopped && portsMatch(t, t.cap.sdw(), false));
            CHECK(prompt);
            CHECK(off);
            CHECK(bus);
            if (!prompt || !off || !bus) {
                std::printf("  stop at command %u of a capture %s: %u data commands before the mute; speaker off %d; "
                            "capture %s, %u streams, bandwidth %u, bank %u/%u\n", target, starting ? "start" : "stop", before,
                            off, statusName(t.cap.report().status), t.link.streamCount(), b.bandwidth, b.currBank,
                            t.m.masterBank);
                break;
            }
            // The capture runs on (or starts again) on a bus the stop left consistent.
            if (starting) t.cap.stop(StopReason::Request);
            const bool again = t.cap.start() == CaptureStatus::Running && portsMatch(t, t.cap.sdw(), true) &&
                               t.link.busParams().currBank == t.m.masterBank;
            CHECK(again);
            t.cap.stop(StopReason::Request);
            CHECK(t.link.streamCount() == 0 && t.link.busParams().bandwidth == 0);
            if (!again) break;
        }
    }
    CHECK(arrivals > 100 && most >= 1);
}

// A speaker start arrives at any message of a capture start, and the reverse.
// A stream operation reads the next bank, programs both streams' ports for it
// and switches; the two threads' operations run one after the other, so the
// bank in use always holds what the streams computed, and a prepare that fails
// (on a NAKed DP1 write) takes back its bandwidth and leaves the banks alone.
TEST(stream_operations_of_two_threads_run_one_after_the_other) {
    unsigned arrivals = 0, waits = 0;
    for (const unsigned mode : {0u, 1u, 2u}) {   // 0: capture first; 1: speaker first; 2: as 0, the speaker's prepare fails
        for (unsigned target = 1; target < 400; ++target) {
            A7 t;
            t.bringUp();
            if (mode == 2) t.m.nakAddress = Sdw::dpn(Rt1320::kSpkPort, Sdw::DPN_BLOCKCTRL1);
            const unsigned c0 = t.m.commandCount;
            bool arrived = false;
            SpeakerStatus ss = SpeakerStatus::NotRun;
            CaptureStatus cs = CaptureStatus::NotRun;
            t.x.second([&] {
                arrived = true;
                if (mode == 1) cs = t.cap.start();
                else ss = t.spk.startEngine();
            }, [&] { return t.m.commandCount - c0 >= target; });
            if (mode == 1) ss = t.spk.startEngine();
            else cs = t.cap.start();
            const bool during = arrived;
            t.x.join();
            const BusParams &b = t.link.busParams();
            const bool spk = mode == 2 ? ss != SpeakerStatus::Running && t.speakerOff() && speakerPortOff(t)
                                       : ss == SpeakerStatus::Running && portsMatch(t, t.spk.sdw(), true);
            // In mode 2 a capture prepare that programs the configured speaker stream's
            // port (sdw_program_params with prepare set) meets the NAK and fails as well.
            // The failed speaker prepare computed the capture's ports for two streams and
            // wrote them to the next bank only (as Linux's does): the bank in use keeps
            // the capture's ports enabled.
            const bool cap = cs == CaptureStatus::Running ? portsMatch(t, t.cap.sdw(), true, mode != 2)
                                                          : mode == 2 && t.link.streamCount() == 0;
            const unsigned running = (cs == CaptureStatus::Running) + (ss == SpeakerStatus::Running);
            const bool ok = spk && cap && b.currBank == t.m.masterBank && b.nextBank == !b.currBank &&
                            b.bandwidth == (cs == CaptureStatus::Running ? kCapBandwidth : 0) +
                                               (ss == SpeakerStatus::Running ? kSpkBandwidth : 0) &&
                            t.link.streamCount() == running;
            CHECK(ok);
            if (!ok) {
                std::printf("  mode %u, second thread at command %u: speaker %s, capture %s, %u streams, bandwidth %u, "
                            "bank %u/%u\n", mode, target, statusName(ss), statusName(cs), t.link.streamCount(), b.bandwidth,
                            b.currBank, t.m.masterBank);
                break;
            }
            waits += t.link.counters().busLockWaits;
            t.spk.stop(StopReason::Request);
            t.cap.stop(StopReason::Request);
            CHECK(t.speakerOff() && t.link.streamCount() == 0 && b.bandwidth == 0 && b.currBank == t.m.masterBank);
            if (!during) break;
            ++arrivals;
        }
    }
    CHECK(arrivals > 150 && waits > 10);
}

TEST(rapid_start_and_stop) {
    A7 t;
    t.bringUp();
    unsigned first = 0, r0 = 0;
    for (unsigned i = 0; i < 20; ++i) {
        const unsigned c0 = t.m.commandCount;
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fill();
        Completion never;
        t.x.wait(never, (i % 3) * 5000);
        t.spk.stop(StopReason::Request);
        CHECK(t.speakerOff() && t.link.streamCount() == 0);
        if (i == 1) first = t.m.commandCount - c0;
        // Every cycle the same transfers, the first one after the init included.
        if (i > 1) CHECK(t.m.commandCount - c0 == first);
        if (i == 1) CHECK(r0 == first);
        if (!i) r0 = t.m.commandCount - c0;
    }
    const SpeakerReport &r = t.spk.report();
    CHECK(r.starts == 20 && r.stops == 20 && r.stopsPs3 == 20 && r.faults == 0 && t.listener.stops.empty());
}

TEST(capture_volume_and_mute_controls) {
    A7 t;
    t.bringUp();
    t.cap.enableControls();
    CHECK(t.cap.setVolume(Rt1320::kFu113MaxStep + 1) == ControlResult::OutOfRange);
    CHECK(t.cap.setVolume(0x20) == ControlResult::Recorded);
    t.m.events.clear();
    CHECK(t.cap.start() == CaptureStatus::Running);
    const CaptureReport &c = t.cap.report();
    for (unsigned ch = 0; ch < 4; ++ch) CHECK(c.volumeRead[ch] == Rt1320::fu113Value(0x20));
    CHECK(t.find('P', Rt1320::kFu113Volume1, Rt1320::fu113Value(0x20) & 0xff) <
          t.find('P', Rt1320::kPde11Request, Rt1320::kPs0));
    CHECK(t.cap.setMute(true) == ControlResult::Applied && c.muteRead == 1);
    CHECK(t.cap.setVolume(0x30) == ControlResult::Applied && c.volumeRead[3] == Rt1320::fu113Value(0x30));
    t.cap.stop(StopReason::Request);
    CHECK(c.stops == 1 && c.stopsPs3 == 1);
}

int main() { return Check::run(); }
