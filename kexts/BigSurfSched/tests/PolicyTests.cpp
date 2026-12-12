// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise placement, snapshot validation, trace publication and guard decisions.
#include "../Guard.hpp"
#include "../Policy.hpp"
#include "../Snapshot.hpp"
#include "../Trace.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bss;

namespace {
const Topology T = DefaultTopology;             // P = 0-3, E = 4-7
const Knobs K {0, DefaultUnparkQueue, 2000000, 500000, 0, 0};
constexpr int16_t Hi = 47, Lo = 4;

ThreadFacts facts(int base, int sched, uint8_t perfctl = PerfUI, uint8_t bound = 0) {
    return {int16_t(base), int16_t(sched), perfctl, bound};
}

// Every core busy with a UI thread at priority 47, nothing queued; tests then free what they need.
WakeView busy() {
    WakeView v {};
    v.hint = -1;
    for (auto &c : v.core) c = {Hi, PerfUI};
    return v;
}
void freeCores(WakeView &v, CpuMask m) {
    v.idle |= m;
    for (unsigned c = 0; c < PolicyCPUs; ++c)
        if (m >> c & 1) v.core[c] = {0, PerfIdle};
}
bool in(int cpu, CpuMask m) { return cpu >= 0 && (m >> cpu & 1); }

void classes() {
    struct { int base; PClass cls; } table[] = {
        {0, PClass::Background}, {4, PClass::Background}, {5, PClass::Utility}, {20, PClass::Utility},
        {21, PClass::Default}, {31, PClass::Default}, {32, PClass::Interactive}, {47, PClass::Interactive},
        {63, PClass::Interactive}, {64, PClass::Pass}, {-1, PClass::Pass}, {97, PClass::Pass},
    };
    for (auto &c : table) CHECK(classFromBasePri(c.base) == c.cls);
    const PClass byPerf[] = {PClass::Pass, PClass::Pass, PClass::Pass, PClass::Pass, PClass::Background, PClass::Utility,
                             PClass::Default, PClass::Interactive, PClass::Interactive, PClass::Interactive, PClass::Pass};
    for (unsigned c = 0; c <= 10; ++c) CHECK(classFromPerfcontrol(uint8_t(c)) == byPerf[c]);

    // Pass-through set: real-time by sched_pri, bound, kernel task, idle, real-time class, unknown.
    CHECK(classify(facts(40, 97), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(40, 40, PerfUI, 1), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(40, 40, PerfKernel), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(0, 0, PerfIdle), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(40, 40, PerfRealtime), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(40, 40, 0), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(80, 80, PerfNonUI), Override::Auto) == PClass::Pass);
    // base_pri drives the class: a decayed sched_pri does not move it.
    CHECK(classify(facts(47, 12), Override::Auto) == PClass::Interactive);
    CHECK(classify(facts(4, 4, PerfBackground), Override::Auto) == PClass::Background);
    CHECK(classify(facts(31, 31, PerfNonUI), Override::Auto) == PClass::Default);
    // Owner overrides replace the class of every non-PASS thread, never of a PASS one.
    CHECK(classify(facts(4, 4, PerfBackground), Override::Perf) == PClass::Interactive);
    CHECK(classify(facts(47, 47), Override::Eco) == PClass::Background);
    CHECK(classify(facts(47, 97), Override::Eco) == PClass::Pass);
    CHECK(classify(facts(40, 40, PerfKernel), Override::Perf) == PClass::Pass);
    CHECK(rank(PClass::Background) < rank(PClass::Utility) && rank(PClass::Utility) < rank(PClass::Default) &&
          rank(PClass::Default) < rank(PClass::Interactive) && rank(PClass::Interactive) < rank(PClass::Pass));
}

// Mode tables spelled out independently of DefaultTables, then each cell exercised through the decisions.
void tables() {
    const Rule any {Prefer::Any, Spill::Now, 0, 0};
    const Rule expected[ModeCount][RuleClasses] = {
        {{Prefer::P, Spill::Now, 1, 1}, any, any, {Prefer::E, Spill::Now, 0, 1}},
        {{Prefer::P, Spill::Now, 1, 1}, any, {Prefer::E, Spill::Now, 0, 1}, {Prefer::E, Spill::Never, 0, 1}},
        {{Prefer::P, Spill::Now, 1, 1}, {Prefer::E, Spill::Now, 0, 1}, {Prefer::E, Spill::Never, 0, 1},
         {Prefer::E, Spill::Never, 0, 1}},
    };
    const CpuMask parked[ModeCount] = {0, 0, 0x0c};
    for (unsigned m = 0; m < ModeCount; ++m) {
        CHECK(DefaultTables[m].parked == parked[m]);
        const Knobs k {parked[m], DefaultUnparkQueue, 2000000, 500000, 0, 0};
        for (unsigned c = 0; c < RuleClasses; ++c) {
            const Rule &r = DefaultTables[m].rule[c], &e = expected[m][c];
            CHECK(r.prefer == e.prefer && r.spill == e.spill && r.displace == e.displace && r.leave == e.leave);
            const PClass cls = PClass(c + 1);
            const CpuMask pref = clusterOf(T, r.prefer), other = CpuMask(0xff & ~pref);

            // Everything idle: the preferred cluster, never a parked core; ANY passes through.
            WakeView v = busy();
            freeCores(v, 0xff);
            Wake w = decideWake(T, k, r, cls, 30, v);
            if (r.prefer == Prefer::Any) { CHECK(w.outcome == WakeOutcome::Passed && w.cpu == -1); continue; }
            CHECK(w.outcome == WakeOutcome::Preferred && in(w.cpu, pref & ~k.parked) && w.cluster == pref && !w.parked);

            // Preferred cluster busy with higher-priority interactive work, the other idle: spill or queue.
            v = busy();
            freeCores(v, other);
            w = decideWake(T, k, r, cls, 30, v);
            if (r.spill == Spill::Now) CHECK(w.outcome == WakeOutcome::Spilled && in(w.cpu, other) && w.cluster == other);
            else CHECK(w.outcome == WakeOutcome::Queued && in(w.cpu, pref & ~k.parked) && w.cluster == pref);

            // Running on the other cluster with a preferred core idle: H2 follows the leave field.
            const int cpu = lowest(other & ~k.parked);
            Leave l = decideLeave(T, k, r, cls, cpu, pref, 10000000, 0);
            CHECK(l.leave == (r.leave != 0) && l.wants == (!r.leave ? WantsNone : r.prefer == Prefer::P ? WantsP : WantsE));
            if (l.leave) CHECK(l.cluster == pref);
        }
    }
}

// Synthetic non-urgent wakes have both a lower-priority busy P core and idle E cores.
void nonUrgentDisplace() {
    const Rule &r = DefaultTables[1].rule[row(PClass::Interactive)];
    struct Case { int16_t pri; int16_t p[4]; uint8_t c[4]; CpuMask idleE; int8_t old; };
    const Case cases[] = {
        {40, {42, 70, 42, 28}, {PerfUI, PerfAboveUI, PerfUI, PerfNonUI}, 0x60, 3},
        {41, {72, 26, 42, 26}, {PerfAboveUI, PerfNonUI, PerfUI, PerfNonUI}, 0xa0, 1},
        {42, {27, 74, 44, 74}, {PerfNonUI, PerfAboveUI, PerfUI, PerfAboveUI}, 0xc0, 0},
    };
    for (const Case &x : cases) {
        WakeView v = busy();
        for (unsigned c = 0; c < 4; ++c) v.core[c] = {x.p[c], x.c[c]};
        for (unsigned c = 4; c < 8; ++c) v.core[c] = {4, PerfBackground};
        freeCores(v, x.idleE);
        Wake w = decideWake(T, K, r, PClass::Interactive, x.pri, v);
        CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == lowest(x.idleE) && w.cluster == T.e);
        // Urgency or a lack of idle E cores restores displacement.
        w = decideWake(T, K, r, PClass::Interactive, 47, v);
        CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == x.old);
        v.idle = 0;
        for (unsigned c = 4; c < 8; ++c) v.core[c] = {4, PerfBackground};
        w = decideWake(T, K, r, PClass::Interactive, x.pri, v);
        CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == x.old);
    }
}

