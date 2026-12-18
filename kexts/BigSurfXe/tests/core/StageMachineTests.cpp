// SPDX-License-Identifier: MIT
// StageMachine: transition table, request queue, gates, guard, quarantine, R, stop/shutdown predicates.
#include "Harness.hpp"

#include <cstring>
#include <functional>

using namespace bsxe;
using namespace bsxe_test;

namespace {

enum class Kind { Idle, Running, Gated, Failed, Quarantined, Guarded, Released };

struct Built {
    const char *name;
    Kind kind;
    int highest;
    bool touched;
    int maxStage;
    std::function<void(Harness &)> build;
    bool held = false;  // Released while the device is still held (released before the handback)
};

void passTo(Harness &h, int n) { CHECK_EQ(h.request(n), 0); h.drainPass(); }

std::vector<Built> states() {
    return {
        {"idle0", Kind::Idle, 0, false, 6, [](Harness &h) { h.arm(); }},
        {"idle1", Kind::Idle, 1, false, 6, [](Harness &h) { h.arm(); passTo(h, 1); }},
        {"gated2", Kind::Gated, 2, true, 6, [](Harness &h) { h.arm(); passTo(h, 2); }},
        {"gated3", Kind::Gated, 3, true, 6, [](Harness &h) { h.arm(); passTo(h, 3); }},
        {"idle4", Kind::Idle, 4, true, 6, [](Harness &h) { h.arm(); passTo(h, 4); }},
        {"idle5", Kind::Idle, 5, true, 6, [](Harness &h) { h.arm(); passTo(h, 5); }},
        {"idle5-r", Kind::Idle, 5, true, 6, [](Harness &h) { h.arm(); passTo(h, 5); CHECK_EQ(h.rc6(), 0); h.drainPass(); }},
        {"queued", Kind::Running, 0, false, 6, [](Harness &h) { h.arm(); CHECK_EQ(h.request(3), 0); }},
        {"active2", Kind::Running, 1, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 1); CHECK_EQ(h.request(2), 0); CHECK(h.next().work == Work::ProbeStart); }},
        {"failed1", Kind::Failed, 0, false, 6, [](Harness &h) {
             h.arm(); CHECK_EQ(h.request(1), 0); h.drain([](const WorkItem &) { return -5; }); }},
        {"failed3", Kind::Failed, 2, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 2); CHECK_EQ(h.request(3), 0);
             auto w = h.next(); h.end(w, -60, EndKind::Returned); }},
        {"failed2-gate", Kind::Failed, 1, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 1); CHECK_EQ(h.request(2), 0);
             auto w = h.next(); CHECK(h.gate(w, 2, kRcPteHash) == GateOutcome::Park); }},
        {"failed-r", Kind::Failed, 5, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 5); CHECK_EQ(h.rc6(), 0);
             auto w = h.next(); h.end(w, -1, EndKind::Returned); }},
        {"quarantined", Kind::Quarantined, 2, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 2); CHECK_EQ(h.request(3), 0);
             auto w = h.next(); CHECK(h.fire(w.epoch) == Claim::Won); }},
        {"guarded", Kind::Guarded, 0, false, 6, [](Harness &h) { h.arm(6, "3:3004"); }},
        {"released", Kind::Released, 6, true, 6, [](Harness &h) { h.arm(); passTo(h, 6); }},
        {"released-abort", Kind::Released, 2, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 2); CHECK_EQ(h.request(99), 0); h.drainPass(); }},
        {"released-held", Kind::Released, 2, true, 6, [](Harness &h) {
             h.arm(); passTo(h, 2); Actions a; CHECK(h.m->release(ReleaseReason::Sleep, h.now, a)); h.perform(a); }, true},
        {"d0-idle0", Kind::Idle, 0, false, 1, [](Harness &h) { h.arm(1); }},
        {"d0-idle1", Kind::Idle, 1, false, 1, [](Harness &h) { h.arm(1); passTo(h, 1); }},
    };
}

// Expected errno, written from glue-plan.md §2.2 and PLAN.md D2/X6 (independent of the implementation).
int expectStage(const Built &b, int n) {
    if (b.kind == Kind::Released) return n == 99 && b.held ? 0 : kEPERM;  // agy review 4, F-02
    if (b.kind == Kind::Quarantined || b.kind == Kind::Guarded) return kEPERM;
    if (b.kind == Kind::Running) return kEBUSY;
    if (n == 99) return b.kind == Kind::Gated || b.kind == Kind::Failed || (b.kind == Kind::Idle && b.touched) ? 0 : kEINVAL;
    if (n < 1 || n > 6) return kEINVAL;
    if (b.kind == Kind::Failed) return kEINVAL;
    if (n <= b.highest || n > b.maxStage) return kEINVAL;
    return 0;
}
int expectRc6(const Built &b) {
    if (b.kind == Kind::Quarantined || b.kind == Kind::Guarded || b.kind == Kind::Released) return kEPERM;
    if (b.kind == Kind::Running) return kEBUSY;
    return b.kind == Kind::Idle && b.highest == 5 ? 0 : kEINVAL;
}
int expectClear(const Built &b) { return b.kind == Kind::Guarded ? 0 : kEINVAL; }

void transitionTable() {
    const int inputs[] = {-1, 0, 1, 2, 3, 4, 5, 6, 7, 98, 99, 100};
    for (const Built &b : states()) {
        {
            Harness h; b.build(h);
            CHECK_EQ(h.m->highest(), b.highest);
            CHECK_EQ(h.m->deviceHeld(), b.touched && (b.kind != Kind::Released || b.held));
            if (b.kind == Kind::Released) CHECK_EQ(h.state(), std::string(b.held ? "released-held" : "released"));
        }
        for (int n : inputs) {
            Harness h; b.build(h);
            size_t before = h.lines.size();
            int rc = h.request(n);
            if (rc != expectStage(b, n)) std::fprintf(stderr, "state %s request %d -> %d\n", b.name, n, rc);
            CHECK_EQ(rc, expectStage(b, n));
            if (rc) {  // every refusal logs ev=refused with the errno and the requested value
                CHECK_EQ(h.lines.size(), before + 1);
                CHECK(h.lastLineHas(" ev=refused rc=-"));
                CHECK(h.lastLineHas((" req=" + std::to_string(n)).c_str()));
            } else {
                CHECK(h.state().rfind("running:", 0) == 0);
            }
        }
        { Harness h; b.build(h); CHECK_EQ(h.rc6(), expectRc6(b)); }
        { Harness h; b.build(h); CHECK_EQ(h.clearGuard(), expectClear(b)); }
    }
}

