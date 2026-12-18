// SPDX-License-Identifier: MIT
// StageMachine sub-stage U, the D2 userspace window: admission
// matrix over every reachable state x {U on, U off, 1, 5, 6, 7, 99, R}, the open/close cycle, overruns (monitor
// and watchdog), release while open, 6/99/R refusal while the gate is not quiet, failed open/close, d1 builds
// without U, and the uAPI overrun rule (UapiStats.hpp).
#include "Harness.hpp"
#include "../../glue/core/UapiStats.hpp"

#include <cstdio>
#include <functional>

using namespace bsxe;
using namespace bsxe_test;

namespace {

enum class Kind { Idle, Running, Gated, Failed, Quarantined, Guarded, Released, Open };

// One reachable session state, described by what section 1 / 5.1 key on (written from the plan, not the code).
struct Built {
    const char *name;
    Kind kind;
    int highest;
    bool held;         // a device-touching stage ran and no handback did (released-held when Released)
    bool s5Pass;       // results[5] == 1
    bool rFailed;      // results[R] < 0
    bool guardSet;     // this session wrote the guard
    bool attempted;    // a window began this boot
    bool quiet;        // the service's UapiGate::quiet()
    bool quiescing;
    std::function<void(Harness &)> build;
};

void passTo(Harness &h, int n) { CHECK_EQ(h.request(n), 0); h.drainPass(); }

// Opens the window from a fresh d2 session; returns the UapiOpen item.
WorkItem openWindow(Harness &h) {
    passTo(h, 5);
    CHECK_EQ(h.uapi(true), 0);
    WorkItem w = h.next();
    CHECK(w.work == Work::UapiOpen);
    h.now += 50;
    CHECK(h.end(w, 0, EndKind::Returned) == Claim::Won);
    return w;
}

void closeWindow(Harness &h, int32_t rc = 0) {
    CHECK_EQ(h.uapi(false), 0);
    WorkItem w = h.next();
    CHECK(w.work == Work::UapiClose);
    h.now += 50;
    CHECK(h.end(w, rc, EndKind::Returned) == Claim::Won);
}

std::vector<Built> states() {
    auto d2 = [](Harness &h) { h.armD2(); };
    std::vector<Built> v = {
        {"idle0", Kind::Idle, 0, false, false, false, false, false, true, false, d2},
        {"idle1", Kind::Idle, 1, false, false, false, false, false, true, false, [=](Harness &h) { d2(h); passTo(h, 1); }},
        {"gated2", Kind::Gated, 2, true, false, false, true, false, true, false, [=](Harness &h) { d2(h); passTo(h, 2); }},
        {"gated3", Kind::Gated, 3, true, false, false, true, false, true, false, [=](Harness &h) { d2(h); passTo(h, 3); }},
        {"idle4", Kind::Idle, 4, true, false, false, true, false, true, false, [=](Harness &h) { d2(h); passTo(h, 4); }},
        {"idle5", Kind::Idle, 5, true, true, false, true, false, true, false, [=](Harness &h) { d2(h); passTo(h, 5); }},
        {"idle5-r", Kind::Idle, 5, true, true, false, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 5); CHECK_EQ(h.rc6(), 0); h.drainPass(); }},
        {"failed-r", Kind::Failed, 5, true, true, true, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 5); CHECK_EQ(h.rc6(), 0); auto w = h.next(); h.end(w, kRcRc6Residency, EndKind::Returned); }},
        {"idle5-noguard", Kind::Idle, 5, true, true, false, false, false, true, false, [](Harness &h) {
             h.armD2(nullptr, false); passTo(h, 5); }},
        {"idle5-quiescing", Kind::Idle, 5, true, true, false, true, false, true, true, [=](Harness &h) {
             d2(h); passTo(h, 5); h.m->setQuiescing(true); }},
        {"queued", Kind::Running, 0, false, false, false, false, false, true, false, [=](Harness &h) {
             d2(h); CHECK_EQ(h.request(5), 0); }},
        {"active5", Kind::Running, 4, true, false, false, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 4); CHECK_EQ(h.request(5), 0); CHECK(h.next().work == Work::Stage5); }},
        {"failed3", Kind::Failed, 2, true, false, false, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 2); CHECK_EQ(h.request(3), 0); auto w = h.next(); h.end(w, -60, EndKind::Returned); }},
        {"quarantined3", Kind::Quarantined, 2, true, false, false, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 2); CHECK_EQ(h.request(3), 0); auto w = h.next(); CHECK(h.fire(w.epoch) == Claim::Won); }},
        {"guarded", Kind::Guarded, 0, false, false, false, false, false, true, false, [](Harness &h) { h.armD2("5:5000"); }},
        {"released", Kind::Released, 6, false, true, false, false, false, true, false, [=](Harness &h) { d2(h); passTo(h, 6); }},
        {"released-held", Kind::Released, 5, true, true, false, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 5); Actions a; CHECK(h.m->release(ReleaseReason::Sleep, h.now, a)); h.perform(a); }},
        {"u-queued", Kind::Running, 5, true, true, false, true, false, true, false, [=](Harness &h) {
             d2(h); passTo(h, 5); CHECK_EQ(h.uapi(true), 0); }},
        {"u-opening", Kind::Running, 5, true, true, false, true, true, true, false, [=](Harness &h) {
             d2(h); passTo(h, 5); CHECK_EQ(h.uapi(true), 0); CHECK(h.next().work == Work::UapiOpen); }},
        {"open", Kind::Open, 5, true, true, false, true, true, true, false, [](Harness &h) { h.armD2(); openWindow(h); }},
        {"open-busy", Kind::Open, 5, true, true, false, true, true, false, false, [](Harness &h) {
             h.armD2(); openWindow(h); h.m->setUapiQuiet(false); }},
        {"open-after-r", Kind::Open, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); passTo(h, 5); CHECK_EQ(h.rc6(), 0); h.drainPass(); CHECK_EQ(h.uapi(true), 0);
             auto w = h.next(); h.end(w, 0, EndKind::Returned); }},
        {"u-closing", Kind::Running, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); openWindow(h); CHECK_EQ(h.uapi(false), 0); }},
        {"closed", Kind::Idle, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); openWindow(h); closeWindow(h); }},
        {"closed-busy", Kind::Idle, 5, true, true, false, true, true, false, false, [](Harness &h) {
             h.armD2(); openWindow(h); closeWindow(h); h.m->setUapiQuiet(false); }},
        {"u-open-failed", Kind::Failed, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); passTo(h, 5); CHECK_EQ(h.uapi(true), 0); auto w = h.next(); h.end(w, kRcDrmRegister, EndKind::Returned); }},
        {"u-close-failed", Kind::Failed, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); openWindow(h); closeWindow(h, kRcDrmUnregister); }},
        {"u-overrun", Kind::Quarantined, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); WorkItem w = openWindow(h); CHECK(h.uapiOverrun(w.epoch)); }},
        {"u-wdog", Kind::Quarantined, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); passTo(h, 5); CHECK_EQ(h.uapi(true), 0); auto w = h.next(); CHECK(h.fire(w.epoch) == Claim::Won); }},
        {"released-open", Kind::Released, 5, true, true, false, true, true, true, false, [](Harness &h) {
             h.armD2(); openWindow(h); Actions a; CHECK(h.m->release(ReleaseReason::PowerOff, h.now, a)); h.perform(a); }},
        {"released-open-busy", Kind::Released, 5, true, true, false, true, true, false, false, [](Harness &h) {
             h.armD2(); openWindow(h); Actions a; CHECK(h.m->release(ReleaseReason::Restart, h.now, a)); h.perform(a);
             h.m->setUapiQuiet(false); }},
        {"handed-back", Kind::Released, 6, false, true, false, false, true, true, false, [](Harness &h) {
             h.armD2(); openWindow(h); closeWindow(h); passTo(h, 6); }},
    };
    return v;
}