void spillAndDisplace() {
    const Rule &interactive = DefaultTables[1].rule[row(PClass::Interactive)];
    const Rule defaultPerf {Prefer::P, Spill::Now, 0, 1};
    // No idle core anywhere, spill now: the original decides, in the preferred pset.
    WakeView v = busy();
    Wake w = decideWake(T, K, interactive, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == -1 && w.cluster == T.p);

    // Displacement takes the P core running the lowest-priority thread of a lower class (no idle core anywhere,
    // so a non-urgent wake-up displaces too).
    v = busy();
    v.core[1] = {10, PerfBackground};
    v.core[2] = {15, PerfUtility};
    v.core[3] = {8, PerfUI};               // lower priority, same class: taken only when no lower class can be
    w = decideWake(T, K, interactive, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 1 && w.cluster == T.p);
    // Only when the waking thread outranks it; otherwise the same-class core at a lower priority (stock's
    // lp_processor), and with none it spills to the idle E core.
    w = decideWake(T, K, interactive, PClass::Interactive, 10, v);
    CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 3 && w.cluster == T.p && !w.prev);
    freeCores(v, T.e);
    w = decideWake(T, K, interactive, PClass::Interactive, 8, v);
    CHECK(w.outcome == WakeOutcome::Spilled && in(w.cpu, T.e));
    // With an E core idle only an urgent wake-up (>= 47) displaces; a non-urgent one takes the idle E core.
    w = decideWake(T, K, interactive, PClass::Interactive, 47, v);
    CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 1 && w.cluster == T.p);
    w = decideWake(T, K, interactive, PClass::Interactive, 46, v);
    CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == 4 && w.cluster == T.e);
    w = decideWake(T, K, interactive, PClass::Interactive, 10, v);
    CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == 4);
    // A higher-priority interactive thread takes the lowest-priority busy UI core.
    v = busy();
    v.core[0] = {45, PerfUI}; v.core[1] = {38, PerfUserInitiated}; v.core[2] = {49, PerfUI}; v.core[3] = {44, PerfUI};
    freeCores(v, T.e);
    w = decideWake(T, K, interactive, PClass::Interactive, 79, v);
    CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 1 && w.cluster == T.p);
    // Equal priority is not taken.
    v.core[1] = {79, PerfAboveUI};
    v.core[0] = v.core[2] = v.core[3] = {79, PerfUI};
    w = decideWake(T, K, interactive, PClass::Interactive, 79, v);
    CHECK(w.outcome == WakeOutcome::Spilled && in(w.cpu, T.e));
    // Real-time or kernel work on a P core is never displaced.
    v = busy();
    v.core[0] = {50, PerfRealtime};
    v.core[1] = {10, PerfRealtime};
    v.core[2] = {15, PerfKernel};
    v.core[3] = {12, PerfKernel};
    freeCores(v, T.e);
    w = decideWake(T, K, interactive, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Spilled);
    // A rule without displace never displaces.
    v = busy();
    v.core[0] = {4, PerfBackground};
    freeCores(v, T.e);
    w = decideWake(T, K, defaultPerf, PClass::Default, 30, v);
    CHECK(w.outcome == WakeOutcome::Spilled && in(w.cpu, T.e));

    // Spill never: queue on the preferred core with the lowest current_pri even with P cores idle.
    const Rule &bgBalanced = DefaultTables[1].rule[row(PClass::Background)];
    v = busy();
    v.core[6] = {3, PerfBackground};
    freeCores(v, T.p);
    w = decideWake(T, K, bgBalanced, PClass::Background, 4, v);
    CHECK(w.outcome == WakeOutcome::Queued && w.cpu == 6);
}