void queueStopsAtFirstFailure() {
    Harness h;
    h.arm();
    CHECK_EQ(h.request(5), 0);
    CHECK_EQ(h.wakes, 1u);
    CHECK_EQ(h.state(), std::string("running:1"));
    std::vector<Work> seen;
    h.drain([&](const WorkItem &w) { seen.push_back(w.work); return w.stage == 3 ? -60 : 0; });
    CHECK(seen == (std::vector<Work>{Work::Stage1, Work::ProbeStart, Work::ResumeGate2}));
    CHECK_EQ(h.state(), std::string("failed:3:-60"));
    CHECK_EQ(h.summary(), std::string("s1=1 s2=1 s3=-60 s4=0 s5=0 s6=0 r=0"));
    CHECK_EQ(h.m->highest(), 2);
    CHECK_EQ(h.m->parkedGate(), 0);
    CHECK(h.next().work == Work::None);
    CHECK_EQ(h.request(6), kEINVAL);  // 6 after a failure is refused
    CHECK_EQ(h.request(4), kEINVAL);
    CHECK_EQ(h.request(99), 0);       // 99 is allowed
    auto w = h.next();
    CHECK(w.work == Work::AbortRelease);
    CHECK_EQ(w.stage, 6);
    CHECK(h.lastLineHas(" stage=6 ev=abort rc=0 gate=0 wdog-s=60"));
    h.end(w, 0, EndKind::Returned);
    CHECK_EQ(h.state(), std::string("released"));
    CHECK(h.lastLineHas(" ev=handback rc=1"));
    CHECK(h.nvram.empty());
    CHECK_EQ(h.nvramWrites, 2u);
    CHECK_EQ(h.m->guardWrites(), 2u);
    CHECK(h.m->canStop());
}

void gates() {
    // Abort from a gate releases the parked bsxe_gate.
    Harness h;
    h.arm();
    passTo(h, 3);
    CHECK_EQ(h.state(), std::string("gated:3"));
    CHECK_EQ(h.m->parkedGate(), 3);
    CHECK(!h.m->canStop());
    CHECK_EQ(h.request(99), 0);
    auto w = h.next();
    CHECK(w.work == Work::AbortAtGate);
    CHECK_EQ(h.m->parkedGate(), 0);
    CHECK(h.lastLineHas(" ev=abort rc=0 gate=3"));
    // A handback that fails (here -1016: jobs pending or MSI still live) quarantines instead of releasing: the
    // guard stays set, nothing is admitted and the kext cannot stop (agy review 3, finding A).
    h.end(w, kRcHandbackLive, EndKind::Returned);
    CHECK_EQ(h.state(), std::string("quarantined:0:0"));
    CHECK_EQ(h.m->result(6), kRcHandbackLive);
    CHECK(h.lastLineHas(" stage=6 ev=handback rc=-1016"));
    CHECK(!h.m->canStop());
    CHECK_EQ(h.request(1), kEPERM);
    CHECK_EQ(h.request(99), kEPERM);

    // Stage 2 must end at G2; stage 4 must not end at a gate.
    Harness g;
    g.arm();
    passTo(g, 1);
    CHECK_EQ(g.request(2), 0);
    auto w2 = g.next();
    g.end(w2, 0, EndKind::Returned);
    CHECK_EQ(g.state(), std::string("failed:2:-1010"));
    CHECK_EQ(g.m->parkedGate(), 0);

    Harness k;
    k.arm();
    passTo(k, 3);
    CHECK_EQ(k.request(4), 0);
    auto w4 = k.next();
    CHECK(w4.work == Work::ResumeGate3);
    k.end(w4, 0, EndKind::AtGate);
    CHECK_EQ(k.state(), std::string("failed:4:-1010"));
    CHECK_EQ(k.m->parkedGate(), 0);
    // end(AtGate) with a protocol rc on a gate stage does not leave a stale parked gate either.
    Harness e;
    e.arm();
    passTo(e, 1);
    CHECK_EQ(e.request(2), 0);
    auto we = e.next();
    e.end(we, kRcGateProtocol, EndKind::AtGate);
    CHECK_EQ(e.m->parkedGate(), 0);
    CHECK_EQ(e.request(99), 0);
    CHECK(e.next().work == Work::AbortRelease);

    // A glue pass check failing at the gate keeps xe parked, so abort goes through the gate.
    Harness p;
    p.arm();
    passTo(p, 1);
    CHECK_EQ(p.request(2), 0);
    auto wp = p.next();
    CHECK(p.gate(wp, 2, kRcPteHash) == GateOutcome::Park);
    CHECK_EQ(p.state(), std::string("failed:2:-1001"));
    CHECK_EQ(p.m->parkedGate(), 2);
    CHECK_EQ(p.m->result(2), kRcPteHash);
    CHECK(p.lastLineHas(" stage=2 ev=end rc=-1001"));
    CHECK(!p.m->canStop());
    CHECK_EQ(p.request(3), kEINVAL);
    CHECK_EQ(p.request(99), 0);
    auto wa = p.next();
    CHECK(wa.work == Work::AbortAtGate);
    CHECK_EQ(p.m->parkedGate(), 0);
    p.end(wa, 0, EndKind::Returned);
    CHECK_EQ(p.state(), std::string("released"));
    // Same at G3 after a GuC check failure.
    Harness p3;
    p3.arm();
    passTo(p3, 2);
    CHECK_EQ(p3.request(3), 0);
    auto w3 = p3.next();
    CHECK(p3.gate(w3, 3, -1012) == GateOutcome::Park);
    CHECK_EQ(p3.state(), std::string("failed:3:-1012"));
    CHECK_EQ(p3.m->parkedGate(), 3);

    // Wrong gate: G3 during stage 2. Protocol failure, xe unwinds now, a later abort is a plain release.
    Harness wg;
    wg.arm();
    passTo(wg, 1);
    CHECK_EQ(wg.request(3), 0);
    auto ww = wg.next();
    CHECK(wg.gate(ww, 3) == GateOutcome::Unwind);
    CHECK_EQ(wg.state(), std::string("failed:2:-1010"));
    CHECK_EQ(wg.m->parkedGate(), 0);
    CHECK(wg.next().work == Work::None);  // queued stage 3 dropped
    CHECK_EQ(wg.request(99), 0);
    auto wr = wg.next();
    CHECK(wr.work == Work::AbortRelease);
    wg.end(wr, 0, EndKind::Returned);
    CHECK_EQ(wg.state(), std::string("released"));
    // A gate outside stages 2/3, an out-of-range gate number, and a positive check rc are protocol failures.
    Harness g4;
    g4.arm();
    passTo(g4, 3);
    CHECK_EQ(g4.request(4), 0);
    auto wg4 = g4.next();
    CHECK(g4.gate(wg4, 3) == GateOutcome::Unwind);
    CHECK_EQ(g4.state(), std::string("failed:4:-1010"));
    CHECK_EQ(g4.m->parkedGate(), 0);
    Harness g1;
    g1.arm();
    CHECK_EQ(g1.request(1), 0);
    auto wg1 = g1.next();
    CHECK(g1.gate(wg1, 7) == GateOutcome::Unwind);
    CHECK_EQ(g1.state(), std::string("failed:1:-1010"));
    Harness pos;
    pos.arm();
    passTo(pos, 1);
    CHECK_EQ(pos.request(2), 0);
    auto wpos = pos.next();
    CHECK(pos.gate(wpos, 2, 3) == GateOutcome::Unwind);
    CHECK_EQ(pos.state(), std::string("failed:2:-1010"));
    CHECK_EQ(pos.m->parkedGate(), 0);

    // Positive rc is a protocol error, not a pass.
    Harness q;
    q.arm();
    CHECK_EQ(q.request(1), 0);
    auto wq = q.next();
    q.end(wq, 7, EndKind::Returned);
    CHECK_EQ(q.state(), std::string("failed:1:-1010"));

    // Work sequence for a full run.
    Harness f;
    f.arm();
    CHECK_EQ(f.request(6), 0);
    std::vector<Work> seen;
    f.drain([&](const WorkItem &w) { seen.push_back(w.work); return 0; });
    CHECK(seen == (std::vector<Work>{Work::Stage1, Work::ProbeStart, Work::ResumeGate2, Work::ResumeGate3,
                                     Work::Stage5, Work::Handback}));
    CHECK_EQ(f.state(), std::string("released"));
    CHECK_EQ(f.summary(), std::string("s1=1 s2=1 s3=1 s4=1 s5=1 s6=1 r=0"));
}

