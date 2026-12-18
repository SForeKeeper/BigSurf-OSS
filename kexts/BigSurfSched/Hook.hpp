// Wake placement, migration, idle balance and ordinary dequeue for BigSurfSched.
// BigSurfSched.cpp instantiates these wrappers with kernel accessors. HookTests.cpp
// uses the same wrappers with a double that checks pset ownership and operation counts.
//
// The caller runs at splsched. Only one pset lock may be held during a handoff.
// Shadow compares the proposed wake CPU against stock. Enforce returns with the
// chosen CPU's pset locked, as XNU thread_setrun requires. The dequeue path runs
// under the local pset lock and delegates bound queue removal to XNU.
#pragma once
#include <stdint.h>
#include "KernelABI.hpp"
#include "Policy.hpp"
#include "Snapshot.hpp"
#include "Trace.hpp"
#include "../BigSurfPower/Link.hpp"

namespace bss {
enum class Enable : uint8_t { Off, Shadow, Enforce };
inline const char *enableName(Enable e) {
    return e == Enable::Shadow ? "shadow" : e == Enable::Enforce ? "enforce" : e == Enable::Off ? "off" : "?";
}

// Why a call made no decision: real-time (checked first), no enabled snapshot, the thread's class is PASS
// (kernel task, idle, real-time perfcontrol class). PassMode retains its slot in the v4 stats ABI.
enum : unsigned { PassRealtime, PassSnapshot, PassClass, PassMode, PassReasons };
constexpr unsigned ClassSlots = RuleClasses + 1;   // indexed by PClass, including hardware exclusions for unbound PASS wakes
enum : unsigned { InShadow, InEnforce, Phases };

// What enforce can see wrong in values it already loads. The first one switches enforce off (selfOff).
//   NullResult   the original returned NULL. In layout B with every CPU online and both psets recommended it
//                does so only when a processor goes offline or is derecommended mid-choice
//                (sched_prim.c:5536-5541), which nothing does on this machine (no CLPC, no CPU offlining).
//   ForeignCpu   the result's cpu_id is outside 0..7: not a processor of processor_array.
//   ForeignPset  a `never` result outside the preferred cluster whose processor_set is not the other layout
//                pset: the published topology and the psets disagree.
//   EmptyTarget  the preferred pset has no available, recommended CPU under its lock.
//   ForeignProcessor  H2 or H3 was passed a processor that is not processor_array[cpu_number()]: both callers of
//                each pass current_processor() (2.4), and the hooks take the cluster from the CPU number.
enum class Violation : uint8_t { None, NullResult, ForeignCpu, ForeignPset, EmptyTarget, ForeignProcessor };
inline const char *violationName(Violation v) {
    static const char *const names[] = {"none", "null result", "cpu_id outside 0-7", "pset outside the layout",
                                        "preferred pset has no usable CPU", "H2/H3 processor is not the current CPU's"};
    return unsigned(v) < 6 ? names[unsigned(v)] : "?";
}

// H2 calls that made no leave decision, after the original said stay: the other cluster has no idle core (the
// cheapest exit, taken first), real-time, bound, about to block (thread_select asks before it uses
// still_running, 2.4), class PASS, no enabled snapshot, or dark standby.
enum : unsigned { AvoidNoIdle, AvoidRealtime, AvoidBound, AvoidBlocking, AvoidClass, AvoidSnapshot, AvoidMode,
                  AvoidReasons };
// H3 calls that looked at no core: no enabled snapshot, dark standby or a parked core, or this core is not recommended.
enum : unsigned { BalanceSnapshot, BalanceMode, BalanceNotRecommended, BalanceReasons };
// Direction of a leave or a balance request: the thread moves to the P cluster (up) or the E cluster (down).
enum : unsigned { ToP, ToE, Directions };
// #698 per-dispatch bind. Why enforce placed an Interactive thread on a P core without binding it there: the core
// runs a thread the placed one does not preempt (stock may have queued it behind that thread; bound, no other P
// core could take it), or the core already holds BindSlots binds not yet cleared. Clears by the state at the
// off-core callout: enforce on, enforce stepped down (off or shadow: a request, self-off, sleep), the thread
// terminating.
enum : unsigned { BindSkipBusy, BindSkipFull, BindSkipReasons };
enum : unsigned { ClearEnforce, ClearSteppedDown, ClearTerminate, ClearReasons };
constexpr unsigned BindSlots = 8;

// Per class and phase. agree: the CPU (stock in shadow, returned in enforce) is in the cluster the policy hands
// to the original; differ: it is not, split by direction: on E while a P core was idle, on P while an E core was
// idle, other (differ minus both); exact: it is the CPU the policy names; byStock: the policy leaves the choice
// to the original (prefer ANY, or no idle core anywhere for a spilling class).
struct ClassOutcome { uint64_t agree, differ, eWithIdleP, pWithIdleE, exact, byStock; };

// One CPU's block, written only by the hook on that CPU, read unlocked by the stats reader. Times are TSC
// ticks; the reader converts them with the TSC rate it measures (HookStats::tscTicks / tscNs).
//   decisionTicks  from after the real-time test to the decision (shadow: after the original; enforce: before)
//   placeTicks     shadow: the original on its own; enforce: the lock hand-over, the original, any fix-up
struct alignas(64) HookCpu {
    uint64_t calls;
    uint64_t phaseCalls[Phases];
    uint64_t pass[PassReasons];
    ClassOutcome out[Phases][ClassSlots];
    uint64_t decisions[Phases], decisionTicks[Phases], decisionTicksMax[Phases], placeTicks[Phases];
    uint64_t hfiExcludedPicks; // non-RT H1 placements on a 0/0 CPU, including XNU availability fallback
    uint64_t hfiRanked;       // enforce returned a strictly higher-ranked CPU than its initial choice
    uint64_t pulledBack;      // enforce: `never` results brought back from the other pset
    uint64_t shadowErrors;    // shadow: the original returned NULL or a CPU outside 0..7
    uint64_t sampled;         // decisions seen by the trace sampler
    Counters counters;
    TraceRing *ring;