bool refusedAlways(const Built &b) {
    return b.kind == Kind::Quarantined || b.kind == Kind::Guarded || b.kind == Kind::Released;
}

// debug.bigsurfxe_uapi=1 (section 1 Admission, 2.1 second window).
int expectOn(const Built &b) {
    if (b.quiescing) return kEBUSY;
    if (refusedAlways(b)) return kEPERM;
    if (b.kind == Kind::Running || b.kind == Kind::Open) return kEBUSY;
    if (b.attempted) return kEINVAL;
    if (b.kind != Kind::Idle || b.highest != 5 || !b.s5Pass || b.rFailed) return kEINVAL;
    if (!b.guardSet) return kEPERM;
    return 0;
}

int expectOff(const Built &b) {
    if (b.quiescing) return kEBUSY;
    if (refusedAlways(b)) return kEPERM;
    if (b.kind == Kind::Running) return kEBUSY;
    return b.kind == Kind::Open ? 0 : kEINVAL;
}

// A stage write: the D1 rules, plus 6/99 refused (EBUSY) while the window is open or the gate is not quiet.
int expectStage(const Built &b, int n) {
    if (b.quiescing) return kEBUSY;
    if (b.kind == Kind::Released && !(n == 99 && b.held)) return kEPERM;
    if (b.kind == Kind::Quarantined || b.kind == Kind::Guarded) return kEPERM;
    if (b.kind == Kind::Running) return kEBUSY;
    const bool handback = n == 6 || n == 99;
    if (handback && b.kind == Kind::Open) return kEBUSY;
    if (handback && b.attempted && !b.quiet) return kEBUSY;
    if (n == 99) return b.kind == Kind::Gated || b.kind == Kind::Failed || b.kind == Kind::Released ||
                               (b.kind == Kind::Idle && b.held) ? 0 : kEINVAL;
    if (n < 1 || n > 6 || b.kind == Kind::Failed || n <= b.highest) return kEINVAL;
    return 0;
}