void guard() {
    Harness h;
    h.arm();
    passTo(h, 1);
    CHECK_EQ(h.nvramWrites, 0u);  // stage 1 touches no device and writes no guard
    CHECK_EQ(h.request(5), 0);
    auto w = h.next();
    CHECK_EQ(h.nvram, std::string("2:2000"));
    CHECK_EQ(h.nvramWrites, 1u);
    CHECK(h.kinds[h.kinds.size() - 4] == ActionKind::WriteGuard);  // before arming and logging the begin
    CHECK(h.gate(w, 2) == GateOutcome::Park);
    h.drainPass();
    CHECK_EQ(h.nvramWrites, 1u);  // no further writes through stage 5
    CHECK_EQ(h.request(6), 0);
    h.drainPass();
    CHECK_EQ(h.nvramWrites, 2u);
    CHECK(h.nvram.empty());

    Harness off;
    off.arm(6, nullptr, false);
    passTo(off, 6);
    CHECK_EQ(off.nvramWrites, 0u);
    CHECK(!off.m->guardSet());

    // Guarded boot: everything refused until cleared; clearing deletes the NVRAM value.
    Harness g;
    g.arm(6, "3:3004");
    CHECK_EQ(g.state(), std::string("guarded:3:3004"));
    CHECK(g.lastLineHas(" stage=0 ev=guard rc=0 guard=3:3004"));
    CHECK_EQ(g.request(1), kEPERM);
    CHECK_EQ(g.request(99), kEPERM);
    CHECK_EQ(g.rc6(), kEPERM);
    CHECK(g.next().work == Work::None);
    CHECK(g.m->canStop());
    CHECK_EQ(std::string(g.m->previousGuard()), std::string("3:3004"));
    CHECK_EQ(g.clearGuard(), 0);
    CHECK(g.nvram.empty());
    CHECK_EQ(g.state(), std::string("armed-idle"));
    CHECK(g.m->previousGuard() == nullptr);
    CHECK_EQ(g.clearGuard(), kEINVAL);
    passTo(g, 2);
    CHECK_EQ(g.nvram, std::string("2:2000"));

    // A previous guard with characters outside the log charset still guards; the log pair is dropped.
    Harness bad;
    bad.arm(6, "3:30 04");
    CHECK_EQ(bad.state(), std::string("guarded:3:30 04"));
    CHECK(bad.lastLineHas(" dropped=1"));
}

