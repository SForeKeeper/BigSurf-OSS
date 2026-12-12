// SPDX-License-Identifier: BSD-3-Clause
// Audio A6 host tests: the watchdog off the work loop (HangWatchdog.hpp) in the
// production speaker path, against the SoundWire double. The kext's thread call
// (BigSurfAudioDriver::hangWorkCall) is the fixture's Call: started by Speaker at
// a stream start, one check every Spk::kHangCheckUs while the watchdog is
// active, a fire queues the stop thread call. A hang is the test no longer
// running the executor: no interrupt is served, no gated code runs, the clock
// and the hardware (the DMA, its status bits) go on, and only Call runs.
// Healthy runs (a whole tone command with its own end, an engine run with an
// ordinary stop, a lost interrupt the gated check handles) must never fire.
#include "Check.hpp"
#include "SpeakerRig.hpp"

using namespace BigSurfAudio;
using namespace SdwModel;
using namespace SpeakerRig;

namespace {

constexpr uint32_t kBufferUs = uint32_t(uint64_t(Spk::kBufferFrames) * 1000000 / Spk::kRate);   // 85,333

struct Hung : A6 {
    struct Call final : HangTimer {
        Hung &t;
        bool queued = false;
        uint64_t dueUs = 0;
        unsigned starts = 0, runs = 0, fires = 0;
        unsigned idleOperations = 0;    // MMIO accesses of the checks that did not clear RUN
        unsigned stopOperations = 0;    // and of the one that did
        uint64_t firedAtUs = 0, clearedAtUs = 0;
        explicit Call(Hung &rig) : t(rig) {}
        void startChecks() override {
            ++starts;
            queued = true;
            dueUs = t.m.clock + Spk::kHangCheckUs;
        }
        // hangWorkCall, whenever the clock has reached its deadline.
        void run() {
            while (queued && t.m.clock >= dueUs) {
                queued = false;
                ++runs;
                HangWatchdog &w = t.spk.hang();
                const unsigned ops = t.m.operations;
                const bool wasRunning = t.m.out.running;
                if (w.check(t.m.clock)) {
                    ++fires;
                    firedAtUs = t.m.clock;
                    t.stopper.scheduleStop();
                }
                if (wasRunning && !t.m.out.running) {
                    clearedAtUs = t.m.clock;
                    stopOperations += t.m.operations - ops;
                } else {
                    idleOperations += t.m.operations - ops;
                }
                if (w.active()) {
                    queued = true;
                    dueUs = t.m.clock + Spk::kHangCheckUs;
                }
            }
        }
    } call{*this};
    struct Hook final : WrapHook {
        void wrapped() override {}
    } hook;
    struct Listener final : EngineListener {
        std::vector<StopReason> stops;
        void engineStopped(StopReason why) override { stops.push_back(why); }
    } listener;
    // The clock at the last period the healthy side served: the executor serves a
    // period at the clock the independent thread last saw.
    uint64_t lastBeatUs = 0, seenUs = 0;
    unsigned seenPeriods = 0;
    void notePeriods() {
        if (spk.report().periods != seenPeriods) lastBeatUs = seenUs;
        seenPeriods = spk.report().periods;
        seenUs = m.clock;
    }

    Hung() {
        spk.setHangTimer(&call);
        x.independent = [this] {
            notePeriods();
            call.run();
        };
    }
    // US with the work loop alive: interrupts served, the gated 10 ms check when an engine runs.
    void healthy(uint32_t us, bool engine) {
        Completion never;
        for (uint32_t d = 0; d < us && spk.streaming(); d += Spk::kPollUs) {
            x.wait(never, Spk::kPollUs);
            if (engine) spk.watchdog();
            x.pump();
            notePeriods();
        }
    }
    // US with the driver's thread and gate hung: nothing of the executor runs. The
    // clock and the hardware go on in 1 ms steps, and the independent call.
    void hang(uint32_t us) {
        for (uint32_t d = 0; d < us; d += 1000) {
            m.clock += 1000;
            m.processEvents();
            call.run();
        }
    }
    bool allZero() {
        for (uint32_t i = 0; i < Spk::kBufferBytes; ++i)
            if (outBuffer()[i]) return false;
        return true;
    }
    bool ampOn() const {   // unmuted in PS0: what the watchdog cannot change
        return m.part.reg(Rt1320::kFu21Mute1) == 0 && m.part.reg(Rt1320::kFu21Mute2) == 0 &&
               m.part.reg(Rt1320::kPde23Actual) == 0;
    }
};

}  // namespace

