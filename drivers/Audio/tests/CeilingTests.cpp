// SPDX-License-Identifier: BSD-3-Clause
// Audio A7a host tests: the production output ceiling (Speaker.cpp's level, the
// FU21 ceiling and the sample-path gain of OutputStage.cpp) against the SoundWire
// double. The level starts at 0 (both limits -30 dB), rises only by a request of
// at most 3 dB, 10 s after the last one and never with a fault pending, falls
// freely, and goes back to 0 on every stop that is not a plain request.
// Faults: an underrun, a lost stream interrupt, a bus parity error, a detach
// (playing and idle), a NAKed PDE23 request at the start, a NAKed FU21 volume
// write (a control's and a lowered ceiling's), a shutdown, a power-down and the
// driver's stop, each with a raised ceiling.
#include "Check.hpp"
#include "SpeakerRig.hpp"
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

struct A7 : A6 {
    Listener listener;
    A7() { spk.setEngine(nullptr, &listener); }
    void idle(uint64_t us) {
        Completion never;
        x.wait(never, uint32_t(us));
    }
    // The kext's 10 ms work-loop check while the engine runs.
    void play(uint32_t us) {
        Completion never;
        for (uint32_t d = 0; d < us && spk.streaming(); d += Spk::kPollUs) {
            x.wait(never, Spk::kPollUs);
            spk.watchdog();
            x.pump();
        }
    }
    // A full-scale 1 kHz square from the client: the loudest thing macOS can send.
    void fillLoud() {
        std::vector<int32_t> in(Spk::kBufferFrames * Spk::kChannels);
        for (uint32_t f = 0; f < Spk::kBufferFrames; ++f)
            in[2 * f] = in[2 * f + 1] = ((f / 24) % 2 ? Hp::kS24Max : Hp::kS24Min) * 256;
        spk.writeOutput(in.data(), 0, Spk::kBufferFrames);
    }
    unsigned volumeInPart() { return Rt1320::fu21Step(uint16_t(spk.report().volumeRead[0])); }
};

// The two limits of LEVEL in centi-dB, summed: what a level is worth.
int totalCentiDb(const Speaker &spk) {
    return Level::sampleCentiDb(spk.level()) + 75 * int(spk.ceiling() - Level::kFu21Floor) - 3000;
}

}  // namespace

TEST(a_fresh_driver_is_at_level_0) {
    A7 t;   // not brought up
    const SpeakerReport &r = t.spk.report();
    CHECK(t.spk.level() == 0 && t.spk.ceiling() == 0x2f && t.spk.volumeStep() == 0x2f && r.level == 0 && r.ceilingStep == 0x2f);
    CHECK(t.spk.output().sampleLevel == 0 && totalCentiDb(t.spk) == -6000);
    // No amplifier, no raise.
    CHECK(t.spk.raiseCeiling(1) == CeilingResult::Detached && t.spk.level() == 0 && t.m.events.empty());
    t.bringUp();
    CHECK(t.spk.level() == 0 && t.spk.startEngine() == SpeakerStatus::Running);
    t.fillLoud();
    t.play(300 * 1000);
    // Full scale from macOS at the control's maximum: -30 dBFS at FU21 -30 dB, no more.
    CHECK(t.spk.setVolume(t.spk.ceiling()) == ControlResult::Applied && t.spk.setVolume(t.spk.ceiling() + 1) == ControlResult::OutOfRange);
    t.play(200 * 1000);
    CHECK(t.m.playedFrames > 20000 && t.m.unsafeFrames == 0 && t.m.maxPlayedDb == -30.0);
    CHECK(t.m.maxPlayedPeak == Level::samplePeak(0) && t.spk.output().saturated > 0);
    t.spk.stop(StopReason::Request);
}