// #109 D1/D5: GPU power level resolution, the level in the guard value and the power guard.
void gpuPower() {
    using bsxe::PowerInputs;
    using bsxe::PowerReason;
    using bsxe::resolvePowerLevel;
    {
        PowerInputs in;
        CHECK_EQ(resolvePowerLevel(in).level, 0);
        CHECK(resolvePowerLevel(in).reason == PowerReason::Default);
        in.compiledDefault = 3;
        CHECK_EQ(resolvePowerLevel(in).level, 3);
        in.bootArgPresent = true;
        in.bootArg = 1;
        CHECK_EQ(resolvePowerLevel(in).level, 1);
        CHECK(resolvePowerLevel(in).reason == PowerReason::BootArg);
        in.bootArg = 7;  // above 3 counts as 3
        CHECK_EQ(resolvePowerLevel(in).level, 3);
        in.bootArg = -2;
        CHECK_EQ(resolvePowerLevel(in).level, 0);
        in.envPresent = true;  // env overrides the boot-arg, also with 0
        in.env = 0;
        CHECK_EQ(resolvePowerLevel(in).level, 0);
        CHECK(resolvePowerLevel(in).reason == PowerReason::Env);
        in.env = 2;
        CHECK_EQ(resolvePowerLevel(in).level, 2);
        CHECK(!resolvePowerLevel(in).guardFound);
        in.guardPresent = true;  // the power guard wins over everything
        CHECK_EQ(resolvePowerLevel(in).level, 0);
        CHECK(resolvePowerLevel(in).reason == PowerReason::Guard);
        CHECK(resolvePowerLevel(in).guardFound);
        CHECK_EQ(std::string(bsxe::powerReasonName(PowerReason::Guard)), std::string("guard"));
        CHECK_EQ(std::string(bsxe::powerReasonName(PowerReason::BootArg)), std::string("boot-arg"));
    }
    CHECK_EQ(bsxe::guardPowerLevel("2:2000:p3"), 3);
    CHECK_EQ(bsxe::guardPowerLevel("4:4041:p1"), 1);
    CHECK_EQ(bsxe::guardPowerLevel("2:2000:p0"), 0);
    CHECK_EQ(bsxe::guardPowerLevel("2:2000"), 0);
    CHECK_EQ(bsxe::guardPowerLevel("2:2000:p9"), 3);
    CHECK_EQ(bsxe::guardPowerLevel("2:2000:p"), 0);
    CHECK_EQ(bsxe::guardPowerLevel("2:2000:p2x"), 0);
    CHECK_EQ(bsxe::guardPowerLevel("empty"), 0);
    CHECK_EQ(bsxe::guardPowerLevel(nullptr), 0);

    // The guard value carries the level when it is above 0; level 0 writes today's two-field value.
    for (int level = 0; level <= 3; ++level) {
        Harness h;
        h.armPower(level);
        CHECK_EQ(h.m->powerLevel(), level);
        passTo(h, 2);
        CHECK_EQ(h.nvram, level ? "2:2000:p" + std::to_string(level) : std::string("2:2000"));
        CHECK_EQ(h.powerGuardWrites, 0u);
    }

    // A guard with p > 0: one WritePowerGuard, the session runs at level 0 (reason guard), a re-arm writes no more.
    {
        Harness g;
        g.armPower(3, "2:2000:p3");
        CHECK_EQ(g.state(), std::string("guarded:2:2000:p3"));
        CHECK_EQ(g.powerGuardWrites, 1u);
        CHECK_EQ(g.powerGuard, std::string("2:2000:p3"));
        CHECK_EQ(g.m->powerLevel(), 0);
        CHECK(g.m->powerReason() == PowerReason::Guard);
        CHECK(g.m->powerGuardPresent());
        g.armPower(3, g.m->previousGuard());  // env change before any stage: the service re-arms
        CHECK_EQ(g.powerGuardWrites, 1u);
        CHECK_EQ(g.m->powerLevel(), 0);
        CHECK_EQ(g.clearGuard(), 0);
        passTo(g, 2);
        CHECK_EQ(g.nvram, std::string("2:2000"));  // ran at level 0
        CHECK_EQ(g.clearPowerGuard(), 0);
        CHECK(g.powerGuard.empty());
        CHECK_EQ(g.powerGuardWrites, 2u);
        CHECK(!g.m->powerGuardPresent());
        CHECK_EQ(g.clearPowerGuard(), kEINVAL);
        CHECK_EQ(g.powerGuardWrites, 2u);
    }
    // p0, the two-field value and an already present power guard push none.
    for (const char *guard : {"2:2000:p0", "3:3004"}) {
        Harness g;
        g.armPower(2, guard);
        CHECK_EQ(g.powerGuardWrites, 0u);
        CHECK_EQ(g.m->powerLevel(), 2);
    }
    {
        Harness g;
        g.armPower(0, "2:2000:p3", true);
        CHECK_EQ(g.powerGuardWrites, 0u);
    }
    // clearPowerGuard only when the key was found (or written this session).
    {
        Harness h;
        h.armPower(1);
        const size_t before = h.kinds.size();
        CHECK_EQ(h.clearPowerGuard(), kEINVAL);
        for (size_t i = before; i < h.kinds.size(); ++i) CHECK(h.kinds[i] != ActionKind::ClearPowerGuard);
        Harness f;
        f.armPower(0, nullptr, true);
        CHECK(f.m->powerGuardPresent());
        CHECK_EQ(f.clearPowerGuard(), 0);
        CHECK(f.powerGuard.empty());
        CHECK_EQ(f.powerGuardWrites, 1u);
    }
}

void quarantine() {
    Harness h;
    h.arm();
    passTo(h, 2);
    CHECK_EQ(h.request(4), 0);
    auto w = h.next();
    h.m->step(4);
    h.now += 90000;
    CHECK(h.fire(w.epoch + 1) == Claim::Stale);
    CHECK(h.fire(w.epoch) == Claim::Won);
    CHECK_EQ(h.state(), std::string("quarantined:3:3004"));
    CHECK_EQ(h.irqDisabled, 1u);
    CHECK_EQ(h.panics, 0u);
    CHECK(h.lastLineHas(" stage=3 ev=wdog rc=-1008 elapsed-ms=90000 progress=3004"));
    CHECK_EQ(h.m->result(3), kRcWatchdog);
    CHECK_EQ(h.nvram, std::string("2:2000"));  // guard stays set
    CHECK(h.next().work == Work::None);         // queued stage 4 is dropped
    // Late completion: recorded, state unchanged.
    h.now += 5000;
    CHECK(h.gate(w, 3) == GateOutcome::ParkForever);
    CHECK(h.lastLineHas(" stage=3 ev=late rc=0 late-ms=95000 gate=3 park=forever"));
    CHECK(h.m->record(3).late);
    CHECK_EQ(h.m->record(3).lateRc, 0);
    CHECK_EQ(h.state(), std::string("quarantined:3:3004"));
    // Terminal: every input refused, nothing stops, no shutdown quiesce.
    for (int n : {1, 4, 5, 6, 99}) CHECK_EQ(h.request(n), kEPERM);
    CHECK_EQ(h.rc6(), kEPERM);
    CHECK_EQ(h.clearGuard(), kEINVAL);
    CHECK(!h.m->canStop());
    CHECK(!h.m->shutdownQuiesceNeeded());
    // A second late completion is ignored.
    size_t n = h.lines.size();
    Actions a;
    h.m->late(w.epoch, -5, h.now, a);
    CHECK_EQ(a.count, 0u);
    CHECK_EQ(h.lines.size(), n);

    Harness p;
    p.arm(6, nullptr, true, true);
    CHECK_EQ(p.request(1), 0);
    auto wp = p.next();
    CHECK(p.fire(wp.epoch) == Claim::Won);
    CHECK_EQ(p.panics, 1u);
    CHECK(p.kinds.back() == ActionKind::Panic);
    CHECK(p.m->canStop() == false);
}