void hint() {
    const Rule &r = DefaultTables[1].rule[row(PClass::Interactive)];
    WakeView v = busy();
    freeCores(v, 0x0a | T.e);              // P cores 1 and 3 idle
    v.hint = 3;
    Wake w = decideWake(T, K, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::HintKept && w.cpu == 3);
    v.hint = 5;                             // idle, but not in the preferred set
    w = decideWake(T, K, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 1);
    v.hint = 0;                             // in the preferred set but busy
    w = decideWake(T, K, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 1);
}

// fixed-priority ABOVEUI user threads (base priority 79) are INTERACTIVE only with
// the aboveUI switch; nothing else changes class.
void aboveUi() {
    CHECK(classify(facts(79, 79, PerfAboveUI), Override::Auto) == PClass::Pass);
    CHECK(classify(facts(79, 79, PerfAboveUI), Override::Auto, true) == PClass::Interactive);
    CHECK(classify(facts(79, 79, PerfAboveUI), Override::Eco, true) == PClass::Interactive);   // no override
    CHECK(classify(facts(64, 64, PerfAboveUI), Override::Auto, true) == PClass::Interactive);
    CHECK(classify(facts(79, 97, PerfAboveUI), Override::Auto, true) == PClass::Pass);         // real-time now
    CHECK(classify(facts(79, 79, PerfAboveUI, 1), Override::Auto, true) == PClass::Pass);      // bound
    CHECK(classify(facts(79, 79, PerfKernel), Override::Auto, true) == PClass::Pass);
    CHECK(classify(facts(79, 79, PerfRealtime), Override::Auto, true) == PClass::Pass);
    CHECK(classify(facts(80, 80, PerfNonUI), Override::Auto, true) == PClass::Pass);
    CHECK(classify(facts(80, 80, PerfUI), Override::Auto, true) == PClass::Pass);
    CHECK(classify(facts(-1, 40, PerfAboveUI), Override::Auto, true) == PClass::Pass);
    CHECK(classify(facts(47, 47, PerfUI), Override::Eco, true) == PClass::Background);         // as without it
}