TEST(a_raise_is_at_most_3_db_and_10_s_after_the_last) {
    A7 t;
    t.bringUp();
    const unsigned commands = t.m.commandCount;
    for (unsigned units : {0u, 5u, 8u, 80u, 0xffffffffu}) CHECK(t.spk.raiseCeiling(units) == CeilingResult::TooLarge);
    CHECK(t.spk.level() == 0);
    CHECK(t.spk.raiseCeiling(4) == CeilingResult::Raised && t.spk.level() == 4 && totalCentiDb(t.spk) == -5700);
    CHECK(t.spk.raiseCeiling(1) == CeilingResult::TooSoon);
    t.idle(Level::kRaiseIntervalUs - 1000);
    CHECK(t.spk.raiseCeiling(1) == CeilingResult::TooSoon && t.spk.level() == 4);
    t.idle(1000);
    CHECK(t.spk.raiseCeiling(1) == CeilingResult::Raised && t.spk.level() == 5);
    // A refused request does not restart the wait.
    t.idle(Level::kRaiseIntervalUs - 1000);
    CHECK(t.spk.raiseCeiling(4) == CeilingResult::TooSoon);
    t.idle(1000);
    CHECK(t.spk.raiseCeiling(4) == CeilingResult::Raised && t.spk.level() == 9);
    const SpeakerReport &r = t.spk.report();
    CHECK(r.raises == 3 && r.raiseRefusals == 8 && r.lastCeiling == CeilingResult::Raised && r.resetEvents == 0);
    CHECK(t.m.commandCount == commands);   // budget: a request with no stream sends nothing
}

TEST(the_amplifier_gain_rises_last_and_ends_at_the_cap) {
    A7 t;
    t.bringUp();
    const uint64_t t0 = t.m.clock;
    unsigned requests = 0;
    for (;; ++requests) {
        const int before = totalCentiDb(t.spk);
        const unsigned level = t.spk.level(), ceiling = t.spk.ceiling();
        if (requests) t.idle(Level::kRaiseIntervalUs);
        const CeilingResult res = t.spk.raiseCeiling(Level::kMaxRaise);
        if (res != CeilingResult::Raised) {
            CHECK(res == CeilingResult::AtMaximum && level == Level::kMax);
            break;
        }
        // 3 dB in total, never more; the last raise ends at the cap, 1.5 dB above level 72
        CHECK(totalCentiDb(t.spk) - before == (level + Level::kMaxRaise > Level::kMax ? 150 : 300));
        CHECK(level >= Level::kSampleTop || t.spk.ceiling() == 0x2f);     // FU21 stays at -30 dB first
        CHECK(t.spk.ceiling() >= ceiling && t.spk.ceiling() <= Rt1320::kFu21MaxStep);
        CHECK(t.spk.volumeStep() == 0x2f);                                // the volume is the control's
    }
    CHECK(requests == 19 && t.spk.level() == Level::kMax && t.spk.ceiling() == 0x51 && totalCentiDb(t.spk) == -450);
    CHECK(t.m.clock - t0 >= 18 * Level::kRaiseIntervalUs);   // 55.5 dB takes 180 s at the least
    CHECK(t.spk.report().raises == 19 && t.spk.report().raiseRefusals == 1);
}