void fireThenGate() {
    // The watchdog fires during stage 2; the worker then reaches G2: park for good, no unwind, no teardown.
    Harness h;
    h.arm();
    passTo(h, 1);
    CHECK_EQ(h.request(3), 0);
    auto w = h.next();
    h.m->step(8);
    h.now += 30000;
    CHECK(h.fire(w.epoch) == Claim::Won);
    CHECK_EQ(h.state(), std::string("quarantined:2:2008"));
    h.now += 2500;
    CHECK(h.gate(w, 2) == GateOutcome::ParkForever);
    CHECK(h.m->parkedForever());
    CHECK(h.lastLineHas(" stage=2 ev=late rc=0 late-ms=32500 gate=2 park=forever"));
    CHECK(h.m->record(2).late);
    CHECK_EQ(h.m->record(2).lateGate, 2);
    CHECK_EQ(h.m->parkedGate(), 0);  // xe is not resumable: never AbortAtGate
    CHECK_EQ(h.state(), std::string("quarantined:2:2008"));
    CHECK(h.next().work == Work::None);
    CHECK_EQ(h.request(99), kEPERM);
    CHECK_EQ(h.request(3), kEPERM);
    CHECK(!h.m->canStop());
    CHECK(!h.m->shutdownQuiesceNeeded());
    Actions a;
    h.m->releasedBySleep(h.now, a);
    CHECK_EQ(a.count, 0u);
    // A second arrival (stale claim) parks too, without new output.
    size_t n = h.lines.size();
    CHECK(h.gate(w, 2) == GateOutcome::ParkForever);
    CHECK_EQ(h.lines.size(), n);
    // A failing check reported by the late gate is recorded as the late rc.
    Harness f;
    f.arm();
    passTo(f, 2);
    CHECK_EQ(f.request(3), 0);
    auto wf = f.next();
    CHECK(f.fire(wf.epoch) == Claim::Won);
    CHECK(f.gate(wf, 3, kRcPteHash) == GateOutcome::ParkForever);
    CHECK_EQ(f.m->record(3).lateRc, kRcPteHash);
    // Inverted order: the timer claimed first but the gate takes the lock before watchdogFired runs.
    Harness inv;
    inv.arm();
    passTo(inv, 1);
    CHECK_EQ(inv.request(2), 0);
    auto wi = inv.next();
    CHECK(inv.m->arbiter().fire(wi.epoch) == Claim::Won);
    Actions b;
    CHECK(inv.m->gate(inv.m->arbiter().complete(wi.epoch), wi.epoch, 2, 0, inv.now, b) == GateOutcome::ParkForever);
    inv.perform(b);
    CHECK(inv.m->parkedForever());
    CHECK(inv.next().work == Work::None);
    CHECK(!inv.m->canStop());
    Actions c;
    CHECK(inv.m->watchdogFired(wi.epoch, inv.now, c));
    inv.perform(c);
    CHECK_EQ(inv.state(), std::string("quarantined:2:2000"));
    CHECK_EQ(inv.m->parkedGate(), 0);
    // A gate with a stale epoch (no stage active) parks for good rather than unwinding.
    Harness st;
    st.arm();
    passTo(st, 1);
    WorkItem old;
    old.epoch = 1;
    Actions d;
    CHECK(st.m->gate(st.m->arbiter().complete(old.epoch), old.epoch, 2, 0, st.now, d) == GateOutcome::ParkForever);
}

void rc6() {
    Harness h;
    h.arm();
    passTo(h, 4);
    CHECK_EQ(h.rc6(), kEINVAL);
    passTo(h, 5);
    CHECK_EQ(h.rc6(), 0);
    CHECK_EQ(h.state(), std::string("running:7"));
    CHECK_EQ(h.rc6(), kEBUSY);
    auto w = h.next();
    CHECK(w.work == Work::Rc6);
    CHECK_EQ(w.stage, 7);
    CHECK_EQ(w.watchdogSeconds, 150u);
    CHECK_EQ(h.m->running(), 7);
    h.end(w, 0, EndKind::Returned);
    CHECK_EQ(h.state(), std::string("armed-idle"));
    CHECK_EQ(h.m->highest(), 5);
    CHECK_EQ(h.summary(), std::string("s1=1 s2=1 s3=1 s4=1 s5=1 s6=0 r=1"));
    CHECK_EQ(h.rc6(), 0);  // may run again
    auto w2 = h.next();
    h.end(w2, -1002, EndKind::Returned);
    CHECK_EQ(h.state(), std::string("failed:7:-1002"));
    CHECK_EQ(h.request(6), kEINVAL);
    CHECK_EQ(h.request(99), 0);

    Harness d0;
    d0.arm(1);
    passTo(d0, 1);
    CHECK_EQ(d0.rc6(), kEINVAL);
}

void watchdogOverride() {
    Harness h;
    h.arm();
    CHECK_EQ(h.m->setWatchdogOverride(-1), kEINVAL);
    CHECK_EQ(h.m->setWatchdogOverride(2), 0);
    CHECK_EQ(h.request(3), 0);
    auto w = h.next();
    CHECK_EQ(w.watchdogSeconds, 5u);  // clamped
    CHECK_EQ(h.armedSeconds, 5u);
    CHECK_EQ(h.armedEpoch, w.epoch);
    h.end(w, 0, EndKind::Returned);
    auto w2 = h.next();
    CHECK_EQ(w2.watchdogSeconds, 30u);  // override consumed: S2 default
    CHECK(h.gate(w2, 2) == GateOutcome::Park);
    CHECK_EQ(h.m->setWatchdogOverride(10000), 0);
    auto w3 = h.next();
    CHECK_EQ(w3.watchdogSeconds, 600u);
    CHECK(w3.epoch > w2.epoch && w2.epoch > w.epoch);
    // An end for another epoch is ignored.
    Actions a;
    h.m->end(w2.epoch, 0, EndKind::AtGate, h.now, a);
    CHECK_EQ(a.count, 0u);
    CHECK_EQ(h.m->running(), 3);
}

void predicates() {
    Harness h;
    h.arm();
    CHECK(h.m->canStop());
    CHECK(!h.m->shutdownQuiesceNeeded());
    passTo(h, 1);
    CHECK(h.m->canStop());
    passTo(h, 2);
    CHECK(!h.m->canStop());
    CHECK(!h.m->shutdownQuiesceNeeded());
    CHECK_EQ(h.request(3), 0);
    auto w = h.next();
    CHECK(h.m->shutdownQuiesceNeeded());  // GuC load has begun
    h.end(w, -60, EndKind::Returned);
    CHECK(h.m->shutdownQuiesceNeeded());
    Actions a;
    h.m->releasedBySleep(h.now, a);
    h.perform(a);
    CHECK_EQ(h.state(), std::string("released-held"));  // stage 2 touched the device; no handback yet (F-02)
    CHECK(h.lastLineHas(" stage=0 ev=handback rc=0 reason=sleep"));
    CHECK(!h.m->shutdownQuiesceNeeded());
    CHECK(!h.m->canStop());  // F-02: the device is still held; only the abort hands it back
    CHECK_EQ(h.request(1), kEPERM);
    CHECK_EQ(h.request(99), 0);
    auto w99 = h.next();
    CHECK(w99.work == Work::AbortRelease);
    h.end(w99, 0, EndKind::Returned);
    CHECK_EQ(h.state(), std::string("released"));
    CHECK(h.m->canStop());
    CHECK_EQ(h.request(99), kEPERM);
}

