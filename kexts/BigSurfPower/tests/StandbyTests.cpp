#include "../Standby.hpp"
#include "../IdlePolicy.hpp"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <limits>
#include <initializer_list>

using namespace bsp::standby;

static Snapshot sample(uint64_t now, uint64_t seed) {
    Snapshot s {};
    s.timeNS = now;
    s.packageValid = true;
    s.package[0] = seed + 10;
    s.package[1] = seed + 20;
    s.package[2] = seed + 30;
    s.coreValidMask = 0xff;
    for (unsigned i = 0; i < StandbyCPUs; ++i) {
        s.coreC6[i] = seed + 40 + i;
        s.coreC7[i] = seed + 60 + i;
    }
    s.slpS0Valid = true;
    s.slpS0Ticks = uint32_t(seed + 40);
    s.blockersValid = true;
    for (unsigned i = 0; i < BlockerCount; ++i) s.blockers[i] = uint32_t(seed + i);
    s.lpmLiveValid = true;
    for (unsigned i = 0; i < LpmStatusWords; ++i) s.lpmLive[i] = uint32_t(seed + 100 + i);
    s.energyValid = true;
    s.energyUnit = uint64_t(14) << 8;
    s.packageEnergy = uint32_t(seed + 200);
    s.observation.displayValid = true;
    s.observation.displayState = 4;
    s.observation.displayOn = true;
    s.observation.clamshellValid = true;
    s.observation.clamshellClosed = false;
    s.observation.powerKeyValid = true;
    s.observation.powerKeyCount = uint32_t(seed + 300);
    return s;
}

static void transitionsAndArming() {
    Controller c;
    const Snapshot a = sample(1000, 1), b = sample(2000, 2);
    assert(c.state() == State::Active && !c.policy().armed);
    assert(c.begin(Trigger::Explicit, a) == Result::Disarmed);
    assert(!c.hasReport());

    assert(c.arm(5000, 0) == Result::Accepted);
    const uint64_t generation = c.policy().generation;
    assert(generation == 1 && c.policy().armed && c.policy().maxIntervalNS == 5000);
    assert(c.begin(Trigger::Display, a) == Result::TriggerDisabled);
    assert(c.state() == State::Active);
    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    const uint64_t id = c.interval();
    assert(id == 1 && c.state() == State::Entering && c.deadlineNS() == 6000);
    assert(c.begin(Trigger::Explicit, a) == Result::Duplicate);
    Snapshot quiesced = sample(1200, 9);
    assert(c.replaceEntry(id + 1, quiesced) == Result::Stale);
    assert(c.replaceEntry(id, quiesced) == Result::Accepted && c.deadlineNS() == 6000);
    assert(c.commit(id) == Result::Accepted && c.state() == State::Standby);
    assert(c.commit(id) == Result::Duplicate);
    assert(c.exit(id + 1, Trigger::Explicit, WakeCause::Explicit, b) == Result::Stale);
    assert(c.exit(id, Trigger::Explicit, WakeCause::Explicit, b) == Result::Completed);
    assert(c.state() == State::Active && c.hasReport());
    assert(c.report().generation == generation && c.report().interval == id);
    assert(c.report().startedNS == quiesced.timeNS && c.report().deadlineNS == 6000);
    assert(c.report().outcome == Outcome::Completed && c.reportSequence() == 1);
    assert(c.exit(id, Trigger::Explicit, WakeCause::Explicit, b) == Result::Duplicate);
    assert(c.reportSequence() == 1);
    assert(c.exit(0, Trigger::Explicit, WakeCause::Explicit, b) == Result::Illegal);
}

static void passiveGating() {
    Controller c;
    Snapshot a = sample(100, 0), b = sample(200, 1);
    assert(c.arm(1000, triggerBit(Trigger::Clamshell)) == Result::Accepted);
    assert(c.begin(Trigger::Display, a) == Result::TriggerDisabled);
    assert(c.begin(Trigger::PowerKey, a) == Result::TriggerDisabled);
    assert(c.begin(Trigger::Clamshell, a) == Result::Accepted);
    const uint64_t id = c.interval();
    assert(c.commit(id) == Result::Accepted);
    assert(c.exit(id, Trigger::Clamshell, WakeCause::Clamshell, b) == Result::Completed);
    assert(c.report().entryReason == Trigger::Clamshell);
    assert(c.report().wakeCause == WakeCause::Clamshell);
}

static void timeoutCancelFailureAndDisarm() {
    Controller c;
    Snapshot a = sample(100, 10), b = sample(1100, 20);
    assert(c.arm(1000, 0) == Result::Accepted);
    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    uint64_t id = c.interval();
    assert(!c.due(1099) && c.due(1100));
    assert(c.timeout(id, b) == Result::Aborted);
    assert(c.report().outcome == Outcome::TimedOut && c.report().exitReason == Trigger::Timeout);
    const uint64_t sequence = c.reportSequence();
    assert(c.timeout(id, b) == Result::Duplicate && c.reportSequence() == sequence);

    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    id = c.interval();
    assert(c.cancel(id, b) == Result::Aborted);
    assert(c.report().outcome == Outcome::Cancelled);

    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    id = c.interval();
    assert(c.fail(id, Failure::Snapshot, b) == Result::Aborted);
    assert(c.report().outcome == Outcome::Failed && c.report().failure == Failure::Snapshot);
    assert(c.state() == State::Active);

    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    id = c.interval();
    assert(c.commit(id) == Result::Accepted);
    assert(c.disarm(b) == Result::Aborted);
    assert(!c.policy().armed && c.report().outcome == Outcome::Disarmed);
    assert(c.cancel(id, b) == Result::Duplicate);
}