// The hard cap, with its numbers written out here: level 74 is -4.5 dB in
// total (samples at 0 dB, FU21 at step 0x51 = 0xfb80), the highest level at or
// below what Linux's desktop default plays for full-scale content (-4.14 dBFS out
// of the topology's DRC, FU21 at 0 dB). No raise, no level and no argument of
// fu21Ceiling passes it, and FU21 in the part and in the report stays at or
// below step 0x51 with the loudest request the cap admits.
TEST(no_request_passes_the_cap) {
    constexpr unsigned kCap = 74, kCapStep = 0x51;
    CHECK(Level::kMax == kCap && Rt1320::fu21Value(kCapStep) == 0xfb80);
    for (unsigned x = 0; x <= 1000; ++x) CHECK(Level::fu21Ceiling(x) <= kCapStep);
    for (unsigned x : {0x7fffffffu, 0x80000000u, 0xffffffffu}) CHECK(Level::fu21Ceiling(x) <= kCapStep);
    // The lower command's own range ends at the cap.
    CHECK(admitCommand(Command::CeilingLower, true, 1, false, true, kCap) == Admission::Run);
    for (uint64_t level : {uint64_t(kCap + 1), uint64_t(80), ~uint64_t(0)})
        CHECK(admitCommand(Command::CeilingLower, true, 1, false, true, level) == Admission::BadArgument);
    A7 t;
    t.bringUp();
    unsigned requests = 0;
    for (; requests < 40; ++requests) {
        if (requests) t.idle(Level::kRaiseIntervalUs);
        const unsigned before = t.spk.level();
        const CeilingResult res = t.spk.raiseCeiling(Level::kMaxRaise);
        const SpeakerReport &r = t.spk.report();
        CHECK(t.spk.level() <= kCap && t.spk.ceiling() <= kCapStep && r.level <= kCap && r.ceilingStep <= kCapStep);
        if (res != CeilingResult::Raised) {
            CHECK(res == CeilingResult::AtMaximum && before == kCap && t.spk.level() == kCap);
            break;
        }
        // A raise that would pass the cap stops at it: less than was asked for, never more.
        CHECK(t.spk.level() == (before + Level::kMaxRaise > kCap ? kCap : before + Level::kMaxRaise));
    }
    CHECK(requests == 19 && t.spk.level() == kCap && t.spk.ceiling() == kCapStep && totalCentiDb(t.spk) == -450);
    for (unsigned units = 1; units <= Level::kMaxRaise; ++units) {
        t.idle(Level::kRaiseIntervalUs);
        CHECK(t.spk.raiseCeiling(units) == CeilingResult::AtMaximum && t.spk.level() == kCap);
    }
    CHECK(t.spk.lowerCeiling(kCap - 1) == CeilingResult::Lowered);
    t.idle(Level::kRaiseIntervalUs);
    CHECK(t.spk.raiseCeiling(Level::kMaxRaise) == CeilingResult::Raised && t.spk.level() == kCap && t.spk.ceiling() == kCapStep);
    // The loudest the cap admits: full-scale samples and the volume at the ceiling.
    t.m.allowedDb = -4.5;
    t.m.allowedPeak = 0x800000;
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    for (unsigned step : {kCapStep + 1, Rt1320::kFu21MaxStep, Rt1320::kFu21MaxStep + 1, 0xffu, 0xffffffffu})
        CHECK(t.spk.setVolume(step) == ControlResult::OutOfRange);
    CHECK(t.spk.setVolume(kCapStep) == ControlResult::Applied && t.volumeInPart() == kCapStep);
    CHECK(t.spk.report().volumeRead[0] == 0xfb80 && t.spk.report().volumeRead[1] == 0xfb80);
    CHECK(t.spk.report().volumeStep == kCapStep && t.spk.report().ceilingStep == kCapStep);
    t.fillLoud();
    t.play(100 * 1000);
    CHECK(t.m.maxPlayedDb == -4.5 && t.m.playedFrames && t.m.unsafeFrames == 0);
    t.spk.stop(StopReason::Request);
}

