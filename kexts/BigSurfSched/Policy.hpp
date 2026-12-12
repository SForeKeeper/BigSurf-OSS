// SPDX-License-Identifier: GPL-2.0-or-later
// Placement classes, mode tables and wake (H1), leave (H2) and IPI (H3) decisions.
// The caller supplies one snapshot. These decisions do not allocate, block or recurse.
#pragma once
#include <stdint.h>

namespace bss {
constexpr unsigned PolicyCPUs = 8;                 // CPU masks are one byte: the 4 P + 4 E cores
using CpuMask = uint8_t;
constexpr int16_t ForegroundPri = 47;                // BASEPRI_FOREGROUND: urgent preemption threshold (sched_prim.c:794)
constexpr int16_t RealtimePri = 97;                // BASEPRI_RTQUEUES, the test the stock function uses

enum class PClass : uint8_t { Pass, Interactive, Default, Utility, Background };
constexpr unsigned RuleClasses = 4;                // table rows Interactive..Background
inline unsigned row(PClass c) { return unsigned(c) - 1; }
// Interactive 4 > Default 3 > Utility 2 > Background 1; PASS (real-time, kernel, idle) is never lower.
inline unsigned rank(PClass c) { return c == PClass::Pass ? 5 : 5 - unsigned(c); }

enum class Prefer : uint8_t { Any, P, E };
enum class Spill : uint8_t { Now, Never };
// One cell of the rule table. Byte fields because the daemon sends rules in PolicyInput (Snapshot.hpp).
struct Rule { Prefer prefer; Spill spill; uint8_t displace, leave; };

enum class PolicyMode : uint8_t { Performance, Balanced, Saver };
constexpr unsigned ModeCount = 3;
enum class Override : uint8_t { Auto, Perf, Eco };

struct ModeTable { Rule rule[RuleClasses]; CpuMask parked; };

inline const char *modeName(PolicyMode m) {
    return m == PolicyMode::Performance ? "performance" : m == PolicyMode::Balanced ? "balanced"
                                                        : m == PolicyMode::Saver    ? "saver" : "?";
}
inline const char *overrideName(Override o) {
    return o == Override::Auto ? "auto" : o == Override::Perf ? "perf" : o == Override::Eco ? "eco" : "?";
}

// Initial rules. The kext holds only the Balanced row as its built-in table; the
// daemon uses all three when the rules file does not name a mode.
constexpr Rule AnyRule {Prefer::Any, Spill::Now, 0, 0};
constexpr ModeTable DefaultTables[ModeCount] = {
    // performance (Default passes through to stock like balanced so background/non-UI work does not saturate P cores)
    {{{Prefer::P, Spill::Now, 1, 1}, AnyRule, AnyRule, {Prefer::E, Spill::Now, 0, 1}}, 0},
    // balanced
    {{{Prefer::P, Spill::Now, 1, 1}, AnyRule, {Prefer::E, Spill::Now, 0, 1}, {Prefer::E, Spill::Never, 0, 1}}, 0},
    // saver: CPUs 2 and 3 soft-parked
    {{{Prefer::P, Spill::Now, 1, 1}, {Prefer::E, Spill::Now, 0, 1}, {Prefer::E, Spill::Never, 0, 1},
      {Prefer::E, Spill::Never, 0, 1}}, 0x0c},
};
constexpr uint32_t DefaultLeaveMinUs = 2000, DefaultIpiMinUs = 500;
constexpr uint8_t DefaultUnparkQueue = 2;

// thread_get_perfcontrol_class values (ProbeABI.hpp ThreadRecord).
enum : uint8_t {
    PerfIdle = 1, PerfKernel, PerfRealtime, PerfBackground, PerfUtility, PerfNonUI, PerfUI, PerfAboveUI, PerfUserInitiated
};

// Class of a thread running on another core, from the kernel's cached current_perfctl_class (H1
// displacement, H3). Unknown values are PASS.
inline PClass classFromPerfcontrol(uint8_t c) {
    switch (c) {
    case PerfBackground: return PClass::Background;
    case PerfUtility: return PClass::Utility;
    case PerfNonUI: return PClass::Default;
    case PerfUI: case PerfAboveUI: case PerfUserInitiated: return PClass::Interactive;
    default: return PClass::Pass;
    }
}

// Classify by base_pri, so timeshare decay never changes the class. User threads are
// 0..63; anything above is a kernel or real-time base priority and is passed through.
inline PClass classFromBasePri(int basePri) {
    if (basePri < 0 || basePri > 63) return PClass::Pass;
    if (basePri >= 32) return PClass::Interactive;
    if (basePri >= 21) return PClass::Default;
    if (basePri >= 5) return PClass::Utility;
    return PClass::Background;
}

// What the hook reads about the thread it places: base_pri and sched_pri, the kernel's perfcontrol class
// (only for the pass-through set: kernel task, idle, real-time) and whether it is bound.
struct ThreadFacts { int16_t basePri, schedPri; uint8_t perfctl, bound; };

// Fixed-priority ABOVEUI threads can opt into Interactive placement.
// Owner overrides do not apply to those threads.
inline bool isAboveUI(const ThreadFacts &t, bool aboveUI) {
    return aboveUI && t.perfctl == PerfAboveUI && t.basePri > 63 && t.basePri < RealtimePri;
}

inline PClass classify(const ThreadFacts &t, Override o, bool aboveUI = false) {
    if (t.bound || t.schedPri >= RealtimePri) return PClass::Pass;
    if (classFromPerfcontrol(t.perfctl) == PClass::Pass) return PClass::Pass;
    const PClass c = classFromBasePri(t.basePri);
    if (c == PClass::Pass) return isAboveUI(t, aboveUI) ? PClass::Interactive : c;
    return o == Override::Perf ? PClass::Interactive : o == Override::Eco ? PClass::Background : c;
}

struct Topology { CpuMask p, e; };
// Three bit planes encode the ordinal of each CPU among eight scores. Equal
// scores share an ordinal. This leaves room for both parking masks in the same
// atomic publication and keeps comparisons at splsched independent of CPU count.
struct CpuOrder {
    CpuMask plane[3];
    uint8_t active;
    explicit operator bool() const { return active != 0; }
    CpuMask higher(int cpu) const {
        CpuMask better = 0;
        // A difference at a more significant bit overrides all lower bits.
        for (CpuMask ones : plane)
            better = (ones & (1u << cpu)) ? CpuMask(better & ones) : CpuMask(better | ones);
        return better;
    }
};
// Knobs of the published snapshot; times in mach_absolute_time ticks. prevCore: the previous-core preference of
// decideWake; aboveUI: the classify() rule for fixed-priority ABOVEUI threads. Both set by the kext's
// boot switches, 0 otherwise.
struct Knobs {
    CpuMask parked;
    uint8_t unparkQueue;
    uint64_t leaveMin, ipiMin;
    uint8_t prevCore, aboveUI;
    CpuMask excluded = 0;               // 0/0 rows cannot be reopened by queue pressure
    CpuOrder order {};
};

inline CpuMask bit(int cpu) { return cpu >= 0 && unsigned(cpu) < PolicyCPUs ? CpuMask(1u << cpu) : 0; }
inline int lowest(CpuMask m) { return m ? __builtin_ctz(m) : -1; }
// Keep the caller's tie choice (last CPU, stock, or first CPU) among equally ranked siblings.
inline int rankedCpu(CpuMask candidates, int tie, const CpuOrder &order) {
    if (order && candidates) {
        for (int i = 2; i >= 0; --i) {
            const CpuMask upper = candidates & order.plane[i];
            if (upper) candidates = upper;
        }
    }
    return (bit(tie) & candidates) ? tie : lowest(candidates);
}
inline CpuMask clusterOf(const Topology &t, Prefer p) {
    return p == Prefer::P ? t.p : p == Prefer::E ? t.e : CpuMask(t.p | t.e);
}

// Cores of `cluster` H1 may use. A parked core joins only when no unparked core of the cluster is idle and
// the arriving thread would bring the shared queue to unparkQueue (H1 runs before enqueue).
inline CpuMask usable(CpuMask cluster, CpuMask idle, uint8_t queue, const Knobs &k) {
    cluster &= CpuMask(~k.excluded);
    const CpuMask open = cluster & CpuMask(~k.parked);
    if (!open && k.excluded) return cluster;
    return !(idle & open) && unsigned(queue) + 1 >= k.unparkQueue ? cluster : open;
}

// Cached state of a core (unlocked hints).
struct CoreState { int16_t currentPri; uint8_t perfctl; };
// Layout B: idle is the OR of the two psets' idle-and-recommended words and the queues are the two psets'.
// Layout A: one pset's word, and its one queue length in both fields.
struct WakeView {
    CpuMask idle;
    int8_t hint;                 // the thread's last CPU, -1 for none
    uint8_t queueP, queueE;
    CoreState core[PolicyCPUs];
};

enum class WakeOutcome : uint8_t { Preferred, HintKept, Displaced, Spilled, Queued, Passed };
constexpr unsigned WakeOutcomes = 6;
// cpu: the processor to return (Preferred, HintKept, Displaced, Queued), or the other cluster's idle core
// the original is expected to take (Spilled; -1 when nothing is idle and the original decides).
// cluster: the pset to hand to the original in layout B. prev: a Displaced decision taken by the previous-core
// preference (cpu is the hint, and the preferred cluster may have an idle core); enforce returns that processor
// itself, because the original would take the idle core.
struct Wake { WakeOutcome outcome; int8_t cpu; CpuMask cluster; bool parked, prev; };

// The previous-core preference: an Interactive wake-up whose last CPU is a usable core
// of its preferred cluster, busy with a lower-class thread at a lower priority, goes back to that CPU and preempts
// it, ahead of an idle core of the cluster. The preempted thread is re-dispatched through thread_setrun
// (sched_prim.c:3635-3670) and takes the idle core instead. Linux's select_idle_sibling prefers an idle CPU to a
// busy previous one; this departs from it so that a frame thread keeps its core's caches and that core's HWP
// controller sees the frame load instead of four controllers seeing a quarter each. The hook loads the
// previous core's cached state only when this can apply (Hook.hpp decide).
// Gated on schedPri >= ForegroundPri (47) so non-urgent (<47) Interactive wake-ups take an idle P core
// immediately instead of triggering XNU's 50 us non-urgent preemption timer on a busy previous core.
inline bool prevCandidate(const Knobs &k, const Rule &r, PClass cls, int16_t schedPri, CpuMask usePref, CpuMask idle,
                          int hint) {
    return k.prevCore && cls == PClass::Interactive && r.displace && schedPri >= ForegroundPri &&
           (bit(hint) & usePref & CpuMask(~idle)) &&
           !(k.order && (k.order.higher(hint) & usePref & idle));
}

inline Wake decideWake(const Topology &t, const Knobs &k, const Rule &r, PClass cls, int16_t schedPri,
                       const WakeView &v) {
    if (cls == PClass::Pass || r.prefer == Prefer::Any) return {WakeOutcome::Passed, -1, 0, false, false};
    const CpuMask pref = clusterOf(t, r.prefer), other = CpuMask((t.p | t.e) & ~pref);
    const bool p = r.prefer == Prefer::P;
    const CpuMask usePref = usable(pref, v.idle, p ? v.queueP : v.queueE, k);
    const CpuMask pick = v.idle & usePref;
    if (prevCandidate(k, r, cls, schedPri, usePref, v.idle, v.hint)) {
        const CoreState &h = v.core[v.hint];
        if (rank(classFromPerfcontrol(h.perfctl)) < rank(cls) && schedPri > h.currentPri)
            return {WakeOutcome::Displaced, v.hint, pref, (bit(v.hint) & k.parked) != 0, true};
    }
    if (pick) {
        const int c = rankedCpu(pick, v.hint, k.order);
        if (c == v.hint) return {WakeOutcome::HintKept, v.hint, pref, (bit(v.hint) & k.parked) != 0, false};
        return {WakeOutcome::Preferred, int8_t(c), pref, (bit(c) & k.parked) != 0, false};
    }
    const CpuMask spill = v.idle & usable(other, v.idle, p ? v.queueE : v.queueP, k);
    // A non-urgent wake-up (< 47, sched_prim.c:794) preempts a busy core only through XNU's non-urgent path, which
    // defers the switch up to the 50 us preemption timer while that core runs kernel code; with an idle core of the
    // other cluster it takes that core instead, as stock does, and H2/H3 bring it back when a preferred core idles.
    // The previous-core preference has the same gate.
    const bool displace = r.displace && !(schedPri < ForegroundPri && spill && r.spill != Spill::Never);
    const auto betterVictim = [&](int cpu, int best) {
        if (best < 0) return true;
        if (v.core[cpu].currentPri != v.core[best].currentPri)
            return v.core[cpu].currentPri < v.core[best].currentPri;
        return k.order && (k.order.higher(best) & bit(cpu));
    };
    if (displace) {
        int best = -1;
        for (unsigned c = 0; c < PolicyCPUs; ++c)
            if ((usePref >> c & 1) && rank(classFromPerfcontrol(v.core[c].perfctl)) < rank(cls) &&
                betterVictim(int(c), best))
                best = int(c);
        if (best >= 0 && schedPri > v.core[best].currentPri)
            return {WakeOutcome::Displaced, int8_t(best), pref, (bit(best) & k.parked) != 0, false};
        // With no lower class available, try the lowest priority in the same class.
        best = -1;
        for (unsigned c = 0; c < PolicyCPUs; ++c)
            if ((usePref >> c & 1) && rank(classFromPerfcontrol(v.core[c].perfctl)) == rank(cls) &&
                betterVictim(int(c), best))
                best = int(c);
        if (best >= 0 && schedPri > v.core[best].currentPri)
            return {WakeOutcome::Displaced, int8_t(best), pref, (bit(best) & k.parked) != 0, false};
    }
    if (r.spill == Spill::Never) {
        int best = -1;
        for (unsigned c = 0; c < PolicyCPUs; ++c)
            if ((usePref >> c & 1) && betterVictim(int(c), best)) best = int(c);
        if (best < 0) return {WakeOutcome::Passed, -1, 0, false, false};
        return {WakeOutcome::Queued, int8_t(best), pref, (bit(best) & k.parked) != 0, false};
    }
    if (!spill) return {WakeOutcome::Spilled, -1, pref, false, false};
    const int c = rankedCpu(spill, -1, k.order);
    return {WakeOutcome::Spilled, int8_t(c), other, (bit(c) & k.parked) != 0, false};
}

// H2 for the thread running on `cpu`. wants: the cluster the thread would leave for (WantsNone when it is where
// it belongs or its rule never forces a leave), the byte H3 reads. cluster: where it would go (up = P, down = E).
enum : uint8_t { WantsNone, WantsP, WantsE };
struct Leave { bool leave; uint8_t wants; CpuMask cluster; };

// A repeated decision for the same thread confirms the last leave.
// Apply leave_min only between different threads.
inline Leave decideLeave(const Topology &t, const Knobs &k, const Rule &r, PClass cls, int cpu, CpuMask idle,
                         uint64_t now, uint64_t lastLeave, bool again = false) {
    if (cls == PClass::Pass) return {false, WantsNone, 0};
    const CpuMask here = bit(cpu), pref = clusterOf(t, r.prefer);
    const bool parkedHere = (here & k.parked) != 0;
    // A parked core is "not preferred" for every class: its thread leaves for an unparked idle core of
    // its preferred cluster (any cluster for ANY) whatever the leave field says.
    if (!parkedHere && (r.prefer == Prefer::Any || (pref & here))) return {false, WantsNone, 0};
    // A rule with leave 0 is never forced off a core, so H3 must not ask its core to reschedule.
    if (!parkedHere && !r.leave) return {false, WantsNone, 0};
    const uint8_t wants = r.prefer == Prefer::P ? WantsP : r.prefer == Prefer::E ? WantsE : WantsNone;
    const CpuMask target = idle & pref & CpuMask(~k.parked);
    // Hysteresis 1: only for an idle core at this instant; 2: leave_min between two forced leaves.
    if (!target || (!again && now - lastLeave < k.leaveMin)) return {false, wants, 0};
    return {true, wants, (target & t.p) ? t.p : t.e};
}

// H3 on `self`, just marked idle: the core of the other cluster to send one IPI to, or -1. A core qualifies
// when it runs a non-real-time thread that would leave for this cluster, and its last IPI is at least ipi_min
// old (hysteresis 3). A new P idle event may ask a core with an Interactive thread again inside ipi_min once that
// core's H2 has answered the prior request and there is no eligible alternative.
// This gives separate idle cores a chance to pull different threads. Whether a thread would
// leave comes from the core's wants byte when H2 on that core classified the thread running there now (known:
// the byte's thread is the core's active_thread), else from the kernel's cached perfcontrol class and the table
// (prefer this cluster, leave 1). A parked core does not pull work.
struct IpiCore {
    uint8_t running;
    int16_t currentPri;
    uint8_t perfctl, wants, known;
    uint64_t lastIpi;
    bool retryAnswered = false;
    PClass knownClass = PClass::Pass;
};

inline int decideIpi(const Topology &t, const Knobs &k, const Rule *table, int self, const IpiCore *core,
                     uint64_t now) {
    const CpuMask me = bit(self);
    if (!me || (me & k.parked)) return -1;
    const bool mineP = (t.p & me) != 0;
    const Prefer mine = mineP ? Prefer::P : Prefer::E;
    const uint8_t mineWants = mineP ? WantsP : WantsE;
    const CpuMask other = mineP ? t.e : t.p;
    int answered = -1;   // the first core asked inside ipi_min whose H2 has answered
    for (unsigned c = 0; c < PolicyCPUs; ++c) {
        if (!(other >> c & 1)) continue;
        const IpiCore &x = core[c];
        if (!x.running || x.currentPri >= RealtimePri) continue;
        const PClass cls = classFromPerfcontrol(x.perfctl);
        const bool wanted = x.known ? x.wants == mineWants
                                    : cls != PClass::Pass && table[row(cls)].prefer == mine && table[row(cls)].leave;
        const PClass effective = x.known ? x.knownClass : cls;
        if (!wanted || now < x.lastIpi) continue;
        if (now - x.lastIpi >= k.ipiMin) return int(c);
        if (answered < 0 && mineP && x.retryAnswered && effective == PClass::Interactive) answered = int(c);
    }
    return answered;
}
}  // namespace bss