static void deltasAndOrdering() {
    Controller c;
    Snapshot a = sample(1000, 0), b = sample(3000, 0);
    a.package[0] = std::numeric_limits<uint64_t>::max() - 3;
    b.package[0] = 5;
    a.package[1] = 100; b.package[1] = 130;
    a.package[2] = 200; b.package[2] = 250;
    a.coreC6[0] = std::numeric_limits<uint64_t>::max() - 5; b.coreC6[0] = 7;
    a.coreC7[0] = 400; b.coreC7[0] = 460;
    a.slpS0Ticks = UINT32_MAX - 1; b.slpS0Ticks = 3;
    for (unsigned i = 0; i < BlockerCount; ++i) {
        a.blockers[i] = UINT32_MAX - i;
        b.blockers[i] = i + 2;
    }
    a.packageEnergy = UINT32_MAX - 9;
    b.packageEnergy = 10;
    // PP0 wraps; PP1 did not move; the platform counter reads 0 at both samples, as on a board that does not
    // feed it.
    a.domainEnergyRead = b.domainEnergyRead = 7;
    a.domainEnergy[0] = UINT32_MAX - 3; b.domainEnergy[0] = 16380;
    a.domainEnergy[1] = b.domainEnergy[1] = 5000;
    assert(c.arm(10000, 0) == Result::Accepted);
    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    const uint64_t id = c.interval();
    assert(c.commit(id) == Result::Accepted);
    assert(c.exit(id, Trigger::Explicit, WakeCause::None, b) == Result::Completed);
    const Report &r = c.report();
    assert(r.durationNS == 2000);
    assert(r.packageDelta[0].valid && r.packageDelta[0].value == 9);
    assert(r.packageDelta[1].value == 30 && r.packageDelta[2].value == 50);
    assert(r.coreC6Delta[0].valid && r.coreC6Delta[0].value == 13);
    assert(r.coreC7Delta[0].valid && r.coreC7Delta[0].value == 60);
    assert(r.coreC6Delta[7].valid && r.coreC7Delta[7].valid);
    assert(r.slpS0Delta.valid && r.slpS0Delta.value == 5);
    assert(r.slpS0US == 610);
    assert(r.blockerDelta[0].valid && r.blockerDelta[0].value == 3);
    assert(r.blockerDelta[96].valid && r.blockerDelta[96].value == 195);
    assert(r.blockerDelta[104].valid && r.blockerDelta[104].value == 211);
    assert(r.energy.valid && r.energy.rawDelta == 20 && r.energy.esu == 14);
    assert(r.energy.microjoules == 1220);
    assert(r.domainEnergy[0].valid && r.domainEnergy[0].rawDelta == 16384 && r.domainEnergy[0].microjoules == 1000000);
    assert(r.domainEnergy[1].valid && !r.domainEnergy[1].rawDelta && !r.domainEnergy[1].microjoules);
    assert(!r.domainEnergy[2].valid && !r.domainEnergy[2].microjoules);
    {
        // The platform counter raises #GP at one sample: no delta from the other sample's value. A counter that
        // wrapped to exactly 0 at one sample still counts. A unit that did not read invalidates every domain.
        Snapshot x = a, y = b;
        x.domainEnergy[2] = 100; y.domainEnergy[2] = 0; y.domainEnergyRead = 3;
        assert(!domainEnergyDelta(x, y, 2).valid && domainEnergyDelta(x, y, 0).valid);
        x.domainEnergy[1] = UINT32_MAX; y.domainEnergy[1] = 0;
        assert(domainEnergyDelta(x, y, 1).valid && domainEnergyDelta(x, y, 1).rawDelta == 1);
        y.energyValid = false;
        assert(!domainEnergyDelta(x, y, 0).valid && !energyDelta(x, y).valid);
    }
    assert(BlockerCount == 105);
    assert(blockerOffset(0) == 0x2004 && blockerOffset(53) == 0x20d8 && blockerOffset(54) == 0x20dc);
    assert(blockerOffset(61) == 0x20f8 && blockerOffset(62) == 0x2100);
    assert(blockerOffset(96) == 0x2188 && blockerOffset(97) == 0x218c && blockerOffset(104) == 0x21a8);
    for (unsigned i = 1; i < BlockerCount; ++i) assert(blockerOffset(i) > blockerOffset(i - 1));
    assert(StandbyPciFunctions == 22);
    assert(standbyPciSlot(0, 0x10, 0) >= 0 && standbyPciSlot(0, 0x10, 1) >= 0);  // THC0, THC1
    assert(standbyPciSlot(0, 0x14, 3) >= 0 && standbyPciSlot(0, 0x14, 7) >= 0 && standbyPciSlot(0, 0x0d, 2) >= 0);
    assert(standbyPciSlot(1, 0x14, 3) == -1 && standbyPciSlot(0, 0x1f, 5) == -1);
    for (unsigned i = 1; i < StandbyPciFunctions; ++i) {
        const unsigned prev = (unsigned(StandbyPciBdf[i - 1].device) << 3) | StandbyPciBdf[i - 1].function;
        const unsigned cur = (unsigned(StandbyPciBdf[i].device) << 3) | StandbyPciBdf[i].function;
        assert(cur > prev);
    }
}

