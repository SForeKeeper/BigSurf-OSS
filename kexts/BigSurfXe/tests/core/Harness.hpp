// SPDX-License-Identifier: MIT
// Test model of the X6 service around StageMachine: performs the Actions (log lines, NVRAM guard, watchdog
// bookkeeping, registry publish) with a fake millisecond clock, and scripts the worker.
#ifndef BSXE_TESTS_HARNESS_HPP
#define BSXE_TESTS_HARNESS_HPP

#include "../../glue/core/CfgStats.hpp"
#include "../../glue/core/LogLine.hpp"
#include "../../glue/core/ResultSink.hpp"
#include "../../glue/core/StageMachine.hpp"
#include "Check.hpp"
#include "HostSink.hpp"

#include <memory>
#include <string>
#include <vector>

namespace bsxe_test {

struct Harness {
    bsxe::LogSequencer seq;
    bsxe::CfgStats cfg;
    std::unique_ptr<bsxe::StageMachine> m{new bsxe::StageMachine(seq, &cfg)};
    std::vector<std::string> lines;
    std::vector<bsxe::ActionKind> kinds;  // every action performed, in order
    std::string nvram;                    // bigsurfxe-guard value ("" = absent)
    unsigned nvramWrites = 0;             // set + delete operations
    std::string powerGuard;               // bigsurf-gpu-power-guard value ("" = absent; #109 D5)
    unsigned powerGuardWrites = 0;
    unsigned wakes = 0, publishes = 0, irqDisabled = 0, panics = 0;
    uint64_t armedEpoch = 0;
    uint32_t armedSeconds = 0;
    // D2 window as the service would run it: gate mode and the monitor's epoch (0 = not running).
    enum class Gate { Closed, Open, Revoked, Frozen } gateMode = Gate::Closed;
    uint64_t monitorEpoch = 0;
    unsigned gateOpens = 0, gateRevokes = 0, gateFreezes = 0;
    uint64_t now = 0;
    char lineBuf[bsxe::kLogLineMax + 1];

    void perform(const bsxe::Actions &a) {
        for (unsigned i = 0; i < a.count; ++i) {
            const bsxe::Action &x = a.items[i];
            kinds.push_back(x.kind);
            switch (x.kind) {
            case bsxe::ActionKind::WakeWorker: ++wakes; break;
            case bsxe::ActionKind::WriteGuard: nvram = m->guardValue(); ++nvramWrites; break;
            case bsxe::ActionKind::ClearGuard: nvram.clear(); ++nvramWrites; break;
            case bsxe::ActionKind::ArmWatchdog: armedEpoch = x.epoch; armedSeconds = x.value; break;
            case bsxe::ActionKind::CancelWatchdog: break;
            case bsxe::ActionKind::Log: {
                bsxe::LogLine l(lineBuf, sizeof lineBuf);
                const char *s = bsxe::formatAction(x, *m, l);
                CHECK(s != nullptr);
                lines.push_back(s);
                break;
            }
            case bsxe::ActionKind::Publish: ++publishes; break;
            case bsxe::ActionKind::DisableIrq: ++irqDisabled; break;
            case bsxe::ActionKind::Panic: ++panics; break;
            case bsxe::ActionKind::UapiGateOpen: gateMode = Gate::Open; ++gateOpens; break;
            case bsxe::ActionKind::UapiGateRevoke: gateMode = Gate::Revoked; ++gateRevokes; break;
            case bsxe::ActionKind::UapiGateFreeze: gateMode = Gate::Frozen; ++gateFreezes; break;
            case bsxe::ActionKind::UapiMonitorArm: monitorEpoch = x.epoch; break;
            case bsxe::ActionKind::UapiMonitorCancel: monitorEpoch = 0; break;
            case bsxe::ActionKind::WritePowerGuard:
                powerGuard = m->previousGuard() ? m->previousGuard() : "";
                ++powerGuardWrites;
                break;
            case bsxe::ActionKind::ClearPowerGuard: powerGuard.clear(); ++powerGuardWrites; break;
            }
        }
    }