// the previous-core preference (Knobs::prevCore) for Interactive wake-ups, both tables that prefer P.
void previousCore() {
    Knobs on = K;
    on.prevCore = 1;
    for (unsigned m = 0; m < 2; ++m) {
        const Rule &r = DefaultTables[m].rule[row(PClass::Interactive)];
        WakeView v = busy();
        freeCores(v, 0x04 | T.e);           // P core 2 idle
        // The previous CPU idle and in the cluster: it is returned, with the switch and without it.
        v.hint = 2;
        const Knobs *const both[] = {&K, &on};
        for (const Knobs *k : both) {
            const Wake w = decideWake(T, *k, r, PClass::Interactive, 47, v);
            CHECK(w.outcome == WakeOutcome::HintKept && w.cpu == 2 && !w.prev);
        }
        // Busy with a DEFAULT thread at a lower priority: displaced onto it, ahead of the idle core 2.
        v.hint = 1;
        v.core[1] = {31, PerfNonUI};
        Wake w = decideWake(T, on, r, PClass::Interactive, 47, v);
        CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 1 && w.prev && w.cluster == T.p && !w.parked);
        // Non-urgent (<47) Interactive wake-ups take the idle P core directly instead of preempting the busy hint.
        CHECK(decideWake(T, on, r, PClass::Interactive, 37, v).outcome == WakeOutcome::Preferred);
        CHECK(decideWake(T, on, r, PClass::Interactive, 46, v).outcome == WakeOutcome::Preferred);
        CHECK(decideWake(T, on, r, PClass::Interactive, 79, v).outcome == WakeOutcome::Displaced);
        w = decideWake(T, K, r, PClass::Interactive, 47, v);   // switch off
        CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 2 && !w.prev);
        // Not taken: the same class there, a priority not below the thread's, a hint outside the cluster,
        // a class other than INTERACTIVE, a rule that does not displace.
        v.core[1] = {31, PerfUI};
        CHECK(decideWake(T, on, r, PClass::Interactive, 47, v).cpu == 2);
        v.core[1] = {47, PerfNonUI};
        CHECK(decideWake(T, on, r, PClass::Interactive, 47, v).cpu == 2);
        v.core[1] = {31, PerfNonUI};
        v.hint = 5;
        v.idle = CpuMask(v.idle & ~0x20);
        v.core[5] = {4, PerfBackground};
        CHECK(decideWake(T, on, r, PClass::Interactive, 47, v).outcome == WakeOutcome::Preferred);
        v.hint = 1;
        const Rule p {Prefer::P, Spill::Now, 0, 1};                          // custom DEFAULT: P, displace 0
        CHECK(decideWake(T, on, p, PClass::Default, 47, v).outcome == WakeOutcome::Preferred);
        Rule noDisplace = r;
        noDisplace.displace = 0;
        CHECK(decideWake(T, on, noDisplace, PClass::Interactive, 47, v).outcome == WakeOutcome::Preferred);
        // No idle P core: the previous core wins over the lowest-priority one.
        v = busy();
        freeCores(v, T.e);
        v.hint = 1;
        v.core[1] = {31, PerfNonUI};
        v.core[3] = {4, PerfBackground};
        w = decideWake(T, on, r, PClass::Interactive, 47, v);
        CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 1 && w.prev);
        w = decideWake(T, K, r, PClass::Interactive, 47, v);
        CHECK(w.outcome == WakeOutcome::Displaced && w.cpu == 3 && !w.prev);
    }
}

void leaveHysteresis() {
    const Rule &r = DefaultTables[1].rule[row(PClass::Interactive)];
    // On an E core with P core 2 idle: leave, upwards; not again within leave_min of the last forced leave.
    Leave l = decideLeave(T, K, r, PClass::Interactive, 5, 0x04, 5000000, 1000000);
    CHECK(l.leave && l.wants == WantsP && l.cluster == T.p);
    l = decideLeave(T, K, r, PClass::Interactive, 5, 0x04, 2999999, 1000000);
    CHECK(!l.leave && l.wants == WantsP);
    l = decideLeave(T, K, r, PClass::Interactive, 5, 0x04, 3000000, 1000000);
    CHECK(l.leave);
    // A repeated decision for the same thread still needs an idle P core.
    CHECK(decideLeave(T, K, r, PClass::Interactive, 5, 0x04, 1004000, 1000000, true).leave);
    CHECK(!decideLeave(T, K, r, PClass::Interactive, 5, T.e, 1004000, 1000000, true).leave);
    // Never for a queue: no idle preferred core, no leave, even with E cores idle.
    l = decideLeave(T, K, r, PClass::Interactive, 5, T.e, 5000000, 0);
    CHECK(!l.leave && l.wants == WantsP);
    // Already on the preferred cluster: nothing wanted.
    l = decideLeave(T, K, r, PClass::Interactive, 1, 0xff, 5000000, 0);
    CHECK(!l.leave && l.wants == WantsNone);
    // Down-migration is the same code: background on a P core with an E core idle.
    l = decideLeave(T, K, DefaultTables[1].rule[row(PClass::Background)], PClass::Background, 0, 0x80, 5000000, 0);
    CHECK(l.leave && l.wants == WantsE && l.cluster == T.e);
    CHECK(!decideLeave(T, K, r, PClass::Pass, 5, 0xff, 5000000, 0).leave);
    // A rule with leave 0 is never forced off, and wants nothing, so H3 does not ask its core.
    const Rule stay {Prefer::P, Spill::Now, 1, 0};
    l = decideLeave(T, K, stay, PClass::Interactive, 5, 0x04, 5000000, 0);
    CHECK(!l.leave && l.wants == WantsNone);
}