TEST(every_stop_but_a_plain_request_takes_the_ceiling_back_to_level_0) {
    struct Case {
        const char *name;
        StopReason why;
        bool fault;                       // the amplifier is verified before the next raise
        std::function<void(A7 &)> cause;
    };
    const Case cases[] = {
        {"underrun", StopReason::Underrun, true, [](A7 &t) { t.m.outFifoAtUs = t.m.clock + 50 * 1000; t.play(300 * 1000); }},
        {"irq-lost", StopReason::IrqLost, true, [](A7 &t) { t.m.outIocLostAtUs = t.m.clock + 50 * 1000; t.play(400 * 1000); }},
        {"bus-error", StopReason::BusError, true, [](A7 &t) { t.m.intstat |= Sdw::INT_PARITY; t.play(100 * 1000); }},
        {"detach", StopReason::Detach, true, [](A7 &t) { t.m.detachAtUs = t.m.clock + 50 * 1000; t.play(300 * 1000); }},
        {"control", StopReason::Control, true, [](A7 &t) {
             t.m.nakAddress = kVolL;
             CHECK(t.spk.setVolume(0x30) == ControlResult::Failed);
         }},
        {"shutdown", StopReason::Shutdown, false, [](A7 &t) { t.spk.powerOff(StopReason::Shutdown); }},
        {"power-down", StopReason::PowerDown, false, [](A7 &t) { t.spk.powerOff(StopReason::PowerDown); }},
        {"driver-stop", StopReason::DriverStop, false, [](A7 &t) { t.spk.powerOff(StopReason::DriverStop); }},
    };
    for (const Case &c : cases) {
        A7 t;
        t.bringUp();
        CHECK(t.raiseTo(48) == 12 && t.spk.ceiling() == 0x37);
        CHECK(t.spk.setVolume(0x37) == ControlResult::Recorded);
        CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.volumeInPart() == 0x37);
        t.fillLoud();
        t.play(200 * 1000);
        CHECK(t.m.maxPlayedDb == -24.0 && t.m.unsafeFrames == 0);
        const size_t from = t.m.events.size();
        c.cause(t);
        const SpeakerReport &r = t.spk.report();
        if (r.stopReason != c.why || t.spk.level() != 0) std::printf("  %s: stopped %s level %u\n", c.name, reasonName(r.stopReason), t.spk.level());
        CHECK(!t.spk.active() && r.stopReason == c.why);
        CHECK(t.spk.level() == 0 && t.spk.ceiling() == 0x2f && t.spk.volumeStep() == 0x2f && t.spk.output().sampleLevel <= 48);
        CHECK(r.resets == 1 && r.resetEvents == 1 && r.lastReset == c.why && r.level == 0 && r.ceilingStep == 0x2f);
        CHECK(t.m.unsafeFrames == 0);   // nothing louder than the level it played at, to the last frame
        if (c.why != StopReason::Detach) {
            // The stop path all the same: mute first, then PS3; the reset itself wrote nothing.
            CHECK(t.nextPeripheralWrite(from) == t.find('P', Rt1320::kFu21Mute1, 1, from) || c.why == StopReason::Control);
            CHECK(t.find('P', Rt1320::kFu21Mute1, 1, from) < t.find('P', Rt1320::kPde23Request, Rt1320::kPs3, from));
            CHECK(t.speakerOff());
        }
        // No raise while the fault stands; the next start is at level 0's -30 dB.
        t.m.nakAddress = UINT32_MAX;
        t.m.outIocLostAtUs = UINT64_MAX;
        t.idle(Level::kRaiseIntervalUs);
        CHECK(r.verifyPending == c.fault);
        if (c.fault) CHECK(t.spk.raiseCeiling(1) == CeilingResult::FaultPending && t.spk.level() == 0);
        if (c.why == StopReason::Detach) continue;   // gone until the bus brings it back and re-initialises it
        t.allow(0);
        t.m.maxPlayedDb = -1000;
        t.m.maxPlayedPeak = 0;
        CHECK(t.spk.clearFault() == c.fault);   // a fault latched: the administrator's clear comes first
        CHECK(t.spk.startEngine() == SpeakerStatus::Running && t.volumeInPart() == 0x2f && !r.verifyPending);
        t.fillLoud();
        t.play(200 * 1000);
        CHECK(t.m.unsafeFrames == 0 && t.m.maxPlayedDb == -30.0 && t.m.maxPlayedPeak == Level::samplePeak(0));
        // Verified again: the owner may raise.
        CHECK(t.spk.raiseCeiling(1) == CeilingResult::Raised && t.spk.level() == 1);
        t.spk.stop(StopReason::Request);
    }
}

TEST(a_failed_start_and_an_idle_detach_reset_it_too) {
    A7 t;
    t.bringUp();
    t.raiseTo(44);
    t.m.nakAddress = Rt1320::kPde23Request;
    // The start's one PS0 request is the stream's (the preset's PS0 phase was the init's).
    CHECK(t.spk.startEngine() == SpeakerStatus::PowerUp && t.spk.report().stopReason == StopReason::StartFailed);
    CHECK(t.spk.level() == 0 && t.spk.report().lastReset == StopReason::StartFailed && t.spk.report().resets == 1);
    CHECK(t.m.playedFrames == 0);
    // Idle, raised, and the part drops off the bus: it comes back from reset, and so does the ceiling.
    A7 u;
    u.bringUp();
    u.raiseTo(44);
    const unsigned commands = u.m.commandCount;
    u.spk.powerOff(StopReason::Shutdown);
    CHECK(u.spk.level() == 0 && u.spk.report().lastReset == StopReason::Shutdown && u.m.commandCount == commands);
    A7 v;
    v.bringUp();
    v.raiseTo(44);
    v.m.detachAtUs = v.m.clock + 1000;
    v.idle(50 * 1000);
    v.x.pump();
    CHECK(v.spk.level() == 0 && v.spk.report().lastReset == StopReason::Detach && v.spk.report().resets == 1);
    CHECK(v.spk.report().verifyPending);   // and the table is read back before the next start
}

TEST(a_plain_stop_keeps_the_level) {
    A7 t;
    t.bringUp();
    t.raiseTo(12);
    for (unsigned i = 0; i < 3; ++i) {
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        t.fillLoud();
        t.play(100 * 1000);
        t.spk.stop(StopReason::Request);
        CHECK(t.spk.level() == 12 && t.spk.output().sampleLevel == 12);
    }
    CHECK(t.spk.report().resetEvents == 0 && t.m.unsafeFrames == 0 && t.listener.stops.empty());
    CHECK(t.m.maxPlayedPeak <= Level::samplePeak(12) && t.m.maxPlayedPeak > Level::samplePeak(11));
}