int expectRc6(const Built &b) {
    if (b.quiescing) return kEBUSY;
    if (refusedAlways(b)) return kEPERM;
    if (b.kind == Kind::Running || b.kind == Kind::Open) return kEBUSY;
    if (b.attempted && !b.quiet) return kEBUSY;
    return b.kind == Kind::Idle && b.highest == 5 ? 0 : kEINVAL;
}

void checkRefusalLine(Harness &h, size_t before, int rc, const char *req, const char *extra) {
    CHECK_EQ(h.lines.size(), before + 1);
    CHECK(h.lastLineHas((" ev=refused rc=-" + std::to_string(rc)).c_str()));
    CHECK(h.lastLineHas(req));
    if (extra) CHECK(h.lastLineHas(extra));
}

unsigned gCases = 0;

void admissionMatrix() {
    for (const Built &b : states()) {
        {
            Harness h; b.build(h);
            CHECK_EQ(h.m->highest(), b.highest);
            CHECK_EQ(h.m->uapiAttempted(), b.attempted);
            CHECK_EQ(h.m->guardSet(), b.guardSet);
            if (b.kind == Kind::Open) CHECK_EQ(h.state(), std::string("open"));
        }
        for (int on = 0; on < 2; ++on) {
            Harness h; b.build(h);
            size_t before = h.lines.size();
            int want = on ? expectOn(b) : expectOff(b);
            int rc = h.uapi(on != 0);
            if (rc != want) std::fprintf(stderr, "state %s uapi=%d -> %d want %d\n", b.name, on, rc, want);
            CHECK_EQ(rc, want);
            if (rc) checkRefusalLine(h, before, rc, " stage=8 ev=refused", on ? " req=8 on=1" : " req=8 on=0");
            else CHECK_EQ(h.state(), std::string("running:8"));
            ++gCases;
        }
        for (int n : {1, 5, 6, 7, 99}) {
            Harness h; b.build(h);
            size_t before = h.lines.size();
            int rc = h.request(n);
            if (rc != expectStage(b, n)) std::fprintf(stderr, "state %s request %d -> %d\n", b.name, n, rc);
            CHECK_EQ(rc, expectStage(b, n));
            if (rc == kEBUSY && (n == 6 || n == 99) && !b.quiescing && b.kind != Kind::Running)
                checkRefusalLine(h, before, rc, (" req=" + std::to_string(n)).c_str(),
                                 b.kind == Kind::Open ? " reason=uapi-open" : " reason=uapi-live");
            ++gCases;
        }
        {
            Harness h; b.build(h);
            size_t before = h.lines.size();
            int rc = h.rc6();
            if (rc != expectRc6(b)) std::fprintf(stderr, "state %s rc6 -> %d\n", b.name, rc);
            CHECK_EQ(rc, expectRc6(b));
            if (rc == kEBUSY && !b.quiescing && b.kind != Kind::Running)
                checkRefusalLine(h, before, rc, " stage=7 ev=refused", " req=7 reason=uapi-");
            ++gCases;
        }
    }
    CHECK(gCases >= 40);
}