void parking() {
    const ModeTable &saver = DefaultTables[2];
    const Knobs k {saver.parked, 2, 2000000, 500000, 0, 0};
    const Rule &r = saver.rule[row(PClass::Interactive)];
    // Only the parked P cores 2, 3 are idle and the P queue is short: they stay out, the thread spills.
    WakeView v = busy();
    freeCores(v, 0x0c | 0x10);
    v.queueP = 0;
    Wake w = decideWake(T, k, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == 4);
    // This arrival brings the P queue to unpark_queue, so a parked core becomes eligible.
    v.queueP = 1;
    w = decideWake(T, k, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 2 && w.parked);
    // An unparked idle P core is preferred over a parked one whatever the queue.
    freeCores(v, 0x02);
    w = decideWake(T, k, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 1 && !w.parked);

    // H2: a parked core's thread leaves for an unparked idle core of its cluster, not for the other cluster.
    Leave l = decideLeave(T, k, r, PClass::Interactive, 2, 0x01, 5000000, 0);
    CHECK(l.leave && l.cluster == T.p);
    l = decideLeave(T, k, r, PClass::Interactive, 2, 0xf8, 5000000, 0);
    CHECK(!l.leave);
    // ANY on a parked core leaves for any unparked idle core.
    const Rule any {Prefer::Any, Spill::Now, 0, 0};
    l = decideLeave(T, k, any, PClass::Default, 3, 0x40, 5000000, 0);
    CHECK(l.leave && l.cluster == T.e && l.wants == WantsNone);
    CHECK(!decideLeave(T, k, any, PClass::Default, 1, 0x40, 5000000, 0).leave);
    // H3: a parked core going idle pulls nothing.
    IpiCore cores[PolicyCPUs] = {};
    for (auto &c : cores) c = {1, 4, PerfBackground, WantsNone, 0, 0};
    CHECK(decideIpi(T, k, saver.rule, 2, cores, 5000000) == -1);
}

void ipi() {
    const Rule *balanced = DefaultTables[1].rule;
    IpiCore cores[PolicyCPUs] = {};
    for (auto &c : cores) c = {1, Hi, PerfUI, WantsNone, 0, 0};
    // E core 5 went idle; P core 1 runs a background thread, which prefers E.
    cores[1] = {1, Lo, PerfBackground, WantsNone, 0, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == 1);
    // ipi_min per target core.
    cores[1].lastIpi = 4600000;
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == -1);
    CHECK(decideIpi(T, K, balanced, 5, cores, 5100000) == 1);
    // The wants byte of the thread running there now carries an override the cached class cannot show, in both
    // directions; a byte H2 wrote for another thread is ignored.
    cores[1] = {1, Hi, PerfUI, WantsE, 1, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == 1);
    cores[1] = {1, Lo, PerfBackground, WantsNone, 1, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == -1);
    cores[1] = {1, Hi, PerfUI, WantsE, 0, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == -1);
    // Real-time and idle cores are skipped; a P core going idle looks at E cores only.
    cores[1] = {1, 97, PerfBackground, WantsE, 1, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == -1);
    cores[1] = {0, Lo, PerfBackground, WantsNone, 0, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == -1);
    cores[6] = {1, Hi, PerfUI, WantsNone, 0, 0};
    CHECK(decideIpi(T, K, balanced, 0, cores, 5000000) == 4);   // E cores run UI threads, which prefer P
    for (auto &c : cores) c = {1, Hi, PerfUserInitiated, WantsNone, 0, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == -1);
    // A cached class whose rule never leaves is not asked.
    Rule stay[RuleClasses];
    for (unsigned i = 0; i < RuleClasses; ++i) stay[i] = balanced[i];
    stay[row(PClass::Background)].leave = 0;
    cores[1] = {1, Lo, PerfBackground, WantsNone, 0, 0};
    CHECK(decideIpi(T, K, balanced, 5, cores, 5000000) == 1);
    CHECK(decideIpi(T, K, stay, 5, cores, 5000000) == -1);
}