TEST(the_bound_is_inside_one_buffer) {
    CHECK(Spk::kHangUs == Spk::kIrqLostUs + Spk::kPollUs && Spk::kHangUs == 60 * 1000 && Spk::kHangCheckUs == 20 * 1000);
    CHECK(Spk::kHangUs + Spk::kHangCheckUs < kBufferUs && kBufferUs == 85333);
}

TEST(a_healthy_tone_command_and_its_own_end_never_fire) {
    Hung t;
    t.bringUp();
    // Nothing is armed before a speaker stream runs: the capture alone starts no
    // check, and a check of an idle watchdog touches no register.
    CHECK(t.cap.start() == CaptureStatus::Running);
    Completion never;
    t.x.wait(never, 200 * 1000);
    t.cap.stop(StopReason::Request);
    const unsigned ops = t.m.operations;
    CHECK(t.call.starts == 0 && !t.spk.hang().active() && !t.spk.hang().check(t.m.clock) && t.m.operations == ops);
    // The whole tone command: capture, the 2 s tone, its tail and its own stop.
    CHECK(t.tone.run() == ToneResult::Played);
    const HangReport h = t.spk.hang().report();
    const SpeakerReport &r = t.spk.report();
    CHECK(t.call.starts == 1 && t.call.fires == 0 && h.fires == 0 && r.hangStops == 0 && r.faults == 0);
    CHECK(h.checks >= 90 && h.checks <= 110);          // 2.04 s at one check every 20 ms
    CHECK(h.maxAgeUs > 0 && h.maxAgeUs <= 45 * 1000);    // a period and a check interval at most
    CHECK(t.call.idleOperations == 0 && t.call.stopOperations == 0);
    CHECK(r.stopReason == StopReason::Request && t.speakerOff() && !t.spk.hang().active() && !t.spk.hang().fired());
    // The call lapses: one more run finds the watchdog disarmed and queues nothing.
    t.x.wait(never, 100 * 1000);
    CHECK(!t.call.queued && t.spk.hang().report().checks == h.checks);
}

TEST(a_healthy_engine_run_an_ordinary_stop_and_a_lost_interrupt_never_fire) {
    Hung t;
    t.spk.setEngine(&t.hook, &t.listener);
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fillOutput();
    t.healthy(1000 * 1000, true);
    CHECK(t.spk.streaming() && t.spk.hang().active() && t.call.starts == 1);
    t.spk.stop(StopReason::Request);
    HangReport h = t.spk.hang().report();
    CHECK(h.fires == 0 && h.checks >= 45 && h.maxAgeUs <= 45 * 1000 && !t.spk.hang().active() && t.speakerOff());
    CHECK(t.spk.report().hangStops == 0 && t.spk.report().faults == 0 && t.listener.stops.empty());
    // A lost stream interrupt with the work loop alive is the gated check's: it
    // stops the stream for IrqLost before the heartbeat is old enough to fire.
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.call.starts == 2);
    t.fillOutput();
    t.healthy(200 * 1000, true);
    t.m.outIocLostAtUs = t.m.clock;
    t.healthy(400 * 1000, true);
    h = t.spk.hang().report();
    CHECK(t.spk.report().stopReason == StopReason::IrqLost && t.spk.report().irqLost == 1 && t.speakerOff());
    CHECK(h.fires == 0 && t.spk.report().hangStops == 0 && h.maxAgeUs <= Spk::kHangUs && !t.spk.hang().active());
    CHECK(t.call.idleOperations == 0 && t.call.stopOperations == 0);
}