TEST(lowering_is_free_and_brings_the_volume_down_at_once) {
    A7 t;
    t.bringUp();
    CHECK(t.raiseTo(60) == 15 && t.spk.ceiling() == 0x43);
    CHECK(t.spk.startEngine() == SpeakerStatus::Running);
    CHECK(t.spk.setVolume(0x43) == ControlResult::Applied && t.volumeInPart() == 0x43);
    t.fillLoud();
    t.play(100 * 1000);
    // Straight after a raise, with no wait: lowering has no interval.
    t.m.events.clear();
    CHECK(t.spk.lowerCeiling(50) == CeilingResult::Lowered && t.spk.level() == 50 && t.spk.ceiling() == 0x39);
    CHECK(t.spk.volumeStep() == 0x39 && t.volumeInPart() == 0x39 && t.spk.report().volumeRead[1] == Rt1320::fu21Value(0x39));
    CHECK(t.find('P', kVolL) != SIZE_MAX && t.find('P', kVolR) != SIZE_MAX);
    CHECK(t.spk.lowerCeiling(51) == CeilingResult::NotLower && t.spk.lowerCeiling(50) == CeilingResult::Unchanged);
    CHECK(t.spk.level() == 50 && t.spk.streaming());
    // A volume already under the new ceiling is left alone: no write.
    CHECK(t.spk.setVolume(0x20) == ControlResult::Applied);
    t.m.events.clear();
    CHECK(t.spk.lowerCeiling(45) == CeilingResult::Lowered && t.spk.volumeStep() == 0x20 && t.m.events.empty());
    CHECK(t.spk.lowerCeiling(0) == CeilingResult::Lowered && t.spk.level() == 0 && t.spk.output().sampleLevel <= 60);
    CHECK(t.spk.report().lowers == 3 && t.spk.report().resetEvents == 0);
    t.spk.stop(StopReason::Request);
    // The FU21 write of a lowered ceiling fails: the stop path, and level 0.
    A7 u;
    u.bringUp();
    u.raiseTo(60);
    CHECK(u.spk.startEngine() == SpeakerStatus::Running && u.spk.setVolume(0x43) == ControlResult::Applied);
    u.m.nakAddress = kVolL;
    CHECK(u.spk.lowerCeiling(50) == CeilingResult::Failed);
    CHECK(!u.spk.active() && u.spk.level() == 0 && u.spk.report().stopReason == StopReason::Control && u.speakerOff());
}

// The tone starts at the ceiling in force, not at the control's volume: a ceiling
// lowered while it plays is written to the part at once, as for the engine.
TEST(lowering_during_a_tone_brings_fu21_down_at_once) {
    A7 t;
    t.bringUp();
    CHECK(t.raiseTo(60) == 15 && t.spk.ceiling() == 0x43);
    CHECK(t.spk.start() == SpeakerStatus::Running && t.volumeInPart() == 0x43);
    t.idle(100 * 1000);
    CHECK(t.m.playedFrames > 0 && t.m.maxPlayedDb == -15.0);
    t.m.events.clear();
    CHECK(t.spk.lowerCeiling(0) == CeilingResult::Lowered && t.spk.ceiling() == 0x2f && t.spk.streaming());
    CHECK(t.find('P', kVolL) != SIZE_MAX && t.find('P', kVolR) != SIZE_MAX && t.volumeInPart() == 0x2f);
    CHECK(t.spk.report().volumeRead[1] == Rt1320::fu21Value(0x2f));
    const unsigned played = t.m.playedFrames;
    t.m.maxPlayedDb = -1000;
    t.idle(200 * 1000);
    CHECK(t.m.playedFrames > played && t.m.maxPlayedDb == -30.0);
    t.spk.stop(StopReason::Request);
    CHECK(t.speakerOff());
}