// The same decisions from the two layouts' inputs: layout B with the P pset holding CPUs 4-7, and layout A
// where one pset queue length stands for both clusters.
void layouts() {
    const Topology b {0xf0, 0x0f};
    const Rule &r = DefaultTables[1].rule[row(PClass::Interactive)];
    WakeView v = busy();
    freeCores(v, 0xff);
    Wake w = decideWake(b, K, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 4 && w.cluster == b.p);
    v = busy();
    freeCores(v, 0x01);
    w = decideWake(b, K, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == 0 && w.cluster == b.e);
    CHECK(validateParked(0x0c, b) == InputError::None && validateParked(0xf0, b) == InputError::Parked);

    // Layout A: one queue. Parked P cores join only when the shared queue reaches unpark_queue.
    const Knobs k {0x0c, 3, 2000000, 500000, 0, 0};
    v = busy();
    freeCores(v, 0x0c);
    v.queueP = v.queueE = 1;
    w = decideWake(T, k, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Spilled && w.cpu == -1);
    v.queueP = v.queueE = 2;
    w = decideWake(T, k, r, PClass::Interactive, 40, v);
    CHECK(w.outcome == WakeOutcome::Preferred && w.cpu == 2);
}

PolicyInput goodInput() {
    PolicyInput in {};
    in.version = PolicyInputVersion;
    in.size = sizeof(in);
    in.generation = 7;
    in.mode = PolicyMode::Saver;
    in.enabled = 1;
    in.parked = DefaultTables[2].parked;
    in.unparkQueue = 2;
    for (unsigned i = 0; i < RuleClasses; ++i) in.rules[i] = DefaultTables[2].rule[i];
    in.leaveMinUs = 2000;
    in.ipiMinUs = 500;
    in.overrideCount = 2;
    in.overrides[0] = {100, 1, 1000, Override::Perf, {}};
    in.overrides[1] = {200, 2, 2000, Override::Eco, {}};
    return in;
}

struct Resolver {
    std::vector<int32_t> gone;
    uint64_t operator()(int32_t pid, uint64_t unique, int32_t) {
        for (int32_t g : gone) if (g == pid) return 0;
        return UINT64_C(0xffffff8000000000) + uint64_t(pid) * 0x5a0 + (unique & 0xf);
    }
};

void snapshotValidation() {
    const PolicyInput good = goodInput();
    CHECK(validateInput(good, sizeof(good), T) == InputError::None);
    struct Case { void (*mutate)(PolicyInput &); InputError error; } cases[] = {
        {[](PolicyInput &i) { i.size = 4; }, InputError::Size},
        {[](PolicyInput &i) { i.version = 1; }, InputError::Version},
        {[](PolicyInput &i) { i.mode = PolicyMode(3); }, InputError::Mode},
        {[](PolicyInput &i) { i.enabled = 2; }, InputError::Enabled},
        {[](PolicyInput &i) { i.rules[1].prefer = Prefer(3); }, InputError::Rule},
        {[](PolicyInput &i) { i.rules[2].spill = Spill(2); }, InputError::Rule},
        {[](PolicyInput &i) { i.rules[0].displace = 2; }, InputError::Rule},
        {[](PolicyInput &i) { i.rules[3].leave = 255; }, InputError::Rule},
        {[](PolicyInput &i) { i.parked = 0x0f; }, InputError::Parked},
        {[](PolicyInput &i) { i.parked = 0xf0; }, InputError::Parked},
        {[](PolicyInput &i) { i.unparkQueue = 0; }, InputError::Unpark},
        {[](PolicyInput &i) { i.unparkQueue = 65; }, InputError::Unpark},
        {[](PolicyInput &i) { i.leaveMinUs = MaxIntervalUs + 1; }, InputError::Interval},
        {[](PolicyInput &i) { i.ipiMinUs = MaxIntervalUs + 1; }, InputError::Interval},
        {[](PolicyInput &i) { i.reserved = 1; }, InputError::Reserved},
        {[](PolicyInput &i) { i.overrideCount = MaxOverrides + 1; }, InputError::OverrideCount},
        {[](PolicyInput &i) { i.overrides[1].pid = 0; }, InputError::Override},
        {[](PolicyInput &i) { i.overrides[1].pid = -5; }, InputError::Override},
        {[](PolicyInput &i) { i.overrides[0].value = Override::Auto; }, InputError::Override},
        {[](PolicyInput &i) { i.overrides[0].value = Override(3); }, InputError::Override},
        {[](PolicyInput &i) { i.overrides[0].uniqueId = 0; }, InputError::Override},
        {[](PolicyInput &i) { i.overrides[1].reserved[2] = 1; }, InputError::Reserved},
        {[](PolicyInput &i) { i.overrides[1].pid = 100; }, InputError::Duplicate},
    };
    for (auto &c : cases) {
        PolicyInput in = good;
        c.mutate(in);
        CHECK(validateInput(in, sizeof(in), T) == c.error);
    }
    CHECK(validateInput(good, sizeof(good) - 1, T) == InputError::Size);
    CHECK(validateInput(good, sizeof(good), Topology {0x0f, 0x1f}) == InputError::Topology);
    CHECK(validateInput(good, sizeof(good), Topology {0x0f, 0}) == InputError::Topology);
    // An entry past overrideCount is not looked at.
    PolicyInput in = good;
    in.overrides[5].pid = -1;
    CHECK(validateInput(in, sizeof(in), T) == InputError::None);

    // A rejected input leaves the destination untouched (the inactive buffer is not half-built).
    PolicySnapshot s;
    builtinSnapshot(s, T, 0, 1, 1);
    const PolicySnapshot before = s;
    Resolver resolve;
    in = good;
    in.enabled = 9;
    CHECK(buildSnapshot(s, in, sizeof(in), T, 0, 1, 1, resolve) == InputError::Enabled);
    CHECK(memcmp(&s, &before, sizeof(s)) == 0);
}