TEST(a_stalled_work_loop_mid_tone_is_silenced_within_the_bound) {
    Hung t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    t.healthy(300 * 1000, false);
    CHECK(t.spk.streaming() && t.call.fires == 0 && !t.allZero() && t.ampOn() && t.m.out.running);
    const uint64_t beat = t.lastBeatUs;
    CHECK(t.m.clock - beat < 25 * 1000);
    // The driver's thread hangs. The DMA plays on from a buffer nobody refills.
    const unsigned ops = t.m.operations;
    while (!t.call.fires && t.m.clock < beat + 500 * 1000) t.hang(1000);
    // The fire: within 80 ms of the last served period, before the DMA has read a
    // whole buffer since then. The buffer is zeros; the DMA still runs and plays them.
    const HangReport fired = t.spk.hang().report();
    CHECK(t.call.fires == 1 && fired.fires == 1 && t.spk.hang().fired());
    CHECK(t.call.firedAtUs - beat > Spk::kHangUs && t.call.firedAtUs - beat <= Spk::kHangUs + Spk::kHangCheckUs);
    CHECK(t.call.firedAtUs - beat < kBufferUs && fired.fireAgeUs == t.call.firedAtUs - beat && fired.firedUs == t.call.firedAtUs);
    CHECK(t.allZero() && t.m.out.running && t.m.operations == ops && t.x.deferredPending);
    const unsigned played = t.m.playedFrames;
    // One check later the RUN bit and the stream's interrupt enables are cleared:
    // a read, a write and the read back, and nothing else.
    while (t.m.out.running && t.m.clock < beat + 500 * 1000) t.hang(1000);
    const HangReport stopped = t.spk.hang().report();
    CHECK(!t.m.out.running && (t.m.read32(kOutSd) & (HdaS::CTL_DMA_START | HdaS::INT_MASK)) == 0);
    CHECK(t.call.clearedAtUs == t.call.firedAtUs + Spk::kHangCheckUs && stopped.stoppedUs == t.call.clearedAtUs);
    CHECK(t.call.clearedAtUs - beat <= Spk::kHangUs + 2 * Spk::kHangCheckUs);
    CHECK(t.call.stopOperations == 3 && t.call.idleOperations == 0 && (stopped.ctlAfter & HdaS::CTL_DMA_START) == 0);
    // The hang goes on: nothing but zeros was played after the fire, the buffer
    // stays zeros, the call has lapsed. The amplifier is still unmuted in PS0:
    // the mute is a SoundWire message and waits for the gate.
    t.hang(300 * 1000);
    CHECK(t.m.playedFrames == played && t.allZero() && !t.call.queued && !t.spk.hang().active());
    CHECK(t.ampOn() && t.spk.streaming() && t.m.unsafeFrames == 0);
    // The gate lives again: the queued stop thread call runs the one stop path.
    t.x.pump();
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::Hang && r.hangStops == 1 && r.faults == 1 && r.verifyPending && t.spk.faultLatched());
    CHECK(t.speakerOff() && !t.spk.streaming() && !t.spk.hang().fired() && t.allZero());
    CHECK(t.spk.hang().report().fires == 1 && t.call.fires == 1);
    t.cap.stop(StopReason::Request);
}