// A d1 (or d0) build has no U: every request is EINVAL and the published shape stays the D1 one.
void noUapiInD1() {
    for (int maxStage : {1, 6}) {
        Harness h;
        h.arm(maxStage);
        if (maxStage == 6) passTo(h, 5);
        size_t before = h.lines.size();
        CHECK_EQ(h.uapi(true), kEINVAL);
        CHECK_EQ(h.uapi(false), kEINVAL);
        CHECK_EQ(h.lines.size(), before + 2);
        CHECK(h.lastLineHas(" stage=8 ev=refused rc=-22 req=8 on=0"));
        CHECK_EQ(h.m->resultCount(), 8);
        CHECK(h.summary().find("u=") == std::string::npos);
        CHECK(!h.m->uapiAttempted());
        CHECK(h.gateMode == Harness::Gate::Closed);
        if (maxStage == 6) CHECK_EQ(h.request(6), 0);
    }
}

void openCloseCycle() {
    Harness h;
    h.armD2();
    passTo(h, 5);
    CHECK_EQ(h.uapi(true), 0);
    CHECK_EQ(h.state(), std::string("running:8"));
    WorkItem w = h.next();
    CHECK(w.work == Work::UapiOpen);
    CHECK_EQ(w.stage, kStageU);
    CHECK_EQ(w.watchdogSeconds, 30u);
    CHECK(h.lastLineHas(" stage=8 ev=begin rc=0 wdog-s=30"));
    CHECK_EQ(h.m->running(), 8);
    CHECK(h.m->uapiAttempted());
    StageRecord *r = h.m->activeRecord();
    CHECK(r != nullptr);
    CHECK_EQ(r->addNumber("drm-register", 0), 0);
    CHECK_EQ(r->addNumber("nodes", 2), 0);
    h.m->step(4);
    h.now += 120;
    size_t kinds = h.kinds.size();
    CHECK(h.end(w, 0, EndKind::Returned) == Claim::Won);
    // CancelWatchdog, UapiGateOpen, UapiMonitorArm, Log, Publish
    CHECK_EQ(h.kinds.size(), kinds + 5);
    CHECK(h.kinds[kinds] == ActionKind::CancelWatchdog);
    CHECK(h.kinds[kinds + 1] == ActionKind::UapiGateOpen);
    CHECK(h.kinds[kinds + 2] == ActionKind::UapiMonitorArm);
    CHECK_EQ(h.state(), std::string("open"));
    CHECK_EQ(h.m->result(kStageU), kRcPass);
    CHECK_EQ(h.m->highest(), 5);
    CHECK_EQ(h.m->windowEpoch(), w.epoch);
    CHECK_EQ(h.monitorEpoch, w.epoch);
    CHECK(h.gateMode == Harness::Gate::Open);
    CHECK(h.lastLineHas(" stage=8 ev=uapi-open rc=1 elapsed-ms=120 progress=8004"));
    CHECK_EQ(h.summary(), std::string("s1=1 s2=1 s3=1 s4=1 s5=1 s6=0 r=0 u=1"));
    CHECK(!h.m->canStop());
    CHECK(h.m->deviceHeld());
    CHECK(h.m->shutdownQuiesceNeeded());
    CHECK(h.next().work == Work::None);  // nothing queued while open
    CHECK(h.m->activeRecord() == nullptr);

    h.now += 5000;
    CHECK_EQ(h.uapi(false), 0);
    CHECK(h.gateMode == Harness::Gate::Revoked);  // before the close item runs
    CHECK_EQ(h.monitorEpoch, w.epoch);            // in-flight entries drain under the monitor
    CHECK_EQ(h.state(), std::string("running:8"));
    WorkItem c = h.next();
    CHECK(c.work == Work::UapiClose);
    CHECK(c.epoch != w.epoch);
    CHECK(h.lastLineHas(" stage=8 ev=begin rc=0 wdog-s=30 window=close"));
    CHECK_EQ(h.m->activeRecord()->addNumber("drm-unregister", 0), 0);
    CHECK_EQ(h.m->activeRecord()->addNumber("nodes", 0), -kEINVAL);  // the open item's keys are kept
    h.now += 80;
    CHECK(h.end(c, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("armed-idle"));
    CHECK(h.m->uapiClosed());
    CHECK_EQ(h.m->result(kStageU), kRcPass);
    CHECK(h.lastLineHas(" stage=8 ev=uapi-close rc=1 elapsed-ms=5200"));
    const StageRecord &rec = h.m->record(kStageU);
    CHECK_EQ(rec.valueCount, 3u);
    CHECK(rec.seqEnd > rec.seqBegin);
    CHECK(h.registry().find("<key>BigSurfXeU</key>") != std::string::npos);
    CHECK_EQ(h.monitorEpoch, w.epoch);  // still watching until the handback is admitted

    CHECK_EQ(h.uapi(true), kEINVAL);  // one window per boot
    CHECK(h.lastLineHas(" req=8 on=1"));
    CHECK_EQ(h.request(6), 0);
    CHECK_EQ(h.monitorEpoch, 0u);
    CHECK(!h.uapiOverrun(w.epoch));  // the monitor was cancelled with the admitted handback
    WorkItem s6 = h.next();
    CHECK(s6.work == Work::Handback);
    CHECK(h.end(s6, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("released"));
    CHECK(h.m->canStop());
    CHECK_EQ(h.nvramWrites, 2u);
    CHECK_EQ(h.gateOpens, 1u);
    CHECK_EQ(h.gateRevokes, 1u);
    CHECK_EQ(h.gateFreezes, 0u);
}

void overrunOpen(bool panic) {
    Harness h;
    h.armD2(nullptr, true, panic);
    WorkItem w = openWindow(h);
    CHECK(!h.uapiOverrun(0));
    CHECK(!h.uapiOverrun(w.epoch + 1));
    CHECK_EQ(h.state(), std::string("open"));
    h.now += 11000;
    size_t kinds = h.kinds.size();
    CHECK(h.uapiOverrun(w.epoch));
    CHECK_EQ(h.state(), std::string("quarantined:8:8000"));
    CHECK_EQ(h.m->result(kStageU), kRcUapiOverrun);
    CHECK_EQ(h.irqDisabled, 1u);
    CHECK_EQ(h.panics, panic ? 1u : 0u);
    CHECK(h.gateMode == Harness::Gate::Frozen);
    CHECK_EQ(h.monitorEpoch, 0u);
    // MonitorCancel, GateFreeze, DisableIrq, Log, Publish (+ Panic)
    CHECK_EQ(h.kinds.size(), kinds + (panic ? 6u : 5u));
    CHECK(h.kinds[kinds + 2] == ActionKind::DisableIrq);
    bool found = false;
    for (const std::string &l : h.lines)
        if (l.find(" stage=8 ev=wdog rc=-1027 elapsed-ms=11050") != std::string::npos) found = true;
    CHECK(found);
    CHECK(!h.uapiOverrun(w.epoch));  // once
    CHECK(!h.m->canStop());
    CHECK(h.m->guardSet());
    CHECK_EQ(h.request(99), kEPERM);
    CHECK_EQ(h.request(6), kEPERM);
    CHECK_EQ(h.uapi(false), kEPERM);
    Actions a;
    CHECK(!h.m->release(ReleaseReason::Sleep, h.now, a));
    CHECK_EQ(a.count, 0u);
}

// The UapiOpen item overruns its own 30 s watchdog: quarantine as for any stage, the gate frozen though never
// opened, and the worker's late completion does not open the window.
void overrunWhileOpening() {
    Harness h;
    h.armD2();
    passTo(h, 5);
    CHECK_EQ(h.uapi(true), 0);
    WorkItem w = h.next();
    h.m->step(2);
    h.now += 30000;
    CHECK(h.fire(w.epoch) == Claim::Won);
    CHECK_EQ(h.state(), std::string("quarantined:8:8002"));
    CHECK_EQ(h.m->result(kStageU), kRcWatchdog);
    CHECK(h.gateMode == Harness::Gate::Frozen);
    CHECK_EQ(h.gateOpens, 0u);
    h.now += 2000;
    CHECK(h.end(w, 0, EndKind::Returned) == Claim::LostToFire);
    CHECK(h.lastLineHas(" stage=8 ev=late rc=0 late-ms=32000"));
    CHECK_EQ(h.gateOpens, 0u);
    CHECK(!h.uapiOverrun(w.epoch));
    CHECK(!h.m->canStop());

    // The close item overruns: also quarantined, gate frozen after the revoke.
    Harness c;
    c.armD2();
    openWindow(c);
    CHECK_EQ(c.uapi(false), 0);
    WorkItem wc = c.next();
    c.now += 31000;
    CHECK(c.fire(wc.epoch) == Claim::Won);
    CHECK_EQ(c.state(), std::string("quarantined:8:8000"));
    CHECK(c.gateMode == Harness::Gate::Frozen);
    CHECK(!c.m->uapiClosed());
}

void notQuiet() {
    Harness h;
    h.armD2();
    WorkItem w = openWindow(h);
    CHECK_EQ(h.request(6), kEBUSY);
    CHECK(h.lastLineHas(" stage=6 ev=refused rc=-16 req=6 reason=uapi-open"));
    CHECK_EQ(h.request(99), kEBUSY);
    CHECK(h.lastLineHas(" req=99 reason=uapi-open"));
    CHECK_EQ(h.rc6(), kEBUSY);
    CHECK_EQ(h.request(5), kEINVAL);
    closeWindow(h);
    h.m->setUapiQuiet(false);  // a process still holds an fd or a mapping
    CHECK_EQ(h.request(6), kEBUSY);
    CHECK(h.lastLineHas(" req=6 reason=uapi-live"));
    CHECK_EQ(h.request(99), kEBUSY);
    CHECK_EQ(h.rc6(), kEBUSY);
    CHECK_EQ(h.state(), std::string("armed-idle"));
    h.m->setUapiQuiet(true);
    CHECK_EQ(h.request(99), 0);
    WorkItem a = h.next();
    CHECK(a.work == Work::AbortRelease);
    CHECK(h.end(a, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("released"));
    (void)w;
}

void releaseWhileOpen() {
    Harness h;
    h.armD2();
    WorkItem w = openWindow(h);
    Actions a;
    CHECK(h.m->release(ReleaseReason::Sleep, h.now, a));
    // CancelWatchdog, MonitorCancel, GateFreeze, Log, Publish
    CHECK_EQ(a.count, 5u);
    CHECK(a.items[1].kind == ActionKind::UapiMonitorCancel);
    CHECK(a.items[2].kind == ActionKind::UapiGateFreeze);
    h.perform(a);
    CHECK_EQ(h.state(), std::string("released-held"));
    CHECK(h.gateMode == Harness::Gate::Frozen);
    CHECK(h.lastLineHas(" stage=0 ev=handback rc=0 reason=sleep"));
    CHECK(!h.uapiOverrun(w.epoch));
    CHECK_EQ(h.uapi(false), kEPERM);
    h.m->setUapiQuiet(false);
    CHECK_EQ(h.request(99), kEBUSY);
    CHECK(h.lastLineHas(" reason=uapi-live"));
    h.m->setUapiQuiet(true);
    CHECK_EQ(h.request(99), 0);
    WorkItem ab = h.next();
    CHECK(ab.work == Work::AbortRelease);
    CHECK(h.end(ab, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("released"));
    CHECK(h.m->canStop());

    // A release while the UapiOpen item executes is refused like any mid-stage release (A41).
    Harness r;
    r.armD2();
    passTo(r, 5);
    CHECK_EQ(r.uapi(true), 0);
    WorkItem wr = r.next();
    Actions none;
    CHECK(!r.m->release(ReleaseReason::Sleep, r.now, none));
    CHECK_EQ(none.count, 0u);
    // A release with the open request still queued (not begun) drops it.
    Harness q;
    q.armD2();
    passTo(q, 5);
    CHECK_EQ(q.uapi(true), 0);
    Actions qa;
    CHECK(q.m->release(ReleaseReason::Restart, q.now, qa));
    q.perform(qa);
    CHECK(q.next().work == Work::None);
    CHECK(q.gateMode == Harness::Gate::Closed);  // the window never began: nothing to freeze
    (void)wr;
}

void failedOpenClose() {
    Harness h;
    h.armD2();
    passTo(h, 5);
    CHECK_EQ(h.uapi(true), 0);
    WorkItem w = h.next();
    CHECK(h.end(w, kRcDrmRegister, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.state(), std::string("failed:8:-1028"));
    CHECK(h.lastLineHas(" stage=8 ev=end rc=-1028"));
    CHECK_EQ(h.gateOpens, 0u);
    CHECK_EQ(h.monitorEpoch, 0u);
    CHECK_EQ(h.uapi(true), kEINVAL);
    CHECK_EQ(h.uapi(false), kEINVAL);
    CHECK_EQ(h.request(6), kEINVAL);
    CHECK_EQ(h.request(99), 0);
    CHECK(h.next().work == Work::AbortRelease);

    Harness c;
    c.armD2();
    openWindow(c);
    closeWindow(c, kRcDrmUnregister);
    CHECK_EQ(c.state(), std::string("failed:8:-1029"));
    CHECK(c.lastLineHas(" stage=8 ev=uapi-close rc=-1029"));
    CHECK(c.m->uapiClosed());
    CHECK(c.gateMode == Harness::Gate::Revoked);
    CHECK_EQ(c.m->result(kStageU), kRcDrmUnregister);

    // A positive body rc is a protocol failure, as for every stage.
    Harness p;
    p.armD2();
    passTo(p, 5);
    CHECK_EQ(p.uapi(true), 0);
    WorkItem wp = p.next();
    CHECK(p.end(wp, 3, EndKind::Returned) == Claim::Won);
    CHECK_EQ(p.state(), std::string("failed:8:-1010"));
}

void afterRc6() {
    Harness h;
    h.armD2();
    passTo(h, 5);
    CHECK_EQ(h.rc6(), 0);
    h.drainPass();
    CHECK_EQ(h.m->result(kStageR), kRcPass);
    CHECK_EQ(h.uapi(true), 0);
    WorkItem w = h.next();
    CHECK(w.work == Work::UapiOpen);
    CHECK(h.end(w, 0, EndKind::Returned) == Claim::Won);
    CHECK_EQ(h.summary(), std::string("s1=1 s2=1 s3=1 s4=1 s5=1 s6=0 r=1 u=1"));
    // R after a clean close is admitted again (the window is gone and the gate is quiet).
    closeWindow(h);
    CHECK_EQ(h.rc6(), 0);
}

void overdueRule() {
    CHECK(!uapiEntryOverdue(UapiKind::Ioctl, 1000, kUapiNoDeadline, 11000));
    CHECK(uapiEntryOverdue(UapiKind::Ioctl, 1000, kUapiNoDeadline, 11001));
    // a close has no bound, as drm_release has none: it is slow past 10 s, never an overrun
    CHECK(!uapiEntryOverdue(UapiKind::Close, 0, kUapiNoDeadline, 10001));
    CHECK(!uapiEntryOverdue(UapiKind::Close, 0, kUapiNoDeadline, UINT64_MAX));
    CHECK(!uapiCloseSlow(0, 10000));
    CHECK(uapiCloseSlow(0, 10001));
    CHECK(!uapiCloseSlow(5000, 4000));  // clock regress
    CHECK(uapiEntryOverdue(UapiKind::Mmap, 0, kUapiNoDeadline, 10001));
    CHECK(uapiEntryOverdue(UapiKind::Open, 0, kUapiNoDeadline, 10001));
    CHECK(!uapiEntryOverdue(UapiKind::Ioctl, 5000, kUapiNoDeadline, 4000));  // clock regress
    CHECK(!uapiEntryOverdue(UapiKind::Wait, 0, 60000, 65000));
    CHECK(uapiEntryOverdue(UapiKind::Wait, 0, 60000, 65001));
    CHECK(!uapiEntryOverdue(UapiKind::Wait, 0, 60000, 30000));  // a long wait inside its deadline is fine
    CHECK(!uapiEntryOverdue(UapiKind::Wait, 0, kUapiNoDeadline, UINT64_MAX));
    CHECK(!uapiEntryOverdue(UapiKind::Wait, 0, UINT64_MAX - 1, UINT64_MAX));
    CHECK_EQ(std::string(uapiKindName(UapiKind::Wait)), std::string("wait"));
    CHECK_EQ(std::string(uapiKindName(UapiKind::Close)), std::string("close"));
}

}  // namespace

int main() {
    admissionMatrix();
    noUapiInD1();
    openCloseCycle();
    overrunOpen(false);
    overrunOpen(true);
    overrunWhileOpening();
    notQuiet();
    releaseWhileOpen();
    failedOpenClose();
    afterRc6();
    overdueRule();
    char extra[48];
    std::snprintf(extra, sizeof extra, "\"admission_cases\":%u", gCases);
    return finishSuite("uapi-window", extra);
}