void snapshotBuild() {
    PolicySnapshot s;
    builtinSnapshot(s, T, 1, 1, 1);
    CHECK(s.source == SnapshotSource::Builtin && s.mode == PolicyMode::Balanced && s.enabled == 1 && s.layout == 1);
    CHECK(s.knobs.parked == 0 && s.knobs.leaveMin == 2000000 && s.knobs.ipiMin == 500000 && s.knobs.unparkQueue == 2);
    for (unsigned i = 0; i < RuleClasses; ++i)
        CHECK(memcmp(&s.rules[i], &DefaultTables[1].rule[i], sizeof(Rule)) == 0);

    Resolver resolve;
    resolve.gone.push_back(200);
    PolicyInput in = goodInput();
    in.overrideCount = 3;
    in.overrides[2] = {300, 3, 3000, Override::Eco, {}};
    CHECK(buildSnapshot(s, in, sizeof(in), T, 0, 125, 3, resolve) == InputError::None);
    CHECK(s.source == SnapshotSource::Daemon && s.generation == 7 && s.mode == PolicyMode::Saver);
    CHECK(s.knobs.parked == 0x0c && s.knobs.leaveMin == 2000 * 1000 * 3 / 125 && s.knobs.ipiMin == 500 * 1000 * 3 / 125);
    CHECK(s.overrides == 2 && s.stale == 1 && s.dropped == 0);
    CHECK(lookup(s, resolve(100, 1000, 1)) == Override::Perf);
    CHECK(lookup(s, resolve(300, 3000, 3)) == Override::Eco);
    CHECK(lookup(s, UINT64_C(0xffffff8000000000) + 200 * 0x5a0) == Override::Auto);
    CHECK(lookup(s, 0) == Override::Auto);

    PolicyReport r {};
    report(r, s);
    CHECK(r.version == PolicyReportVersion && r.generation == 7 && r.mode == PolicyMode::Saver && r.parked == 0x0c &&
          r.overrides == 2 && r.stale == 1 && r.leaveMinUs == 2000 && r.topology.p == T.p && r.acting == 0);

    // Probe bound: keys that share a home slot fill at most HashProbes slots; the next one is dropped, and a
    // lookup of a colliding absent key stops after HashProbes probes.
    std::vector<uint64_t> same;
    for (uint64_t k = UINT64_C(0xffffff8000001000); same.size() < HashProbes + 2; k += 0x10)
        if (slotOf(k) == 17) same.push_back(k);
    clear(s);
    for (unsigned i = 0; i < HashProbes; ++i) CHECK(insert(s, same[i], Override::Eco));
    CHECK(!insert(s, same[HashProbes], Override::Eco));
    for (unsigned i = 0; i < HashProbes; ++i) CHECK(lookup(s, same[i]) == Override::Eco);
    CHECK(lookup(s, same[HashProbes + 1]) == Override::Auto);
    for (unsigned i = 0; i < HashSlots; ++i)
        CHECK(!s.slot[i].key || (i >= 17 && i < 17 + HashProbes));

    // Through buildSnapshot: a full input whose keys collide counts the overflow as dropped.
    struct Colliding {
        const std::vector<uint64_t> *keys;
        uint64_t operator()(int32_t pid, uint64_t, int32_t) { return (*keys)[unsigned(pid - 1) % keys->size()]; }
    } colliding {&same};
    in = goodInput();
    in.overrideCount = HashProbes + 2;
    for (unsigned i = 0; i < in.overrideCount; ++i) in.overrides[i] = {int32_t(i + 1), 1, i + 1, Override::Perf, {}};
    CHECK(buildSnapshot(s, in, sizeof(in), T, 0, 1, 1, colliding) == InputError::None);
    CHECK(s.overrides == HashProbes && s.dropped == 2);
}