TEST(a_stalled_work_loop_under_a_running_engine) {
    Hung t;
    t.spk.setEngine(&t.hook, &t.listener);
    t.bringUp();
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    t.fillOutput();
    t.healthy(300 * 1000, true);
    const uint64_t beat = t.lastBeatUs;
    // The driver's work loop hangs; the client's I/O thread is not the driver's
    // and keeps writing through clipOutputSamples.
    std::vector<int32_t> loud(64 * 2, Hp::kS24Max * 256);
    const uint64_t framesBefore = t.spk.output().frames, hungAtUs = t.m.clock;
    bool zeroAfterFire = true;
    for (unsigned ms = 0; ms < 300; ++ms) {
        t.hang(1000);
        t.spk.writeOutput(loud.data(), (ms * 64) % Spk::kBufferFrames, 64);
        if (t.call.fires) zeroAfterFire = zeroAfterFire && t.allZero();
    }
    CHECK(t.call.fires == 1 && t.call.firedAtUs - beat <= Spk::kHangUs + Spk::kHangCheckUs && zeroAfterFire);
    CHECK(!t.m.out.running && t.call.clearedAtUs == t.call.firedAtUs + Spk::kHangCheckUs && t.call.stopOperations == 3);
    // Writes went in until the fire (one a millisecond) and none after it.
    const uint64_t accepted = t.spk.output().frames - framesBefore;
    CHECK(accepted == ((t.call.firedAtUs - hungAtUs) / 1000 - 1) * 64 && accepted >= 30 * 64 && t.ampOn());
    // The work loop comes back: its timer sees the latch before the thread call runs.
    t.x.deferredPending = false;
    t.spk.watchdog();
    t.x.pump();
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::Hang && r.hangStops == 1 && r.faults == 1 && r.irqLost == 0 && t.speakerOff());
    CHECK(t.listener.stops.size() == 1 && t.listener.stops[0] == StopReason::Hang && t.spk.faultLatched());
    // The next start arms the watchdog again, and the buffer takes writes again.
    CHECK(t.spk.clearFault());
    CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.spk.hang().active() && t.call.starts == 2);
    t.spk.writeOutput(loud.data(), 0, 64);
    CHECK(!t.allZero());
    t.healthy(200 * 1000, true);
    CHECK(t.spk.streaming() && t.spk.hang().report().fires == 1);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff() && t.m.unsafeFrames == 0);
}

TEST(a_fire_makes_a_shutdowns_stop_a_fault_and_a_stop_that_comes_first_wins) {
    Hung t;
    t.bringUp();
    CHECK(t.cap.start() == CaptureStatus::Running);
    CHECK(t.spk.start() == SpeakerStatus::Running);
    t.healthy(200 * 1000, false);
    // The heartbeat is 70 ms old, but the stop path begins before the check runs:
    // the check does nothing (no register, no zeroing of a buffer it does not own).
    t.call.queued = false;                 // the thread call is late
    t.hang(70 * 1000);
    const unsigned ops = t.m.operations;
    CHECK(!t.allZero());
    t.spk.stop(StopReason::Request);
    const unsigned after = t.m.operations;
    CHECK(after > ops && !t.spk.hang().check(t.m.clock) && t.m.operations == after && t.spk.hang().report().fires == 0);
    CHECK(t.spk.report().stopReason == StopReason::Request && t.spk.report().faults == 0 && t.speakerOff());
    // A fire, then a shutdown's stop before the queued one: the reason stays the
    // shutdown's and the stop is a fault all the same.
    CHECK(t.spk.start() == SpeakerStatus::Running && t.call.queued);
    t.healthy(200 * 1000, false);
    while (!t.call.fires && t.spk.streaming()) t.hang(1000);
    CHECK(t.call.fires == 1 && t.m.out.running);
    t.x.deferredPending = false;
    t.spk.powerOff(StopReason::Shutdown);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.stopReason == StopReason::Shutdown && r.hangStops == 1 && r.faults == 1 && r.verifyPending && t.speakerOff());
    // The second step never ran (the stop path cleared RUN in its own order), and
    // a late check finds nothing to do.
    const unsigned ops2 = t.m.operations;
    t.hang(100 * 1000);
    CHECK(t.call.stopOperations == 0 && t.m.operations == ops2 && t.spk.hang().report().stoppedUs == 0 && !t.call.queued);
    t.cap.stop(StopReason::Request);
}

int main() { return Check::run(); }