// The interval readouts built from two samples (Standby.hpp addWakes, wakeVectorDelta, wakeCpuDelta,
// threadDelta, packageC0Delta), with the faults the processor and the kernel can produce: an MSR that raises
// #GP at one sample, counters that wrap, and a kernel that offers no interrupt statistics.
static void cStateAndWakeReadouts() {
    static_assert(wakeClass(0xdd) == WakeTimer && wakeClass(0xde) == WakeSignal && wakeClass(0xd7) == WakeSignal &&
                  wakeClass(0xd6) == WakeSignal && wakeClass(0xdf) == WakeOther && wakeClass(0xd0) == WakeOther &&
                  wakeClass(0xcf) == WakeDevice && wakeClass(0x20) == WakeDevice, "XNU local APIC vectors");
    Snapshot entry {}, exit {};
    entry.wakeValid = exit.wakeValid = true;
    // CPU 0 held 0xfffffffe timer wake-ups at the entry and took 5 more; the sample keeps the low 32 bits.
    uint64_t cpu0[WakeVectors] {}, cpu5[WakeVectors] {}, none[WakeVectors] {};
    cpu0[0xdd] = 0xfffffffeULL;
    addWakes(entry, 0, cpu0);
    addWakes(entry, 5, none);
    cpu0[0xdd] += 5; cpu0[0xde] = 7; cpu0[0x52] = 2;
    cpu5[0xdd] = (1ULL << 32) + 3; cpu5[0xd6] = 4; cpu5[0xd7] = 1; cpu5[0x52] = 9; cpu5[0xdf] = 6;
    addWakes(exit, 0, cpu0);
    addWakes(exit, 5, cpu5);
    addWakes(exit, StandbyCPUs, cpu5);  // a CPU number outside the sample changes nothing
    assert(wakeVectorDelta(entry, exit, 0xdd).valid && wakeVectorDelta(entry, exit, 0xdd).value == 8);
    assert(wakeVectorDelta(entry, exit, 0xde).value == 7 && wakeVectorDelta(entry, exit, 0x52).value == 11);
    assert(wakeVectorDelta(entry, exit, 0xd6).value == 4 && wakeVectorDelta(entry, exit, 0x21).value == 0);
    assert(wakeCpuDelta(entry, exit, 0, WakeTimer).value == 5 && wakeCpuDelta(entry, exit, 0, WakeSignal).value == 7);
    assert(wakeCpuDelta(entry, exit, 0, WakeDevice).value == 2 && wakeCpuDelta(entry, exit, 0, WakeOther).value == 0);
    assert(wakeCpuDelta(entry, exit, 5, WakeTimer).value == 3 && wakeCpuDelta(entry, exit, 5, WakeSignal).value == 5);
    assert(wakeCpuDelta(entry, exit, 5, WakeDevice).value == 9 && wakeCpuDelta(entry, exit, 5, WakeOther).value == 6);
    assert(wakeCpuDelta(entry, exit, 1, WakeTimer).value == 0);
    exit.wakeValid = false;  // the kernel's PM callbacks carry no InterruptStats
    assert(!wakeVectorDelta(entry, exit, 0xdd).valid && !wakeCpuDelta(entry, exit, 0, WakeTimer).valid);

    // CPU 2 read MPERF and the C1 counter at both samples, across a wrap of each; CPU 6's C1 read raised #GP
    // at the exit sample, so its mask bit is clear there and only its TSC difference is reported.
    entry.threadValidMask = 0x44; exit.threadValidMask = 0x04;
    entry.tsc[2] = 1000; exit.tsc[2] = 9000;
    entry.mperf[2] = std::numeric_limits<uint64_t>::max() - 9; exit.mperf[2] = 90;
    entry.coreC1[2] = std::numeric_limits<uint64_t>::max(); exit.coreC1[2] = 6999;
    entry.tsc[6] = 50; exit.tsc[6] = 850; entry.mperf[6] = 5; exit.mperf[6] = 700; exit.coreC1[6] = 0;
    const auto two = threadDelta(entry, exit, 2), six = threadDelta(entry, exit, 6), seven = threadDelta(entry, exit, 7);
    assert(two.valid && two.tsc == 8000 && two.mperf == 100 && two.c1 == 7000);
    assert(!six.valid && six.tsc == 800 && !six.mperf && !six.c1);
    assert(!seven.valid && !seven.tsc);

    // MSR 0x659 read at both samples; 0x65a faulted at the entry; 0x65b is not implemented.
    entry.packageC0Read = 0x3; exit.packageC0Read = 0x7;
    entry.packageC0[1] = std::numeric_limits<uint64_t>::max() - 1; exit.packageC0[1] = 40;
    entry.packageC0[2] = 0; exit.packageC0[2] = 500;
    assert(packageC0Delta(entry, exit, 1).valid && packageC0Delta(entry, exit, 1).value == 42);
    assert(!packageC0Delta(entry, exit, 2).valid && !packageC0Delta(entry, exit, 2).value);
    assert(!packageC0Delta(entry, exit, 3).valid);
}

// The live and standby paths sample the same four C0 MSRs. A #GP on the graphics
// counter must preserve the independent CPU and overlap readings, including valid zeros.
static void packageC0Reads() {
    struct Msr {
        unsigned reads = 0;
        bool read(uint32_t msr, uint64_t &ticks) {
            assert(msr == 0x658 + reads++);
            if (msr == 0x65a) return false;
            ticks = msr == 0x659 ? 0 : UINT64_C(0x100000000) + msr;
            return true;
        }
    } io;
    uint64_t ticks[PackageC0Counters] {};
    assert(readPackageCounters(io, PackageC0MSR, ticks) == 0xb && io.reads == 4);
    assert(ticks[0] == UINT64_C(0x100000658) && ticks[1] == 0 && ticks[3] == UINT64_C(0x10000065b));
}