void trace() {
    TraceRecord r = makeRecord(TraceKind::Leave, PClass::Utility, PolicyMode::Saver, 6, 2, UINT64_C(0x1234567890),
                               40, TraceOverride | TraceParked, UINT64_C(0x100000005), 77);
    CHECK(kindOf(r) == TraceKind::Leave && classOf(r) == PClass::Utility && modeOf(r) == PolicyMode::Saver);
    CHECK(lastCpuOf(r) == 6 && chosenCpuOf(r) == 2 && r.tid == 0x34567890 && r.timeUs == 5 && r.schedPri == 40 &&
          r.flags == (TraceOverride | TraceParked) && r.hookTicks == 77);
    r = makeRecord(TraceKind::Place, PClass::Pass, PolicyMode::Performance, -1, 15, 1, 0, 0, 0, 0);
    CHECK(lastCpuOf(r) == -1 && chosenCpuOf(r) == -1);

    // A ring copied while its writer keeps going: only intact records newer than `since` are taken.
    static TraceRing ring;
    for (uint32_t i = 0; i < 5000; ++i) push(ring, makeRecord(TraceKind::Place, PClass::Default, PolicyMode::Balanced, 0, 1, i, 0, 0, i, 0));
    CHECK(ring.write == 5000 && ring.record[5000 % RingRecords - 1].tid == 4999);
    const uint32_t before = ring.write;
    static TraceRing copy;
    copy = ring;
    for (uint32_t i = 5000; i < 5100; ++i) push(ring, makeRecord(TraceKind::Place, PClass::Default, PolicyMode::Balanced, 0, 1, i, 0, 0, i, 0));
    // Model a copy that raced the writer: slots it overwrote hold the newer sequence in the copy.
    for (uint32_t i = 5000; i < 5100; ++i) copy.record[i % RingRecords] = ring.record[i % RingRecords];
    const TraceRange range = readable(0, before, ring.write);
    CHECK(range.end == 5000 && range.first == 5100 + 1 - RingRecords && range.lost == range.first);
    CHECK(readable(4000, before, ring.write).first == 4000 && readable(4000, before, ring.write).lost == 0);
    for (uint32_t s = range.first; s != range.end; ++s) CHECK(copy.record[s % RingRecords].tid == s);
    TraceRange quiet = readable(4990, 5000, 5000);
    CHECK(quiet.first == 4990 && quiet.end == 5000 && quiet.lost == 0);
    // Sequence numbers wrap at 2^32.
    quiet = readable(UINT32_MAX - 2, 3, 3);
    CHECK(quiet.first == UINT32_MAX - 2 && quiet.end == 3 && quiet.lost == 0);
    // A copy overrun by more than a ring keeps nothing.
    TraceRange overrun = readable(0, 100, 100 + 2 * RingRecords);
    CHECK(overrun.first == overrun.end);

    Counters perCpu[2] = {};
    countWake(perCpu[0], PClass::Interactive, WakeOutcome::Spilled);
    countWake(perCpu[1], PClass::Interactive, WakeOutcome::Spilled);
    countLeave(perCpu[1], PClass::Background, false);
    perCpu[0].ipi = 3;
    Counters total;
    sum(total, perCpu, 2);
    CHECK(total.wake[1][unsigned(WakeOutcome::Spilled)] == 2 && total.leave[4][1] == 1 && total.ipi == 3);
}

void guard() {
    GuardStart g = guardAtStart({false, false, 0});
    CHECK(g.verdict == GuardVerdict::MayArm && g.streak == 0 && !g.moveSession);
    // A session left by an earlier boot: this boot runs stock, the streak counts it.
    g = guardAtStart({true, false, 0});
    CHECK(g.verdict == GuardVerdict::StockThisBoot && g.streak == 1 && g.moveSession);
    // The stock boot stops cleanly unarmed: the streak stays; the next boot arms.
    uint8_t streak = guardCleanStop(false, g.streak);
    CHECK(streak == 1 && guardAtStart({false, false, streak}).verdict == GuardVerdict::MayArm);
    // A second unclean armed boot in a row holds the kext disarmed, and keeps holding.
    g = guardAtStart({true, false, streak});
    CHECK(g.verdict == GuardVerdict::Held && g.streak == 2 && g.moveSession);
    CHECK(guardAtStart({false, false, g.streak}).verdict == GuardVerdict::Held);
    // An armed boot that stops cleanly clears the streak.
    CHECK(guardCleanStop(true, 1) == 0);
    // A daemon restart within the same boot is not an unclean boot.
    g = guardAtStart({true, true, 1});
    CHECK(g.verdict == GuardVerdict::MayArm && g.streak == 1 && !g.moveSession);
}
}  // namespace

int main() {
    classes();
    tables();
    spillAndDisplace();
    nonUrgentDisplace();
    hint();
    previousCore();
    aboveUi();
    leaveHysteresis();
    parking();
    ipi();
    layouts();
    snapshotValidation();
    snapshotBuild();
    trace();
    guard();
    printf("PolicyTests: %u checks passed\n", checks);
    return 0;
}