    // H2 (stage 4). leaves: shadow would leave / enforce forced leaves, by class and direction; held: a leave the
    // leave_min timer refused; landed/missed (enforce): the next H1 call on this CPU for the thread that left put
    // it in / outside the cluster it left for; answered/ignored: the first H2 call after an H3 request for this
    // CPU said leave / did not. avoidTicks: from after the pass-through tests to the decision.
    uint64_t avoidCalls, avoidPhaseCalls[Phases], avoidStock, avoidPass[AvoidReasons];
    uint64_t avoidDecisions[Phases], avoidTicks[Phases], avoidTicksMax[Phases];
    uint64_t leaves[Phases][ClassSlots][Directions], leaveHeld[Phases], leaveLanded, leaveMissed;
    uint64_t requestAnswered[Phases], requestIgnored[Phases];
    // H3 (stage 4). requests: by the class of the thread on the target core and its direction; none: no core
    // qualified. balanceTicks: from after the pass-through tests to the decision.
    uint64_t balanceCalls, balancePhaseCalls[Phases], balancePass[BalanceReasons];
    uint64_t requests[Phases][ClassSlots][Directions], balanceNone[Phases];
    uint64_t balanceDecisions[Phases], balanceTicks[Phases], balanceTicksMax[Phases];
    // H2's own state. lastLeave: time of the last leave (leave_min). leftThread/leftCluster: the thread enforce
    // told to leave and where to, for landed/missed. wantsThread/wants/wantsClass: the last thread H2 classified
    // here and what it would leave for; H3 on other CPUs reads them (relaxed) and trusts them only while
    // wantsThread is the core's active_thread. ipiSeen: lastIpi as this CPU's H2 last saw it; H3 on other CPUs
    // reads it (relaxed): a request this CPU's H2 has answered no longer holds ipi_min. ipiLeft: the request
    // this CPU's H2 answered with a leave, for this CPU's H3 to pass on once (#463 r15); own CPU only.
    uint64_t lastLeave, leftThread, wantsThread, ipiSeen, ipiLeft;
    uint8_t leftCluster, wants, wantsClass;
    // #463 r14: the E core (cpu + 1; 0 none) this CPU's last enforce H1 decision sent an Interactive thread that
    // prefers P to, and that thread. Written by H1 and read and cleared by H3, both on this CPU only.
    uint8_t spilledTo;
    uint8_t dequeueWake;  // idle balance delivers this sibling AST after releasing the pset lock (CPU + 1).
    uint64_t spilledThread;
    // #698. binds and bindSkip: counted by the CPU whose H1 made the decision. clears, bindDropped (the record's
    // thread went off core here unbound: someone else unbound it) and bindOutlived (it went off core here bound
    // to another processor: our bind was replaced by a thread_bind() caller and is not ours to clear): counted
    // by the CPU the thread was bound to, whose off-core callout handles it. bindOutlived must stay 0.
    uint64_t binds, bindSkip[BindSkipReasons], clears[ClearReasons], bindDropped, bindOutlived;
    // Written by H3 on the other cluster's CPUs (the one word of another CPU's block a hook writes, 6.1 rule 5),
    // so on its own line.
    alignas(64) uint64_t lastIpi;
    // #698: the threads H1 bound to THIS CPU that have not gone off core since. Filled (thread, then its bit) by
    // H1 on any CPU while it holds this CPU's pset lock, so fills are serialized; emptied (0, then the bit) only
    // by this CPU's off-core callout. The other words of another CPU's block a hook writes (6.1 rule 5).
    alignas(64) uint64_t boundThread[BindSlots];
    uint8_t boundUsed;
};

// Layout B as found once at install (Probe.hpp classifyLayout): the P and E psets and processor_array.
struct HookLayout { uint64_t psetP, psetE; uint64_t processor[PolicyCPUs]; };

// K provides: unsigned cpu(); HookCpu *block(unsigned cpu); Enable enable(); const PolicySnapshot *snapshot();
// const HookLayout &layout(); uint64_t orig(uint64_t pset, uint64_t hint, uint64_t thread);
// template <class T> T load(uint64_t address); uint8_t perfClass(uint64_t thread); uint64_t task(uint64_t thread);
// void lock(uint64_t pset); void unlock(uint64_t pset) (lck_ticket_lock/unlock of pset->sched_lock);
// uint64_t ticks() (rdtsc); uint64_t now() (mach_absolute_time: nanoseconds on x86); uint32_t traceMask();
// void selfOff(Violation); bool bindOn() (#698: bigsurf-sched-bind=1 and the off-core callout installed);
// void storeBound(uint64_t thread, uint64_t processor) (thread->bound_processor, one aligned 8-byte store);
// bool standby() (BigSurfPower Link::standby dark-standby signal, #1041).
template <class K> CpuMask idleWord(K &k, uint64_t pset) {
    namespace o = abi::pset;
    return CpuMask(k.template load<uint64_t>(pset + o::AvailableMap) & k.template load<uint64_t>(pset + o::IdleMap) &
                   k.template load<uint64_t>(pset + o::RecommendedMask));
}
template <class K> uint8_t queueOf(K &k, uint64_t pset) {
    const int32_t n = k.template load<int32_t>(pset + abi::pset::RunqCount);
    return n < 0 ? 0 : n > 255 ? 255 : uint8_t(n);
}
template <class K> int cpuOf(K &k, uint64_t processor) {
    const int32_t c = k.template load<int32_t>(processor + abi::processor::CpuId);
    return c >= 0 && unsigned(c) < PolicyCPUs ? int(c) : -1;
}

inline uint8_t outcomeFlags(const Wake &d) {
    uint8_t f = d.parked ? TraceParked : 0;
    switch (d.outcome) {
    case WakeOutcome::Spilled: f |= TraceSpill; break;
    // Displace and hint-kept together: displaced onto the thread's previous core (Policy.hpp prevCandidate).
    case WakeOutcome::Displaced: f |= TraceDisplace | (d.prev ? TraceHintKept : 0); break;
    case WakeOutcome::HintKept: f |= TraceHintKept; break;
    case WakeOutcome::Queued: f |= TraceQueued; break;
    default: break;
    }
    return f;
}

// An active registry sample supplies all HFI inputs to one decision. Until
// the producer publishes its first complete table, its atomic zero-performance
// hint can still soft-park CPUs.
inline Knobs placementKnobs(const PolicySnapshot &snapshot, const bsp::Link *link, CpuMask *reportedMask = nullptr) {
    Knobs k = snapshot.knobs;
    if (!link) return k;
    const uint64_t word = __atomic_load_n(&snapshot.hfiWord, __ATOMIC_ACQUIRE);
    HfiPlacement sample;
    __builtin_memcpy(&sample, &word, sizeof(sample));
    const CpuMask mask = sample.order ? sample.unusable : bsp::linkHfiUnusable(link);
    k.order = sample.order;
    k.excluded = sample.excluded;
    k.parked |= mask;
    if (reportedMask) *reportedMask = mask;
    return k;
}

// QoS still selects the cluster. If hardware excludes that entire cluster, its
// shared queue cannot service the thread, including a normally non-spilling one.
inline Rule placementRule(Rule r, const Topology &t, CpuMask excluded) {
    if (excluded == CpuMask(t.p | t.e)) return AnyRule;
    if (r.prefer != Prefer::Any && !(clusterOf(t, r.prefer) & ~excluded))
        r.prefer = r.prefer == Prefer::P ? Prefer::E : Prefer::P;
    return r;
}

// A decision and the inputs it was made from.
struct Decision {
    const PolicySnapshot *s;
    Rule rule;
    PClass cls;
    Override o;
    bool aboveUI;
    WakeView v;
    Wake d;
    Knobs knobs;   // the snapshot's knobs with the HFI hint folded in, fixed for this decision
};

// Shared by H1 and H2: passes real-time, PerfKernel/PerfIdle/PerfRealtime, and all kernel_task threads
// (thread_get_perfcontrol_class only marks base_pri > 47 kernel threads as PerfKernel).
template <class K>
PClass classifyThread(K &k, const PolicySnapshot &s, uint64_t thread, int16_t schedPri, Override &outOverride,
                      bool &outAboveUI) {
    outOverride = Override::Auto;
    outAboveUI = false;
    if (schedPri >= RealtimePri) return PClass::Pass;
    const uint8_t perfctl = k.perfClass(thread);
    if (classFromPerfcontrol(perfctl) == PClass::Pass) return PClass::Pass;
    const int16_t basePri = k.template load<int16_t>(thread + abi::thread::BasePri);
    const bool needTask = s.overrides != 0 || (s.kernelTask != 0 && basePri <= 47);
    const uint64_t taskKey = needTask ? k.task(thread) : 0;
    if (s.kernelTask && taskKey == s.kernelTask) return PClass::Pass;
    // Fixed-priority ABOVEUI has its own policy even in a matched task. The ring's
    // override bit identifies decisions that actually used the owner's class.
    outOverride = s.overrides && classFromBasePri(basePri) != PClass::Pass ? lookup(s, taskKey) : Override::Auto;
    const ThreadFacts facts {basePri, schedPri, perfctl, 0};
    const PClass cls = classify(facts, outOverride, s.knobs.aboveUI);
    outAboveUI = cls == PClass::Interactive && isAboveUI(facts, s.knobs.aboveUI);
    return cls;
}

// Everything after the real-time test, shared by shadow and enforce. False: no decision, counted; the caller
// returns the original's result. During runtime dark standby (k.standby(), #1041), decide() keeps the published
// PolicySnapshot rules active so Background and Utility daemons steer to Skymont LP E-cores (4..7) while Interactive
// threads prefer Lion Cove P-cores (0..3).
template <class K>
bool decide(K &k, HookCpu &self, unsigned phase, uint64_t hint, uint64_t thread, int16_t schedPri, Decision &x) {
    x.s = k.snapshot();
    if (!x.s || !x.s->enabled) { ++self.pass[PassSnapshot]; return false; }
    // bound_processor is not read: the only caller, thread_setrun, routes bound threads elsewhere before it
    // calls choose_processor_smt (KC ffffff800038b770, profile range ThreadSetrun+0x50).
    x.cls = classifyThread(k, *x.s, thread, schedPri, x.o, x.aboveUI);
    const Topology &t = x.s->topology;
    x.knobs = placementKnobs(*x.s, k.powerLink());
    if (x.cls == PClass::Pass) {
        ++self.pass[PassClass];
        if (!x.knobs.excluded) return false;
        // thread_setrun has already separated bound work and H1 passed real-time
        // work to XNU. An unbound PASS wake observes only hardware exclusions.
        x.knobs.parked = x.knobs.excluded;
        x.knobs.order = {};
        x.rule = AnyRule;
    } else {
        x.rule = placementRule(x.s->rules[row(x.cls)], t, x.knobs.excluded);
    }
    const Knobs &knobs = x.knobs;
    ClassOutcome &out = self.out[phase][unsigned(x.cls)];
    if (x.rule.prefer == Prefer::Any) {   // decideWake would pass it without looking at the view
        countWake(self.counters, x.cls, WakeOutcome::Passed);
        if (!knobs.order && (phase != InEnforce || !knobs.parked)) { ++out.byStock; return false; }
        // Stock supplies the affinity tie-break for unrestricted placement.
        x.v = WakeView {};
        x.v.hint = int8_t(hint ? cpuOf(k, hint) : -1);
        x.d = {WakeOutcome::Passed, -1, CpuMask(t.p | t.e), false, false};
        return true;
    }
    const HookLayout &l = k.layout();
    const bool towardP = x.rule.prefer == Prefer::P;
    x.v = WakeView {};
    // The preferred pset first. When it has a usable idle core decideWake returns from it without looking at
    // the other cluster (Policy.hpp: `pick` reads only the preferred bits and queue), so the other pset's lines,
    // written by CPUs of the other cluster, are read only for a spill, a displacement or a queue.
    const CpuMask idlePref = idleWord(k, towardP ? l.psetP : l.psetE);
    const uint8_t queuePref = queueOf(k, towardP ? l.psetP : l.psetE);
    (towardP ? x.v.queueP : x.v.queueE) = queuePref;
    x.v.idle = idlePref;
    x.v.hint = int8_t(hint ? cpuOf(k, hint) : -1);
    const Rule &r = x.rule;
    const CpuMask usePref = usable(clusterOf(t, r.prefer), idlePref, queuePref, knobs);
    if (!(idlePref & usePref)) {
        x.v.idle = CpuMask(idlePref | idleWord(k, towardP ? l.psetE : l.psetP));
        (towardP ? x.v.queueE : x.v.queueP) = queueOf(k, towardP ? l.psetE : l.psetP);
        // The cores' cached priority and class matter only when the preferred cluster has no usable idle core
        // and the rule may displace or must queue there (decideWake's own test, with the same usable()).
        if (r.displace || r.spill == Spill::Never) {
            namespace p = abi::processor;
            for (unsigned c = 0; c < PolicyCPUs; ++c)
                x.v.core[c] = {int16_t(k.template load<int32_t>(l.processor[c] + p::CurrentPri)),
                               uint8_t(k.template load<int32_t>(l.processor[c] + p::CurrentClass))};
        }
    }
    // The previous-core preference needs the previous core's cached state, which the loop above did not load
    // when the preferred cluster has an idle core: two loads, only when the preference can apply.
    if ((idlePref & usePref) && prevCandidate(knobs, r, x.cls, schedPri, usePref, idlePref, x.v.hint)) {
        namespace p = abi::processor;
        const uint64_t h = l.processor[x.v.hint];
        x.v.core[x.v.hint] = {int16_t(k.template load<int32_t>(h + p::CurrentPri)),
                              uint8_t(k.template load<int32_t>(h + p::CurrentClass))};
    }
    x.d = decideWake(t, knobs, r, x.cls, schedPri, x.v);
    countWake(self.counters, x.cls, x.d.outcome);
    // A spill with no idle core anywhere still names the preferred cluster (cpu -1): enforce hands that pset to
    // the original so stock preemption is tried there first (2.1).
    if (x.d.outcome == WakeOutcome::Passed) { ++out.byStock; return false; }
    return true;
}

inline void countOutcome(ClassOutcome &o, int cpu, const Decision &x) {
    const CpuMask b = bit(cpu);
    if (b & x.d.cluster) {
        ++o.agree;
        if (cpu == x.d.cpu) ++o.exact;
        return;
    }
    ++o.differ;
    const Topology &t = x.s->topology;
    if ((b & t.e) && (x.v.idle & t.p)) ++o.eWithIdleP;
    else if ((b & t.p) && (x.v.idle & t.e)) ++o.pWithIdleE;
}

template <class K>
void account(K &k, HookCpu &self, unsigned phase, const Decision &x, int cpu, uint64_t thread, int16_t schedPri,
             uint64_t decision, uint64_t place, TraceKind kind, int lastCpu, uint8_t extra) {
    countOutcome(self.out[phase][unsigned(x.cls)], cpu, x);
    ++self.decisions[phase];
    self.decisionTicks[phase] += decision;
    if (decision > self.decisionTicksMax[phase]) self.decisionTicksMax[phase] = decision;
    self.placeTicks[phase] += place;
    // 1 in traceMask()+1 decisions, so the shares in a ring are those of the counters (4.1, stage 3).
    if (self.sampled++ & k.traceMask()) return;
    uint8_t flags = uint8_t(outcomeFlags(x.d) | (x.o != Override::Auto ? TraceOverride : 0) | extra);
    if (kind == TraceKind::Place && cpu != lastCpu) flags &= uint8_t(~TraceHintKept);
    if (!(bit(cpu) & x.d.cluster)) flags |= TraceDisagree;
    push(*self.ring, makeRecord(kind, x.cls, x.s->mode, lastCpu, kind == TraceKind::Shadow ? x.d.cpu : cpu,
                                k.template load<uint64_t>(thread + abi::thread::ThreadId), schedPri, flags,
                                k.now() / 1000, decision > UINT32_MAX ? UINT32_MAX : uint32_t(decision)));
}

template <class K> uint64_t violated(K &k, Violation v, uint64_t result) {
    k.selfOff(v);
    return result;
}

// The preferred pset's CPU with the lowest current_pri, under that pset's lock: what stock returns as
// lp_processor. An idle core has current_pri IDLEPRI 0 (processor.c:641-643), so it wins when there is one.
// The set stock checks before it returns a processor it did not take from the idle word:
// pset_available_cpumap() = cpu_available_map & recommended_bitmask (sched_prim.c:5072-5076, processor.c:593-596).
template <class K> CpuMask availableMap(K &k, uint64_t pset) {
    namespace o = abi::pset;
    return CpuMask(k.template load<uint64_t>(pset + o::AvailableMap) & k.template load<uint64_t>(pset + o::RecommendedMask));
}
// An unavailable unparked sibling cannot service
// its shared queue. Keep that availability fallback distinct from a load-triggered unpark.
struct ParkingSet { CpuMask cpus; bool load; };
template <class K> ParkingSet parkingSet(K &k, uint64_t pset, const Knobs &knobs, unsigned arriving) {
    const CpuMask available = CpuMask(availableMap(k, pset) & ~knobs.excluded);
    const CpuMask open = CpuMask(available & ~knobs.parked);
    if (!open || open == available) return {available, false};
    const CpuMask idle = CpuMask(open & k.template load<uint64_t>(pset + abi::pset::IdleMap));
    if (idle) return {idle, false};
    if (unsigned(queueOf(k, pset)) + arriving >= knobs.unparkQueue) return {available, true};
    return {open, false};
}

template <class K> int lowestPri(K &k, CpuMask usableMap, const CpuOrder &order = {}) {
    const HookLayout &l = k.layout();
    int best = -1;
    int32_t bestPri = 0;
    for (unsigned c = 0; c < PolicyCPUs; ++c) {
        if (!(usableMap >> c & 1)) continue;
        const int32_t pri = k.template load<int32_t>(l.processor[c] + abi::processor::CurrentPri);
        if (best < 0 || pri < bestPri || (pri == bestPri && order && (order.higher(best) & bit(int(c))))) { best = int(c); bestPri = pri; }
    }
    return best;
}

struct ParkPlacement { int cpu; bool idle, preempt, load; };

// choose_processor_smt excludes active cores with pending scheduling ASTs. A remote
// sample is only a hint for a lock handoff. The returned processor is chosen under its
// pset lock. If nobody can be preempted, it only names the shared queue to enqueue on.
template <class K>
ParkPlacement parkPlacement(K &k, uint64_t pset, const Knobs &knobs, int stock, int16_t pri) {
    const ParkingSet set = parkingSet(k, pset, knobs, 1);
    if (set.cpus & bit(stock)) return {stock, false, false, set.load};
    const CpuMask idle = CpuMask(set.cpus & k.template load<uint64_t>(pset + abi::pset::IdleMap));
    if (idle) return {rankedCpu(idle, -1, knobs.order), true, false, set.load};
    CpuMask active = CpuMask(set.cpus & ~k.template load<uint64_t>(pset + abi::pset::PendingUrgent));
    if (active && !k.urgent(pri))
        active &= CpuMask(~k.template load<uint64_t>(pset + abi::pset::PendingPreempt));
    const int cpu = lowestPri(k, active, knobs.order);
    if (cpu >= 0 && k.template load<int32_t>(k.layout().processor[cpu] + abi::processor::CurrentPri) < pri)
        return {cpu, false, true, set.load};
    return {cpu >= 0 ? cpu : rankedCpu(set.cpus, -1, knobs.order), false, false, set.load};
}

// A parked stock choice can hide an idle or preemptible CPU in the other pset.
// Sample before transferring the lock. Racing capacity changes get one locked decision
// on each side, with the caller holding the result pset on return.
template <class K>
ParkPlacement repairParked(K &k, uint64_t held, uint64_t other, const Decision &x, int stock, int16_t pri) {
    const Knobs &knobs = x.knobs;
    ParkPlacement local = parkPlacement(k, held, knobs, stock, pri);
    if ((x.rule.spill == Spill::Never && local.cpu >= 0) || local.idle) return local;
    const bool kept = local.cpu == stock;
    if (kept && x.rule.prefer != Prefer::Any) return local;
    if (local.preempt && x.rule.displace && pri >= ForegroundPri) return local;
    const auto better = [&](const ParkPlacement &remote) {
        if (local.cpu < 0) return remote.cpu >= 0;
        if (kept) return remote.idle && !(bit(remote.cpu) & knobs.parked);
        return remote.idle || (!local.preempt && remote.preempt);
    };
    if (!better(parkPlacement(k, other, knobs, -1, pri))) return local;
    k.unlock(held);
    k.lock(other);
    ParkPlacement remote = parkPlacement(k, other, knobs, -1, pri);
    if (better(remote)) return remote;
    k.unlock(other);
    k.lock(held);
    return parkPlacement(k, held, knobs, stock, pri);
}

// One writer per CPU with interrupts off. The status reader can sample the
// count concurrently, and the writer needs only ordinary aligned loads/stores on x86.
inline void countHfiPick(uint64_t &count) {
    __atomic_store_n(&count, __atomic_load_n(&count, __ATOMIC_RELAXED) + 1, __ATOMIC_RELAXED);
}

// Refine stock's result under the pset lock it returned. Prefer a higher-ranked
// idle sibling, or one at the same preemption priority without a pending AST.
// Strictly higher masks preserve XNU's affinity and tie order on uniform rows.
template <class K>
int rankStock(K &k, uint64_t held, CpuMask cluster, const Knobs &knobs, int stock, int16_t pri, uint8_t &flags) {
    CpuMask higher = knobs.order.higher(stock) & cluster;
    if (!higher) return stock;
    const ParkingSet set = parkingSet(k, held, knobs, 1);
    if (set.load) flags |= TraceLoadUnpark;
    higher &= set.cpus;
    if (!higher) return stock;
    const CpuMask idle = CpuMask(k.template load<uint64_t>(held + abi::pset::IdleMap));
    if (higher & idle) return rankedCpu(higher & idle, -1, knobs.order);
    if (bit(stock) & idle) return stock;
    higher &= CpuMask(~k.template load<uint64_t>(held + abi::pset::PendingUrgent));
    if (!k.urgent(pri)) higher &= CpuMask(~k.template load<uint64_t>(held + abi::pset::PendingPreempt));
    const auto &l = k.layout();
    const int32_t stockPri = k.template load<int32_t>(l.processor[stock] + abi::processor::CurrentPri);
    CpuMask peers = 0;
    while (higher) {
        const int cpu = lowest(higher);
        higher &= CpuMask(higher - 1);
        if (k.template load<int32_t>(l.processor[cpu] + abi::processor::CurrentPri) == stockPri) peers |= bit(cpu);
    }
    return rankedCpu(peers | bit(stock), stock, knobs.order);
}

// ANY spans both psets. An unlocked remote idle word is a forecast for
// shadow and a reason to transfer the lock in enforce. Only a strictly
// higher idle candidate can displace an eligible stock or local idle choice.
template <class K>
CpuMask eligibleIdle(K &k, uint64_t pset, const Knobs &knobs) {
    const CpuMask idle = idleWord(k, pset);
    if (!(idle & knobs.parked)) return idle;
    return CpuMask(idle & parkingSet(k, pset, knobs, 1).cpus);
}

template <class K>
CpuMask betterRemote(K &k, uint64_t held, CpuMask otherCluster, const Knobs &knobs, int stock) {
    const bool stockEligible = !(knobs.parked & bit(stock)) || (parkingSet(k, held, knobs, 1).cpus & bit(stock));
    CpuMask better = stockEligible ? CpuMask(knobs.order.higher(stock) & otherCluster) : otherCluster;
    if (better) {
        const int local = rankedCpu(eligibleIdle(k, held, knobs), stock, knobs.order);
        if (local >= 0) better &= knobs.order.higher(local);
    }
    return better;
}

template <class K> uint64_t shadowPlace(K &k, HookCpu &self, uint64_t pset, uint64_t hint, uint64_t thread) {
    ++self.phaseCalls[InShadow];
    const uint64_t t0 = k.ticks();
    const uint64_t chosen = k.orig(pset, hint, thread);
    const int16_t schedPri = k.template load<int16_t>(thread + abi::thread::SchedPri);
    if (schedPri >= RealtimePri) { ++self.pass[PassRealtime]; return chosen; }
    const uint64_t t1 = k.ticks();
    Decision x;
    if (!decide(k, self, InShadow, hint, thread, schedPri, x)) return chosen;
    const int stock = chosen ? cpuOf(k, chosen) : -1;
    if (stock < 0) { ++self.shadowErrors; return chosen; }
    uint8_t extra = 0;
    if (x.rule.prefer == Prefer::Any && x.knobs.order) {
        const Topology &t = x.s->topology;
        const bool onP = (bit(stock) & t.p) != 0;
        x.d.cluster = onP ? t.p : t.e;
        const uint64_t held = onP ? k.layout().psetP : k.layout().psetE;
        const int candidate = (bit(stock) & x.knobs.parked)
            ? parkPlacement(k, held, x.knobs, stock, schedPri).cpu : stock;
        x.d.cpu = candidate < 0 ? -1 : int8_t(rankStock(k, held, x.d.cluster, x.knobs, candidate, schedPri, extra));
        const uint64_t other = onP ? k.layout().psetE : k.layout().psetP;
        const CpuMask better = betterRemote(k, held, onP ? t.e : t.p, x.knobs, stock);
        if (better) {
            const int remote = rankedCpu(better & eligibleIdle(k, other, x.knobs), -1, x.knobs.order);
            if (remote >= 0) {
                x.d.cluster = onP ? t.e : t.p;
                x.d.cpu = int8_t(remote);
            }
        }
        x.d.parked = (bit(x.d.cpu) & x.knobs.parked) != 0;
        if (!x.d.parked) extra = 0;
    }
    const uint64_t t2 = k.ticks();
    account(k, self, InShadow, x, stock, thread, schedPri, t2 - t1, t1 - t0, TraceKind::Shadow, stock, extra);
    return chosen;
}

// #698 (PLAN-sched.md 6.1 rule 5): enforce placed an Interactive thread on P core `cpu`; bind the thread there for
// this one dispatch, so no other core takes it from the shared run queue. Called before enforcePlace returns,
// with the thread locked at splsched (thread_setrun's contract, sched_prim.c:5499) and `chosen`'s pset locked
// (enforcePlace's return contract below). thread_setrun then re-reads bound_processor to pick the run queue
// (KC ffffff800038bb38, profile ThreadSetrun+0x409): bound -> chosen->runq (+0x268), which only `chosen`'s
// thread_select dequeues. XNU's writer, thread_bind_internal (sched_prim.c:1923-1941), needs the thread locked
// at splsched and on no run queue: both hold, as thread_setrun has not enqueued it. Real-time threads never
// get here (enforcePlace returns before deciding), as thread_bind_internal asserts (sched_pri < 97).
// The thread's off-core callout clears it (hookOffCore). Bound only where it runs next without waiting for a
// thread it does not preempt: the core is idle, or its current thread has a lower priority (thread_setrun
// preempts it). A busy core with an equal or higher priority is left unbound, as stock may queue the thread
// there and another P core freeing first must still be able to take it.
// Scoped to aboveUI frame threads (#369/#116) outside runtime dark standby (#1041): general base_pri <= 63
// Interactive threads and dark-standby placements stay unbound so sibling idle P cores can dequeue them
// immediately without waiting on non-urgent preemption timers, idle collisions or off-core bind churn.
template <class K>
void bindChosen(K &k, HookCpu &self, const Decision &x, int cpu, uint64_t chosen, uint64_t thread, int16_t schedPri) {
    if (k.standby() || !x.aboveUI || !(bit(cpu) & x.s->topology.p) || !k.bindOn()) return;
    namespace p = abi::processor;
    if (k.template load<int32_t>(chosen + p::State) != p::Idle &&
        k.template load<int32_t>(chosen + p::CurrentPri) >= schedPri) {
        ++self.bindSkip[BindSkipBusy];
        return;
    }
    HookCpu &target = *k.block(unsigned(cpu));
    const unsigned used = __atomic_load_n(&target.boundUsed, __ATOMIC_RELAXED);
    if (used == (1u << BindSlots) - 1) { ++self.bindSkip[BindSkipFull]; return; }
    const unsigned i = unsigned(__builtin_ctz(~used));
    __atomic_store_n(&target.boundThread[i], thread, __ATOMIC_RELAXED);
    __atomic_fetch_or(&target.boundUsed, uint8_t(1u << i), __ATOMIC_RELEASE);
    k.storeBound(thread, chosen);
    ++self.binds;
}

// Contract with the only caller, thread_setrun (sched_prim.c:5542-5556; KC ffffff800038b7d1-ffffff800038b8f5):
//  - on entry `pset` is locked by this thread: thread_setrun calls lck_ticket_lock(starting_pset + 0x100)
//    immediately before the call (KC ffffff800038b7d4-ffffff800038b7db);
//  - a non-NULL result's processor_set (+0x28) must be locked by this thread: thread_setrun loads it and panics
//    unless sched_lock.lck_ticket_owner (pset+0x10c) is the current thread's ctid (KC ffffff800038b8db-
//    ffffff800038b8f5, pset_assert_locked at sched_prim.c:5553 compiled into the release kernel);
//  - NULL must leave no pset locked: thread_setrun retries with lck_ticket_lock(starting_pset) (KC
//    ffffff800038b7fb-ffffff800038b826), and a ticket lock taken twice by one thread never comes back.
// choose_processor_smt itself keeps the same contract (sched_prim.c:5067-5085: change_locked_pset to the result's
// pset, or pset_unlock and NULL), so returning its result unchanged after the hand-over satisfies it.
// #463 r14: the E core an Interactive thread that prefers P was just sent to, for this CPU's next H3 (spilledTo).
inline uint8_t spillMark(const Decision &x, int cpu) {
    return x.cls == PClass::Interactive && x.rule.prefer == Prefer::P && (bit(cpu) & x.s->topology.e)
               ? uint8_t(cpu + 1) : 0;
}

template <class K> uint64_t enforcePlace(K &k, HookCpu &self, uint64_t pset, uint64_t hint, uint64_t thread) {
    ++self.phaseCalls[InEnforce];
    self.spilledTo = 0;
    const int16_t schedPri = k.template load<int16_t>(thread + abi::thread::SchedPri);
    // Real-time threads go to the stock function untouched: it branches to sched_rtlocal_choose_processor_smt
    // on the same test (KC ffffff800039272a-ffffff800039274e; 2.5).
    if (schedPri >= RealtimePri) { ++self.pass[PassRealtime]; return k.orig(pset, hint, thread); }
    const uint64_t t0 = k.ticks();
    Decision x;
    if (!decide(k, self, InEnforce, hint, thread, schedPri, x)) return k.orig(pset, hint, thread);
    const HookLayout &l = k.layout();
    const Topology &t = x.s->topology;
    // decideWake's cluster is one of the two topology masks (Policy.hpp clusterOf), and the layout's psets
    // were matched to those masks at install (BigSurfSched.cpp fillLayout).
    const bool towardP = (x.d.cluster & t.p) != 0;
    const uint64_t target = x.rule.prefer == Prefer::Any ? pset : towardP ? l.psetP : l.psetE;
    const uint64_t t1 = k.ticks();
    // The hand-over of sched_amp_choose_processor (sched_amp.c:661-664): release the held pset, then take the
    // target; never two at once (6.1 rule 2). The hint is passed on as AMP passes it: choose_processor_smt
    // drops a hint outside its pset itself (sched_prim.c:4726-4729), and machine_choose_processor, which it
    // skips for such a hint, returns its argument while pmInitDone is 0 (pmCPU.c:714-716; stage 0 0.4).
    if (target != pset) {
        k.unlock(pset);
        k.lock(target);
    }
    // The previous-core preference: the original would take an idle core of the target, so the previous core is
    // returned itself, under the target's lock (the contract above), once it is still in the target's available
    // set, the test stock makes for a processor it returns (lowestPri). thread_setrun then preempts its thread.
    int cpu = x.d.cpu;
    uint64_t chosen;
    if (x.d.prev && (availableMap(k, target) & bit(cpu))) {
        chosen = l.processor[cpu];
    } else {
        x.d.prev = false;
        chosen = k.orig(target, hint, thread);
        if (!chosen) return violated(k, Violation::NullResult, chosen);   // nothing locked
        cpu = cpuOf(k, chosen);
        if (cpu < 0) return violated(k, Violation::ForeignCpu, chosen);  // its own pset locked
    }
    uint8_t extra = 0;
    if (x.cls != PClass::Pass && x.rule.prefer == Prefer::Any && x.knobs.order) {
        const bool onP = (t.p & bit(cpu)) != 0;
        const uint64_t held = onP ? l.psetP : l.psetE;
        const uint64_t other = onP ? l.psetE : l.psetP;
        const CpuMask better = betterRemote(k, held, onP ? t.e : t.p, x.knobs, cpu);
        if (better && (better & eligibleIdle(k, other, x.knobs))) {
            k.unlock(held);
            k.lock(other);
            const int remote = rankedCpu(better & eligibleIdle(k, other, x.knobs), -1, x.knobs.order);
            if (remote >= 0) {
                if (x.knobs.order.higher(cpu) & bit(remote)) countHfiPick(self.hfiRanked);
                cpu = remote;
                chosen = l.processor[cpu];
            } else {
                // The target filled or went offline during the handoff. XNU
                // reselects under the lock we hold, including its availability fallback.
                chosen = k.orig(other, hint, thread);
                if (!chosen) return 0;   // XNU unlocked the pset; thread_setrun retries.
                cpu = cpuOf(k, chosen);
                if (cpu < 0) return violated(k, Violation::ForeignCpu, chosen);
            }
        }
    }
    // `never`: stock spill (the next_pset walk, sched_prim.c:5039-5045, or the lc_processor fallback) left the
    // preferred cluster; queue on it instead, at its lowest-priority core (2.1).
    if (x.rule.spill == Spill::Never && !(bit(cpu) & clusterOf(t, x.rule.prefer)) &&
        (!x.knobs.excluded || (availableMap(k, target) & ~x.knobs.excluded))) {
        // The lock the original left held is the result's own processor_set (sched_prim.c:5071), the field
        // thread_setrun reads (KC ffffff800038b8db).
        const uint64_t held = k.template load<uint64_t>(chosen + abi::processor::ProcessorSet);
        if (held != (towardP ? l.psetE : l.psetP)) return violated(k, Violation::ForeignPset, chosen);
        k.unlock(held);
        k.lock(target);
        const ParkPlacement local = (x.d.cluster & x.knobs.parked)
            ? parkPlacement(k, target, x.knobs, -1, schedPri)
            : ParkPlacement {lowestPri(k, availableMap(k, target), x.knobs.order), false, false, false};
        if (local.cpu < 0 && x.knobs.excluded) {
            // The stock result's pset lock has been dropped. Ask XNU again with
            // the current lock so availability changes during the handoff are seen.
            chosen = k.orig(target, hint, thread);
            if (!chosen) return 0;   // availability raced the handoff; XNU left no pset locked.
            cpu = cpuOf(k, chosen);
            if (cpu < 0) return violated(k, Violation::ForeignCpu, chosen);
        } else {
            if (local.cpu < 0) {
                k.unlock(target);
                return violated(k, Violation::EmptyTarget, 0);
            }
            cpu = local.cpu;
            chosen = l.processor[cpu];
            ++self.pulledBack;
            extra = uint8_t(TraceQueued | (local.load ? TraceLoadUnpark : 0));
        }
    }
    if ((bit(cpu) & x.knobs.parked) && !(extra & TraceQueued)) {
        const uint64_t held = (bit(cpu) & t.p) ? l.psetP : l.psetE;
        const uint64_t other = held == l.psetP ? l.psetE : l.psetP;
        const ParkPlacement local = repairParked(k, held, other, x, cpu, schedPri);
        if (local.cpu < 0) {
            if (!(bit(cpu) & x.knobs.excluded)) {
                k.unlock(held);
                return violated(k, Violation::EmptyTarget, 0);
            }
            if (!(bit(cpu) & availableMap(k, held))) {
                chosen = k.orig(held, hint, thread);
                if (!chosen) return 0;   // no available processor at recheck; retry in thread_setrun.
                cpu = cpuOf(k, chosen);
                if (cpu < 0) return violated(k, Violation::ForeignCpu, chosen);
            }
        }
        if (local.cpu >= 0 && local.cpu != cpu) {
            x.d.prev = false;
            x.d.outcome = local.preempt ? WakeOutcome::Displaced : local.idle ? WakeOutcome::Preferred : WakeOutcome::Queued;
            cpu = local.cpu;
            chosen = l.processor[cpu];
        }
        if (local.load) extra |= TraceLoadUnpark;
    }
    if (!x.d.prev && x.knobs.order) {
        const bool onP = (bit(cpu) & t.p) != 0;
        const int ranked = rankStock(k, onP ? l.psetP : l.psetE, onP ? t.p : t.e, x.knobs, cpu, schedPri, extra);
        if (ranked != cpu) countHfiPick(self.hfiRanked);
        cpu = ranked;
        chosen = l.processor[cpu];
    }
    if (bit(cpu) & x.knobs.excluded) countHfiPick(self.hfiExcludedPicks);
    x.d.parked = (bit(cpu) & x.knobs.parked) != 0;
    if (!x.d.parked) extra &= uint8_t(~TraceLoadUnpark);
    if (x.rule.prefer != Prefer::Any && !(bit(cpu) & clusterOf(t, x.rule.prefer))) extra |= TraceSpill;
    const uint64_t t2 = k.ticks();
    account(k, self, InEnforce, x, cpu, thread, schedPri, t1 - t0, t2 - t1, TraceKind::Place, x.v.hint, extra);
    if (x.rule.prefer != Prefer::Any && !(bit(cpu) & x.knobs.excluded)) bindChosen(k, self, x, cpu, chosen, thread, schedPri);
    self.spilledTo = spillMark(x, cpu);
    self.spilledThread = thread;
    return chosen;
}

// A thread H2 told to leave is re-dispatched by thread_dispatch on the CPU it left, through thread_setrun
// (sched_prim.c:3635-3660), so the next H1 call on that CPU for that thread shows where it went.
template <class K> void followLeave(K &k, HookCpu &self, uint64_t chosen) {
    const int cpu = chosen ? cpuOf(k, chosen) : -1;
    if (bit(cpu) & self.leftCluster) {
        ++self.leaveLanded;
    } else {
        ++self.leaveMissed;
    }
}

// The wrapper.
template <class K> uint64_t hookChoose(K &k, uint64_t pset, uint64_t hint, uint64_t thread) {
    const unsigned cpu = k.cpu();
    HookCpu *self = cpu < PolicyCPUs ? k.block(cpu) : nullptr;
    if (!self) return k.orig(pset, hint, thread);
    ++self->calls;
    switch (k.enable()) {
    case Enable::Shadow: return shadowPlace(k, *self, pset, hint, thread);
    case Enable::Enforce: {
        if (self->leftThread != thread) return enforcePlace(k, *self, pset, hint, thread);
        self->leftThread = 0;
        const uint64_t chosen = enforcePlace(k, *self, pset, hint, thread);
        followLeave(k, *self, chosen);
        return chosen;
    }
    default: return k.orig(pset, hint, thread);
    }
}

// #698: the off-core callout, pmDispatch->pmThreadGoingOffCore, which thread_dispatch calls for every thread that
// leaves a CPU (inlined machine_thread_going_off_core, KC ffffff800038f8ee-ffffff800038f925 for a thread still
// runnable, ffffff800038fa8b-ffffff800038fac8 for one that waits or terminates; profile ThreadDispatch). It runs
// on the CPU the thread ran on, interrupts off, with the thread's wake lock and thread lock held
// (sched_prim.c:3561-3562), and the thread on no run queue: a runnable thread is re-dispatched by thread_setrun
// only after the callout (sched_prim.c:3642, 3670), so with the bind cleared H1 chooses again. A thread H1
// bound runs only on the CPU it is bound to, so this CPU's list is the only one to look in. Whatever the enable
// state (enforce off, self-off, sleep, the watchdog), every bind ends here at the end of its dispatch.
// A record whose thread is no longer bound here is dropped without a write: the bound_processor value belongs to
// a thread_bind() caller (sched_prim.c:1847) or to nobody.
template <class K> void hookOffCore(K &k, uint64_t thread, bool terminating) {
    const unsigned cpu = k.cpu();
    if (cpu >= PolicyCPUs) return;
    HookCpu &self = *k.block(cpu);
    const unsigned used = __atomic_load_n(&self.boundUsed, __ATOMIC_ACQUIRE);
    if (!used) return;   // every switch with no bind pending on this CPU: one load
    for (unsigned i = 0; i < BindSlots; ++i) {
        if (!(used >> i & 1) || __atomic_load_n(&self.boundThread[i], __ATOMIC_RELAXED) != thread) continue;
        const uint64_t bound = k.template load<uint64_t>(thread + abi::thread::BoundProcessor);
        if (bound == k.layout().processor[cpu]) {
            k.storeBound(thread, 0);
            ++self.clears[terminating ? ClearTerminate : k.enable() == Enable::Enforce ? ClearEnforce : ClearSteppedDown];
        } else {
            ++(bound ? self.bindOutlived : self.bindDropped);
        }
        __atomic_store_n(&self.boundThread[i], 0, __ATOMIC_RELAXED);
        __atomic_fetch_and(&self.boundUsed, uint8_t(~(1u << i)), __ATOMIC_RELEASE);
        return;
    }
}

// #698 counters over all CPUs, read unlocked by the status handler.
struct BindStats { uint64_t binds, skip[BindSkipReasons], clears[ClearReasons], dropped, outlived; unsigned pending; };
inline void sumBind(BindStats &s, const HookCpu *cpus, unsigned count) {
    s = BindStats {};
    for (unsigned c = 0; c < count; ++c) {
        const HookCpu &h = cpus[c];
        s.binds += h.binds;
        for (unsigned r = 0; r < BindSkipReasons; ++r) s.skip[r] += h.bindSkip[r];
        for (unsigned r = 0; r < ClearReasons; ++r) s.clears[r] += h.clears[r];
        s.dropped += h.bindDropped;
        s.outlived += h.bindOutlived;
        s.pending += unsigned(__builtin_popcount(__atomic_load_n(&h.boundUsed, __ATOMIC_RELAXED)));
    }
}

// ---- H2: bool sched_dualq_thread_avoid_processor(processor_t processor, thread_t thread, ast_t reason) ----
// Callers (25G241): csw_check_locked (KC ffffff800038c815; sched_prim.c:5801, a true becomes AST_PREEMPT at KC
// ffffff800038c866), itself called by csw_check (ast_check, quantum expiry) and by processor_setrun for the
// current processor (sched_prim.c:4611-4616, where the running thread may be the idle thread: bound, passed
// through); and thread_select inlined in thread_block_reason (KC ffffff800038d958; sched_prim.c:2587, skipped
// for AST_YIELD at KC ffffff800038d951). All run at splsched with `processor`'s pset locked and pass the current
// processor; neither call passes `reason` (rdx is not set before either call), and the original ignores it. The hook takes no lock, calls nothing that blocks, and returns a bool as the original does; stock code
// does everything after a true (AST_PREEMPT, thread_select refusing to keep the thread, AST_REBALANCE,
// thread_dispatch -> thread_setrun -> H1).

// After the original said stay: true when the policy says leave. Counted; the timers and the wants byte updated.
template <class K> bool leaveDecision(K &k, HookCpu &self, unsigned phase, unsigned cpu, uint64_t thread, uint64_t request) {
    const PolicySnapshot *s = k.snapshot();
    if (!s || !s->enabled) { ++self.avoidPass[AvoidSnapshot]; return false; }
    const Topology &t = s->topology;
    const HookLayout &l = k.layout();
    const Knobs knobs = placementKnobs(*s, k.powerLink());
    const CpuMask here = bit(int(cpu));
    const bool onP = (here & t.p) != 0;
    // The other cluster's idle-and-usable word, read without that pset's lock (this core's own is held): a stale
    // bit costs one context switch, which H1 then places by the state it finds (3.3 rule 1 is "an idle core at
    // that instant"). A parked core's thread may leave for its own cluster too (decideLeave), so only then is
    // the own pset's word read.
    CpuMask idle = idleWord(k, onP ? l.psetE : l.psetP);
    if (here & knobs.parked) idle = CpuMask(idle | idleWord(k, onP ? l.psetP : l.psetE));
    if (!idle) {
        ++self.avoidPass[AvoidNoIdle];
        return false;
    }
    namespace th = abi::thread;
    const int16_t schedPri = k.template load<int16_t>(thread + th::SchedPri);
    if (schedPri >= RealtimePri) { ++self.avoidPass[AvoidRealtime]; return false; }   // 2.5
    // A bound thread goes back to its processor whatever H1 chooses (2.4), so a leave only costs a switch.
    if (k.template load<uint64_t>(thread + th::BoundProcessor)) {
        ++self.avoidPass[AvoidBound];
        __atomic_store_n(&self.wants, uint8_t(WantsNone), __ATOMIC_RELAXED);
        __atomic_store_n(&self.wantsThread, thread, __ATOMIC_RELAXED);
        return false;
    }
    // thread_select asks about a thread that is about to block too; a leave there changes nothing and would only
    // start the leave_min timer (still_running test, KC ffffff800038d925-ffffff800038d979).
    if ((k.template load<uint32_t>(thread + th::State) & th::StillRunningMask) != th::Run) {
        ++self.avoidPass[AvoidBlocking];
        if (self.leftThread == thread) self.leftThread = 0;   // it blocks here instead: no leave to confirm
        return false;
    }
    const uint64_t t0 = k.ticks();
    Override o = Override::Auto;
    bool dummyAboveUI = false;
    const PClass cls = classifyThread(k, *s, thread, schedPri, o, dummyAboveUI);
    if (cls == PClass::Pass) {
        ++self.avoidPass[AvoidClass];
        __atomic_store_n(&self.wants, uint8_t(WantsNone), __ATOMIC_RELAXED);
        __atomic_store_n(&self.wantsThread, thread, __ATOMIC_RELAXED);
        return false;
    }
    const Rule r = placementRule(s->rules[row(cls)], t, knobs.excluded);
    // The clock only when a leave is possible (decideLeave reads `now` only after finding a target).
    const CpuMask target = CpuMask(idle & clusterOf(t, r.prefer) & ~knobs.parked);
    const uint64_t now = target ? k.now() : 0;
    // The thread_select after this CPU's own AST_PREEMPT for this thread (Policy.hpp decideLeave `again`).
    const bool again = phase == InEnforce && self.leftThread == thread;
    // #463: an idle P core's request for an Interactive thread on E is not timed by leave_min. H3 asks once, when
    // the P core goes idle; a refusal here left the core idle until the thread's next quantum check (5-10 ms, run
    // B1b). XNU's AMP balance has no such timer (sched_amp.c). Ordinary context checks still pay leave_min.
    const bool retry = phase == InEnforce && request && !onP && cls == PClass::Interactive && r.prefer == Prefer::P;
    const Leave d = decideLeave(t, knobs, r, cls, int(cpu), idle, now, self.lastLeave, again || retry);
    __atomic_store_n(&self.wants, d.wants, __ATOMIC_RELAXED);
    __atomic_store_n(&self.wantsClass, uint8_t(cls), __ATOMIC_RELAXED);
    __atomic_store_n(&self.wantsThread, thread, __ATOMIC_RELAXED);
    const uint64_t t1 = k.ticks();
    ++self.avoidDecisions[phase];
    self.avoidTicks[phase] += t1 - t0;
    if (t1 - t0 > self.avoidTicksMax[phase]) self.avoidTicksMax[phase] = t1 - t0;
    if (!d.leave) {
        if (target && d.wants != WantsNone) ++self.leaveHeld[phase];   // refused by leave_min (3.3 rule 2)
        if (again) self.leftThread = 0;                                // the pending leave is called off
        return false;
    }
    if (again) return true;   // confirmed: counted, timed and traced when it was first decided
    const bool earlyRetry = retry && now - self.lastLeave < knobs.leaveMin;
    self.lastLeave = now;
    ++self.leaves[phase][unsigned(cls)][d.cluster == t.p ? ToP : ToE];
    if (phase != InEnforce) return true;
    self.leftThread = thread;
    self.leftCluster = CpuMask(clusterOf(t, r.prefer) & ~knobs.parked);
    if (self.sampled++ & k.traceMask()) return true;
    push(*self.ring, makeRecord(TraceKind::Leave, cls, s->mode, int(cpu), lowest(CpuMask(target & d.cluster)),
                                k.template load<uint64_t>(thread + th::ThreadId), schedPri,
                                uint8_t((o != Override::Auto ? TraceOverride : 0) | (earlyRetry ? TraceRetry : 0)), now / 1000,
                                t1 - t0 > UINT32_MAX ? UINT32_MAX : uint32_t(t1 - t0)));
    return true;
}

// K adds: bool origAvoid(uint64_t processor, uint64_t thread, uint32_t reason).
template <class K> bool hookAvoid(K &k, uint64_t processor, uint64_t thread, uint32_t reason) {
    // The stock rules first (plan 2.4): on this machine they say stay for every thread (no SMT: processor_primary
    // is the processor itself and processor_secondary is NULL, KC ffffff800038abbe-ffffff800038ac34).
    const bool stock = k.origAvoid(processor, thread, reason);
    const unsigned cpu = k.cpu();
    HookCpu *self = cpu < PolicyCPUs ? k.block(cpu) : nullptr;
    if (!self) return stock;
    ++self->avoidCalls;
    const Enable e = k.enable();
    if (e == Enable::Off) return stock;
    const unsigned phase = e == Enable::Enforce ? InEnforce : InShadow;
    ++self->avoidPhaseCalls[phase];
    if (stock) { ++self->avoidStock; return true; }
    // Both callers assert processor == current_processor() (csw_check_locked sched_prim.c:5767, thread_select
    // :2444). The kext's processor_array copy costs no kernel load.
    if (processor != k.layout().processor[cpu]) {
        if (phase == InEnforce) k.selfOff(Violation::ForeignProcessor);
        else ++self->shadowErrors;
        return false;
    }
    // Dark standby (#1041): suppress forced cross-cluster leaves in enforce while keeping the caller's pset lock
    // intact; retire any pre-standby H3 timestamp or pending leave so wake starts clean.
    if (phase == InEnforce && k.standby()) {
        const uint64_t ipi = __atomic_load_n(&self->lastIpi, __ATOMIC_RELAXED);
        if (ipi != __atomic_load_n(&self->ipiSeen, __ATOMIC_RELAXED)) __atomic_store_n(&self->ipiSeen, ipi, __ATOMIC_RELAXED);
        self->ipiLeft = 0;
        self->leftThread = 0;
        ++self->avoidPass[AvoidMode];
        return false;
    }
    // An H3 request for this CPU since the last call (H3 stores the time; this CPU's H2 only reads it).
    const uint64_t ipi = __atomic_load_n(&self->lastIpi, __ATOMIC_RELAXED);
    const bool asked = ipi != __atomic_load_n(&self->ipiSeen, __ATOMIC_RELAXED);
    if (asked) __atomic_store_n(&self->ipiSeen, ipi, __ATOMIC_RELAXED);
    const bool leave = leaveDecision(k, *self, phase, cpu, thread, asked ? ipi : 0);
    if (asked) ++(leave ? self->requestAnswered : self->requestIgnored)[phase];
    if (asked && leave && phase == InEnforce) self->ipiLeft = ipi;
    return phase == InEnforce && leave;
}

// XNU 25G241 thread_select calls sched_dualq_choose_thread at splsched with the
// processor's pset locked, after checking its separate real-time queue. A null result
// with must_idle set goes directly to idle balance, skipping the unlocked steal and retry.
template <class K> uint64_t hookChooseThread(K &k, uint64_t processor, int priority) {
    if (k.enable() != Enable::Enforce) return k.origChooseThread(processor, priority);
    const PolicySnapshot *s = k.snapshot();
    if (!s || !s->enabled) return k.origChooseThread(processor, priority);
    const Knobs knobs = placementKnobs(*s, k.powerLink());
    // With no eligible CPU anywhere, XNU must also be able to steal across psets.
    if (!knobs.parked || knobs.excluded == CpuMask(s->topology.p | s->topology.e))
        return k.origChooseThread(processor, priority);
    const unsigned cpu = k.cpu();
    if (!(knobs.parked & bit(int(cpu))) || k.standby())
        return k.origChooseThread(processor, priority);

    const uint64_t pset = k.template load<uint64_t>(processor + abi::processor::ProcessorSet);
    const ParkingSet set = parkingSet(k, pset, knobs, 0);
    // A pset with no eligible sibling still has to drain work already on its own shared queue.
    if ((set.cpus & bit(int(cpu))) || (!set.cpus && queueOf(k, pset))) return k.origChooseThread(processor, priority);
    namespace p = abi::processor;
    if (k.template load<int32_t>(processor + p::BoundCount) &&
        k.template load<int32_t>(processor + p::BoundRunq) >= priority)
        return k.dequeueBound(processor);

    // A stock wake (e.g. kernel_task), or a queue drain after H1, can have woken only
    // this CPU. Notify a sibling that can service the waiting work after H3 unlocks.
    if (set.cpus && queueOf(k, pset)) {
        const CpuMask idle = CpuMask(set.cpus & k.template load<uint64_t>(pset + abi::pset::IdleMap));
        int next = rankedCpu(idle, -1, knobs.order);
        if (next < 0) {
            next = lowestPri(k, set.cpus, knobs.order);
            if (k.template load<int32_t>(k.layout().processor[next] + p::CurrentPri) >=
                k.template load<int32_t>(pset + abi::pset::RunqHigh)) next = -1;
        }
        k.block(cpu)->dequeueWake = uint8_t(next + 1);
    }
    k.mustIdle(processor);
    return 0;
}

// ---- H3: bool sched_SMT_balance(processor_t cprocessor, processor_set_t cpset) ----
// One caller: thread_select inlined in thread_block_reason (KC ffffff800038e449; sched_prim.c:2975), right after
// it set `cprocessor` (the current processor) IDLE, at splsched, holding `cpset`'s lock and the outgoing thread's
// lock. The function must return with `cpset` unlocked (the caller never unlocks it after, KC ffffff800038e44e-
// ffffff800038e466; sched_prim.c:2974-2976); its bool goes to processor->next_idle_short (KC ffffff800038e44e).
// The original unlocks `cpset` on every path and returns false here (is_SMT is false, KC ffffff8000391c31,
// ffffff8000391d06-ffffff8000391d15). So the hook calls the original first, returns its result unchanged, and
// works only after the original dropped the lock, holding none: the stock sender sends its IPI from exactly
// there (sched_prim.c:2190-2197, KC ffffff8000391cd1-ffffff8000391d4c). The request is that IPI:
// cause_ast_check(target) (sched_ipi_perform's SCHED_IPI_IMMEDIATE, sched_prim.c:4511-4512) sets MP_AST in the
// target's cpu_signals and sends the interrupt; it needs no pset lock and returns at once (KC ffffff80004e2b50-
// ffffff80004e2ba1). sched_ipi_action, which sched_amp_balance calls under the target pset's lock, only adds
// the pending-AST bits stock uses to skip duplicate IPIs; it is not called. The target then runs ast_check ->
// csw_check -> csw_check_locked -> H2 under its own pset lock.

// K adds: bool origBalance(uint64_t processor, uint64_t pset); void ast(uint64_t processor) (cause_ast_check).
template <class K> bool hookBalance(K &k, uint64_t processor, uint64_t pset) {
    const bool r = k.origBalance(processor, pset);   // cpset unlocked from here on
    const unsigned cpu = k.cpu();
    HookCpu *self = cpu < PolicyCPUs ? k.block(cpu) : nullptr;
    if (!self) return r;
    const uint8_t dequeueWake = self->dequeueWake;
    self->dequeueWake = 0;
    ++self->balanceCalls;
    const Enable e = k.enable();
    if (e == Enable::Off) return r;
    const unsigned phase = e == Enable::Enforce ? InEnforce : InShadow;
    ++self->balancePhaseCalls[phase];
    const HookLayout &l = k.layout();
    if (processor != l.processor[cpu]) {   // sched_SMT_balance asserts cprocessor == current_processor() (sched_prim.c:2160)
        if (phase == InEnforce) k.selfOff(Violation::ForeignProcessor);
        else ++self->shadowErrors;
        return r;
    }
    // Dark standby (#1041): return after origBalance unlocked cpset without scanning remote cores or issuing
    // cause_ast_check IPIs (vector 0xde), keeping sleeping cores in C6/C7/C10.
    if (phase == InEnforce && k.standby()) {
        self->spilledTo = 0;
        ++self->balancePass[BalanceMode];
        return r;
    }
    if (phase == InEnforce && dequeueWake) k.ast(l.processor[dequeueWake - 1]);
    const PolicySnapshot *s = k.snapshot();
    if (!s || !s->enabled) { ++self->balancePass[BalanceSnapshot]; return r; }
    // An idle parked CPU lets its siblings pull work. H1 can still send it a wake-up under load.
    const Knobs knobs = placementKnobs(*s, k.powerLink());
    if (bit(int(cpu)) & knobs.parked) {
        self->spilledTo = 0;
        ++self->balancePass[BalanceMode];
        return r;
    }
    // sched_amp_balance pulls nothing to a core that is not recommended (sched_amp_common.c:338).
    if (!(k.template load<uint8_t>(processor + abi::processor::Recommended) & 1)) {
        ++self->balancePass[BalanceNotRecommended];
        return r;
    }
    const Topology &t = s->topology;
    const bool mineP = (bit(int(cpu)) & t.p) != 0;
    const CpuMask other = mineP ? t.e : t.p;
    const uint64_t t0 = k.ticks();
    const uint64_t now = k.now();
    // #463 Round F: an idle P core's request reached this E core as its thread blocked, so no H2 answered it, and
    // the P core, still idle, does not ask again; an Interactive thread on another E core waited for its quantum
    // (10.0 ms). This E core, idle now, first passes the unanswered request once to the E core the P core would ask
    // next, then makes its own request as always. #463 r15 (K=1 9.9/8.9 ms, K=2 10.0 ms): the same when this core's
    // H2 answered with a leave: the thread went to the shared P run queue and another P core took it, so the
    // asker stayed idle until the next Interactive thread on E reached its quantum. A request answered with a stay
    // (no P core idle then) is not passed on.
    const uint64_t pending = __atomic_load_n(&self->lastIpi, __ATOMIC_RELAXED);
    const bool forward = !mineP && phase == InEnforce && pending && now >= pending && now - pending < knobs.ipiMin &&
                         (pending != __atomic_load_n(&self->ipiSeen, __ATOMIC_RELAXED) || pending == self->ipiLeft);
    if (forward) {
        __atomic_store_n(&self->ipiSeen, pending, __ATOMIC_RELAXED);
        self->ipiLeft = 0;
    }
    // #463 r14 (directed up K=3, 5.3 ms): this P core, busy with the waker, sent the Interactive thread it woke to
    // an idle E core and went idle microseconds later, while that core was still DISPATCHING (or had just set
    // RUNNING with the idle thread's cached class), so the scan below skipped it; no H3 runs again until this core
    // wakes, and x86 has no short-idle re-check (next_idle_short is arm64-only, sched_prim.c:6534). The core this
    // CPU's last H1 sent such a thread to is asked first, as a core whose H2 wants P. ast_check drops an IPI that
    // arrives before RUNNING (sched_prim.c:5857); the request then waits in lastIpi for that core's next H2.
    // #463 r15 (K=2 7.6 ms): the thread sits in the E pset's shared run queue, so another E core can take it first;
    // a target RUNNING another thread (its own class) is not asked this way and the scan decides.
    const int spilled = mineP && phase == InEnforce ? int(self->spilledTo) - 1 : -1;
    const uint64_t spilledThread = self->spilledThread;
    self->spilledTo = 0;
    namespace p = abi::processor;
    for (int pass = forward ? 0 : 1; pass < 2; ++pass) {
        const bool forP = mineP || pass == 0;
        const CpuMask scan = pass == 0 ? CpuMask(t.e & ~bit(int(cpu))) : other;
        const int asker = pass == 0 ? lowest(CpuMask(t.p & ~knobs.parked)) : int(cpu);
        const uint64_t ts = pass == 0 || !forward ? t0 : k.ticks();
        // The other cluster's cores, unlocked, as sched_amp_balance reads the same cached fields for the same
        // purpose (sched_amp_common.c:346-351): a stale value costs one IPI that ends in H2 saying stay (2.4).
        IpiCore core[PolicyCPUs] = {};
        for (unsigned c = 0; c < PolicyCPUs; ++c) {
            if (!(scan >> c & 1)) continue;
            const uint64_t proc = l.processor[c];
            const int32_t state = k.template load<int32_t>(proc + p::State);
            const bool spillCore = pass == 1 && int(c) == spilled;
            if (state != p::Running && !(spillCore && state == p::Dispatching)) continue;
            HookCpu &b = *k.block(c);
            const uint64_t active = k.template load<uint64_t>(proc + p::ActiveThread);
            const uint64_t lastIpi = __atomic_load_n(&b.lastIpi, __ATOMIC_RELAXED);
            // The target's H2 already answered the last request (it left, stayed or found no idle P): a new idle
            // P core may ask again within ipi_min (#463 run B1b: a re-idle tens of us later otherwise waited 5-10 ms).
            const bool retry = forP && lastIpi && now >= lastIpi && now - lastIpi < knobs.ipiMin &&
                               lastIpi == __atomic_load_n(&b.ipiSeen, __ATOMIC_RELAXED);
            core[c] = {1, int16_t(k.template load<int32_t>(proc + p::CurrentPri)),
                       uint8_t(k.template load<int32_t>(proc + p::CurrentClass)),
                       __atomic_load_n(&b.wants, __ATOMIC_RELAXED),
                       uint8_t(active && active == __atomic_load_n(&b.wantsThread, __ATOMIC_RELAXED)),
                       lastIpi, retry,
                       retry ? PClass(__atomic_load_n(&b.wantsClass, __ATOMIC_RELAXED)) : PClass::Pass};
            // DISPATCHING, RUNNING the spilled thread, or RUNNING with the idle thread's cached class.
            const bool mark = spillCore && (state == p::Dispatching || active == spilledThread ||
                                            core[c].perfctl == PerfIdle);
            if (mark) { core[c].wants = WantsP; core[c].known = 1; core[c].knownClass = PClass::Interactive; }
        }
        int target = -1;
        if (asker >= 0 && spilled >= 0 && pass == 1 && core[spilled].running) {
            IpiCore only[PolicyCPUs] = {};
            only[spilled] = core[spilled];
            target = decideIpi(t, knobs, s->rules, asker, only, now);
        }
        if (asker >= 0 && target < 0) target = decideIpi(t, knobs, s->rules, asker, core, now);
        const uint64_t t1 = k.ticks();
        ++self->balanceDecisions[phase];
        self->balanceTicks[phase] += t1 - ts;
        if (t1 - ts > self->balanceTicksMax[phase]) self->balanceTicksMax[phase] = t1 - ts;
        if (target < 0) { ++self->balanceNone[phase]; continue; }
        HookCpu &b = *k.block(unsigned(target));
        const IpiCore &x = core[target];
        // Two idle P cores can see the same completed request. Only one may replace it with a new request.
        uint64_t expectedIpi = x.lastIpi;
        if (!__atomic_compare_exchange_n(&b.lastIpi, &expectedIpi, now, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            ++self->balanceNone[phase];
            continue;
        }
        const PClass cls = pass == 1 && target == spilled ? PClass::Interactive
                           : x.known ? PClass(__atomic_load_n(&b.wantsClass, __ATOMIC_RELAXED))
                                     : classFromPerfcontrol(x.perfctl);
        ++self->requests[phase][unsigned(cls) < ClassSlots ? unsigned(cls) : 0][forP ? ToP : ToE];
        if (phase != InEnforce) continue;
        k.ast(l.processor[target]);
        // The record carries no thread id: the target's thread is another CPU's and may be gone; it is not read.
        if (self->sampled++ & k.traceMask()) continue;
        const uint8_t flags = now - x.lastIpi < knobs.ipiMin ? TraceRetry : 0;
        push(*self->ring, makeRecord(TraceKind::Ipi, cls, s->mode, int(cpu), target, 0, x.currentPri, flags,
                                     now / 1000, t1 - ts > UINT32_MAX ? UINT32_MAX : uint32_t(t1 - ts)));
    }
    return r;
}

// kern.bigsurf_sched.stats: the per-CPU blocks summed, plus the kext-wide enforce state.
constexpr uint32_t HookStatsVersion = 4;
struct HookStats {
    uint32_t version;
    uint8_t installed, enable, lastViolation, traceShift;
    uint64_t calls, violations;
    uint64_t tscTicks, tscNs;   // TSC ticks and nanoseconds over the same interval: ns = ticks * tscNs / tscTicks
    uint64_t phaseCalls[Phases];
    uint64_t pass[PassReasons];
    ClassOutcome out[Phases][ClassSlots];
    uint64_t decisions[Phases], decisionTicks[Phases], decisionTicksMax[Phases], placeTicks[Phases];
    uint64_t pulledBack, shadowErrors;
    uint64_t wake[ClassSlots][WakeOutcomes];
    // H2 and H3 (stage 4), the HookCpu fields of the same names summed.
    uint64_t avoidCalls, avoidPhaseCalls[Phases], avoidStock, avoidPass[AvoidReasons];
    uint64_t avoidDecisions[Phases], avoidTicks[Phases], avoidTicksMax[Phases];
    uint64_t leaves[Phases][ClassSlots][Directions], leaveHeld[Phases], leaveLanded, leaveMissed;
    uint64_t requestAnswered[Phases], requestIgnored[Phases];
    uint64_t balanceCalls, balancePhaseCalls[Phases], balancePass[BalanceReasons];
    uint64_t requests[Phases][ClassSlots][Directions], balanceNone[Phases];
    uint64_t balanceDecisions[Phases], balanceTicks[Phases], balanceTicksMax[Phases];
};

inline void sumStats(HookStats &s, const HookCpu *cpus, unsigned count) {
    for (unsigned n = 0; n < count; ++n) {
        const HookCpu &h = cpus[n];
        s.calls += h.calls;
        for (unsigned i = 0; i < PassReasons; ++i) s.pass[i] += h.pass[i];
        for (unsigned p = 0; p < Phases; ++p) {
            s.phaseCalls[p] += h.phaseCalls[p];
            s.decisions[p] += h.decisions[p];
            s.decisionTicks[p] += h.decisionTicks[p];
            s.placeTicks[p] += h.placeTicks[p];
            if (h.decisionTicksMax[p] > s.decisionTicksMax[p]) s.decisionTicksMax[p] = h.decisionTicksMax[p];
            for (unsigned c = 0; c < ClassSlots; ++c) {
                const ClassOutcome &a = h.out[p][c];
                ClassOutcome &b = s.out[p][c];
                b.agree += a.agree; b.differ += a.differ; b.eWithIdleP += a.eWithIdleP;
                b.pWithIdleE += a.pWithIdleE; b.exact += a.exact; b.byStock += a.byStock;
            }
        }
        for (unsigned i = 0; i < ClassSlots; ++i)
            for (unsigned j = 0; j < WakeOutcomes; ++j) s.wake[i][j] += h.counters.wake[i][j];
        s.pulledBack += h.pulledBack;
        s.shadowErrors += h.shadowErrors;
        s.avoidCalls += h.avoidCalls;
        s.avoidStock += h.avoidStock;
        s.leaveLanded += h.leaveLanded;
        s.leaveMissed += h.leaveMissed;
        s.balanceCalls += h.balanceCalls;
        for (unsigned i = 0; i < AvoidReasons; ++i) s.avoidPass[i] += h.avoidPass[i];
        for (unsigned i = 0; i < BalanceReasons; ++i) s.balancePass[i] += h.balancePass[i];
        for (unsigned p = 0; p < Phases; ++p) {
            s.avoidPhaseCalls[p] += h.avoidPhaseCalls[p];
            s.avoidDecisions[p] += h.avoidDecisions[p];
            s.avoidTicks[p] += h.avoidTicks[p];
            if (h.avoidTicksMax[p] > s.avoidTicksMax[p]) s.avoidTicksMax[p] = h.avoidTicksMax[p];
            s.leaveHeld[p] += h.leaveHeld[p];
            s.requestAnswered[p] += h.requestAnswered[p];
            s.requestIgnored[p] += h.requestIgnored[p];
            s.balancePhaseCalls[p] += h.balancePhaseCalls[p];
            s.balanceNone[p] += h.balanceNone[p];
            s.balanceDecisions[p] += h.balanceDecisions[p];
            s.balanceTicks[p] += h.balanceTicks[p];
            if (h.balanceTicksMax[p] > s.balanceTicksMax[p]) s.balanceTicksMax[p] = h.balanceTicksMax[p];
            for (unsigned c = 0; c < ClassSlots; ++c)
                for (unsigned d = 0; d < Directions; ++d) {
                    s.leaves[p][c][d] += h.leaves[p][c][d];
                    s.requests[p][c][d] += h.requests[p][c][d];
                }
        }
    }
}

// kern.bigsurf_sched.trace: write a TraceRequest, read a TraceDump of one CPU's ring.
struct TraceRequest { uint32_t cpu, since; };
constexpr uint32_t TraceDumpVersion = 1;
struct TraceDump {
    uint32_t version, cpu, first, end, lost, reserved;   // records hold sequences [first, end)
    TraceRecord record[RingRecords];
};

// copy: scratch the size of a ring. The live ring's writer may run on its CPU during the copy.
inline void dumpRing(const TraceRing &live, uint32_t since, TraceRing &copy, TraceDump &out) {
    const uint32_t before = __atomic_load_n(&live.write, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < RingRecords; ++i) copy.record[i] = live.record[i];
    const uint32_t after = __atomic_load_n(&live.write, __ATOMIC_ACQUIRE);
    const TraceRange r = readable(since, before, after);
    out.first = r.first;
    out.end = r.end;
    out.lost = r.lost;
    for (uint32_t q = r.first, i = 0; q != r.end; ++q, ++i) out.record[i] = copy.record[q % RingRecords];
}
}  // namespace bss