static void observationsAndFirstFlip() {
    Controller c;
    Snapshot a = sample(1000, 0), b = sample(2000, 1);
    a.flip.valid = b.flip.valid = true;
    a.flip.generation = 7;
    a.flip.published = true;
    b.flip = a.flip;
    assert(c.arm(5000, triggerBit(Trigger::PowerKey)) == Result::Accepted);
    assert(c.begin(Trigger::PowerKey, a) == Result::Accepted);
    uint64_t id = c.interval();
    assert(c.commit(id) == Result::Accepted);
    assert(c.exit(id, Trigger::PowerKey, WakeCause::PowerKey, b) == Result::Completed);
    assert(!c.report().firstFlip.valid);
    assert(c.report().entry.observation.displayOn && !c.report().entry.observation.clamshellClosed);
    assert(c.report().wakeCause == WakeCause::PowerKey);

    a.flip.generation = 8;
    a.flip.published = false;
    b.flip.generation = 9;
    b.flip.published = true;
    b.flip.rc = -6;
    b.flip.microseconds = 4321;
    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    id = c.interval();
    assert(c.commit(id) == Result::Accepted);
    assert(c.exit(id, Trigger::Explicit, WakeCause::Display, b) == Result::Completed);
    assert(c.report().firstFlip.valid && c.report().firstFlip.microseconds == 4321);
    assert(c.report().firstFlip.rc == -6 && c.report().firstFlip.generation == 9);
}

static void runtimeBackendPublicationRaces() {
    Snapshot a = sample(100, 10), b = sample(1200, 20);
    bsp::IdleLifecycle lifecycle;
    assert(lifecycle.publishIdle());
    const uint32_t generation = lifecycle.generation;

    // Preliminary eligibility is not readiness: notifier failure never opens either controller or admission state.
    bsp::RuntimeDeepBackend notifierFailure;
    Controller unavailable;
    bsp::RuntimeDeepAdmission unavailableGate;
    assert(!notifierFailure.publish(true, false, true));
    assert(!notifierFailure.permits(generation, generation, lifecycle.valid(generation)));
    assert(!unavailable.policy().armed && unavailableGate.current() == bsp::RuntimeDeepAdmission::Disarmed);

    // An arm that arrives before final publication fails closed even when initialization publishes immediately after it.
    bsp::RuntimeDeepBackend publishing;
    Controller early;
    bsp::RuntimeDeepAdmission earlyGate;
    assert(!publishing.permits(generation, generation, lifecycle.valid(generation)));
    assert(!early.policy().armed && earlyGate.current() == bsp::RuntimeDeepAdmission::Disarmed);
    assert(publishing.publish(true, true, true));

    // Readiness loss after controller publication rolls the partial arm back before admission becomes visible.
    assert(early.arm(1000, 0) == Result::Accepted);
    publishing.revoke();
    if (!publishing.permits(generation, generation, lifecycle.valid(generation)))
        assert(early.disarm(a) == Result::Accepted);
    assert(!early.policy().armed && earlyGate.current() == bsp::RuntimeDeepAdmission::Disarmed);

    // The post-admission readiness recheck also closes a gate published just before notifier loss.
    bsp::RuntimeDeepBackend postAdmission;
    Controller partial;
    bsp::RuntimeDeepAdmission partialGate;
    assert(postAdmission.publish(true, true, true));
    assert(partial.arm(1000, 0) == Result::Accepted);
    assert(partialGate.arm(generation, generation,
                           postAdmission.permits(generation, generation, lifecycle.valid(generation))));
    postAdmission.revoke();
    assert(!postAdmission.permits(generation, generation, lifecycle.valid(generation)));
    assert(partialGate.beginClose() && partialGate.finishClose(true));
    assert(partial.disarm(a) == Result::Accepted);
    assert(!partial.policy().armed && partialGate.current() == bsp::RuntimeDeepAdmission::Disarmed);

    // Enter rechecks the same final-ready contract; loss produces one lifecycle failure and disarms the policy.
    bsp::RuntimeDeepBackend enterBackend;
    Controller enter;
    bsp::RuntimeDeepAdmission enterGate;
    assert(enterBackend.publish(true, true, true));
    assert(enter.arm(1000, 0) == Result::Accepted);
    assert(enterGate.arm(generation, generation,
                         enterBackend.permits(generation, generation, lifecycle.valid(generation))));
    assert(enter.begin(Trigger::Explicit, a) == Result::Accepted);
    const uint64_t interval = enter.interval();
    enterBackend.revoke();
    assert(!enterBackend.permits(generation, generation, lifecycle.valid(generation)));
    assert(enterGate.beginClose() && enterGate.finishClose(true));
    assert(enter.fail(interval, Failure::Lifecycle, b) == Result::Aborted);
    assert(enter.disarm(b) == Result::Accepted);
    assert(!enter.policy().armed && enter.state() == State::Active && enter.reportSequence() == 1);
    assert(enterGate.current() == bsp::RuntimeDeepAdmission::Disarmed && enterGate.inFlightCount() == 0);
}