    void arm(int maxStage = 6, const char *guard = nullptr, bool guardEnabled = true, bool panic = false,
             bool uapi = false) {
        bsxe::StageConfig c;
        c.maxStage = maxStage;
        c.guardEnabled = guardEnabled;
        c.watchdogPanic = panic;
        c.uapi = uapi;
        if (guard) nvram = guard;
        bsxe::Actions a;
        m->arm(c, guard, now, a);
        perform(a);
    }
    int request(int n) { bsxe::Actions a; int rc = m->requestStage(n, now, a); perform(a); return rc; }
    int rc6() { bsxe::Actions a; int rc = m->requestRc6(now, a); perform(a); return rc; }
    // D2: profile d2's arm (sub-stage U present).
    void armD2(const char *guard = nullptr, bool guardEnabled = true, bool panic = false) {
        arm(6, guard, guardEnabled, panic, true);
    }
    int uapi(bool on) { bsxe::Actions a; int rc = m->requestUapi(on, now, a); perform(a); return rc; }
    bool uapiOverrun(uint64_t epoch) {
        bsxe::Actions a;
        bool done = m->uapiOverrun(epoch, now, a);
        perform(a);
        return done;
    }
    int clearGuard() { bsxe::Actions a; int rc = m->clearGuard(now, a); perform(a); return rc; }
    // #109: arm with a GPU power level (and the power guard found at start, as the service passes it).
    void armPower(int level, const char *guard = nullptr, bool powerGuardFound = false) {
        bsxe::PowerConfig p;
        p.level = level;
        p.reason = level ? bsxe::PowerReason::BootArg : bsxe::PowerReason::Default;
        p.guardFound = powerGuardFound;
        if (guard) nvram = guard;
        if (powerGuardFound) powerGuard = "found";
        m->setPower(p);
        bsxe::Actions a;
        m->arm(bsxe::StageConfig(), guard, now, a);
        perform(a);
    }
    int clearPowerGuard() { bsxe::Actions a; int rc = m->clearPowerGuard(now, a); perform(a); return rc; }
    bsxe::WorkItem next() { bsxe::Actions a; auto w = m->next(now, a); perform(a); return w; }
    // #683/#948 S4 phases as the service runs them (BigSurfXe::pmRun): the monitor's cancel and re-arm performed.
    int suspendBegin() { bsxe::Actions a; int rc = m->suspendBegin(a, now); perform(a); return rc; }
    void suspendEnd(int32_t rc) { bsxe::Actions a; m->suspendEnd(rc, a, now); perform(a); }
    void resumeEnd(int32_t rc) { bsxe::Actions a; m->resumeEnd(rc, a, now); perform(a); }
    // Worker completes the active stage (claims the arbiter first, as X6 does).
    bsxe::Claim end(const bsxe::WorkItem &w, int32_t rc, bsxe::EndKind kind) {
        bsxe::Claim c = m->arbiter().complete(w.epoch);
        bsxe::Actions a;
        if (c == bsxe::Claim::Won) m->end(w.epoch, rc, kind, now, a);
        else if (c == bsxe::Claim::LostToFire) m->late(w.epoch, rc, now, a);
        perform(a);
        return c;
    }
    // Worker inside bsxe_gate(gateNumber) with the glue's pass-check result, as X6 does.
    bsxe::GateOutcome gate(const bsxe::WorkItem &w, int gateNumber, int32_t checkRc = 0) {
        bsxe::Claim c = m->arbiter().complete(w.epoch);
        bsxe::Actions a;
        bsxe::GateOutcome o = m->gate(c, w.epoch, gateNumber, checkRc, now, a);
        perform(a);
        return o;
    }
    bsxe::Claim fire(uint64_t epoch) {
        bsxe::Claim c = m->arbiter().fire(epoch);
        bsxe::Actions a;
        if (c == bsxe::Claim::Won) m->watchdogFired(epoch, now, a);
        perform(a);
        return c;
    }
    // Default kind for a passing stage: stages 2 and 3 end at their gate.
    static bsxe::EndKind kindFor(int stage) {
        return stage == 2 || stage == 3 ? bsxe::EndKind::AtGate : bsxe::EndKind::Returned;
    }
    // Runs queued work until the worker is idle; each stage takes `ms` and ends with rcFor(stage).
    template <class F> void drain(F rcFor, uint64_t ms = 100) {
        for (;;) {
            auto w = next();
            if (w.work == bsxe::Work::None) return;
            now += ms;
            int32_t rc = rcFor(w);
            if (rc == 0 && (w.stage == 2 || w.stage == 3)) {
                CHECK(gate(w, w.stage) == bsxe::GateOutcome::Park);
                continue;
            }
            end(w, rc, bsxe::EndKind::Returned);
        }
    }
    void drainPass(uint64_t ms = 100) { drain([](const bsxe::WorkItem &) { return 0; }, ms); }

    std::string state() const { char b[64]; CHECK(m->formatState(b, sizeof b)); return b; }
    std::string summary() const { char b[160]; CHECK(m->formatSummary(b, sizeof b)); return b; }
    // Appends a glue line that is not produced by the machine (scanout, irq-first, cfg-*), as bsxe_log_v1.
    void glueLine(int stage, bsxe::Event ev, int64_t rc, const char *pairs) {
        bsxe::LogLine l(lineBuf, sizeof lineBuf);
        CHECK(l.begin(seq.next(), now, stage, ev, rc));
        l.addPairs(pairs);
        lines.push_back(l.finish());
    }
    // What the service's uAPI sources would report (published as BigSurfXeUapi in a uapi build).
    bsxe::UapiStats uapiStats = [] { bsxe::UapiStats u; u.reset(); return u; }();
    std::string registry() const {
        HostSink s;
        CHECK(bsxe::publishAll(s, *m, &cfg));
        if (m->uapiEnabled()) CHECK(bsxe::publishUapi(s, uapiStats));
        CHECK(s.balanced());
        return s.plist();
    }
    bool lastLineHas(const char *needle) const {
        return !lines.empty() && lines.back().find(needle) != std::string::npos;
    }
};

}  // namespace bsxe_test

#endif