// F7: will-sleep / will-power-off / will-restart. A release never happens under a stage on the worker.
void releases() {
    // Mid-stage: refused with no output; the stage keeps its watchdog, which still quarantines an overrun.
    Harness h;
    h.arm();
    passTo(h, 2);
    CHECK_EQ(h.request(3), 0);
    auto w = h.next();
    Actions a;
    CHECK(!h.m->releasedBySleep(h.now, a));
    CHECK(!h.m->release(ReleaseReason::PowerOff, h.now, a));
    CHECK_EQ(a.count, 0u);
    CHECK_EQ(h.state(), std::string("running:3"));
    CHECK_EQ(h.m->running(), 3);
    CHECK(!h.m->canStop());
    h.now += 90000;
    CHECK(h.fire(w.epoch) == Claim::Won);
    CHECK_EQ(h.irqDisabled, 1u);
    CHECK(h.lastLineHas(" stage=3 ev=wdog rc=-1008"));
    CHECK_EQ(h.state(), std::string("quarantined:3:3000"));
    CHECK(!h.m->canStop());
    CHECK(!h.m->release(ReleaseReason::Restart, h.now, a));
    CHECK_EQ(a.count, 0u);

    // Mid-stage, then the stage returns: recorded as usual, and the release is accepted afterwards.
    Harness e;
    e.arm();
    passTo(e, 3);
    CHECK_EQ(e.request(4), 0);
    auto w4 = e.next();
    Actions b;
    CHECK(!e.m->release(ReleaseReason::Sleep, e.now, b));
    CHECK(!e.m->canStop());
    e.now += 500;
    CHECK(e.end(w4, 0, EndKind::Returned) == Claim::Won);
    CHECK(e.lastLineHas(" stage=4 ev=end rc=1"));
    CHECK_EQ(e.state(), std::string("armed-idle"));
    CHECK(!e.m->canStop());  // xe is live and not handed back
    size_t n = e.kinds.size();
    Actions c;
    CHECK(e.m->release(ReleaseReason::PowerOff, e.now, c));
    e.perform(c);
    CHECK(e.kinds[n] == ActionKind::CancelWatchdog);  // stale at this point; the arbiter already decided
    CHECK_EQ(c.items[0].epoch, w4.epoch);
    CHECK(e.lastLineHas(" stage=0 ev=handback rc=0 reason=power-off"));
    CHECK_EQ(e.state(), std::string("released-held"));  // xe live, GFX0 open: not handed back
    CHECK(!e.m->canStop());  // F-02: stop() would unload under the open device
    CHECK_EQ(e.nvram, std::string("2:2000"));  // the guard stays set: the next boot comes up guarded
    Actions d;
    CHECK(!e.m->release(ReleaseReason::Sleep, e.now, d));  // already released: no output
    CHECK_EQ(d.count, 0u);
    CHECK_EQ(e.request(5), kEPERM);
    CHECK_EQ(e.rc6(), kEPERM);
    // F-02: 99 is the only input a held release takes; its handback ends the session for real.
    CHECK_EQ(e.request(99), 0);
    auto w99 = e.next();
    CHECK(w99.work == Work::AbortRelease);
    CHECK(e.end(w99, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(e.state(), std::string("released"));
    CHECK(e.m->canStop());
    CHECK(e.nvram.empty());  // the abort handback cleared the guard
    CHECK_EQ(e.request(99), kEPERM);

    // Parked at a gate: released (the service wakes the gate and xe unwinds); nothing is resumable after.
    Harness g;
    g.arm();
    passTo(g, 2);
    CHECK_EQ(g.state(), std::string("gated:2"));
    Actions r;
    CHECK(g.m->release(ReleaseReason::Restart, g.now, r));
    g.perform(r);
    CHECK(g.lastLineHas(" stage=0 ev=handback rc=0 reason=restart"));
    CHECK_EQ(g.m->parkedGate(), 0);
    CHECK(g.next().work == Work::None);
    CHECK_EQ(g.state(), std::string("released-held"));
    CHECK(!g.m->canStop());
    CHECK_EQ(g.request(99), 0);  // F-02: hands back what the probe still holds after xe unwound
    auto wg = g.next();
    CHECK(wg.work == Work::AbortRelease);
    CHECK(g.end(wg, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(g.state(), std::string("released"));
    CHECK(g.m->canStop());

    // Queued but not begun: released; the worker finds nothing.
    Harness q;
    q.arm();
    CHECK_EQ(q.request(1), 0);
    Actions s;
    CHECK(q.m->releasedBySleep(q.now, s));
    q.perform(s);
    CHECK(q.lastLineHas(" stage=0 ev=handback rc=0 reason=sleep"));
    CHECK(q.next().work == Work::None);
    CHECK(!q.m->record(1).ran);
}

// X13R3-s56 F3: while the power-message thread quiesces xe after a release, no request starts a stage.
void quiescing() {
    Harness h;
    h.arm();
    passTo(h, 5);
    Actions a;
    CHECK(h.m->release(ReleaseReason::Sleep, h.now, a));
    h.perform(a);
    h.m->setQuiescing(true);
    CHECK_EQ(h.state(), std::string("released-held"));
    CHECK_EQ(h.request(99), kEBUSY);
    CHECK(h.next().work == Work::None);
    h.m->setQuiescing(false);
    CHECK_EQ(h.request(99), 0);
    auto w = h.next();
    CHECK(w.work == Work::AbortRelease);
}

void d0Maximum() {
    Harness h;
    h.arm(1);
    CHECK(h.lastLineHas(" stage=0 ev=arm rc=0 max-stage=1"));
    CHECK_EQ(h.request(2), kEINVAL);
    CHECK(h.lastLineHas(" stage=2 ev=refused rc=-22 req=2"));
    CHECK_EQ(h.request(1), 0);
    auto w = h.next();
    CHECK(w.work == Work::Stage1);
    CHECK_EQ(w.watchdogSeconds, 120u);  // S1 default covers the self-test's failure-path timeouts (A38)
    h.end(w, 0, EndKind::Returned);
    CHECK_EQ(h.state(), std::string("armed-idle"));
    CHECK_EQ(h.request(99), kEINVAL);  // nothing touched, nothing to hand back
    CHECK(h.m->canStop());
}

void records() {
    Harness h;
    h.arm();
    CHECK(h.m->activeRecord() == nullptr);
    CHECK_EQ(h.request(1), 0);
    h.next();
    StageRecord *r = h.m->activeRecord();
    CHECK(r != nullptr);
    CHECK_EQ(r->addNumber("device-id", 0x64a0), 0);
    CHECK_EQ(r->addNumber("device-id", 1), -kEINVAL);
    CHECK_EQ(r->addNumber("Bad", 1), -kEINVAL);
    CHECK_EQ(r->addNumber("", 1), -kEINVAL);
    CHECK_EQ(r->addString("guc-version", "70.72.1"), 0);
    CHECK_EQ(std::string(r->stringAt(r->values[1])), std::string("70.72.1"));
    for (unsigned i = 2; i < kRecordValues; ++i) CHECK_EQ(r->addNumber(("k" + std::to_string(i)).c_str(), i), 0);
    CHECK_EQ(r->addNumber("overflow", 1), -kERANGE);
    StageRecord fresh;
    fresh.reset();
    std::string big(600, 'x');
    CHECK_EQ(fresh.addString("a", big.c_str()), 0);
    CHECK_EQ(fresh.addString("b", big.c_str()), -kERANGE);
    CHECK_EQ(fresh.addString("c", nullptr), -kERANGE);
    CHECK_EQ(fresh.valueCount, 1u);
    // Progress breadcrumbs.
    h.m->step(7);
    CHECK_EQ(h.m->progress(), 1007);
    h.m->step(1234);
    CHECK_EQ(h.m->progress(), 1234);
}

void formatBounds() {
    Harness h;
    h.arm(6, "1:1000");
    char tiny[8];
    CHECK(!h.m->formatState(tiny, sizeof tiny));
    CHECK_EQ(std::strlen(tiny), 7u);
    CHECK(!h.m->formatSummary(tiny, sizeof tiny));
}

// ---- D2 window monitor across the close (agy D2 review F-01, F-05) ----------------------------------------------

unsigned monitorCancels(const Harness &h, size_t from = 0) {
    unsigned n = 0;
    for (size_t i = from; i < h.kinds.size(); ++i) n += h.kinds[i] == ActionKind::UapiMonitorCancel;
    return n;
}

WorkItem openUapi(Harness &h, bool panic = false) {
    h.armD2(nullptr, true, panic);
    passTo(h, 5);
    CHECK_EQ(h.uapi(true), 0);
    WorkItem w = h.next();
    CHECK(w.work == Work::UapiOpen);
    h.now += 50;
    CHECK(h.end(w, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("open"));
    return w;
}

// An ioctl in flight when the window is revoked still overruns into a quarantine: while the UapiClose item is
// queued, while it executes, and after it ended armed-idle with the entry still draining (gate not quiet).
void uapiOverrunDuringClose() {
    for (int when = 0; when < 3; ++when) {
        Harness h;
        WorkItem w = openUapi(h);
        h.m->setUapiQuiet(false);  // one ioctl stays in flight
        CHECK_EQ(h.uapi(false), 0);
        CHECK(h.gateMode == Harness::Gate::Revoked);
        CHECK_EQ(h.monitorEpoch, w.epoch);
        CHECK_EQ(monitorCancels(h), 0u);
        WorkItem c{};
        if (when >= 1) {
            c = h.next();
            CHECK(c.work == Work::UapiClose);
        }
        if (when == 2) {
            h.now += 20;
            CHECK(h.end(c, 0, EndKind::Returned) == Claim::Won);
            CHECK_EQ(h.state(), std::string("armed-idle"));
            CHECK(h.m->uapiClosed());
            CHECK_EQ(h.request(6), kEBUSY);  // the drain is not quiet: the handback waits
            CHECK(h.lastLineHas(" reason=uapi-live"));
            CHECK_EQ(h.monitorEpoch, w.epoch);
        }
        // A config read since U's last item began (F-05: the wdog line samples it, not the stale record).
        CHECK(!h.cfg.recordAccess(0x04, 2, CfgRw::Read, 2000, "command"));
        h.now += 11000;
        const size_t kinds = h.kinds.size();
        CHECK(h.uapiOverrun(w.epoch));
        CHECK_EQ(h.state().rfind("quarantined:8:", 0), 0u);
        CHECK_EQ(h.m->result(kStageU), kRcUapiOverrun);
        CHECK(h.gateMode == Harness::Gate::Frozen);
        CHECK_EQ(h.monitorEpoch, 0u);
        CHECK_EQ(monitorCancels(h, kinds), 1u);
        CHECK_EQ(h.irqDisabled, 1u);
        bool wdog = false;
        for (const std::string &l : h.lines)
            if (l.find(" stage=8 ev=wdog rc=-1027") != std::string::npos) {
                wdog = true;
                CHECK(l.find(" cfg-reads=1 cfg-max-us=2") != std::string::npos);  // sampled, not the open's 0
            }
        CHECK(wdog);
        CHECK_EQ(h.m->record(kStageU).cfgReads, 1u);
        CHECK(!h.uapiOverrun(w.epoch));  // once
        CHECK(!h.m->canStop());
        h.m->setUapiQuiet(true);
        CHECK_EQ(h.request(6), kEPERM);
        CHECK_EQ(h.request(99), kEPERM);
        if (when == 1) {
            // The close item returns after the quarantine: stale, it changes nothing.
            CHECK(h.end(c, 0, EndKind::Returned) == Claim::Won);
            CHECK_EQ(h.state().rfind("quarantined:8:", 0), 0u);
            CHECK(!h.m->uapiClosed());
            CHECK_EQ(h.m->result(kStageU), kRcUapiOverrun);
        }
    }
}

// A clean close keeps the monitor until the handback is admitted, then cancels it exactly once; nothing after
// (the handback, its end) cancels again, and the cancelled epoch never quarantines.
void uapiCleanCloseCancelsOnce() {
    for (int via = 0; via < 3; ++via) {  // 6, 99, R
        Harness h;
        WorkItem w = openUapi(h);
        const size_t opened = h.kinds.size();
        CHECK_EQ(h.uapi(false), 0);
        WorkItem c = h.next();
        h.now += 20;
        CHECK(h.end(c, 0, EndKind::Returned) == Claim::Won);
        CHECK_EQ(h.state(), std::string("armed-idle"));
        CHECK_EQ(monitorCancels(h, opened), 0u);
        CHECK_EQ(h.monitorEpoch, w.epoch);
        const int rc = via == 0 ? h.request(6) : via == 1 ? h.request(99) : h.rc6();
        CHECK_EQ(rc, 0);
        CHECK_EQ(monitorCancels(h, opened), 1u);
        CHECK_EQ(h.monitorEpoch, 0u);
        CHECK(!h.uapiOverrun(w.epoch));
        h.drainPass();
        if (via == 2) {
            CHECK_EQ(h.request(6), 0);
            h.drainPass();
        }
        CHECK_EQ(h.state(), std::string("released"));
        CHECK_EQ(monitorCancels(h, opened), 1u);
        CHECK(h.gateMode == Harness::Gate::Revoked);
        CHECK_EQ(h.gateFreezes, 0u);
    }
    // A release after the close cancels it (once) with the freeze.
    Harness r;
    WorkItem w = openUapi(r);
    const size_t opened = r.kinds.size();
    CHECK_EQ(r.uapi(false), 0);
    WorkItem c = r.next();
    CHECK(r.end(c, 0, EndKind::Returned) == Claim::Won);
    Actions a;
    CHECK(r.m->release(ReleaseReason::Sleep, r.now, a));
    r.perform(a);
    CHECK_EQ(monitorCancels(r, opened), 1u);
    CHECK(r.gateMode == Harness::Gate::Frozen);
    CHECK(!r.uapiOverrun(w.epoch));
}


// #683 H2.2: the suspend of a live device is admitted from the open window and from armed-idle after stage 4; while
// suspended every request is refused EBUSY, a release and a uAPI overrun do nothing and stop/shutdown are refused;
// each phase is retryable: a failed suspend returns to the state it found, a failed resume (wedged) too, and a later
// suspend is admitted again.
void s4Suspend() {
    {  // the everyday state: the open window
        Harness h;
        WorkItem w = openUapi(h);
        CHECK_EQ(h.m->suspendCheck(), 0);
        CHECK_EQ(h.state(), std::string("open"));  // the look ahead changes nothing
        CHECK_EQ(h.suspendBegin(), 0);
        CHECK_EQ(h.state(), std::string("suspending"));
        CHECK_EQ(h.m->suspendCheck(), kEBUSY);
        CHECK_EQ(h.suspendBegin(), kEBUSY);
        CHECK_EQ(h.m->resumeBegin(), kEINVAL);  // not suspended yet
        h.suspendEnd(0);
        CHECK_EQ(h.state(), std::string("suspended"));
        CHECK(h.m->pmPhase() == StageMachine::PmPhase::Suspended);
        const size_t lines = h.lines.size();
        CHECK_EQ(h.request(6), kEBUSY);
        CHECK_EQ(h.request(kStageAbort), kEBUSY);
        CHECK_EQ(h.rc6(), kEBUSY);
        CHECK_EQ(h.uapi(false), kEBUSY);
        CHECK_EQ(h.lines.size(), lines + 4);  // each refusal is logged
        CHECK(h.lastLineHas(" ev=refused"));
        CHECK(h.next().work == Work::None);
        bsxe::Actions a;
        CHECK(!h.m->release(ReleaseReason::Sleep, h.now, a));
        CHECK_EQ(a.count, 0u);
        CHECK(!h.m->canStop());
        CHECK(!h.m->shutdownQuiesceNeeded());
        h.m->setUapiQuiet(false);
        h.now += 60000;
        CHECK(!h.uapiOverrun(w.epoch));  // the verdict waits for the resume
        CHECK_EQ(h.m->resumeBegin(), 0);
        CHECK_EQ(h.state(), std::string("resuming"));
        CHECK_EQ(h.m->resumeBegin(), kEINVAL);
        h.resumeEnd(0);
        CHECK_EQ(h.state(), std::string("open"));
        CHECK_EQ(h.m->pmSuspends(), 1u);
        CHECK_EQ(h.m->pmResumes(), 1u);
        // retry after a failed suspend: back to open, and the next one is admitted
        CHECK_EQ(h.suspendBegin(), 0);
        h.suspendEnd(-16);
        CHECK_EQ(h.state(), std::string("open"));
        CHECK_EQ(h.m->pmSuspendFails(), 1u);
        CHECK_EQ(h.m->pmLastRc(), -16);
        CHECK_EQ(h.suspendBegin(), 0);
        h.suspendEnd(0);
        CHECK_EQ(h.m->resumeBegin(), 0);
        h.resumeEnd(-5);  // wedged: the window stays open (ioctls answer -ECANCELED from xe)
        CHECK_EQ(h.state(), std::string("open"));
        CHECK_EQ(h.m->pmWedges(), 1u);
        CHECK_EQ(h.suspendBegin(), 0);  // a wedged device is suspended again on the next sleep
        h.suspendEnd(0);
        CHECK_EQ(h.m->resumeBegin(), 0);
        h.resumeEnd(0);
        CHECK_EQ(h.state(), std::string("open"));
        CHECK(h.uapiOverrun(w.epoch));  // the monitor's verdict after the resume
    }
    {  // armed-idle after stage 4 and 5: admitted; ends armed-idle with the queue usable
        for (int n = 4; n <= 5; ++n) {
            Harness h;
            h.arm();
            passTo(h, n);
            CHECK_EQ(h.suspendBegin(), 0);
            CHECK_EQ(h.request(n + 1), kEBUSY);
            h.suspendEnd(0);
            CHECK_EQ(h.m->resumeBegin(), 0);
            h.resumeEnd(0);
            CHECK_EQ(h.state(), std::string("armed-idle"));
            CHECK(h.m->shutdownQuiesceNeeded());
            CHECK_EQ(h.request(n + 1), 0);
        }
    }
    {  // refused: no live device, gated, running, quiescing, released
        Harness idle;
        idle.arm();
        passTo(idle, 1);
        CHECK_EQ(idle.suspendBegin(), kEINVAL);
        Harness gated;
        gated.arm();
        passTo(gated, 3);
        CHECK_EQ(gated.suspendBegin(), kEINVAL);
        CHECK_EQ(gated.state(), std::string("gated:3"));
        Harness running;
        running.arm();
        passTo(running, 4);
        CHECK_EQ(running.request(5), 0);
        CHECK_EQ(running.suspendBegin(), kEBUSY);
        CHECK(running.next().work == Work::Stage5);
        CHECK_EQ(running.suspendBegin(), kEBUSY);
        Harness quiesce;
        quiesce.arm();
        passTo(quiesce, 4);
        quiesce.m->setQuiescing(true);
        CHECK_EQ(quiesce.suspendBegin(), kEBUSY);
        quiesce.m->setQuiescing(false);
        bsxe::Actions a;
        CHECK(quiesce.m->release(ReleaseReason::Sleep, quiesce.now, a));
        CHECK_EQ(quiesce.suspendBegin(), kEPERM);
        Harness handed;
        handed.arm();
        passTo(handed, 6);
        CHECK_EQ(handed.suspendBegin(), kEPERM);  // released after the handback
    }
}

}  // namespace

int main() {
    transitionTable();
    queueStopsAtFirstFailure();
    gates();
    guard();
    gpuPower();
    quarantine();
    fireThenGate();
    rc6();
    watchdogOverride();
    predicates();
    releases();
    quiescing();
    d0Maximum();
    records();
    formatBounds();
    uapiOverrunDuringClose();
    uapiCleanCloseCancelsOnce();
    s4Suspend();
    return finishSuite("stage-machine");
}