static void runtimeAdmissionRollbackAndSleep() {
    Snapshot a = sample(100, 10), b = sample(1200, 20);

    // Entry-snapshot failure uses the same close-before-report order as every accepted-begin rollback.
    bsp::IdleLifecycle lifecycle;
    assert(lifecycle.publishIdle());
    const uint32_t generation = lifecycle.generation;
    bsp::RuntimeDeepAdmission gate;
    Controller snapshotFailure;
    assert(gate.arm(generation, generation, lifecycle.valid(generation)));
    assert(snapshotFailure.arm(1000, 0) == Result::Accepted);
    assert(snapshotFailure.begin(Trigger::Explicit, a) == Result::Accepted);
    const uint64_t failedInterval = snapshotFailure.interval();
    assert(gate.beginClose() && gate.finishClose(false) && gate.quiesced());
    assert(snapshotFailure.fail(failedInterval, Failure::Snapshot, b) == Result::Aborted);
    assert(snapshotFailure.reportSequence() == 1 && snapshotFailure.report().failure == Failure::Snapshot);

    // Will-sleep closes an armed gate without fabricating an interval report, then lifecycle teardown becomes safe.
    assert(gate.beginClose() && gate.finishClose(true));
    assert(snapshotFailure.disarm(b) == Result::Accepted && snapshotFailure.reportSequence() == 1);
    assert(gate.current() == bsp::RuntimeDeepAdmission::Disarmed && gate.inFlightCount() == 0);
    assert(lifecycle.suspend() && !lifecycle.valid(generation));

    // An active callback is counted before close. The rendezvous-equivalent leave must happen before final disarm.
    bsp::IdleLifecycle activeLifecycle;
    assert(activeLifecycle.publishIdle());
    const uint32_t activeGeneration = activeLifecycle.generation;
    bsp::RuntimeDeepAdmission activeGate;
    Controller active;
    assert(activeGate.arm(activeGeneration, activeGeneration, activeLifecycle.valid(activeGeneration)));
    assert(active.arm(1000, 0) == Result::Accepted && active.begin(Trigger::Explicit, a) == Result::Accepted);
    const uint64_t activeInterval = active.interval();
    assert(activeGate.activate(activeGeneration, activeGeneration, activeLifecycle.valid(activeGeneration)));
    assert(active.commit(activeInterval) == Result::Accepted);
    auto callback = activeGate.beginEntry(activeGeneration);
    assert(activeGate.commitEntry(callback) && activeGate.inFlightCount() == 1);
    assert(activeGate.beginClose() && activeGate.current() == bsp::RuntimeDeepAdmission::Closing);
    activeGate.leave(callback);
    assert(activeGate.finishClose(true) && activeGate.inFlightCount() == 0);
    assert(active.fail(activeInterval, Failure::Lifecycle, b) == Result::Aborted);
    assert(active.disarm(b) == Result::Accepted && active.reportSequence() == 1);
    assert(activeLifecycle.suspend() && activeGate.entryAfterCloseCount() == 0);

    // The command gate may serialize timeout or explicit exit first; only the winner publishes a terminal report.
    for (bool timeoutFirst : {false, true}) {
        bsp::IdleLifecycle raceLifecycle;
        assert(raceLifecycle.publishIdle());
        bsp::RuntimeDeepAdmission raceGate;
        Controller race;
        assert(raceGate.arm(raceLifecycle.generation, raceLifecycle.generation,
                            raceLifecycle.valid(raceLifecycle.generation)));
        assert(race.arm(1000, 0) == Result::Accepted && race.begin(Trigger::Explicit, a) == Result::Accepted);
        const uint64_t id = race.interval();
        assert(raceGate.activate(raceLifecycle.generation, raceLifecycle.generation,
                                 raceLifecycle.valid(raceLifecycle.generation)));
        assert(race.commit(id) == Result::Accepted);
        assert(raceGate.beginClose() && raceGate.finishClose(false));
        if (timeoutFirst) {
            assert(race.timeout(id, b) == Result::Aborted);
            assert(race.exit(id, Trigger::Explicit, WakeCause::Explicit, b) == Result::Duplicate);
        } else {
            assert(race.exit(id, Trigger::Explicit, WakeCause::Explicit, b) == Result::Completed);
            assert(race.timeout(id, b) == Result::Duplicate);
        }
        assert(race.reportSequence() == 1 && raceGate.quiesced());
    }
}

static void commandValidationAndSerializedInterleave() {
    Command command {};
    assert(parseCommand("arm 3000 5", 10, command));
    assert(command.kind == CommandKind::Arm && command.durationMS == 3000 && command.triggerMask == 5);
    assert(parseCommand("enter", 5, command) && command.kind == CommandKind::Enter);
    assert(parseCommand("exit 42", 7, command) && command.interval == 42);
    assert(parseCommand("cancel 9", 8, command) && command.interval == 9);
    assert(parseCommand("inactive", 8, command) && command.kind == CommandKind::Inactive);
    const char nulTerminated[] = "enter";
    assert(parseCommand(nulTerminated, sizeof(nulTerminated), command) && command.kind == CommandKind::Enter);
    assert(!parseCommand("arm 0 0", 7, command));
    assert(!parseCommand("arm 3001 8", 10, command));
    assert(!parseCommand("exit", 4, command));
    assert(!parseCommand("sleep", 5, command));

    Controller c;
    Snapshot a = sample(10, 0), b = sample(20, 1);
    assert(c.arm(1000, 0) == Result::Accepted);
    // The production IOCommandGate can order either request first. Both legal orders leave one interval and one report.
    assert(c.begin(Trigger::Explicit, a) == Result::Accepted);
    const uint64_t id = c.interval();
    assert(c.exit(id, Trigger::Explicit, WakeCause::Explicit, b) == Result::Completed);
    assert(c.commit(id) == Result::Duplicate);
    assert(c.reportSequence() == 1 && c.state() == State::Active);
}