// A ceiling lowered at any message of a volume write wins: FU21 in the part ends
// at the new ceiling, as the control and the report say, and the stream goes on.
TEST(a_ceiling_lowered_during_a_volume_write_wins) {
    unsigned swept = 0;
    for (unsigned target = 1; target < 60; ++target) {
        A7 t;
        t.bringUp();
        t.raiseTo(60);
        CHECK(t.spk.startEngine() == SpeakerStatus::Running);
        const unsigned c0 = t.m.commandCount;
        bool fired = false;
        CeilingResult lowered = CeilingResult::None;
        t.x.betweenMessages = [&] {
            if (fired || t.m.commandCount - c0 < target) return;
            fired = true;
            lowered = t.spk.lowerCeiling(0);
        };
        const ControlResult res = t.spk.setVolume(0x43);
        t.x.betweenMessages = nullptr;
        if (!fired) break;
        ++swept;
        auto inPart = [&](uint32_t reg) { return uint16_t(t.m.part.reg(Rt1320::mbq(reg)) << 8 | t.m.part.reg(reg)); };
        const uint16_t low = Rt1320::fu21Value(0x2f);
        const bool ok = lowered == CeilingResult::Lowered && res == ControlResult::Applied && t.spk.streaming() &&
                        inPart(kVolL) == low && inPart(kVolR) == low && t.spk.volumeStep() == 0x2f &&
                        t.spk.report().volumeRead[0] == low && t.spk.report().volumeRead[1] == low;
        CHECK(ok);
        if (!ok) {
            std::printf("  lowered after %u commands: %s/%s part %#x/%#x streaming %d\n", target, ceilingResultName(lowered),
                        resultName(res), inPart(kVolL), inPart(kVolR), t.spk.streaming());
            break;
        }
        t.spk.stop(StopReason::Request);
    }
    CHECK(swept >= 8);
}

// The rules against an independent count of them: a long run of random requests,
// volumes, starts and stops. The level is what the rules give, FU21 in the part
// is never above its ceiling, and nothing plays above the level in force.
TEST(random_requests_never_pass_the_rules) {
    A7 t;
    t.bringUp();
    uint32_t lcg = 12345;
    auto next = [&](uint32_t n) {
        lcg = lcg * 1664525u + 1013904223u;
        return (lcg >> 8) % n;
    };
    unsigned level = 0, raises = 0;
    bool raised = false;
    uint64_t lastRaise = 0;
    unsigned top = 0;
    for (unsigned i = 0; i < 2500; ++i) {
        switch (next(6)) {
        case 0: {   // a raise of 0..6 levels
            const unsigned units = next(7);
            const bool ok = units >= 1 && units <= 4 && level < 74 && (!raised || t.m.clock - lastRaise >= 10 * 1000 * 1000);
            const CeilingResult res = t.spk.raiseCeiling(units);
            CHECK((res == CeilingResult::Raised) == ok);
            if (ok) {
                level = level + units > 74 ? 74 : level + units;
                raised = true;
                lastRaise = t.m.clock;
                ++raises;
                t.allow(level);
            }
            break;
        }
        case 1:   // a lower, with no stream (frames already written keep the gain they were written at)
            if (!t.spk.active() && level && next(8) == 0) {
                const unsigned to = level - 1 - next(level < 12 ? level : 12);
                CHECK(t.spk.lowerCeiling(to) == CeilingResult::Lowered);
                level = to;
                t.allow(level);
            }
            break;
        case 2: {   // a volume request anywhere in and above the range
            const unsigned step = next(0x60);
            const ControlResult res = t.spk.setVolume(step);
            CHECK((res == ControlResult::OutOfRange) == (step > 0x2f + (level > 40 ? level - 40 : 0)));
            break;
        }
        case 3:
            if (!t.spk.active()) {
                CHECK(t.spk.startEngine() == SpeakerStatus::Running);
                t.fillLoud();
            }
            break;
        case 4:
            if (t.spk.active()) t.spk.stop(StopReason::Request);
            break;
        default:
            if (t.spk.active()) {
                t.fillLoud();
                t.play(30 * 1000 + next(4) * 250 * 1000);
            } else {
                t.idle(1000 * 1000 * (1 + next(12)));
            }
        }
        top = level > top ? level : top;
        CHECK(t.spk.level() == level && t.spk.volumeStep() <= t.spk.ceiling());
        if (t.spk.active()) CHECK(t.volumeInPart() <= t.spk.ceiling());
    }
    CHECK(top == Level::kMax && t.m.maxPlayedDb > -30.0);   // the run reached the FU21 half of the range
    CHECK(raises > 20 && t.spk.report().raises == raises && t.m.playedFrames > 100000 && t.m.unsafeFrames == 0);
}

int main() { return Check::run(); }
