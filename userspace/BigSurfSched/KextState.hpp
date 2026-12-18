// Reading the kext's H1 state from user space (#116), shared by bigsurf-sched and bigsurf-schedd.
#pragma once
#include <stdio.h>
#include <sys/sysctl.h>
#include <string>
#include "Hook.hpp"

namespace bss {
// kern.bigsurf_sched.stats (root) as text: calls, pass-through reasons, then for shadow and enforce the
// outcome by class (agree, differ with its direction, exact, by-stock), the wake outcomes by class and the
// time per decision; then H2 (leaves) and H3 (balance requests) by phase, class and direction (stage 4).
// tools/sched-report.py reads the `H2 enforce (forced leaves): ... leaves=N` line with `since_load_ms` for M4
// and the `H2 cost per decision` line for M6.
inline std::string hookStatsText() {
    static HookStats st;
    size_t size = sizeof(st);
    if (sysctlbyname("kern.bigsurf_sched.stats", &st, &size, nullptr, 0) || size != sizeof(st) ||
        st.version != HookStatsVersion)
        return "hook: unavailable\n";
    auto u = [](uint64_t v) { return (unsigned long long)v; };
    const double nsPerTick = st.tscTicks ? double(st.tscNs) / double(st.tscTicks) : 0;
    char line[320];
    snprintf(line, sizeof(line),
             "hook: installed=%u enable=%s calls=%llu shadow_calls=%llu enforce_calls=%llu self_off=%llu%s%s%s "
             "trace=1/%u\n  pass rt=%llu snapshot=%llu class=%llu\n",
             st.installed, enableName(Enable(st.enable)), u(st.calls), u(st.phaseCalls[InShadow]),
             u(st.phaseCalls[InEnforce]), u(st.violations), st.violations ? " (" : "",
             st.violations ? violationName(Violation(st.lastViolation)) : "", st.violations ? ")" : "",
             1u << st.traceShift, u(st.pass[PassRealtime]), u(st.pass[PassSnapshot]), u(st.pass[PassClass]));
    std::string s = line;
    // A review window can be seconds into a long boot. The reducer differences the
    // unrounded totals before converting TSC ticks to ns, including its H1 ring p99.
    snprintf(line, sizeof(line), "clock_ticks=%llu clock_ns=%llu\n", u(st.tscTicks), u(st.tscNs));
    s += line;
    static const char *const names[] = {"", "interactive", "default", "utility", "background"};
    static const char *const phases[] = {"shadow (stock result vs policy)", "enforce (returned result vs policy)"};
    for (unsigned p = 0; p < Phases; ++p) {
        snprintf(line, sizeof(line), "%s: decisions=%llu\n", phases[p], u(st.decisions[p]));
        s += line;
        for (unsigned c = 1; c < ClassSlots; ++c) {
            const ClassOutcome &o = st.out[p][c];
            const uint64_t other = o.differ - o.eWithIdleP - o.pWithIdleE;
            snprintf(line, sizeof(line),
                     "  %-11s agree=%llu differ=%llu (on-E-with-idle-P=%llu on-P-with-idle-E=%llu other=%llu) exact=%llu "
                     "by-stock=%llu\n",
                     names[c], u(o.agree), u(o.differ), u(o.eWithIdleP), u(o.pWithIdleE), u(other), u(o.exact),
                     u(o.byStock));
            s += line;
        }
        const uint64_t n = st.decisions[p];
        snprintf(line, sizeof(line),
                 "window_totals phase=%s h1_n=%llu h1_ticks=%llu place_ticks=%llu h2_n=%llu h2_ticks=%llu\n",
                 p == InShadow ? "shadow" : "enforce", u(n), u(st.decisionTicks[p]), u(st.placeTicks[p]),
                 u(st.avoidDecisions[p]), u(st.avoidTicks[p]));
        s += line;
        snprintf(line, sizeof(line),
                 "  time per decision: mean %.0f ns max %.0f ns; %s mean %.0f ns\n",
                 n ? double(st.decisionTicks[p]) / double(n) * nsPerTick : 0.0,
                 double(st.decisionTicksMax[p]) * nsPerTick,
                 p == InShadow ? "stock choose_processor_smt" : "hand-over + choose_processor_smt",
                 n ? double(st.placeTicks[p]) / double(n) * nsPerTick : 0.0);
        s += line;
    }
    snprintf(line, sizeof(line), "  enforce pulled back (spill never)=%llu; shadow errors=%llu\n", u(st.pulledBack),
             u(st.shadowErrors));
    s += line;
    s += "wake outcomes (both phases): preferred hint-kept displaced spilled queued passed\n";
    for (unsigned c = 1; c < ClassSlots; ++c) {
        snprintf(line, sizeof(line), "  %-11s %llu %llu %llu %llu %llu %llu\n", names[c], u(st.wake[c][0]), u(st.wake[c][1]),
                 u(st.wake[c][2]), u(st.wake[c][3]), u(st.wake[c][4]), u(st.wake[c][5]));
        s += line;
    }
    // H2 and H3 (stage 4).
    snprintf(line, sizeof(line),
             "H2 avoid: calls=%llu shadow_calls=%llu enforce_calls=%llu since_load_ms=%llu stock_leave=%llu\n"
             "  pass no-idle-other=%llu rt=%llu bound=%llu blocking=%llu class=%llu snapshot=%llu standby=%llu\n",
             u(st.avoidCalls), u(st.avoidPhaseCalls[InShadow]), u(st.avoidPhaseCalls[InEnforce]), u(st.tscNs / 1000000),
             u(st.avoidStock), u(st.avoidPass[AvoidNoIdle]), u(st.avoidPass[AvoidRealtime]), u(st.avoidPass[AvoidBound]),
             u(st.avoidPass[AvoidBlocking]), u(st.avoidPass[AvoidClass]), u(st.avoidPass[AvoidSnapshot]),
             u(st.avoidPass[AvoidMode]));
    s += line;
    static const char *const leavePhases[] = {"H2 shadow (would leave)", "H2 enforce (forced leaves)"};
    static const char *const requestPhases[] = {"H3 shadow (would request)", "H3 enforce (balance requests)"};
    for (unsigned p = 0; p < Phases; ++p) {
        uint64_t total = 0;
        for (unsigned c = 1; c < ClassSlots; ++c) total += st.leaves[p][c][ToP] + st.leaves[p][c][ToE];
        snprintf(line, sizeof(line),
                 "%s: decisions=%llu leaves=%llu held=%llu after-request answered=%llu ignored=%llu\n",
                 leavePhases[p], u(st.avoidDecisions[p]), u(total), u(st.leaveHeld[p]), u(st.requestAnswered[p]),
                 u(st.requestIgnored[p]));
        s += line;
        if (p == InEnforce) {
            snprintf(line, sizeof(line), "  placed by H1 after the leave: in the cluster left for=%llu elsewhere=%llu\n",
                     u(st.leaveLanded), u(st.leaveMissed));
            s += line;
        }
        for (unsigned c = 1; c < ClassSlots; ++c) {
            snprintf(line, sizeof(line), "  %-11s to-P=%llu to-E=%llu\n", names[c], u(st.leaves[p][c][ToP]),
                     u(st.leaves[p][c][ToE]));
            s += line;
        }
        const uint64_t n = st.avoidDecisions[p];
        snprintf(line, sizeof(line), "  H2 cost per decision: mean %.0f ns max %.0f ns\n",
                 n ? double(st.avoidTicks[p]) / double(n) * nsPerTick : 0.0, double(st.avoidTicksMax[p]) * nsPerTick);
        s += line;
    }
    snprintf(line, sizeof(line),
             "H3 balance: calls=%llu shadow_calls=%llu enforce_calls=%llu\n  pass snapshot=%llu standby-or-parked=%llu "
             "not-recommended=%llu\n",
             u(st.balanceCalls), u(st.balancePhaseCalls[InShadow]), u(st.balancePhaseCalls[InEnforce]),
             u(st.balancePass[BalanceSnapshot]), u(st.balancePass[BalanceMode]), u(st.balancePass[BalanceNotRecommended]));
    s += line;
    for (unsigned p = 0; p < Phases; ++p) {
        uint64_t total = 0;
        for (unsigned c = 0; c < ClassSlots; ++c) total += st.requests[p][c][ToP] + st.requests[p][c][ToE];
        snprintf(line, sizeof(line), "%s: decisions=%llu requests=%llu none=%llu\n", requestPhases[p],
                 u(st.balanceDecisions[p]), u(total), u(st.balanceNone[p]));
        s += line;
        for (unsigned c = 1; c < ClassSlots; ++c) {
            snprintf(line, sizeof(line), "  %-11s to-P=%llu to-E=%llu\n", names[c], u(st.requests[p][c][ToP]),
                     u(st.requests[p][c][ToE]));
            s += line;
        }
        const uint64_t n = st.balanceDecisions[p];
        snprintf(line, sizeof(line), "  H3 cost per decision: mean %.0f ns max %.0f ns\n",
                 n ? double(st.balanceTicks[p]) / double(n) * nsPerTick : 0.0, double(st.balanceTicksMax[p]) * nsPerTick);
        s += line;
    }
    return s;
}
}  // namespace bss