// Interval tuning summaries (0xe2 auto-demotion hold, HWP Saver transition and -bsp-telemetry pause, #1041)
// carried on the exit Snapshot into Report::exit across completed and aborted intervals, and popcount8/mode
// naming helpers.
static void intervalTuningSummaries() {
    static_assert(PkgCstConfigControlMSR == 0xe2 && CstDemoteMask == UINT64_C(0x7e000000), "0xe2 demotion bits 30:25");
    static_assert((UINT64_C(0x74008008) & ~CstDemoteMask) == UINT64_C(0x00008008), "Surface Lunar Lake 0xe2 clear");
    static_assert(popcount8(0) == 0 && popcount8(0x01) == 1 && popcount8(0x7f) == 7 &&
                  popcount8(0x80) == 1 && popcount8(0xff) == 8, "8-CPU mask counts");
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Off), "off") == 0);
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Performance), "performance") == 0);
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Balanced), "balanced") == 0);
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Saver), "saver") == 0);
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Static), "static") == 0);
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Stopped), "stopped") == 0);
    assert(std::strcmp(standbyHwpModeName(StandbyHwpMode::Standby), "standby") == 0);

    Controller c;
    Snapshot a = sample(1000, 1), b = sample(66000000000ULL, 2);
    // Surface Lunar Lake MSR_PKG_CST_CONFIG_CONTROL reading (BigSurfPowerEngine IORegistry property, 25G241):
    // 0x74008008 cleared to 0x00008008 across all 8 CPUs and restored on exit.
    b.cstDemote.active = true;
    b.cstDemote.validMask = 0xff;
    b.cstDemote.wroteMask = 0xff;
    b.cstDemote.clearedMask = 0xff;
    b.cstDemote.restoredMask = 0xff;
    b.cstDemote.faultMask = 0x00;
    b.cstDemote.cpu0Saved = 0x74008008ULL;
    b.cstDemote.cpu0Held = 0x00008008ULL;
    b.cstDemote.cpu4Saved = 0x74008008ULL;
    b.cstDemote.cpu4Held = 0x00008008ULL;
    b.standbyHwp.applied = true;
    b.standbyHwp.preMode = StandbyHwpMode::Performance;
    b.standbyHwp.standbyMode = StandbyHwpMode::Standby;
    b.standbyHwp.restoredMode = StandbyHwpMode::Performance;
    b.standbyHwp.cpu0Written = 0xc0001901ULL;
    b.standbyHwp.cpu4Written = 0xc0001501ULL;
    b.telemetryPause.paused = true;
    b.telemetryPause.skippedSamples = 1;
    b.uncoreLimit.active = true;
    b.uncoreLimit.readOk = true;
    b.uncoreLimit.wrote = true;
    b.uncoreLimit.restored = true;
    b.uncoreLimit.saved = 0x042cULL;
    b.uncoreLimit.held = 0x0408ULL;
    b.standbyEpb.active = true;
    b.standbyEpb.validMask = 0xff;
    b.standbyEpb.wroteMask = 0xff;
    b.standbyEpb.restoredMask = 0xff;
    b.standbyEpb.cpu0Saved = 6;
    b.standbyEpb.cpu0Held = 15;
    b.standbyEpb.cpu4Saved = 6;
    b.standbyEpb.cpu4Held = 15;

    assert(c.arm(70000000000ULL, triggerBit(Trigger::Display)) == Result::Accepted);
    assert(c.begin(Trigger::Display, a) == Result::Accepted);
    const uint64_t id = c.interval();
    assert(c.commit(id) == Result::Accepted);
    assert(c.exit(id, Trigger::Display, WakeCause::Display, b) == Result::Completed);
    const auto &r = c.report();
    assert(r.exit.cstDemote.active && r.exit.cstDemote.validMask == 0xff && r.exit.cstDemote.restoredMask == 0xff);
    assert(r.exit.cstDemote.cpu0Saved == 0x74008008ULL && r.exit.cstDemote.cpu0Held == 0x00008008ULL);
    assert(r.exit.cstDemote.cpu4Saved == 0x74008008ULL && r.exit.cstDemote.cpu4Held == 0x00008008ULL);
    assert(r.exit.standbyHwp.applied && r.exit.standbyHwp.standbyMode == StandbyHwpMode::Standby);
    assert(r.exit.standbyHwp.cpu0Written == 0xc0001901ULL && r.exit.standbyHwp.cpu4Written == 0xc0001501ULL);
    assert(r.exit.telemetryPause.paused && r.exit.telemetryPause.skippedSamples == 1);
    assert(r.exit.uncoreLimit.active && r.exit.uncoreLimit.readOk && r.exit.uncoreLimit.wrote &&
           r.exit.uncoreLimit.restored && !r.exit.uncoreLimit.fault &&
           r.exit.uncoreLimit.saved == 0x042cULL && r.exit.uncoreLimit.held == 0x0408ULL);
    assert(r.exit.standbyEpb.active && r.exit.standbyEpb.validMask == 0xff && r.exit.standbyEpb.wroteMask == 0xff &&
           r.exit.standbyEpb.restoredMask == 0xff && r.exit.standbyEpb.faultMask == 0 &&
           r.exit.standbyEpb.cpu0Saved == 6 && r.exit.standbyEpb.cpu0Held == 15 &&
           r.exit.standbyEpb.cpu4Saved == 6 && r.exit.standbyEpb.cpu4Held == 15);
}

// Production UncoreLimitHold (MSR 0x620) and StandbyEpbHold + holdStandbyCpuMsrs (MSR 0xe2 + MSR 0x1b0) with
// hardware #GP faults, signature/CPUID gating, already-clamped/powersave values, upper-bit preservation, and
// zero-extra-pass cross-CPU rendezvous piggybacking (#1041).
static void uncoreLimitAndStandbyEpbHolds() {
    struct SingleMsr {
        uint64_t value {};
        unsigned reads {}, writes {};
        unsigned failReadAt {}, failWriteAt {};
        bool read(uint32_t msr, uint64_t &out) {
            assert(msr == UncoreRatioLimitMSR);
            ++reads;
            if (reads == failReadAt) return false;
            out = value;
            return true;
        }
        bool write(uint32_t msr, uint64_t in) {
            assert(msr == UncoreRatioLimitMSR);
            ++writes;
            if (writes == failWriteAt) return false;
            value = in;
            return true;
        }
    };

    // Inactive release and non-Lunar Lake signature gate leave 0x620 untouched.
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        out.active = true;
        SingleMsr io {0x042c};
        releaseUncoreLimit(hold, out, io);
        assert(!out.active && io.reads == 0 && io.writes == 0);
        holdUncoreLimit(hold, false, io);
        assert(!hold.active && io.reads == 0 && io.writes == 0);
    }
    // Normal clamp on Lunar Lake firmware 0x042c -> 0x0408 (minRatio 4, maxRatio 0x2c, targetMax 8, high bits
    // preserved), double-hold idempotency, and exit restore.
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {UINT64_C(0xa50000000000042c)};
        holdUncoreLimit(hold, true, io);
        holdUncoreLimit(hold, true, io);
        assert(hold.active && hold.readOk && hold.wrote && !hold.fault);
        assert(io.reads == 2 && io.writes == 1 && io.value == UINT64_C(0xa500000000000408));
        releaseUncoreLimit(hold, out, io);
        assert(!hold.active && out.active && out.readOk && out.wrote && out.restored && !out.fault);
        assert(out.saved == UINT64_C(0xa50000000000042c) && out.held == UINT64_C(0xa500000000000408));
        assert(io.writes == 2 && io.value == UINT64_C(0xa50000000000042c));
    }
    // Firmware minRatio > UncoreStandbyMaxRatio (0x0a2c: minRatio 10 > 8, maxRatio 0x2c): clamps to minRatio (0x0a0a)
    // and never below firmware's floor.
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {0x0a2c};
        holdUncoreLimit(hold, true, io);
        assert(hold.active && hold.readOk && hold.wrote && !hold.fault && io.value == 0x0a0a);
        releaseUncoreLimit(hold, out, io);
        assert(out.active && out.readOk && out.wrote && out.restored && !out.fault &&
               out.saved == 0x0a2c && out.held == 0x0a0a && io.reads == 2 && io.writes == 2 && io.value == 0x0a2c);
    }
    // Out-of-range or pre-clamped ratios (minRatio == 0, maxRatio == targetMax, maxRatio < targetMax,
    // minRatio > maxRatio): 1 read, 0 writes, wrote == false, held == saved.
    for (uint64_t v : {UINT64_C(0x002c), UINT64_C(0x0408), UINT64_C(0x0404), UINT64_C(0x0a0a), UINT64_C(0x0c0a)}) {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {v};
        holdUncoreLimit(hold, true, io);
        releaseUncoreLimit(hold, out, io);
        assert(out.active && out.readOk && !out.wrote && !out.restored && !out.fault);
        assert(out.saved == v && out.held == v && io.reads == 1 && io.writes == 0);
    }
    // #GP faults on entry read, entry write, post-write readback (still restores on exit), and exit restore write.
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {0x042c};
        io.failReadAt = 1;
        holdUncoreLimit(hold, true, io);
        releaseUncoreLimit(hold, out, io);
        assert(out.active && !out.readOk && !out.wrote && !out.restored && out.fault && io.writes == 0);
    }
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {0x042c};
        io.failWriteAt = 1;
        holdUncoreLimit(hold, true, io);
        releaseUncoreLimit(hold, out, io);
        assert(out.active && out.readOk && !out.wrote && !out.restored && out.fault &&
               out.saved == 0x042c && out.held == 0 && io.writes == 1 && io.value == 0x042c);
    }
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {0x042c};
        io.failReadAt = 2;
        holdUncoreLimit(hold, true, io);
        assert(io.value == 0x0408);
        releaseUncoreLimit(hold, out, io);
        assert(out.active && out.readOk && out.wrote && out.restored && out.fault &&
               out.saved == 0x042c && out.held == 0 && io.writes == 2 && io.value == 0x042c);
    }
    {
        UncoreLimitHold hold {};
        UncoreLimitSummary out {};
        SingleMsr io {0x042c};
        io.failWriteAt = 2;
        holdUncoreLimit(hold, true, io);
        releaseUncoreLimit(hold, out, io);
        assert(out.active && out.readOk && out.wrote && !out.restored && out.fault && io.value == 0x0408);
    }

    // Piggybacked 0xe2 + 0x1b0 rendezvous: 0xe2 already cleared while 0x1b0 needs write still triggers apply & restore;
    // CPU without X86_FEATURE_EPB is untouched; upper bits of 0x1b0 are preserved; #GP faults tracked per CPU.
    struct CpuPairIo {
        uint64_t cst {0x00008008}, epb {UINT64_C(0xdeadbeef00000006)};
        unsigned cstReads {}, cstWrites {}, epbReads {}, epbWrites {};
        unsigned failEpbReadAt {}, failEpbWriteAt {};
        bool epbSupported {true};
        bool read(uint32_t msr, uint64_t &out) {
            if (msr == PkgCstConfigControlMSR) { ++cstReads; out = cst; return true; }
            assert(msr == EnergyPerfBiasMSR);
            ++epbReads;
            if (epbReads == failEpbReadAt) return false;
            out = epb;
            return true;
        }
        bool write(uint32_t msr, uint64_t in) {
            if (msr == PkgCstConfigControlMSR) { ++cstWrites; cst = in; return true; }
            assert(msr == EnergyPerfBiasMSR);
            ++epbWrites;
            if (epbWrites == failEpbWriteAt) return false;
            epb = in;
            return true;
        }
    };
    {
        CpuPairIo cpus[StandbyCPUs] {};
        cpus[1].epb = UINT64_C(0x10000000f);  // already ENERGY_PERF_BIAS_POWERSAVE (15): 1 read, 0 writes
        cpus[2].epbSupported = false;         // CPUID.06H:ECX[3] clear: 0 reads, 0 writes
        cpus[3].failEpbReadAt = 1;            // entry read #GP
        cpus[5].failEpbWriteAt = 1;           // entry write #GP
        cpus[6].failEpbReadAt = 2;            // post-write readback #GP: still restored on exit
        cpus[7].failEpbWriteAt = 2;           // exit restore #GP
        CstDemoteHold cst {};
        StandbyEpbHold epb {};
        unsigned savePasses = 0, applyPasses = 0, restorePasses = 0;
        holdStandbyCpuMsrs(
            cst, epb,
            [&] {
                ++savePasses;
                for (unsigned i = 0; i < StandbyCPUs; ++i) {
                    saveCstDemoteCpu(cst, i, cpus[i]);
                    saveStandbyEpbCpu(epb, i, cpus[i].epbSupported, cpus[i]);
                }
            },
            [&] {
                ++applyPasses;
                for (unsigned i = 0; i < StandbyCPUs; ++i) {
                    applyCstDemoteCpu(cst, i, cpus[i]);
                    applyStandbyEpbCpu(epb, i, cpus[i].epbSupported, cpus[i]);
                }
            });
        assert(savePasses == 1 && applyPasses == 1);
        for (unsigned i = 0; i < StandbyCPUs; ++i) assert(cpus[i].cstReads == 1 && cpus[i].cstWrites == 0);
        assert(cpus[0].epb == UINT64_C(0xdeadbeef0000000f) && cpus[4].epb == UINT64_C(0xdeadbeef0000000f));
        assert(cpus[1].epbReads == 1 && cpus[1].epbWrites == 0);
        assert(cpus[2].epbReads == 0 && cpus[2].epbWrites == 0);
        assert(cpus[6].epb == UINT64_C(0xdeadbeef0000000f));

        CstDemoteSummary cstOut {};
        StandbyEpbSummary epbOut {};
        releaseStandbyCpuMsrs(cst, cstOut, epb, epbOut, [&] {
            ++restorePasses;
            for (unsigned i = 0; i < StandbyCPUs; ++i) {
                restoreCstDemoteCpu(cst, i, cpus[i]);
                restoreStandbyEpbCpu(epb, i, cpus[i]);
            }
        });
        assert(restorePasses == 1 && cstOut.wroteMask == 0 && cstOut.restoredMask == 0);
        assert(epbOut.active);
        assert(epbOut.validMask == uint8_t((1U << 0) | (1U << 1) | (1U << 4) | (1U << 7)));
        assert(epbOut.wroteMask == uint8_t((1U << 0) | (1U << 4) | (1U << 6) | (1U << 7)));
        assert(epbOut.restoredMask == uint8_t((1U << 0) | (1U << 4) | (1U << 6)));
        assert(epbOut.faultMask == uint8_t((1U << 3) | (1U << 5) | (1U << 6) | (1U << 7)));
        assert(epbOut.cpu0Saved == UINT64_C(0xdeadbeef00000006) && epbOut.cpu0Held == UINT64_C(0xdeadbeef0000000f));
        assert(epbOut.cpu4Saved == UINT64_C(0xdeadbeef00000006) && epbOut.cpu4Held == UINT64_C(0xdeadbeef0000000f));
        assert(cpus[0].epb == UINT64_C(0xdeadbeef00000006) && cpus[6].epb == UINT64_C(0xdeadbeef00000006));

        // When both 0xe2 and 0x1b0 are already in their standby values, applyPass and restorePass are skipped (1 pass total).
        CpuPairIo clean[StandbyCPUs] {};
        for (auto &c : clean) c.epb = 15;
        savePasses = applyPasses = restorePasses = 0;
        holdStandbyCpuMsrs(
            cst, epb,
            [&] {
                ++savePasses;
                for (unsigned i = 0; i < StandbyCPUs; ++i) {
                    saveCstDemoteCpu(cst, i, clean[i]);
                    saveStandbyEpbCpu(epb, i, true, clean[i]);
                }
            },
            [&] { ++applyPasses; });
        releaseStandbyCpuMsrs(cst, cstOut, epb, epbOut, [&] { ++restorePasses; });
        assert(savePasses == 1 && applyPasses == 0 && restorePasses == 0);
        assert(epbOut.active && epbOut.validMask == 0xff && epbOut.wroteMask == 0 && epbOut.restoredMask == 0);
    }
}

int main() {
    transitionsAndArming();
    passiveGating();
    timeoutCancelFailureAndDisarm();
    deltasAndOrdering();
    cStateAndWakeReadouts();
    packageC0Reads();
    observationsAndFirstFlip();
    runtimeBackendPublicationRaces();
    runtimeAdmissionRollbackAndSleep();
    commandValidationAndSerializedInterleave();
    intervalTuningSummaries();
    uncoreLimitAndStandbyEpbHolds();
}
