// Host tests for #116 stages 2-4: the H1 wrapper of Hook.hpp compiled against a double of the kernel structures
// that counts every load and call (operation budget in the style of drivers/Display/tests/BudgetTests.hpp) and
// holds the pset lock the way thread_setrun and choose_processor_smt do, the shadow comparison, the enforce
// placement with its lock hand-over and self-off, and Control.hpp's install decision, route check, enable
// transitions with the watchdog and shadow gates, snapshot channel with its daemon-loss fallback, and the NVRAM
// guard record of Guard.hpp. Stage 4: H2 (leave decision, leave_min, pass-through, shadow, the caller's lock
// state left as found) and H3 (target choice, ipi_min, the IPI sent only after the original dropped the pset
// lock, shadow), the request -> leave -> H1 placement chain, their self-off and budgets, and the route set.
#include "../Control.hpp"
#include "../../BigSurfPower/HFI.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bss;

namespace {
// ---- Kernel double ----
constexpr uint64_t Base = 0xffffff8010000000ull;
constexpr uint64_t Thread = Base + 0x0000, PsetP = Base + 0x1000, PsetE = Base + 0x2000, Proc = Base + 0x3000;
constexpr uint64_t PsetX = Base + 0x2800;   // a pset outside the layout
constexpr uint64_t ProcStride = 0x1000;
uint64_t proc(int c) { return Proc + uint64_t(c) * ProcStride; }

struct Kernel {
    std::vector<uint8_t> mem = std::vector<uint8_t>(0x3000 + 8 * ProcStride);
    HookCpu cpus[PolicyCPUs] {};
    TraceRing rings[PolicyCPUs] {};
    HookLayout lay {};
    const PolicySnapshot *snap = nullptr;
    Enable state = Enable::Off;
    unsigned cpuNumber = 0;
    uint64_t stock = 0;        // what the original returns
    uint8_t perfctl = PerfUI;
    uint64_t taskKey = 0x1234;
    uint64_t clock = 1000000, tsc = 5000;
    uint32_t mask = 0;                  // trace every decision unless a test samples
    unsigned loads = 0, origCalls = 0, perfCalls = 0, taskCalls = 0, nowCalls = 0, snapshotLoads = 0, enableLoads = 0;
    unsigned tickCalls = 0, lockCalls = 0, unlockCalls = 0, offCalls = 0;
    unsigned avoidOrigCalls = 0, balanceOrigCalls = 0, astCalls = 0;
    bool avoidStock = false, balanceStock = false;   // what the originals return
    bool bindSwitch = false;                         // #698: bigsurf-sched-bind=1 and the callout installed
    bool standbyFlag = false;                        // BigSurfPower Link::standby dark-standby override (#1041)
    const bsp::Link *link = nullptr;
    unsigned bindChecks = 0, boundStores = 0, standbyLoads = 0;
    std::vector<int> asts;                           // cpu_id of every cause_ast_check target
    Violation lastOff = Violation::None;
    // The pset this thread holds, and the order of lock operations and calls to the original.
    uint64_t locked = 0;
    bool loseFallback = false;
    uint64_t derecommendOnLock = 0;   // a recommendation change during a pset handoff
    std::vector<std::string> events;

    Kernel() {
        for (unsigned c = 0; c < PolicyCPUs; ++c) { cpus[c].ring = &rings[c]; lay.processor[c] = proc(int(c)); }
        lay.psetP = PsetP;
        lay.psetE = PsetE;
        for (int c = 0; c < 8; ++c) {
            put<int32_t>(proc(c) + abi::processor::CpuId, c);
            put<uint64_t>(proc(c) + abi::processor::ProcessorSet, c < 4 ? PsetP : PsetE);
            setCore(c, 47, PerfUI);
        }
        setPset(PsetP, 0, 0x0f, 0);
        setPset(PsetE, 0, 0xf0, 0);
        setThread(31, 31, 0x55);
        setThreadState(abi::thread::Run, 0);
        for (int c = 0; c < 8; ++c) setRunning(c, Thread + 0x100 * uint64_t(c + 1));
    }
    template <class T> void put(uint64_t a, T v) { memcpy(&mem[a - Base], &v, sizeof(v)); }
    void setCore(int c, int pri, int cls) {
        put<int32_t>(proc(c) + abi::processor::CurrentPri, pri);
        put<int32_t>(proc(c) + abi::processor::CurrentClass, cls);
    }
    void setPset(uint64_t p, uint64_t idle, uint64_t recommended, int32_t queue) {
        put<uint64_t>(p + abi::pset::IdleMap, idle);
        put<uint64_t>(p + abi::pset::AvailableMap, recommended);
        put<uint64_t>(p + abi::pset::RecommendedMask, recommended);
        put<int32_t>(p + abi::pset::RunqCount, queue);
    }
    void setThread(int base, int sched, uint64_t tid) {
        put<int16_t>(Thread + abi::thread::BasePri, int16_t(base));
        put<int16_t>(Thread + abi::thread::SchedPri, int16_t(sched));
        put<uint64_t>(Thread + abi::thread::ThreadId, tid);
    }
    template <class T> T peek(uint64_t a) const {
        T v;
        memcpy(&v, &mem[a - Base], sizeof(v));
        return v;
    }
    void resetCounts() {
        loads = origCalls = perfCalls = taskCalls = nowCalls = snapshotLoads = enableLoads = 0;
        tickCalls = lockCalls = unlockCalls = offCalls = 0;
        avoidOrigCalls = balanceOrigCalls = astCalls = 0;
        bindChecks = boundStores = standbyLoads = 0;
        events.clear();
        asts.clear();
    }
    unsigned calls() const {
        return origCalls + perfCalls + taskCalls + nowCalls + tickCalls + lockCalls + unlockCalls + avoidOrigCalls +
               balanceOrigCalls + astCalls;
    }
    // H2/H3 inputs: a core's state and running thread, the thread's state word and bound processor.
    void setRunning(int c, uint64_t active) {
        put<int32_t>(proc(c) + abi::processor::State, abi::processor::Running);
        put<uint64_t>(proc(c) + abi::processor::ActiveThread, active);
        put<uint8_t>(proc(c) + abi::processor::Recommended, 1);
    }
    void setThreadState(uint32_t state, uint64_t bound) {
        put<uint32_t>(Thread + abi::thread::State, state);
        put<uint64_t>(Thread + abi::thread::BoundProcessor, bound);
    }
    static std::string name(uint64_t p) { return p == PsetP ? "P" : p == PsetE ? "E" : p == PsetX ? "X" : "?"; }

    // The K interface of Hook.hpp.
    unsigned cpu() { return cpuNumber; }
    HookCpu *block(unsigned c) { return &cpus[c]; }
    Enable enable() { ++enableLoads; return state; }
    const PolicySnapshot *snapshot() { ++snapshotLoads; return snap; }
    const HookLayout &layout() { return lay; }
    // choose_processor_smt: entered with its pset locked; leaves the result's processor_set locked, or none
    // for NULL (sched_prim.c:5067-5085).
    uint64_t orig(uint64_t pset, uint64_t, uint64_t) {
        ++origCalls;
        events.push_back("orig " + name(pset));
        assert(locked == pset);
        locked = stock ? peek<uint64_t>(stock + abi::processor::ProcessorSet) : 0;
        return stock;
    }
    bool urgent(int16_t pri) { return pri >= 47; }
    uint64_t origChooseThread(uint64_t processor, int) {
        assert(locked == peek<uint64_t>(processor + abi::processor::ProcessorSet));
        return stock;
    }
    uint64_t dequeueBound(uint64_t processor) {
        assert(locked == peek<uint64_t>(processor + abi::processor::ProcessorSet));
        const uint64_t count = processor + abi::processor::BoundCount;
        put<int32_t>(count, peek<int32_t>(count) - 1);
        return Thread + 0x100;
    }
    void mustIdle(uint64_t processor) {
        assert(locked == peek<uint64_t>(processor + abi::processor::ProcessorSet));
        put<uint8_t>(processor + abi::processor::MustIdle, 1);
    }
    // One ticket lock at a time, never taken twice.
    void lock(uint64_t p) {
        ++lockCalls;
        events.push_back("lock " + name(p));
        assert(locked == 0);
        locked = p;
        if (derecommendOnLock == p) {
            put<uint64_t>(p + abi::pset::RecommendedMask, 0);
            derecommendOnLock = 0;
            if (loseFallback) stock = 0;
        }
    }
    void unlock(uint64_t p) { ++unlockCalls; events.push_back("unlock " + name(p)); assert(locked == p); locked = 0; }
    uint64_t ticks() { ++tickCalls; return tsc += 120; }
    uint32_t traceMask() { return mask; }
    void selfOff(Violation v) { ++offCalls; lastOff = v; state = Enable::Off; }
    bool bindOn() { ++bindChecks; return bindSwitch; }
    const bsp::Link *powerLink() { return link; }
    bool standby() { ++standbyLoads; return standbyFlag || bsp::linkStandby(link); }
    // thread->bound_processor: thread_setrun holds the thread lock; H1's store also has the result's pset
    // locked (the return contract), the off-core callout's has no pset lock (thread_dispatch holds none there).
    void storeBound(uint64_t thread, uint64_t processor) { ++boundStores; put<uint64_t>(thread + abi::thread::BoundProcessor, processor); }
    template <class T> T load(uint64_t a) {
        ++loads;
        assert(a >= Base && a + sizeof(T) <= Base + mem.size());
        T v;
        memcpy(&v, &mem[a - Base], sizeof(v));
        return v;
    }
    uint8_t perfClass(uint64_t) { ++perfCalls; return perfctl; }
    uint64_t task(uint64_t) { ++taskCalls; return taskKey; }
    uint64_t now() { ++nowCalls; return clock += 120; }
    // sched_dualq_thread_avoid_processor: called with the processor's pset locked; locks nothing.
    bool origAvoid(uint64_t processor, uint64_t, uint32_t) {
        ++avoidOrigCalls;
        events.push_back("avoid");
        assert(locked == peek<uint64_t>(processor + abi::processor::ProcessorSet));
        return avoidStock;
    }
    // sched_SMT_balance: entered with cpset locked, returns with it unlocked (sched_prim.c:2148-2200).
    bool origBalance(uint64_t, uint64_t pset) {
        ++balanceOrigCalls;
        events.push_back("balance");
        assert(locked == pset);
        locked = 0;
        return balanceStock;
    }
    // cause_ast_check: the stock sender calls it with no pset lock held (sched_prim.c:2192-2197).
    void ast(uint64_t processor) {
        ++astCalls;
        assert(locked == 0);
        const int c = peek<int32_t>(processor + abi::processor::CpuId);
        events.push_back("ast " + std::to_string(c));
        asts.push_back(c);
    }
};

PolicySnapshot balanced() {
    PolicySnapshot s;
    builtinSnapshot(s, DefaultTopology, uint8_t(Layout::B), 1, 1);
    return s;
}

// thread_setrun: lock the starting pset, call, then the contract of the result (Hook.hpp enforcePlace): a
// processor's own pset locked, or nothing locked for NULL.
uint64_t call(Kernel &k, uint64_t hint = 0, uint64_t start = PsetP) {
    k.locked = start;
    const uint64_t r = hookChoose(k, start, hint, Thread);
    CHECK(k.locked == (r ? k.peek<uint64_t>(r + abi::processor::ProcessorSet) : 0));
    k.locked = 0;
    return r;
}
using Events = std::vector<std::string>;

// ---- Budget ----
void budgets() {
    // off: the CPU number, the enable word, the original; nothing else.
    {
        Kernel k;
        k.stock = proc(2);
        CHECK(call(k) == proc(2));
        CHECK(k.loads == 0 && k.origCalls == 1 && k.calls() == 1 && k.enableLoads == 1 && k.snapshotLoads == 0);
        CHECK(k.cpus[0].calls == 1 && k.cpus[0].phaseCalls[InShadow] == 0);
    }
    // shadow, worst case: an overridden UTILITY thread (balanced: E, spill now) turned BACKGROUND by an eco
    // override (E, spill never: the 8 cores' cached state is read), with a hint, traced.
    {
        Kernel k;
        PolicySnapshot s = balanced();
        insert(s, k.taskKey, Override::Eco);
        s.overrides = 1;
        k.snap = &s;
        k.state = Enable::Shadow;
        k.stock = proc(1);
        k.setThread(10, 10, 7);
        CHECK(call(k, proc(3)) == proc(1));
        // 2 thread priorities + 6 idle-word + 2 queue + 1 hint + 16 core + 1 stock CPU + 1 thread id.
        CHECK(k.loads <= 29);
        // original, class, task, 3 TSC reads, the record's clock.
        CHECK(k.origCalls == 1 && k.perfCalls == 1 && k.taskCalls == 1 && k.tickCalls == 3 && k.nowCalls == 1 && k.calls() <= 7);
        CHECK(k.snapshotLoads == 1 && k.enableLoads == 1 && k.lockCalls == 0 && k.unlockCalls == 0);
        CHECK(k.cpus[0].counters.wake[unsigned(PClass::Background)][unsigned(WakeOutcome::Queued)] == 1);
    }
    // shadow, common case: an interactive thread with a P core idle; no override, so no get_threadtask; not
    // sampled, so neither the thread id nor the clock.
    {
        Kernel k;
        PolicySnapshot s = balanced();
        k.snap = &s;
        k.state = Enable::Shadow;
        k.mask = 15;
        k.cpus[0].sampled = 1;
        k.setPset(PsetP, 0x04, 0x0f, 0);
        k.stock = proc(2);
        k.setThread(47, 47, 9);
        call(k);
        // 2 thread priorities + 3 idle-word + 1 queue of the P pset + 1 stock CPU: the E pset is not read.
        CHECK(k.loads <= 7 && k.taskCalls == 0 && k.nowCalls == 0 && k.calls() == 5 && k.rings[0].write == 0);
    }
    // Real-time threads leave before the snapshot, the class call or the clock (2.5).
    {
        Kernel k;
        PolicySnapshot s = balanced();
        k.snap = &s;
        k.state = Enable::Shadow;
        k.setThread(97, 97, 1);
        call(k);
        CHECK(k.loads == 1 && k.origCalls == 1 && k.tickCalls == 1 && k.calls() == 2 && k.snapshotLoads == 0 &&
              k.cpus[0].pass[PassRealtime] == 1);
        k.state = Enable::Enforce;
        k.resetCounts();
        call(k);
        CHECK(k.loads == 1 && k.calls() == 1 && k.snapshotLoads == 0 && k.cpus[0].pass[PassRealtime] == 2);
    }
    // enforce, common case: interactive, a P core idle, thread_setrun started on P: no hand-over.
    {
        Kernel k;
        PolicySnapshot s = balanced();
        k.snap = &s;
        k.state = Enable::Enforce;
        k.mask = 15;
        k.cpus[0].sampled = 1;
        k.setPset(PsetP, 0x04, 0x0f, 0);
        k.stock = proc(2);
        k.setThread(47, 47, 9);
        CHECK(call(k) == proc(2));
        // 2 thread priorities + 3 idle-word + 1 queue (P only) + 1 result CPU.
        CHECK(k.loads <= 7 && k.origCalls == 1 && k.perfCalls == 1 && k.tickCalls == 3 && k.calls() == 5);
        CHECK(k.lockCalls == 0 && k.unlockCalls == 0 && k.offCalls == 0);
        // Started on E: one unlock and one lock more.
        k.resetCounts();
        call(k, 0, PsetE);
        CHECK(k.loads <= 7 && k.calls() == 7 && k.unlockCalls == 1 && k.lockCalls == 1);
    }
    // enforce, worst case: an eco-overridden thread (BACKGROUND, E, never) with a hint, nothing idle on E, the
    // original spilling to P, so the result is brought back under the E lock; traced.
    {
        Kernel k;
        PolicySnapshot s = balanced();
        insert(s, k.taskKey, Override::Eco);
        s.overrides = 1;
        k.snap = &s;
        k.state = Enable::Enforce;
        k.stock = proc(1);
        k.setThread(10, 10, 7);
        const uint64_t r = call(k, proc(3));
        CHECK(r >= proc(4) && r <= proc(7));
        // 2 + 6 + 2 + 1 hint + 16 core + 1 result CPU + 1 processor_set + 2 maps + 4 current_pri + 1 thread id.
        CHECK(k.loads <= 36);
        CHECK(k.origCalls == 1 && k.perfCalls == 1 && k.taskCalls == 1 && k.tickCalls == 3 && k.nowCalls == 1);
        CHECK(k.lockCalls == 2 && k.unlockCalls == 2 && k.calls() <= 11 && k.snapshotLoads == 1);
    }
}

// ---- Shadow behaviour ----
void passThrough() {
    Kernel k;
    PolicySnapshot s = balanced();
    k.state = Enable::Shadow;
    k.stock = proc(4);
    // No snapshot, then a disabled one.
    call(k);
    CHECK(k.cpus[0].pass[PassSnapshot] == 1);
    s.enabled = 0;
    k.snap = &s;
    call(k);
    CHECK(k.cpus[0].pass[PassSnapshot] == 2);
    s.enabled = 1;
    // Kernel task and idle perfcontrol classes pass, including kernel_task threads at base_pri <= 47.
    for (uint8_t c : {uint8_t(PerfKernel), uint8_t(PerfIdle), uint8_t(PerfRealtime)}) {
        k.perfctl = c;
        CHECK(call(k) == proc(4));
    }
    CHECK(k.cpus[0].pass[PassClass] == 3 && k.rings[0].write == 0);
    s.kernelTask = k.taskKey;
    const struct { int pri; uint8_t pc; } kthreads[] = {
        {4, PerfBackground}, {20, PerfUtility}, {31, PerfNonUI}, {37, PerfUserInitiated}, {47, PerfUI}
    };
    for (const auto &kt : kthreads) {
        k.setThread(kt.pri, kt.pri, 0x99);
        k.perfctl = kt.pc;
        CHECK(call(k) == proc(4));
    }
    CHECK(k.cpus[0].pass[PassClass] == 8 && k.rings[0].write == 0);
    // Same base_pri in another task (or even with an override slot) still enforces; kernel_task passes even with override.
    insert(s, k.taskKey, Override::Perf);
    s.overrides = 1;
    k.setThread(31, 31, 0x9a);
    k.perfctl = PerfNonUI;
    CHECK(call(k) == proc(4) && k.cpus[0].pass[PassClass] == 9);
    s.kernelTask = k.taskKey + 0x10;
    s.knobs.aboveUI = true;
    k.setThread(79, 79, 0x9b);
    k.perfctl = PerfAboveUI;
    Override effective;
    bool aboveUI;
    CHECK(classifyThread(k, s, Thread, 79, effective, aboveUI) == PClass::Interactive);
    CHECK(aboveUI && effective == Override::Auto);
    s.overrides = 0;
    k.setThread(47, 47, 0x9b);
    k.perfctl = PerfUI;
    s.kernelTask = k.taskKey + 0x10;   // restore mismatching kernelTask before continuing passThrough
    s.kernelTask = 0;
    // A CPU number outside the 8 blocks: straight to the original, nothing written.
    k.cpuNumber = 9;
    k.resetCounts();
    CHECK(call(k) == proc(4) && k.origCalls == 1 && k.loads == 0 && k.enableLoads == 0);
    // The original's NULL is returned and counted as a shadow error, which keeps enforce refused this boot.
    k.cpuNumber = 0;
    k.perfctl = PerfUI;
    k.stock = 0;
    k.setThread(47, 47, 3);
    k.setPset(PsetP, 0x02, 0x0f, 0);
    CHECK(call(k) == 0);
    CHECK(k.cpus[0].shadowErrors == 1 && k.cpus[0].out[InShadow][unsigned(PClass::Interactive)].differ == 0);
}

void comparison() {
    Kernel k;
    PolicySnapshot s = balanced();
    k.snap = &s;
    k.state = Enable::Shadow;
    k.cpuNumber = 3;
    HookCpu &h = k.cpus[3];
    const unsigned bg = unsigned(PClass::Background), ia = unsigned(PClass::Interactive), df = unsigned(PClass::Default);
    // Background (balanced: E, never), E core 5 idle.
    k.setThread(4, 4, 0x100);
    k.setPset(PsetE, 0x20, 0xf0, 0);
    k.stock = proc(1);                                    // stock went to a P core
    call(k);
    const ClassOutcome &obg = h.out[InShadow][bg], &oia = h.out[InShadow][ia], &odf = h.out[InShadow][df];
    CHECK(obg.differ == 1 && obg.agree == 0 && obg.pWithIdleE == 1 && obg.eWithIdleP == 0);
    TraceRecord r = k.rings[3].record[0];
    CHECK(kindOf(r) == TraceKind::Shadow && classOf(r) == PClass::Background && lastCpuOf(r) == 1 && chosenCpuOf(r) == 5);
    CHECK((r.flags & TraceDisagree) && r.tid == 0x100 && r.hookTicks == 120 && modeOf(r) == PolicyMode::Balanced);
    k.stock = proc(5);                                    // the same core
    call(k);
    CHECK(obg.agree == 1 && obg.exact == 1 && !(k.rings[3].record[1].flags & TraceDisagree));
    k.stock = proc(6);                                    // the right cluster, another core
    call(k);
    CHECK(obg.agree == 2 && obg.exact == 1);
    // Interactive (P, displace): P core 2 idle, the hint on 2 is kept.
    k.setThread(47, 47, 0x200);
    k.setPset(PsetP, 0x04, 0x0f, 0);
    k.stock = proc(2);
    call(k, proc(2));
    CHECK(oia.agree == 1 && oia.exact == 1);
    CHECK(h.counters.wake[ia][unsigned(WakeOutcome::HintKept)] == 1 && (k.rings[3].record[3].flags & TraceHintKept));
    // Interactive with no idle P core but an idle E core: spills to E; the stock E pick agrees.
    k.setPset(PsetP, 0, 0x0f, 1);
    k.setPset(PsetE, 0x10, 0xf0, 0);
    k.stock = proc(4);
    call(k);
    CHECK(oia.agree == 2 && h.counters.wake[ia][unsigned(WakeOutcome::Spilled)] == 1);
    // Interactive, P core 1 idle, stock on E core 6: on E with an idle P.
    k.setPset(PsetP, 0x02, 0x0f, 0);
    k.setPset(PsetE, 0, 0xf0, 0);
    k.stock = proc(6);
    call(k);
    CHECK(oia.differ == 1 && oia.eWithIdleP == 1 && (k.rings[3].record[5].flags & TraceDisagree));
    // Default (balanced: ANY): the policy leaves it to the original.
    k.setThread(31, 31, 0x300);
    call(k);
    CHECK(odf.byStock == 1 && odf.agree == 0 && odf.differ == 0);
    // Six decisions recorded; the ANY call is counted, not traced or timed.
    CHECK(h.phaseCalls[InShadow] == 7 && h.calls == 7 && h.decisions[InShadow] == 6 && k.rings[3].write == 6);
    // Statistics sum the blocks.
    static HookStats st;
    sumStats(st, k.cpus, PolicyCPUs);
    CHECK(st.calls == 7 && st.out[InShadow][bg].agree == 2 && st.out[InShadow][bg].differ == 1 &&
          st.out[InShadow][df].byStock == 1 && st.decisionTicks[InShadow] == 6 * 120 &&
          st.decisionTicksMax[InShadow] == 120 && st.placeTicks[InShadow] == 6 * 120);
}

void traceDump() {
    static TraceRing ring, copy;
    static TraceDump dump;
    for (uint32_t i = 0; i < 10; ++i) push(ring, makeRecord(TraceKind::Shadow, PClass::Utility, PolicyMode::Balanced, 1, 5, i, 20, 0, i, 0));
    dumpRing(ring, 0, copy, dump);
    CHECK(dump.first == 0 && dump.end == 10 && dump.lost == 0 && dump.record[9].tid == 9);
    dumpRing(ring, 7, copy, dump);
    CHECK(dump.first == 7 && dump.end == 10 && dump.record[0].tid == 7);
}

// ---- Enforce ----
PolicySnapshot table(PolicyMode m, Topology t = DefaultTopology) {
    PolicySnapshot s;
    builtinSnapshot(s, t, uint8_t(Layout::B), 1, 1);
    s.mode = m;
    s.knobs.parked = DefaultTables[unsigned(m)].parked;
    for (unsigned c = 0; c < RuleClasses; ++c) s.rules[c] = DefaultTables[unsigned(m)].rule[c];
    return s;
}

Kernel *enforcing(Kernel &k, const PolicySnapshot &s) {
    k.snap = &s;
    k.state = Enable::Enforce;
    return &k;
}

// Two updates feed H1's policy decision with the same daemon snapshot. Stock
// still selects within the pset for ordinary wakes (XNU choose_processor_smt).
void thermalParking() {
    Kernel k;
    PolicySnapshot s = table(PolicyMode::Balanced);
    s.knobs.parked = 1;
    enforcing(k, s);
    k.setThread(47, 47, 1);
    k.setPset(PsetP, 0x07, 0x0f, 0);
    k.stock = proc(2);
    bsp::Link link {};
    k.link = &link;
    bsp::CPU cpus[8] {};
    for (unsigned i = 0; i < 8; ++i) {
        cpus[i].seen = true;
        cpus[i].features = 1u << 19;
        cpus[i].hfiLeaf = (i << 16) | 3;
    }
    bsp::hfi::Layout layout;
    CHECK(bsp::hfi::layout(cpus, layout));
    alignas(8) uint64_t words[512] {};
    auto *bytes = reinterpret_cast<uint8_t *>(words);
    for (unsigned i = 0; i < 8; ++i) bytes[16 + i * 8] = 100;
    bsp::hfi::Feedback feedback;
    struct Ack {
        bool write(uint32_t msr, uint64_t v) { return msr == bsp::hfi::Status && v == 0; }
    } io;
    words[0] = 1;
    bytes[32] = 0;
    CHECK(bsp::hfi::poll(layout, feedback, link, bytes, bsp::hfi::Updated, io) == bsp::hfi::Event::Changed);
    HookCpu self {};
    Decision x {};
    CHECK(bsp::linkHfiUnusable(k.link) == 4 && decide(k, self, InEnforce, proc(2), Thread, 47, x) && x.d.cpu == 1);
    // The peer mask soft-parks immediately. The complete producer sample also
    // excludes a 0/0 CPU when the shared queue reaches the unpark threshold.
    HfiTable sample {};
    const auto publishSample = [&] {
        memcpy(sample.perf, link.hfiPerf, sizeof(sample.perf));
        memcpy(sample.eff, link.hfiEff, sizeof(sample.eff));
        sample.active = 1;
        updateHfi(s, sample);
    };
    publishSample();
    k.setPset(PsetP, bit(2), 0x0f, 4);
    CHECK(call(k, proc(2)) != proc(2));
    k.locked = PsetP;
    k.cpuNumber = 2;
    CHECK(hookChooseThread(k, proc(2), 0) == 0);
    k.locked = 0;
    k.cpuNumber = 0;
    k.setPset(PsetP, 0x07, 0x0f, 0);
    ++words[0];
    bytes[32] = 100;
    CHECK(bsp::hfi::poll(layout, feedback, link, bytes, bsp::hfi::Updated, io) == bsp::hfi::Event::Changed);
    publishSample();
    CHECK(bsp::linkHfiUnusable(k.link) == 0 && decide(k, self, InEnforce, proc(2), Thread, 47, x) && x.d.cpu == 2);
    CHECK(s.knobs.parked == 1);
    // An unrelated E-core hint leaves XNU free to select a different eligible P-core.
    bytes[48] = 0;
    ++words[0];
    CHECK(bsp::hfi::poll(layout, feedback, link, bytes, bsp::hfi::Updated, io) == bsp::hfi::Event::Changed);
    publishSample();
    k.stock = proc(3);
    CHECK(bsp::linkHfiUnusable(k.link) == 0x10 && call(k, proc(2)) == proc(3));
}

// The lock hand-over for each table's classes, against the double of thread_setrun and choose_processor_smt.
void enforceBalanced() {
    Kernel k;
    const PolicySnapshot s = table(PolicyMode::Balanced);
    enforcing(k, s);
    const unsigned ia = unsigned(PClass::Interactive), bg = unsigned(PClass::Background), ut = unsigned(PClass::Utility);
    // Interactive from an E start, P core 2 idle: release E, take P, the original picks inside P.
    k.setThread(47, 47, 1);
    k.setPset(PsetP, 0x04, 0x0f, 0);
    k.stock = proc(2);
    CHECK(call(k, 0, PsetE) == proc(2));
    CHECK((k.events == Events {"unlock E", "lock P", "orig P"}));
    CHECK(k.cpus[0].out[InEnforce][ia].agree == 1 && k.cpus[0].out[InEnforce][ia].exact == 1);
    TraceRecord r = k.rings[0].record[0];
    CHECK(kindOf(r) == TraceKind::Place && chosenCpuOf(r) == 2 && lastCpuOf(r) == -1 && !(r.flags & TraceDisagree));
    // The same from a P start: no lock operation. The hint goes to the original as it came.
    k.resetCounts();
    CHECK(call(k, proc(6), PsetP) == proc(2) && (k.events == Events {"orig P"}));
    // No idle P core, E core 5 idle: spill to E, the hand-over goes the other way.
    k.setPset(PsetP, 0, 0x0f, 1);
    k.setPset(PsetE, 0x20, 0xf0, 0);
    k.stock = proc(5);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(5) && (k.events == Events {"unlock P", "lock E", "orig E"}));
    // #369 (run R8 b1): every P core on a UI thread (47) below the waking thread's priority. XNU started at the
    // idle E pset and dropped the hint (choose_starting_pset); the thread is displaced on P, not spilled.
    k.setThread(63, 63, 1);
    k.stock = proc(1);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(1) && (k.events == Events {"unlock E", "lock P", "orig P"}));
    k.setThread(47, 47, 1);
    // Nothing idle anywhere and nothing to displace: the original starts on P (stock preemption there first)
    // and may spill itself; a spilling class keeps what it returns.
    k.setPset(PsetE, 0, 0xf0, 1);
    k.stock = proc(7);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(7) && (k.events == Events {"unlock E", "lock P", "orig P", }));
    CHECK(k.cpus[0].out[InEnforce][ia].differ == 1 && k.cpus[0].pulledBack == 0);
    // Utility (E, now) from a P start, E core 4 idle; the result lands on E.
    k.setThread(10, 10, 2);
    k.setPset(PsetE, 0x10, 0xf0, 0);
    k.stock = proc(4);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(4) && (k.events == Events {"unlock P", "lock E", "orig E"}));
    CHECK(k.cpus[0].out[InEnforce][ut].agree == 1);
    // Background (E, never), E idle core 6: straight to E.
    k.setThread(4, 4, 3);
    k.setPset(PsetE, 0x40, 0xf0, 0);
    k.stock = proc(6);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(6) && (k.events == Events {"orig E"}));
    // Background with nothing idle on E: the original walks to P and returns P core 1; the result is brought
    // back to E's lowest-priority core under E's lock.
    k.setPset(PsetE, 0, 0xf0, 3);
    for (int c = 4; c < 8; ++c) k.setCore(c, 31, PerfNonUI);
    k.setCore(6, 4, PerfBackground);
    k.stock = proc(1);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(6));
    CHECK((k.events == Events {"unlock P", "lock E", "orig E", "unlock P", "lock E"}));
    CHECK(k.cpus[0].pulledBack == 1 && k.cpus[0].out[InEnforce][bg].agree == 2 && k.offCalls == 0);
    CHECK(k.rings[0].record[k.rings[0].write - 1].flags & TraceQueued);
    // A derecommended E core is never the pull-back target.
    k.setPset(PsetE, 0, 0xb0, 3);   // core 6 not recommended
    k.resetCounts();
    const uint64_t back = call(k, 0, PsetP);
    CHECK(back != proc(6) && back >= proc(4) && back <= proc(7));
    // Default (ANY) and kernel-class threads: the original on thread_setrun's pset, nothing else.
    k.setThread(31, 31, 4);
    k.resetCounts();
    k.stock = proc(3);
    CHECK(call(k, 0, PsetP) == proc(3) && (k.events == Events {"orig P"}) && k.loads == 2);
    k.setThread(47, 47, 5);
    k.perfctl = PerfKernel;
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(3) && (k.events == Events {"orig E"}));
}

void enforcePerformance() {
    Kernel k;
    const PolicySnapshot s = table(PolicyMode::Performance);
    enforcing(k, s);
    const unsigned df = unsigned(PClass::Default), ut = unsigned(PClass::Utility), bg = unsigned(PClass::Background);
    // Default (ANY in Performance), Utility (ANY) and kernel-class threads pass through.
    k.setThread(31, 31, 1);
    k.perfctl = PerfNonUI;
    k.setPset(PsetP, 0x08, 0x0f, 0);
    k.stock = proc(3);
    CHECK(call(k, 0, PsetE) == proc(3) && (k.events == Events {"orig E"}));
    CHECK(k.cpus[0].out[InEnforce][df].byStock == 1);
    // Custom daemon Performance rule placing Default on P still enforces P hand-over.
    PolicySnapshot customPerf = s;
    customPerf.rules[row(PClass::Default)] = {Prefer::P, Spill::Now, 0, 1};
    k.snap = &customPerf;
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(3) && (k.events == Events {"unlock E", "lock P", "orig P"}));
    CHECK(k.cpus[0].out[InEnforce][df].agree == 1);
    k.snap = &s;
    // Utility is ANY: passed through, by stock.
    k.setThread(10, 10, 2);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(3) && (k.events == Events {"orig E"}) && k.cpus[0].out[InEnforce][ut].byStock == 1);
    // Background is E, spill now. With P core 3 idle and E busy the policy itself spills to P.
    k.setThread(4, 4, 3);
    k.setPset(PsetE, 0, 0xf0, 2);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(3) && (k.events == Events {"orig P"}));
    // Nothing idle anywhere: E is handed over; the P result the original spilled to is kept.
    k.setPset(PsetP, 0, 0x0f, 1);
    k.stock = proc(0);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(0) && (k.events == Events {"unlock P", "lock E", "orig E"}));
    CHECK(k.cpus[0].pulledBack == 0 && k.cpus[0].out[InEnforce][bg].differ == 1 && k.cpus[0].out[InEnforce][bg].agree == 1);
}

// H1 must park the CPU it returns to thread_setrun, including a hint or spill selected by XNU.
// Each call also checks the pset lock handed back to the caller.
void enforceSaver() {
    PolicySnapshot s = table(PolicyMode::Saver);
    Kernel k;
    enforcing(k, s);
    k.setThread(47, 47, 1);
    k.setCore(0, 60, PerfUI);
    k.setCore(1, 47, PerfUI);

    for (int parked : {2, 3}) {
        k.stock = proc(parked);
        // XNU keeps the idle hint. An idle unparked sibling wins even with two queued threads.
        k.setPset(PsetP, bit(parked) | bit(1), 0x0f, 2);
        CHECK(call(k, proc(parked), PsetE) == proc(1));
        // Below threshold the parked idle hint gives way to the least-priority open sibling.
        k.setPset(PsetP, bit(parked), 0x0f, 0);
        CHECK(call(k, proc(parked)) == proc(1));
        // processor_setrun enqueues the first arrival. H1 sees one waiting on the second.
        k.put<int32_t>(PsetP + abi::pset::RunqCount, 1);

        CHECK(call(k, proc(parked)) == proc(parked));
        const TraceRecord &placed = k.rings[0].record[k.rings[0].write - 1];
        CHECK(chosenCpuOf(placed) == parked && (placed.flags & TraceParked) && (placed.flags & TraceLoadUnpark));
    }

    // CPU 1 drains the P queue while H1 hands the lock from E to P. The old depth
    // admitted CPU 2. The final result and its trace must use the new depth.
    struct DrainingQueue : Kernel {
        void lock(uint64_t pset) {
            assert(pset == PsetP);
            put<int32_t>(pset + abi::pset::RunqCount, 0);
            Kernel::lock(pset);
        }
    } drain;
    enforcing(drain, s);
    drain.setThread(47, 47, 4);
    drain.stock = proc(2);
    drain.setPset(PsetP, bit(2), 0x0f, 2);
    drain.locked = PsetE;
    CHECK(hookChoose(drain, PsetE, proc(2), Thread) == proc(0) && drain.locked == PsetP);
    CHECK(chosenCpuOf(drain.rings[0].record[0]) == 0 && !(drain.rings[0].record[0].flags & (TraceParked | TraceHintKept | TraceLoadUnpark)));

    // A stock spill from E to P arrives holding P's lock. CPU 1 is derecommended.
    k.setThread(31, 31, 2);
    k.setPset(PsetP, 0x0e, 0x0d, 0);
    k.setPset(PsetE, 0, 0xf0, 0);
    CHECK(call(k, 0, PsetE) == proc(0));
    CHECK(!(k.rings[0].record[k.rings[0].write - 1].flags & TraceParked));
    // If only parked CPUs can run, retain XNU's usable result.
    k.setPset(PsetP, 0x0c, 0x0c, 0);
    CHECK(call(k) == proc(3));
    CHECK(!(k.rings[0].record[k.rings[0].write - 1].flags & TraceLoadUnpark));

    // A configurable spill-never rule brings a stock E choice back to P. Only CPU 1 is open.
    s.rules[row(PClass::Interactive)].spill = Spill::Never;
    k.setThread(47, 47, 3);
    k.setPset(PsetP, 0x0c, 0x0e, 0);
    k.setCore(2, 0, PerfIdle);
    k.setCore(3, 0, PerfIdle);
    k.stock = proc(4);
    CHECK(call(k, 0, PsetE) == proc(1) && k.cpus[0].pulledBack == 1);
}

// CPU 0 becomes busy during the E-to-P lock transfer. When no open P can preempt,
// H1 must find the still-idle E CPU and return holding its pset lock.
void saverSpillRace() {
    struct Race : Kernel {
        void lock(uint64_t pset) {
            Kernel::lock(pset);
            if (pset == PsetP) setPset(PsetP, bit(2), 0x0f, 0);
        }
    } k;
    PolicySnapshot s = table(PolicyMode::Saver);
    enforcing(k, s);
    k.setThread(47, 47, 3);
    k.stock = proc(2);
    k.setCore(0, 60, PerfUI);
    k.setCore(1, 60, PerfUI);
    for (bool pending : {false, true}) {
        k.setPset(PsetP, bit(0) | bit(2), 0x0f, 0);
        k.setPset(PsetE, bit(4), 0xf0, 0);
        if (pending) {
            k.setCore(0, 4, PerfBackground);
            k.put<uint64_t>(PsetP + abi::pset::PendingUrgent, bit(0));
        }
        k.locked = PsetE;
        CHECK(hookChoose(k, PsetE, proc(0), Thread) == proc(4) && k.locked == PsetE);
        CHECK(k.rings[0].record[k.rings[0].write - 1].flags & TraceSpill);
    }
    // At non-urgent priority the pending-preempt mask also excludes CPU 0.
    // With E busy, CPU 4 can still preempt its lower-priority worker.
    k.setThread(47, 46, 4);
    k.setPset(PsetP, bit(0) | bit(2), 0x0f, 0);
    k.put<uint64_t>(PsetP + abi::pset::PendingUrgent, 0);
    k.put<uint64_t>(PsetP + abi::pset::PendingPreempt, bit(0));
    k.setPset(PsetE, 0, 0xf0, 0);
    k.setCore(4, 4, PerfBackground);
    k.locked = PsetE;
    CHECK(hookChoose(k, PsetE, proc(0), Thread) == proc(4) && k.locked == PsetE);
}

// Both candidate psets change during the repair. Once the sampled E spill is lost,
// the single return to P must see its new idle CPU instead of the old busy choice.
void saverLostSpill() {
    struct Race : Kernel {
        void lock(uint64_t pset) {
            Kernel::lock(pset);
            if (pset == PsetE) setPset(PsetE, 0, 0xf0, 0);
            else setPset(PsetP, bit(1) | bit(2), 0x0f, 0);
        }
    } k;
    PolicySnapshot s = table(PolicyMode::Saver);
    enforcing(k, s);
    k.setThread(47, 47, 1);
    k.setPset(PsetP, bit(2), 0x0f, 0);
    k.setPset(PsetE, bit(4), 0xf0, 0);
    // Stock returns a P core despite the initial E decision, holding the P lock.
    k.stock = proc(2);
    k.locked = PsetE;
    CHECK(hookChoose(k, PsetE, proc(2), Thread) == proc(1) && k.locked == PsetP);
    CHECK(k.lockCalls == 2 && k.unlockCalls == 2);
}

// Layout B with the P cluster on CPUs 4-7: the psets are chosen by the topology masks, not by position.
void enforceSwappedLayout() {
    Kernel k;
    const PolicySnapshot s = table(PolicyMode::Balanced, Topology {0xf0, 0x0f});
    k.lay.psetP = PsetE;   // the pset holding CPUs 4-7 is the P pset here
    k.lay.psetE = PsetP;
    enforcing(k, s);
    k.setThread(47, 47, 1);
    k.setPset(PsetE, 0x20, 0xf0, 0);   // CPUs 4-7: idle core 5
    k.stock = proc(5);
    CHECK(call(k, 0, PsetP) == proc(5) && (k.events == Events {"unlock P", "lock E", "orig E"}));
    CHECK(k.cpus[0].out[InEnforce][unsigned(PClass::Interactive)].agree == 1);
}

// The hook reads the other pset only when the preferred one has no usable idle core; its decisions are those
// of decideWake on the full view, for every class of all three tables. Then enforce on the same inputs.
void lazyView() {
    uint32_t seed = 12345;
    auto rnd = [&]() { seed = seed * 1103515245u + 12345u; return seed >> 8; };
    for (uint8_t prev = 0; prev < 2; ++prev)   // the previous-core preference (#39 F3) off and on
    for (PolicyMode m : {PolicyMode::Balanced, PolicyMode::Performance, PolicyMode::Saver}) {
        PolicySnapshot s = table(m);
        s.knobs.prevCore = prev;
        for (unsigned i = 0; i < 3000; ++i) {
            Kernel k;
            k.snap = &s;
            k.state = Enable::Shadow;
            static const int bases[] = {47, 31, 10, 4};
            const int base = bases[rnd() % 4];
            k.setThread(base, base + int(rnd() % 3), i);
            const uint8_t idleP = uint8_t(rnd() & 0x0f), idleE = uint8_t(rnd() & 0xf0);
            const int32_t qP = int32_t(rnd() % 3), qE = int32_t(rnd() % 3);
            k.setPset(PsetP, idleP, 0x0f, qP);
            k.setPset(PsetE, idleE, 0xf0, qE);
            WakeView v {};
            v.idle = CpuMask(idleP | idleE);
            v.queueP = uint8_t(qP);
            v.queueE = uint8_t(qE);
            for (int c = 0; c < 8; ++c) {
                static const uint8_t cls[] = {PerfUI, PerfNonUI, PerfUtility, PerfBackground};
                const int pri = int(rnd() % 50);
                const uint8_t pc = cls[rnd() % 4];
                k.setCore(c, pri, pc);
                v.core[c] = {int16_t(pri), pc};
            }
            const int hintCpu = int(rnd() % 9) - 1;
            v.hint = int8_t(hintCpu);
            k.stock = proc(int(rnd() % 8));
            call(k, hintCpu >= 0 ? proc(hintCpu) : 0);
            const PClass cls = classFromBasePri(base);
            const Wake w = decideWake(s.topology, s.knobs, s.rules[row(cls)], cls, int16_t(k.peek<int16_t>(Thread + abi::thread::SchedPri)), v);
            if (w.outcome == WakeOutcome::Passed) {
                CHECK(k.rings[0].write == 0);
                continue;
            }
            CHECK(k.rings[0].write == 1);
            const TraceRecord &r = k.rings[0].record[0];
            const uint8_t kinds = TraceSpill | TraceDisplace | TraceHintKept | TraceQueued | TraceParked;
            CHECK(chosenCpuOf(r) == w.cpu && (r.flags & kinds) == outcomeFlags(w));
            // The same inputs in enforce, from either starting pset (call() checks the lock contract): a `never`
            // result is always in the preferred cluster, and no call takes more than two locks.
            k.state = Enable::Enforce;
            k.resetCounts();
            const uint64_t got = call(k, hintCpu >= 0 ? proc(hintCpu) : 0, rnd() & 1 ? PsetP : PsetE);
            const Rule &rule = s.rules[row(cls)];
            CHECK(got && k.offCalls == 0 && k.lockCalls <= 2 && k.lockCalls == k.unlockCalls);
            if (rule.spill == Spill::Never) CHECK(bit(k.peek<int32_t>(got + abi::processor::CpuId)) & clusterOf(s.topology, rule.prefer));
            // A previous-core decision returns that processor itself, without the original.
            if (w.prev) CHECK(prev && got == proc(hintCpu) && k.origCalls == 0);
        }
    }
}

// Each violation switches enforce off once, counted, and leaves the caller's lock contract intact.
void selfOff() {
    const PolicySnapshot s = table(PolicyMode::Balanced);
    // NULL from the original: nothing locked, NULL returned, then off: the next call goes straight through.
    {
        Kernel k;
        enforcing(k, s);
        k.setThread(47, 47, 1);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        k.stock = 0;
        CHECK(call(k, 0, PsetE) == 0 && k.offCalls == 1 && k.lastOff == Violation::NullResult && k.state == Enable::Off);
        k.stock = proc(2);
        k.resetCounts();
        CHECK(call(k, 0, PsetE) == proc(2) && (k.events == Events {"orig E"}) && k.offCalls == 0);
    }
    // A result whose cpu_id is outside 0-7: returned with its own pset locked.
    {
        Kernel k;
        enforcing(k, s);
        k.setThread(47, 47, 1);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        k.put<int32_t>(proc(7) + abi::processor::CpuId, 9);
        k.stock = proc(7);
        CHECK(call(k, 0, PsetP) == proc(7) && k.lastOff == Violation::ForeignCpu && k.state == Enable::Off);
    }
    // A `never` result on P whose processor_set is not the layout's P pset: no pull-back, returned as is.
    {
        Kernel k;
        enforcing(k, s);
        k.setThread(4, 4, 1);
        k.setPset(PsetE, 0, 0xf0, 2);
        k.put<uint64_t>(proc(1) + abi::processor::ProcessorSet, PsetX);
        k.stock = proc(1);
        CHECK(call(k, 0, PsetP) == proc(1) && k.lastOff == Violation::ForeignPset);
        CHECK((k.events == Events {"unlock P", "lock E", "orig E"}) && k.cpus[0].pulledBack == 0);
    }
    // A `never` pull-back into an E pset with no available CPU: E released, NULL, off.
    {
        Kernel k;
        enforcing(k, s);
        k.setThread(4, 4, 1);
        k.setPset(PsetE, 0, 0xf0, 2);
        k.stock = proc(1);
        // The maps change between the decision and the pull-back (the double has no other CPU; the test sets
        // them before the call, which the decision also reads: it still queues on E from the cached cores).
        k.put<uint64_t>(PsetE + abi::pset::AvailableMap, 0);
        CHECK(call(k, 0, PsetP) == 0 && k.lastOff == Violation::EmptyTarget);
        CHECK((k.events == Events {"unlock P", "lock E", "orig E", "unlock P", "lock E", "unlock E"}));
    }
}

// ---- Install decision ----
void install() {
    const GuardRecord clean0 {false, 0};
    auto plan = [&](Mode m, bool profile, bool layout, bool found, GuardRecord g) {
        return planInstall({m, profile, layout, found, g});
    };
    CHECK(plan(Mode::Off, true, true, true, clean0).verdict == Install::ArgOff);
    CHECK(plan(Mode::Observe, true, true, true, clean0).verdict == Install::ArgObserve);
    CHECK(plan(Mode::Hook, false, true, true, clean0).verdict == Install::Profile);
    CHECK(plan(Mode::Hook, true, false, true, clean0).verdict == Install::Layout);
    InstallPlan p = plan(Mode::Hook, true, true, false, clean0);
    CHECK(p.verdict == Install::GuardAbsent && !p.write);
    p = plan(Mode::Hook, true, true, true, clean0);
    CHECK(p.verdict == Install::Route && p.write && p.record.routed && p.record.streak == 0);
    p = plan(Mode::Hook, true, true, true, {true, 0});        // the last routed boot died
    CHECK(p.verdict == Install::GuardStock && p.write && !p.record.routed && p.record.streak == 1);
    p = plan(Mode::Hook, true, true, true, {false, 1});       // one stock boot later: route again
    CHECK(p.verdict == Install::Route && p.record.routed && p.record.streak == 1);
    p = plan(Mode::Hook, true, true, true, {true, 1});        // died again: held
    CHECK(p.verdict == Install::GuardHeld && p.write && !p.record.routed && p.record.streak == 2);
    p = plan(Mode::Hook, true, true, true, {false, 2});
    CHECK(p.verdict == Install::GuardHeld && !p.write);
    // An invalid boot-arg is observe (Probe.hpp), which never routes.
    CHECK(plan(parseArgument("hook").mode, true, true, true, clean0).verdict == Install::ArgObserve);
    CHECK(plan(parseArgument(nullptr).mode, true, true, true, clean0).verdict == Install::Route);

    const uint8_t jump[2] = {0xe9, 0x10}, absolute[2] = {0xff, 0x25}, prologue[2] = {0x55, 0x48};
    CHECK(routeResult(true, 0x1000, jump) == Route::Installed);
    CHECK(routeResult(true, 0x1000, absolute) == Route::Installed);
    CHECK(routeResult(false, 0x1000, jump) == Route::Refused);
    CHECK(routeResult(true, 0, jump) == Route::NoTrampoline);
    CHECK(routeResult(true, 0x1000, prologue) == Route::NoJump);
    CHECK(!afterFailedRoute(1).routed && afterFailedRoute(1).streak == 1);
}

void guardRecords() {
    GuardRecord r {};
    CHECK(parseGuard("routed:0", 8, r) && r.routed && r.streak == 0);
    CHECK(parseGuard("clean:255", 9, r) && !r.routed && r.streak == 255);
    CHECK(parseGuard("clean:7\0", 8, r) && r.streak == 7);   // stored with its NUL
    for (const char *bad : {"", "routed:", "clean:256", "clean:1x", "clean:0001", "dirty:1", "Routed:1", "clean"})
        CHECK(!parseGuard(bad, strlen(bad), r));
    char text[GuardRecordMax];
    for (GuardRecord g : {GuardRecord {true, 0}, GuardRecord {false, 9}, GuardRecord {true, 255}}) {
        const size_t n = formatGuard(text, g);
        GuardRecord back {};
        CHECK(n == strlen(text) && parseGuard(text, n, back) && back.routed == g.routed && back.streak == g.streak);
    }
    // The guard across boots as the kext drives it: install decision at boot, atShutdown on a clean stop.
    GuardRecord nv {false, 0};
    auto boot = [&](bool cleanStop) {
        const InstallPlan p = planInstall({Mode::Hook, true, true, true, nv});
        if (p.write) nv = p.record;
        const bool routedNow = p.verdict == Install::Route;
        if (cleanStop) nv = atShutdown(routedNow, nv.streak);
        return p.verdict;
    };
    CHECK(boot(true) == Install::Route && !nv.routed && nv.streak == 0);
    CHECK(boot(false) == Install::Route && nv.routed);                 // hang with the route installed
    CHECK(boot(true) == Install::GuardStock && !nv.routed && nv.streak == 1);
    CHECK(boot(false) == Install::Route && nv.routed && nv.streak == 1);
    CHECK(boot(true) == Install::GuardHeld && nv.streak == 2);
    CHECK(boot(true) == Install::GuardHeld && nv.streak == 2);
    nv = {false, 0};                                                   // bigsurf-sched guard reset
    CHECK(boot(true) == Install::Route && nv.streak == 0);
    CHECK(boot(true) == Install::Route && nv.streak == 0);             // a clean routed boot clears the streak
}

// ---- Enable ----
struct Armed {
    bool value;
    unsigned asked = 0;
    bool operator()() { ++asked; return value; }
};

void enable() {
    Armed armed {true}, disarmed {false};
    Enable next = Enable::Off;
    const EnforceGate clean {100, 0, 0}, none {0, 0, 0}, errors {100, 1, 0}, tripped {100, 0, 1};
    CHECK(decideEnable(Enable::Off, 1, true, none, armed, next) == EnableResult::Ok && next == Enable::Shadow && armed.asked == 1);
    CHECK(decideEnable(Enable::Off, 1, true, none, disarmed, next) == EnableResult::WatchdogNotArmed && disarmed.asked == 1);
    CHECK(decideEnable(Enable::Off, 1, false, none, armed, next) == EnableResult::NotInstalled && armed.asked == 1);
    // Already shadow, and every off: the watchdog is not asked.
    CHECK(decideEnable(Enable::Shadow, 1, true, none, disarmed, next) == EnableResult::Unchanged && disarmed.asked == 1);
    CHECK(decideEnable(Enable::Shadow, 0, true, none, disarmed, next) == EnableResult::Ok && next == Enable::Off);
    CHECK(decideEnable(Enable::Off, 0, false, none, disarmed, next) == EnableResult::Unchanged && disarmed.asked == 1);
    CHECK(decideEnable(Enable::Off, 3, true, clean, armed, next) == EnableResult::Invalid);
    CHECK(decideEnable(Enable::Off, -1, true, clean, armed, next) == EnableResult::Invalid && armed.asked == 1);
    // Enforce: shadow decisions this boot, no shadow error, no self-off, then the watchdog.
    CHECK(decideEnable(Enable::Shadow, 2, true, clean, armed, next) == EnableResult::Ok && next == Enable::Enforce && armed.asked == 2);
    CHECK(decideEnable(Enable::Off, 2, true, clean, armed, next) == EnableResult::Ok && armed.asked == 3);
    CHECK(decideEnable(Enable::Shadow, 2, true, clean, disarmed, next) == EnableResult::WatchdogNotArmed && disarmed.asked == 2);
    CHECK(decideEnable(Enable::Off, 2, true, none, armed, next) == EnableResult::NoShadow);
    CHECK(decideEnable(Enable::Shadow, 2, true, errors, armed, next) == EnableResult::ShadowErrors);
    CHECK(decideEnable(Enable::Shadow, 2, true, tripped, armed, next) == EnableResult::SelfOff && armed.asked == 3);
    CHECK(decideEnable(Enable::Off, 2, false, clean, armed, next) == EnableResult::NotInstalled);
    CHECK(decideEnable(Enable::Enforce, 2, true, clean, armed, next) == EnableResult::Unchanged && armed.asked == 3);
    // Stepping down never asks the watchdog and is never refused.
    CHECK(decideEnable(Enable::Enforce, 1, true, tripped, disarmed, next) == EnableResult::Ok && next == Enable::Shadow);
    CHECK(decideEnable(Enable::Enforce, 0, false, tripped, disarmed, next) == EnableResult::Ok && next == Enable::Off &&
          disarmed.asked == 2);

    auto w = [](const char *t) { return watchdogArmed(t, strlen(t)); };
    CHECK(w("mode=armed timeout=60s beats=3") && w("mode=armed"));
    CHECK(!w("mode=armedx") && !w("mode=waiting-for-beat timeout=60s") && !w("mode=stopped") && !w("") && !w("mode=arm"));
}

// ---- Watchdog state: kern.bigsurf_watchdog.status read through its handler ----
// Mirrors of xnu's sysctl_oid, sysctl_oid_list and sysctl_req (bsd/sys/sysctl.h), same field names.
struct sysctl_oid;
struct sysctl_oid_list { sysctl_oid *slh_first; };
struct sysctl_req {
    void *p;
    int lock;
    uint64_t oldptr;
    size_t oldlen, oldidx;
    int (*oldfunc)(sysctl_req *, const void *, size_t);
    uint64_t newptr;
    size_t newlen, newidx;
    int (*newfunc)(sysctl_req *, void *, size_t);
};
struct sysctl_oid {
    sysctl_oid_list *oid_parent;
    struct { sysctl_oid *sle_next; } oid_link;
    int oid_number, oid_kind;
    void *oid_arg1;
    int oid_arg2;
    const char *oid_name;
    int (*oid_handler)(sysctl_oid *, void *, int, sysctl_req *);
    const char *oid_fmt, *oid_descr;
    int oid_version, oid_refcnt;
};

const char *statusOut = "";
int statusError = 0;
unsigned statusCalls = 0;
// BigSurfWatchdog's statusSysctl: SYSCTL_OUT of the text and its NUL.
int statusHandler(sysctl_oid *, void *, int, sysctl_req *req) {
    ++statusCalls;
    if (statusError) return statusError;
    if (req->newptr || req->newlen) return 22;
    return req->oldfunc(req, statusOut, strlen(statusOut) + 1);
}

struct Tree {
    sysctl_oid_list kern {}, kernMutable {}, watchdogChildren {};
    sysctl_oid anchor {}, ostype {}, other {}, node {}, beat {}, status {};
    Tree() {
        anchor.oid_number = SysctlMutableAnchor;
        anchor.oid_arg1 = &kernMutable;
        ostype = {&kern, {nullptr}, 1, int(0x80000000u | unsigned(SysctlTypeString)), nullptr, 0, "ostype", statusHandler, "A", "", 1, 0};
        other = {&kernMutable, {&node}, 100, SysctlTypeNode, nullptr, 0, "bigsurf_sched", nullptr, "N", "", 1, 0};
        node = {&kernMutable, {nullptr}, 101, SysctlTypeNode, &watchdogChildren, 0, "bigsurf_watchdog", nullptr, "N", "", 1, 0};
        beat = {&watchdogChildren, {&status}, 100, 2, nullptr, 0, "beat", nullptr, "I", "", 1, 0};
        status = {&watchdogChildren, {nullptr}, 103, int(0x80000000u | unsigned(SysctlTypeString)), nullptr, 0, "status", statusHandler, "A", "", 1, 0};
        kern.slh_first = &anchor;
        anchor.oid_link.sle_next = &ostype;
        kernMutable.slh_first = &other;
        watchdogChildren.slh_first = &beat;
    }
    WatchdogState read() { return watchdogState<sysctl_oid_list, sysctl_req>(&kern); }
};

void watchdogRead() {
    const char *armed = "mode=armed timeout=120s beats=37 age=1s phase=idle(1s) failures=0 last-failure=none/0(0s) test=0 "
                        "probe=0s late-max=3ms nmi=yes shutdown-check=yes power-notify=yes status=\"running; NMI backtraces available\"";
    {
        Tree t;
        statusOut = armed; statusError = 0; statusCalls = 0;
        CHECK(t.read() == WatchdogState::Armed && statusCalls == 1);
        statusOut = "mode=stopped-by-daemon timeout=120s beats=40";
        CHECK(t.read() == WatchdogState::NotArmed);
        statusOut = "mode=waiting-for-first-beat timeout=120s beats=0";
        CHECK(t.read() == WatchdogState::NotArmed);
        statusOut = "";
        CHECK(t.read() == WatchdogState::Unreadable);
        statusError = 1;  // EPERM, as kernel_sysctlbyname gets from sysctl_root
        CHECK(t.read() == WatchdogState::Unreadable);
        statusError = 0;
        std::string longText = std::string(armed) + std::string(WatchdogStatusMax, 'x');
        statusOut = longText.c_str();  // does not fit: ENOMEM, never a partial read taken as armed
        CHECK(t.read() == WatchdogState::Unreadable);
        statusOut = armed;
        t.status.oid_kind = 2;  // an int OID under that name
        CHECK(t.read() == WatchdogState::Unreadable);
        t.status.oid_kind = SysctlTypeString;
        t.status.oid_handler = nullptr;
        CHECK(t.read() == WatchdogState::Unreadable);
    }
    {
        Tree t;
        statusOut = armed; statusCalls = 0;
        t.beat.oid_link.sle_next = nullptr;  // node without status
        CHECK(t.read() == WatchdogState::Absent && statusCalls == 0);
        t.other.oid_link.sle_next = nullptr;  // watchdog kext not loaded
        CHECK(t.read() == WatchdogState::Absent);
        CHECK((watchdogState<sysctl_oid_list, sysctl_req>(nullptr)) == WatchdogState::Absent);
    }
    {
        Tree t;  // kern without the mutable anchor: the node in the plain list
        t.kern.slh_first = &t.ostype;
        t.ostype.oid_link.sle_next = &t.node;
        statusOut = armed;
        CHECK(t.read() == WatchdogState::Armed);
        t.node.oid_kind = SysctlTypeString;  // not a node
        CHECK(t.read() == WatchdogState::Absent);
    }
    {
        // decideEnable asks once, on the transition, and the kernel glue keeps what it found.
        Tree t;
        statusOut = "mode=asleep timeout=120s";
        statusCalls = 0;
        struct {
            Tree *t;
            WatchdogState state;
            bool operator()() { state = t->read(); return state == WatchdogState::Armed; }
        } check {&t, WatchdogState::Armed};
        Enable next = Enable::Off;
        CHECK(decideEnable(Enable::Off, 1, true, EnforceGate {}, check, next) == EnableResult::WatchdogNotArmed &&
              check.state == WatchdogState::NotArmed && statusCalls == 1);
        statusOut = armed;
        CHECK(decideEnable(Enable::Off, 1, true, EnforceGate {}, check, next) == EnableResult::Ok && next == Enable::Shadow &&
              check.state == WatchdogState::Armed && statusCalls == 2);
        CHECK(decideEnable(Enable::Shadow, 1, true, EnforceGate {}, check, next) == EnableResult::Unchanged && statusCalls == 2);
    }
}

// ---- Snapshot channel ----
struct Sync {
    unsigned count = 0;
    void operator()() { ++count; }
};
struct NoProcess {
    uint64_t operator()(int32_t, uint64_t, int32_t) { return 0; }
};

PolicyInput daemonInput(PolicyMode mode) {
    PolicyInput in {};
    in.version = PolicyInputVersion;
    in.size = sizeof(in);
    in.generation = 7;
    in.mode = mode;
    in.enabled = 1;
    in.unparkQueue = DefaultUnparkQueue;
    for (unsigned i = 0; i < RuleClasses; ++i) in.rules[i] = DefaultTables[unsigned(mode)].rule[i];
    in.leaveMinUs = DefaultLeaveMinUs;
    in.ipiMinUs = DefaultIpiMinUs;
    return in;
}

// Publish the same power-kext sample across daemon policy changes. The stock
// double deliberately picks a slower CPU and leaves its pset locked, as thread_setrun expects.
void hfiRanking() {
    Channel channel {};
    Sync sync;
    NoProcess resolve;
    Kernel k;
    const uint64_t userTask = k.taskKey;
    channel.kernelTask = userTask + 8;
    bsp::Link link {};
    k.link = &link;
    k.state = Enable::Enforce;
    k.setThread(47, 47, 1);
    k.stock = proc(1);
    k.setPset(PsetP, 0x0f, 0x0f, 0);
    for (auto mode : {PolicyMode::Performance, PolicyMode::Balanced, PolicyMode::Saver}) {
        auto in = daemonInput(mode);
        channel.feedback({{220, 100, 170, 160, 80, 80, 80, 80}, {80, 90, 150, 200, 230, 230, 230, 230}, 1});
        channel.daemon(in, sizeof(in), DefaultTopology, uint8_t(Layout::B), 1, 1, resolve, sync);
        k.snap = channel.published;
        k.resetCounts();
        CHECK(call(k, proc(1), PsetE) == proc(mode == PolicyMode::Saver ? 3 : 0));
        // One stock call, one pset handoff, bounded XNU loads including the sampled trace.
        CHECK(k.loads <= 14 && k.origCalls == 1 && k.lockCalls == 1 && k.unlockCalls == 1);
    }
    auto in = daemonInput(PolicyMode::Balanced);
    const char *rows = " cpu0=100/0 cpu1=100/0 cpu2=10/0 cpu3=240/0 cpu4=90/0 cpu5=95/0 cpu6=105/0 cpu7=110/0";
    const HfiTable normal = hfiFromRegistry((std::string("state=active bytes=4096") + rows).c_str());
    channel.feedback(normal);
    channel.daemon(in, sizeof(in), DefaultTopology, uint8_t(Layout::B), 1, 1, resolve, sync);
    k.snap = channel.published;
    // Both sets have idle CPUs. Shadow keeps XNU's lock and predicts P3;
    // enforce transfers the lock and returns P3 over every idle E-core.
    k.setThread(31, 31, 2);
    k.setPset(PsetE, 0xf0, 0xf0, 0);
    k.stock = proc(4);
    k.state = Enable::Shadow;
    CHECK(call(k) == proc(4));
    CHECK(chosenCpuOf(k.rings[0].record[k.rings[0].write - 1]) == 3);
    k.state = Enable::Enforce;
    k.resetCounts();
    CHECK(call(k) == proc(3) && k.loads <= 20 && k.lockCalls == 1 && k.unlockCalls == 1);
    HfiTable reverse = normal;
    k.stock = proc(3);
    reverse.perf[7] = reverse.perf[3];
    channel.feedback(reverse);
    CHECK(call(k) == proc(3));
    ++reverse.perf[7];
    channel.feedback(reverse);
    CHECK(call(k) == proc(7));
    channel.feedback(normal);
    k.stock = proc(4);
    k.derecommendOnLock = PsetP;
    CHECK(call(k) == proc(7) && !k.offCalls);
    // The same handoff can race XNU's final availability check and return NULL.
    k.setPset(PsetP, 0x0f, 0x0f, 0);
    k.derecommendOnLock = PsetP;
    k.loseFallback = true;
    CHECK(call(k) == 0 && !k.offCalls && k.state == Enable::Enforce);
    k.stock = proc(4);
    k.loseFallback = false;
    CHECK(call(k) == proc(7));
    // XNU's idle hint E4 has the top score but is policy-parked. Compare P3
    // to the eligible E siblings when deciding whether to transfer the lock.
    k.setPset(PsetP, 0x0f, 0x0f, 0);
    in.parked = bit(4);
    channel.daemon(in, sizeof(in), DefaultTopology, uint8_t(Layout::B), 1, 1, resolve, sync);
    k.snap = channel.published;
    HfiTable parked = normal;
    parked.perf[4] = 255;
    channel.feedback(parked);
    CHECK(call(k, proc(4), PsetE) == proc(3));
    in.parked = 0;
    channel.daemon(in, sizeof(in), DefaultTopology, uint8_t(Layout::B), 1, 1, resolve, sync);
    k.snap = channel.published;
    channel.feedback(normal);
    k.setThread(47, 47, 1);
    k.stock = proc(1);
    // CPU 3 is derecommended, CPUs 0 and 1 tie. Stock keeps its tie choice.
    k.setPset(PsetP, 0x0f, 0x07, 0);
    CHECK(call(k) == proc(1));
    k.setPset(PsetP, 0, 0x0f, 0);
    k.setCore(3, 47, PerfBackground);
    k.setCore(1, 47, PerfBackground);
    CHECK(call(k) == proc(3));
    k.put<uint64_t>(PsetP + abi::pset::PendingUrgent, bit(3));
    CHECK(call(k) == proc(1));
    k.put<uint64_t>(PsetP + abi::pset::PendingUrgent, 0);
    // HFI invalidates every E-core for a spill-never background rule.
    k.setThread(4, 4, 2);
    k.setPset(PsetE, 0xf0, 0xf0, 8);
    k.setPset(PsetP, 0, 0x0f, 8);
    k.stock = proc(4);
    HfiTable hot = normal;
    for (int cpu = 4; cpu < 8; ++cpu) hot.perf[cpu] = 0;
    const auto *policy = channel.published;
    const unsigned syncs = sync.count;
    channel.feedback(hot);
    CHECK(channel.published == policy && sync.count == syncs);
    CHECK(call(k) == proc(3) && k.offCalls == 0);
    // Every E row is still excluded when XNU derecommends all P CPUs.
    k.setPset(PsetE, bit(4), bit(4), 0);
    k.setPset(PsetP, 0, 0, 0);
    CHECK(call(k) == proc(4) && k.cpus[0].hfiExcludedPicks == 1 && k.offCalls == 0);
    CHECK(k.state == Enable::Enforce);
    k.setPset(PsetE, 0xf0, 0xf0, 8);
    hot.perf[7] = 110;
    channel.feedback(hot);
    CHECK(call(k) == proc(7));
    k.setPset(PsetE, bit(4), bit(4), 0);
    CHECK(call(k) == proc(4) && k.cpus[0].hfiExcludedPicks == 2 && k.offCalls == 0);

    // An unbound kernel wake with an idle E4 hint observes the same hardware
    // exclusion as user work. With only E4 online the recorded fallback is E4.
    k.setThread(80, 80, 2);
    k.perfctl = PerfKernel;
    hot.perf[5] = 95;
    channel.feedback(hot);
    k.setPset(PsetE, bit(4) | bit(5), bit(4) | bit(5), 0);
    CHECK(call(k, proc(4), PsetE) == proc(5) && k.cpus[0].hfiExcludedPicks == 2);
    k.setThread(4, 4, 2);
    k.taskKey = channel.kernelTask;
    k.perfctl = PerfBackground;
    CHECK(call(k, proc(4), PsetE) == proc(5) && k.cpus[0].hfiExcludedPicks == 2);
    k.setPset(PsetE, bit(4), bit(4), 0);
    CHECK(call(k, proc(4), PsetE) == proc(4) && k.cpus[0].hfiExcludedPicks == 3);
    k.setThread(RealtimePri, RealtimePri, 2);
    k.perfctl = PerfRealtime;
    CHECK(call(k, proc(4), PsetE) == proc(4) && k.cpus[0].hfiExcludedPicks == 3);
    k.perfctl = PerfUI;
    k.taskKey = userTask;
    k.setThread(4, 4, 2);

    // Firmware transitions E4 from 0/80 to 120/0. While the peer bytes are
    // changing, the mask from the prior tick must never manufacture a 0/0 row.
    hot.eff[4] = 80;
    channel.feedback(hot);
    link.hfiUnusable = bit(4);
    link.hfiEff[4] = 0;
    CHECK(!(placementKnobs(*policy, &link).excluded & bit(4)));
    hot.perf[4] = 120;
    hot.eff[4] = 0;
    channel.feedback(hot);
    CHECK(!(placementKnobs(*policy, &link).parked & bit(4)));
    CHECK(sync.count == syncs && channel.published == policy);
    link.hfiUnusable = 0;
    channel.feedback(normal);
    k.setPset(PsetE, 0xf0, 0xf0, 0);
    k.setPset(PsetP, 0, 0x0f, 0);
    k.stock = proc(4);
    CHECK(call(k) == proc(7));
    k.link = nullptr;
    CHECK(call(k) == proc(4));
    k.link = &link;
    // BigSurfPower keeps its last score bytes over suspend. Its state withdraws
    // both ranking and exclusions, then the next active publication restores them.
    channel.feedback(hfiFromRegistry((std::string("state=suspended") + rows).c_str()));
    CHECK(call(k) == proc(4));
    channel.feedback(normal);
    CHECK(call(k) == proc(7));
    CHECK(channel.daemonGone(DefaultTopology, uint8_t(Layout::B), 1, 1, sync));
    k.snap = channel.published;
    CHECK(call(k) == proc(7));
    hot.perf[4] = hot.eff[4] = 0;
    channel.feedback(hot);
    CHECK(placementKnobs(*k.snap, &link).excluded & bit(4));
    CHECK(call(k, proc(4), PsetE) != proc(4));

    channel.feedback({{}, {}, 1});
    CHECK(call(k, proc(4), PsetE) == proc(4) && !k.offCalls);
    k.cpuNumber = 4;
    k.locked = PsetE;
    k.stock = Thread;
    CHECK(hookChooseThread(k, proc(4), 0) == Thread);

}

void channelFallback() {
    static Channel c;   // zero-initialized, as the kext's global
    Sync sync;
    NoProcess resolve;
    const uint8_t layout = uint8_t(Layout::B);
    CHECK(!c.daemonGone(DefaultTopology, layout, 1, 1, sync) && sync.count == 0);
    c.kernelTask = 0xdeadbeefull;
    c.builtin(DefaultTopology, layout, 1, 1, sync);
    CHECK(c.published == &c.buffer[0] && c.published->source == SnapshotSource::Builtin &&
          c.published->kernelTask == 0xdeadbeefull && sync.count == 1);
    PolicyInput in = daemonInput(PolicyMode::Performance);
    CHECK(c.daemon(in, sizeof(in), DefaultTopology, layout, 1, 1, resolve, sync) == InputError::None);
    CHECK(c.published == &c.buffer[1] && c.published->source == SnapshotSource::Daemon &&
          c.published->mode == PolicyMode::Performance && c.published->generation == 7 && sync.count == 2);
    // A rejected input leaves the published snapshot and takes no rendezvous.
    PolicyInput bad = in;
    bad.version = 9;
    CHECK(c.daemon(bad, sizeof(bad), DefaultTopology, layout, 1, 1, resolve, sync) == InputError::Version);
    CHECK(c.published == &c.buffer[1] && c.published->mode == PolicyMode::Performance && c.rejections == 1 && sync.count == 2);
    // The daemon goes away: built-in balanced, written into the buffer no hook holds, after a rendezvous.
    CHECK(c.daemonGone(DefaultTopology, layout, 1, 1, sync));
    CHECK(c.published == &c.buffer[0] && c.published->source == SnapshotSource::Builtin &&
          c.published->mode == PolicyMode::Balanced && c.published->overrides == 0 && sync.count == 3);
    CHECK(!c.daemonGone(DefaultTopology, layout, 1, 1, sync) && sync.count == 3);
    CHECK(c.publications == 1);
}

// ---- Stage 4: H2 and H3 ----
// csw_check_locked and thread_select hold the processor's pset across the predicate; H2 leaves it as it found it
// and takes no lock.
bool avoid(Kernel &k, int cpu) {
    k.cpuNumber = unsigned(cpu);
    const uint64_t pset = cpu < 4 ? PsetP : PsetE;
    k.locked = pset;
    const unsigned locks = k.lockCalls + k.unlockCalls;
    const bool r = hookAvoid(k, proc(cpu), Thread, 0);
    CHECK(k.locked == pset && k.lockCalls + k.unlockCalls == locks);
    k.locked = 0;
    return r;
}
// thread_select calls sched_SMT_balance with cpset locked and expects it unlocked on return; H3 takes no lock.
bool balance(Kernel &k, int cpu) {
    k.cpuNumber = unsigned(cpu);
    const uint64_t pset = cpu < 4 ? PsetP : PsetE;
    k.locked = pset;
    const unsigned locks = k.lockCalls + k.unlockCalls;
    const bool r = hookBalance(k, proc(cpu), pset);
    CHECK(k.locked == 0 && k.lockCalls + k.unlockCalls == locks);
    return r;
}
Kernel enforcing(PolicySnapshot &s) {
    Kernel k;
    k.snap = &s;
    k.state = Enable::Enforce;
    k.clock = 100000000;
    // Every core runs a background thread unless a test says otherwise: only an E core going idle wants them.
    for (int c = 0; c < 8; ++c) k.setCore(c, 4, PerfBackground);
    return k;
}

void leaveDecisions() {
    PolicySnapshot s = balanced();
    // Up: an interactive thread on E core 5 while P core 2 is idle: leave (csw_check_locked), confirmed by the
    // thread_select its AST_PREEMPT runs; once H1 has placed it, no other leave here within leave_min.
    {
        Kernel k = enforcing(s);
        k.setThread(47, 47, 9);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        CHECK(avoid(k, 5));
        HookCpu &c = k.cpus[5];
        CHECK(c.leaves[InEnforce][unsigned(PClass::Interactive)][ToP] == 1 && c.leftThread == Thread);
        CHECK(c.wants == WantsP && c.wantsThread == Thread && c.leftCluster == 0x0f);
        // Run I: the thread_select 4 us later was refused by leave_min (held 33331, 45 % of the leaves placed by
        // H1 in the idle session), so the thread kept running on E. It says leave without a second count or timer.
        const uint64_t first = k.clock;
        k.clock += 4000;
        CHECK(avoid(k, 5) && c.leaves[InEnforce][unsigned(PClass::Interactive)][ToP] == 1);
        CHECK(c.leaveHeld[InEnforce] == 0 && c.lastLeave == first && c.leftThread == Thread);
        // thread_dispatch -> thread_setrun -> H1 puts it on the idle P core; the next leave waits (3.3 rule 2).
        k.stock = proc(2);
        CHECK(call(k, proc(5), PsetE) == proc(2) && c.leftThread == 0 && c.leaveLanded == 1);
        CHECK(!avoid(k, 5) && c.leaveHeld[InEnforce] == 1);
        k.clock = first + s.knobs.leaveMin;
        CHECK(avoid(k, 5) && c.leaves[InEnforce][unsigned(PClass::Interactive)][ToP] == 2);
        // leave_min is per CPU: another E core's thread leaves at once.
        CHECK(avoid(k, 6));
        // Never for a queue (3.3 rule 1): no idle P core, no leave, whatever the P queue holds.
        k.clock += s.knobs.leaveMin;
        k.setPset(PsetP, 0, 0x0f, 5);
        CHECK(!avoid(k, 5) && c.avoidPass[AvoidNoIdle] == 1);
        // An idle but derecommended core does not count (the idle word is idle & available & recommended).
        k.setPset(PsetP, 0x04, 0x0b, 0);
        CHECK(!avoid(k, 5));
    }
    // The confirmation is for the pending leave only: a thread that blocks instead is no longer pending, and its
    // next leave waits for leave_min. With no idle P core at thread_select it stays (3.3 rule 1) and pending.
    {
        Kernel k = enforcing(s);
        k.setThread(47, 47, 9);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        HookCpu &c = k.cpus[5];
        CHECK(avoid(k, 5) && c.leftThread == Thread);
        k.setThreadState(abi::thread::Run | 1, 0);                        // TH_WAIT: about to block
        CHECK(!avoid(k, 5) && c.leftThread == 0);
        k.setThreadState(abi::thread::Run, 0);
        k.clock += 4000;
        CHECK(!avoid(k, 5) && c.leaveHeld[InEnforce] == 1);
        k.clock += s.knobs.leaveMin;
        CHECK(avoid(k, 5) && c.leftThread == Thread);
        k.setPset(PsetP, 0, 0x0f, 0);                                     // P core 2 taken before thread_select
        CHECK(!avoid(k, 5) && c.leftThread == Thread);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        CHECK(avoid(k, 5) && c.leaves[InEnforce][unsigned(PClass::Interactive)][ToP] == 2);
    }
    // Down: a background thread on P core 1 while E core 6 is idle.
    {
        Kernel k = enforcing(s);
        k.setThread(4, 4, 9);
        k.setPset(PsetE, 0x40, 0xf0, 0);
        CHECK(avoid(k, 1) && k.cpus[1].leaves[InEnforce][unsigned(PClass::Background)][ToE] == 1);
        // On its preferred cluster nothing is wanted and nothing is timed.
        k.resetCounts();
        k.setPset(PsetP, 0x04, 0x0f, 0);
        CHECK(!avoid(k, 6) && k.cpus[6].wants == WantsNone && k.nowCalls == 0);
    }
    // balanced and performance DEFAULT are prefer ANY: never asked to leave; custom rule with leave 1 asks to leave.
    {
        Kernel k = enforcing(s);
        k.setThread(31, 31, 9);
        k.perfctl = PerfNonUI;
        k.setPset(PsetP, 0x04, 0x0f, 0);
        CHECK(!avoid(k, 5) && k.cpus[5].wants == WantsNone && k.cpus[5].avoidDecisions[InEnforce] == 1);
        PolicySnapshot perf = table(PolicyMode::Performance);
        k.snap = &perf;
        CHECK(!avoid(k, 5) && k.cpus[5].wants == WantsNone && k.cpus[5].avoidDecisions[InEnforce] == 2);
        perf.rules[row(PClass::Default)] = {Prefer::P, Spill::Now, 0, 1};
        CHECK(avoid(k, 5) && k.cpus[5].leaves[InEnforce][unsigned(PClass::Default)][ToP] == 1);
    }
    // An eco override turns an interactive thread BACKGROUND: down from a P core (get_threadtask only with
    // overrides published).
    {
        PolicySnapshot o = balanced();
        insert(o, 0x1234, Override::Eco);
        o.overrides = 1;
        Kernel k = enforcing(o);
        k.setThread(47, 47, 9);
        k.setPset(PsetE, 0x10, 0xf0, 0);
        CHECK(avoid(k, 0) && k.taskCalls == 1 && k.cpus[0].leaves[InEnforce][unsigned(PClass::Background)][ToE] == 1);
    }
}

// Real-time, bound, blocking, kernel and idle threads, a stock true and no snapshot (2.5, 2.4).
void leavePassThrough() {
    PolicySnapshot s = balanced();
    auto fresh = [&]() {
        Kernel k = enforcing(s);
        k.setThread(47, 47, 9);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        return k;
    };
    {
        Kernel k = fresh();
        k.setThread(97, 97, 9);
        CHECK(!avoid(k, 5) && k.cpus[5].avoidPass[AvoidRealtime] == 1 && k.perfCalls == 0);
    }
    {
        Kernel k = fresh();
        k.setThreadState(abi::thread::Run, proc(5));
        CHECK(!avoid(k, 5) && k.cpus[5].avoidPass[AvoidBound] == 1 && k.perfCalls == 0);
        CHECK(k.cpus[5].wantsThread == Thread && k.cpus[5].wants == WantsNone);
    }
    {
        Kernel k = fresh();
        k.setThreadState(abi::thread::Run | 1, 0);                        // TH_WAIT: about to block
        CHECK(!avoid(k, 5) && k.cpus[5].avoidPass[AvoidBlocking] == 1 && k.cpus[5].lastLeave == 0);
    }
    // kernel_task threads at base_pri <= 47 (e.g. PerfNonUI tid=650) pass through H2 and clear wants.
    for (uint8_t pc : {uint8_t(PerfKernel), uint8_t(PerfIdle), uint8_t(PerfRealtime)}) {
        Kernel k = fresh();
        k.perfctl = pc;
        CHECK(!avoid(k, 5) && k.cpus[5].avoidPass[AvoidClass] == 1 && k.nowCalls == 0);
    }
    {
        PolicySnapshot kt = balanced();
        kt.kernelTask = 0x1234;
        Kernel k = enforcing(kt);
        k.setThread(31, 31, 0x28a);
        k.perfctl = PerfNonUI;
        k.setPset(PsetP, 0x04, 0x0f, 0);
        CHECK(!avoid(k, 5) && k.cpus[5].avoidPass[AvoidClass] == 1 && k.cpus[5].wants == WantsNone && k.nowCalls == 0);
    }
    {
        Kernel k = fresh();
        k.avoidStock = true;                                             // the stock SMT rules win, untouched
        CHECK(avoid(k, 5) && k.cpus[5].avoidStock == 1 && k.snapshotLoads == 0 && k.loads == 0);
        k.state = Enable::Off;
        k.resetCounts();
        CHECK(avoid(k, 5) && k.calls() == 1 && k.enableLoads == 1);
        k.avoidStock = false;
        CHECK(!avoid(k, 5) && k.loads == 0 && k.snapshotLoads == 0);
    }
    {
        Kernel k = fresh();
        k.snap = nullptr;
        CHECK(!avoid(k, 5) && k.cpus[5].avoidPass[AvoidSnapshot] == 1);
    }
    // shadow: the same decision and timers, counted, never acted on, no ring record.
    {
        Kernel k = fresh();
        k.state = Enable::Shadow;
        CHECK(!avoid(k, 5));
        const HookCpu &c = k.cpus[5];
        CHECK(c.leaves[InShadow][unsigned(PClass::Interactive)][ToP] == 1 && c.leftThread == 0 && k.rings[5].write == 0);
        CHECK(!avoid(k, 5) && c.leaveHeld[InShadow] == 1);
    }
}

void balanceDecisions() {
    PolicySnapshot s = balanced();
    // P core 1 goes idle; E core 6 runs a UI thread (prefers P): one IPI, after the original dropped cpset.
    {
        Kernel k = enforcing(s);
        k.setCore(6, 47, PerfUI);
        k.balanceStock = true;                                           // the original's result is returned
        CHECK(balance(k, 1));
        CHECK(k.events == (Events {"balance", "ast 6"}) && k.cpus[6].lastIpi == k.clock);
        CHECK(k.cpus[1].requests[InEnforce][unsigned(PClass::Interactive)][ToP] == 1);
        // ipi_min per target: P core 2 going idle right after sends nothing (3.3 rule 3).
        k.resetCounts();
        CHECK(!balance(k, 2) == !k.balanceStock && k.astCalls == 0 && k.cpus[2].balanceNone[InEnforce] == 1);
        k.clock += s.knobs.ipiMin;
        CHECK(balance(k, 2) && k.asts == std::vector<int> {6});
    }
    // E core 5 goes idle; P core 3 runs a background thread: down. Real-time and idle cores are skipped.
    {
        Kernel k = enforcing(s);
        k.setCore(0, 100, PerfBackground);
        k.put<int32_t>(proc(1) + abi::processor::State, 4);              // IDLE
        k.setCore(2, 47, PerfUI);
        balance(k, 5);
        CHECK(k.asts == std::vector<int> {3} && k.cpus[5].requests[InEnforce][unsigned(PClass::Background)][ToE] == 1);
    }
    // The wants byte H2 wrote for the thread running there now overrides the cached class, both ways; one
    // written for another thread does not.
    {
        Kernel k = enforcing(s);
        k.setCore(6, 4, PerfBackground);                                 // cached class: prefers E
        k.cpus[6].wantsThread = Thread + 0x700;                          // core 6's active thread
        k.cpus[6].wants = WantsP;
        k.cpus[6].wantsClass = uint8_t(PClass::Interactive);
        balance(k, 1);
        CHECK(k.asts == std::vector<int> {6} && k.cpus[1].requests[InEnforce][unsigned(PClass::Interactive)][ToP] == 1);
        k.clock += s.knobs.ipiMin;
        k.setCore(6, 47, PerfUI);
        k.cpus[6].wants = WantsNone;
        k.resetCounts();
        balance(k, 1);
        CHECK(k.astCalls == 0);
        k.cpus[6].wantsThread = Thread;                                  // stale: another thread
        balance(k, 1);
        CHECK(k.asts == std::vector<int> {6});
    }
    // A derecommended idle core pulls nothing (sched_amp_balance); shadow counts and times without an IPI.
    {
        Kernel k = enforcing(s);
        k.setCore(6, 47, PerfUI);
        k.put<uint8_t>(proc(1) + abi::processor::Recommended, 0);
        balance(k, 1);
        CHECK(k.astCalls == 0 && k.cpus[1].balancePass[BalanceNotRecommended] == 1);
        k.put<uint8_t>(proc(1) + abi::processor::Recommended, 1);
        k.state = Enable::Shadow;
        balance(k, 1);
        CHECK(k.astCalls == 0 && k.cpus[1].requests[InShadow][unsigned(PClass::Interactive)][ToP] == 1);
        CHECK(k.cpus[6].lastIpi == k.clock);
        k.state = Enable::Off;
        k.resetCounts();
        balance(k, 1);
        CHECK(k.calls() == 1 && k.loads == 0 && k.snapshotLoads == 0);
    }
}

// A parked P core yields an interactive thread to an idle P sibling. It sends no balance
// IPI when it idles, while that unparked sibling can still request an interactive thread on E.
void saverMigration() {
    PolicySnapshot s = table(PolicyMode::Saver);
    Kernel k = enforcing(s);
    k.setThread(47, 47, 1);
    k.setPset(PsetP, bit(3), 0x0f, 2);
    CHECK(!avoid(k, 2)); // the only idle sibling is parked too
    k.setPset(PsetP, bit(1), 0x0f, 0);
    CHECK(avoid(k, 2));
    k.setCore(6, 47, PerfUI);
    balance(k, 2);
    CHECK(k.astCalls == 0);
    balance(k, 1);
    CHECK(k.asts == std::vector<int> {6});
}

// H2 evicts a thread with ANY preference. XNU keeps the old CPU as its idle hint;
// H1 must still apply parking, and landed counts only an unparked destination.
void saverAnyLeave() {
    PolicySnapshot s = table(PolicyMode::Saver);
    s.rules[row(PClass::Interactive)] = AnyRule;
    Kernel k = enforcing(s);
    k.setThread(47, 47, 2);
    k.setPset(PsetP, bit(1), 0x0f, 0);
    CHECK(avoid(k, 2));
    k.setPset(PsetP, bit(1) | bit(2), 0x0f, 0);
    k.stock = proc(2);
    CHECK(call(k, proc(2)) == proc(1) && k.cpus[2].leaveLanded == 1);
    // If the P siblings go offline, ANY can still land on an unparked idle E core.
    k.clock += s.knobs.leaveMin;
    CHECK(avoid(k, 2));
    k.setPset(PsetP, bit(2), bit(2), 0);
    k.setPset(PsetE, bit(4), 0xf0, 0);
    CHECK(call(k, proc(2)) == proc(4) && k.cpus[2].leaveLanded == 2);
    // The last idle destination disappears between eviction and redispatch.
    k.clock += s.knobs.leaveMin;
    CHECK(avoid(k, 2));
    k.setPset(PsetE, 0, 0xf0, 0);
    CHECK(call(k, proc(2)) == proc(2) && k.cpus[2].leaveMissed == 1);
}

// After bound or RT work, thread_select asks for ordinary work. A null result with
// must_idle set bypasses the stock cross-pset steal and goes straight to idle balance.
void saverDequeue() {
    PolicySnapshot s = table(PolicyMode::Saver);
    Kernel k = enforcing(s);
    k.stock = Thread;
    k.setPset(PsetE, 0, 0xf0, 2);
    for (int cpu : {2, 3}) {
        const uint64_t processor = proc(cpu);
        k.cpuNumber = unsigned(cpu);
        k.locked = PsetP;
        k.setPset(PsetP, 0, 0xf, 1);
        k.put<int32_t>(PsetP + abi::pset::RunqHigh, 47);
        k.put<int32_t>(processor + abi::processor::BoundCount, 1);
        k.put<int32_t>(processor + abi::processor::BoundRunq, 4);
        CHECK(hookChooseThread(k, processor, 0) == Thread + 0x100);
        CHECK(k.peek<int32_t>(PsetP + abi::pset::RunqCount) == 1);
        CHECK(hookChooseThread(k, processor, 0) == 0);
        CHECK(k.peek<uint8_t>(processor + abi::processor::MustIdle) == 1);
        k.put<uint8_t>(processor + abi::processor::MustIdle, 0);
        balance(k, cpu);
        CHECK(!k.asts.empty() && k.asts.back() == 0);
        k.locked = PsetP;
        k.setPset(PsetP, 0, 0xf, 0);
        CHECK(hookChooseThread(k, processor, 0) == 0 &&
              k.peek<uint8_t>(processor + abi::processor::MustIdle) == 1);
        k.put<uint8_t>(processor + abi::processor::MustIdle, 0);
        k.put<int32_t>(PsetP + abi::pset::RunqCount, 2);
        CHECK(hookChooseThread(k, processor, 0) == Thread);
        CHECK(k.peek<uint8_t>(processor + abi::processor::MustIdle) == 0);
    }
    for (Enable phase : {Enable::Off, Enable::Shadow}) {
        k.state = phase;
        k.setPset(PsetP, 0, 0xf, 1);
        k.resetCounts();
        CHECK(hookChooseThread(k, proc(3), 0) == Thread);
        CHECK(k.loads == 0 && k.snapshotLoads == 0);
    }
    k.state = Enable::Enforce;
    k.standbyFlag = true;
    CHECK(hookChooseThread(k, proc(3), 0) == Thread);
    k.standbyFlag = false;
    s.knobs.parked = 0;
    k.resetCounts();
    CHECK(hookChooseThread(k, proc(3), 0) == Thread);
    CHECK(k.loads == 0 && k.snapshotLoads == 1 && k.standbyLoads == 0);
}

// E4 has a 0/0 row and E5 can service its queue. Standby uses stock
// dequeue and also retires a sibling wake queued just before standby entry.
void hfiStandbyDequeue() {
    PolicySnapshot s = table(PolicyMode::Balanced);
    updateHfi(s, {{100, 100, 100, 100, 0, 100, 100, 100}, {}, 1});
    Kernel k = enforcing(s);
    bsp::Link link {};
    k.link = &link;
    k.cpuNumber = 4;
    k.stock = Thread;
    k.setPset(PsetE, bit(5), 0xf0, 1);
    k.locked = PsetE;
    k.standbyFlag = true;
    CHECK(hookChooseThread(k, proc(4), 0) == Thread && !k.cpus[4].dequeueWake);
    balance(k, 4);
    CHECK(k.astCalls == 0);
    k.standbyFlag = false;
    k.locked = PsetE;
    CHECK(hookChooseThread(k, proc(4), 0) == 0 && k.cpus[4].dequeueWake == 6);
    k.standbyFlag = true;
    balance(k, 4);
    CHECK(!k.cpus[4].dequeueWake && k.astCalls == 0);
}

// Stage 4's chain on the double: P core 2 idles, H3 asks E core 6, whose next H2 says leave, and the
// re-dispatch through H1 on CPU 6 places the thread on P core 2.
void migrationChain() {
    PolicySnapshot s = balanced();
    Kernel k = enforcing(s);
    k.setThread(47, 47, 9);
    k.setRunning(6, Thread);
    k.setCore(6, 47, PerfUI);
    k.setPset(PsetP, 0x04, 0x0f, 0);
    balance(k, 2);
    CHECK(k.asts == std::vector<int> {6});
    CHECK(avoid(k, 6) && k.cpus[6].requestAnswered[InEnforce] == 1);
    // The next H2 on CPU 6 (thread_select, run by that AST_PREEMPT) is not after a request; it confirms the leave.
    k.clock += 4000;
    CHECK(avoid(k, 6) && k.cpus[6].leaves[InEnforce][unsigned(PClass::Interactive)][ToP] == 1);
    CHECK(k.cpus[6].requestAnswered[InEnforce] == 1 && k.cpus[6].requestIgnored[InEnforce] == 0);
    // thread_dispatch on CPU 6 -> thread_setrun(E pset) -> H1: the thread goes to the idle P core.
    k.stock = proc(2);
    CHECK(call(k, proc(6), PsetE) == proc(2));
    CHECK(k.cpus[6].leaveLanded == 1 && k.cpus[6].leftThread == 0);
    // Placed outside the cluster it left for (P core taken meanwhile; H1 spills back to E).
    CHECK(avoid(k, 6) == false);                                         // leave_min since the last leave
    k.clock += s.knobs.leaveMin;
    CHECK(avoid(k, 6));
    k.setPset(PsetP, 0, 0x0f, 0);
    k.setPset(PsetE, 0x80, 0xf0, 0);
    k.stock = proc(7);
    call(k, proc(6), PsetE);
    CHECK(k.cpus[6].leaveMissed == 1);
    // A request the target's H2 does not act on (nothing idle by then) is counted as ignored.
    k.setPset(PsetP, 0x04, 0x0f, 0);
    k.clock += s.knobs.ipiMin;
    balance(k, 2);
    k.setPset(PsetP, 0, 0x0f, 0);
    CHECK(!avoid(k, 6) && k.cpus[6].requestIgnored[InEnforce] == 1);
}

// #463: an early request and a forced redispatch can both outlive a short idle window.
void interactiveIdleRetry() {
    PolicySnapshot s = balanced();
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(5, Thread);
        k.setCore(5, 37, PerfUI);
        k.setPset(PsetP, 0x08, 0x0f, 0);
        balance(k, 3);
        CHECK(k.asts == std::vector<int> {5});
        k.clock += 2000;
        balance(k, 3);
        CHECK(k.asts == std::vector<int> {5});    // coalesce an unanswered request
        k.setPset(PsetP, 0, 0x0f, 0);
        CHECK(!avoid(k, 5));                    // the first request arrived after P filled again
        k.clock += 111000;
        k.setPset(PsetP, 0x08, 0x0f, 0);
        balance(k, 3);
        CHECK(k.asts == (std::vector<int> {5, 5}));
        k.clock += 2000;
        CHECK(avoid(k, 5));
        CHECK(avoid(k, 5));                    // thread_select confirms the preemption
        k.stock = proc(3);
        CHECK(call(k, proc(5), PsetE) == proc(3));
        CHECK(k.cpus[5].leaveLanded == 1);
    }
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(5, Thread);
        k.setCore(5, 37, PerfUI);
        k.setPset(PsetP, 0x01, 0x0f, 0);
        balance(k, 0);
        CHECK(avoid(k, 5));
        CHECK(avoid(k, 5));
        k.setPset(PsetP, 0, 0x0f, 0);
        k.setPset(PsetE, 0x20, 0xf0, 0);
        k.stock = proc(5);
        CHECK(call(k, proc(5), PsetE) == proc(5));
        CHECK(k.cpus[5].leaveMissed == 1);
        k.clock += 1270000;
        k.setPset(PsetP, 0x01, 0x0f, 0);
        k.setPset(PsetE, 0, 0xf0, 0);
        CHECK(!avoid(k, 5));                    // normal H2 still honors leave_min
        balance(k, 0);
        CHECK(avoid(k, 5));                    // new idle request for that same missed thread
        CHECK(avoid(k, 5));
        k.stock = proc(0);
        CHECK(call(k, proc(5), PsetE) == proc(0));
        CHECK(k.cpus[5].leaveLanded == 1);
    }
}

// #463 run B1b (directed up, 06553343): H3 asks once, when a P core goes idle. Three refusals left that core idle
// for 5-10 ms with an Interactive thread on E. Each sequence below is one from the capture.
void interactiveRequestNotHeld() {
    PolicySnapshot s = balanced();
    // 2900777824: E core 4 forced a leave 0.7 ms before P core 0 went idle; leave_min held the request.
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(4, Thread);
        k.setCore(4, 37, PerfUI);
        k.setPset(PsetP, 0x08, 0x0f, 0);
        balance(k, 3);
        CHECK(avoid(k, 4) && avoid(k, 4));
        k.stock = proc(3);
        CHECK(call(k, proc(4), PsetE) == proc(3) && k.cpus[4].leaveLanded == 1);
        k.setPset(PsetP, 0x01, 0x0f, 0);
        k.clock += 706000;
        CHECK(!avoid(k, 4));                   // an ordinary context check still pays leave_min
        balance(k, 0);
        CHECK(k.asts == (std::vector<int> {4, 4}));
        CHECK(avoid(k, 4) && k.cpus[4].requestAnswered[InEnforce] == 2);
        CHECK(avoid(k, 4));
        k.stock = proc(0);
        CHECK(call(k, proc(4), PsetE) == proc(0) && k.cpus[4].leaveLanded == 2);
    }
    // 1611481443: P core 3's request moved E core 4's thread to P3; the next Interactive thread there waited on
    // ipi_min when P core 0 went idle 91 us later.
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(4, Thread);
        k.setCore(4, 37, PerfUI);
        k.setPset(PsetP, 0x08, 0x0f, 0);
        balance(k, 3);
        CHECK(avoid(k, 4) && avoid(k, 4));
        k.stock = proc(3);
        CHECK(call(k, proc(4), PsetE) == proc(3) && k.cpus[4].leaveLanded == 1);
        k.setPset(PsetP, 0x01, 0x0f, 0);
        k.clock += 91000;
        balance(k, 0);
        CHECK(k.asts == (std::vector<int> {4, 4}));
        CHECK(avoid(k, 4) && avoid(k, 4));
    }
    // 974091640: the request's leave missed (another thread took P core 1, H1 kept the thread on E core 4), and
    // P core 1 went idle again 66 us later.
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(4, Thread);
        k.setCore(4, 37, PerfUI);
        k.setPset(PsetP, 0x02, 0x0f, 0);
        balance(k, 1);
        CHECK(avoid(k, 4) && avoid(k, 4));
        k.setPset(PsetP, 0, 0x0f, 0);
        k.setPset(PsetE, 0x10, 0xf0, 0);
        k.stock = proc(4);
        CHECK(call(k, proc(4), PsetE) == proc(4) && k.cpus[4].leaveMissed == 1);
        k.setPset(PsetP, 0x02, 0x0f, 0);
        k.setPset(PsetE, 0, 0xf0, 0);
        k.clock += 66000;
        balance(k, 1);
        CHECK(k.asts == (std::vector<int> {4, 4}));
        CHECK(avoid(k, 4) && avoid(k, 4));
    }
}

// #463 Round D (directed up, sched-012 E2FF5B59): two idle P cores asked the same E core inside ipi_min, one
// thread moved, and the other P core stayed idle 6.9-9.9 ms while an Interactive thread on another E core waited
// for its quantum. A core not asked inside ipi_min comes before one asked again after its H2 answered.
void interactiveRequestSpread() {
    PolicySnapshot s = balanced();
    // 5871665242: P core 2's request to E core 4 found no idle P core (stay); P core 1 went idle 12 us later
    // and asked E core 4 again while E core 5 ran an Interactive spinner no one had asked.
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(4, Thread);
        k.setCore(4, 37, PerfUI);
        k.setCore(5, 37, PerfUI);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        balance(k, 2);
        CHECK(k.asts == (std::vector<int> {4}));
        k.setPset(PsetP, 0, 0x0f, 0);
        CHECK(!avoid(k, 4) && k.cpus[4].requestIgnored[InEnforce] == 1);
        k.setPset(PsetP, 0x06, 0x0f, 0);
        k.clock += 12000;
        balance(k, 1);
        CHECK(k.asts == (std::vector<int> {4, 5}));
        k.clock += 6000;                       // P core 2 goes idle again: E core 4 answered, E core 5 not yet
        balance(k, 2);
        CHECK(k.asts == (std::vector<int> {4, 5, 4}));
    }
    // 5414080845: P core 0 had been asking E core 4 every 50-140 us; its last request moved E core 4's thread to
    // P core 0. P core 3 went idle and asked E core 4 again while E core 7 ran an Interactive spinner.
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(4, Thread);
        k.setCore(4, 37, PerfUI);
        k.setCore(7, 37, PerfUI);
        k.setPset(PsetP, 0x01, 0x0f, 0);
        balance(k, 0);
        CHECK(avoid(k, 4) && avoid(k, 4));
        k.stock = proc(0);
        CHECK(call(k, proc(4), PsetE) == proc(0) && k.cpus[4].leaveLanded == 1);
        k.setPset(PsetP, 0x08, 0x0f, 0);
        k.clock += 50000;
        balance(k, 3);
        CHECK(k.asts == (std::vector<int> {4, 7}));
        k.setPset(PsetP, 0x09, 0x0f, 0);
        k.clock += 1000;                       // P core 0 idle again: E core 7 is asked, E core 4 answered
        balance(k, 0);
        CHECK(k.asts == (std::vector<int> {4, 7, 4}));
    }
    // 7332543818: P core 3's earlier request moved E core 4's thread to P3; P3 went idle 82 us later and asked
    // E core 4 again, whose next thread blocked. E cores 5 and 7 ran Interactive spinners; P core 1 went idle 15 us
    // later and asked E core 5. Each idle P core asks its own core.
    {
        Kernel k = enforcing(s);
        k.setThread(37, 37, PerfUI);
        k.setRunning(4, Thread);
        k.setCore(4, 37, PerfUI);
        k.setCore(5, 37, PerfUI);
        k.setCore(7, 37, PerfUI);
        k.setPset(PsetP, 0x08, 0x0f, 0);
        balance(k, 3);
        CHECK(avoid(k, 4) && avoid(k, 4));
        k.stock = proc(3);
        CHECK(call(k, proc(4), PsetE) == proc(3) && k.cpus[4].leaveLanded == 1);
        k.clock += 82000;
        balance(k, 3);
        CHECK(k.asts == (std::vector<int> {4, 5}));
        k.setPset(PsetP, 0x0a, 0x0f, 0);
        k.clock += 15000;
        balance(k, 1);
        CHECK(k.asts == (std::vector<int> {4, 5, 7}));
    }
}

// #463 Round F 7302831853 (10.0 ms): P core 2's request to E core 5 was answered; the subject then ran on E5.
// P core 3 went idle 49 us later and asked E core 6 (fresh, an Interactive thread at 46), whose thread blocked as
// the request arrived; P3 stayed idle without asking again and the subject left E5 at its quantum. E6, idle,
// passes the unanswered request to E5 once.
void forwardedRequest() {
    PolicySnapshot s = balanced();
    // pull: P core 0 runs a background thread (0: the Round F order, 1: E6's own request goes out as well);
    // answered: E6's H2 answered P3's request with a stay (no P core idle then), so there is nothing to pass on;
    // left (#463 r15): it answered with a leave and E6 went idle, so the request is passed on as if unanswered.
    for (int variant = 0; variant < 4; ++variant) {
        const bool pull = variant == 1, answered = variant == 2, left = variant == 3;
        Kernel k = enforcing(s);
        for (int c = 0; c < 3; ++c) k.setCore(c, 47, PerfUI);
        if (pull) k.setCore(0, 4, PerfBackground);
        k.setThread(37, 37, PerfUI);
        k.setRunning(5, Thread);
        k.setCore(5, 37, PerfUI);
        k.setCore(6, 46, PerfUI);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        balance(k, 2);
        CHECK(k.asts == (std::vector<int> {5}));
        k.setPset(PsetP, 0, 0x0f, 0);
        CHECK(!avoid(k, 5) && k.cpus[5].requestIgnored[InEnforce] == 1);
        k.setPset(PsetP, 0x08, 0x0f, 0);
        k.put<int32_t>(proc(3) + abi::processor::State, abi::processor::Idle);
        k.clock += 49000;
        balance(k, 3);
        CHECK(k.asts == (std::vector<int> {5, 6}));
        if (answered || left) {
            k.setRunning(6, Thread);
            if (answered) k.setPset(PsetP, 0, 0x0f, 0);
            CHECK(avoid(k, 6) == left);
            k.setPset(PsetP, 0x08, 0x0f, 0);
            CHECK(k.cpus[6].ipiSeen == k.cpus[6].lastIpi);
        }
        k.put<int32_t>(proc(6) + abi::processor::State, abi::processor::Idle);
        k.setPset(PsetE, 0x40, 0xf0, 0);
        k.clock += 4000;
        balance(k, 6);
        CHECK(k.asts == (answered ? std::vector<int> {5, 6} : pull ? std::vector<int> {5, 6, 5, 0}
                                                                   : std::vector<int> {5, 6, 5}));
        CHECK(k.cpus[6].ipiSeen == k.cpus[6].lastIpi);
        // Once only: E6's next idle entry has nothing to pass on.
        const size_t n = k.asts.size();
        k.clock += 4000;
        balance(k, 6);
        CHECK(k.asts.size() == n);   // P0 was asked 4 us ago (ipi_min)
    }
}

// #463 r14 directed up K=3 (5.314 ms): P core 0, running the waker at 49 with P1-P3 busy, sent the subject
// (Interactive, 37) to idle E core 4 and went idle 4 us later, while E4 was still DISPATCHING; the scan skipped
// E4 and P0 stayed idle until an unrelated wake-up. K=2 (0.371 ms): the same, but P0 asked E4, whose
// Interactive thread was leaving, instead of E6, where it had sent the subject. P0 asks the core it sent the
// thread to first, once.
void spilledToDispatching() {
    PolicySnapshot s = balanced();
    const uint64_t IdleThread = Thread + 0x7000;
    // 0: target DISPATCHING; 1: target RUNNING with the idle thread's cached class; 2: the K=2 order (E4 runs an
    // Interactive thread, the subject went to E6); 3: a later H1 on P0 that sent nothing to E clears the mark.
    for (int variant = 0; variant < 4; ++variant) {
        const int e = variant == 2 ? 6 : 4;
        Kernel k = enforcing(s);
        k.setCore(0, 49, PerfUI);
        for (int c = 1; c < 4; ++c) k.setCore(c, 37, PerfUI);
        if (variant == 2) k.setCore(4, 37, PerfUI);
        k.setThread(37, 37, 11007);
        k.setPset(PsetP, 0, 0x0f, 0);
        k.setPset(PsetE, bit(e), 0xf0, 0);
        k.put<int32_t>(proc(e) + abi::processor::State, abi::processor::Idle);
        k.stock = proc(e);
        k.cpuNumber = 0;
        CHECK(call(k, 0, PsetP) == proc(e));
        CHECK(k.cpus[0].spilledTo == e + 1);
        if (variant == 3) {
            k.setThread(47, 47, 11008);
            k.setPset(PsetP, 0x02, 0x0f, 0);
            k.stock = proc(1);
            CHECK(call(k, 0, PsetP) == proc(1) && k.cpus[0].spilledTo == 0);
        }
        // XNU's sched_ipi_action set the target DISPATCHING; it runs the idle thread until its thread_select.
        k.setPset(PsetE, 0, 0xf0, 0);
        k.put<uint64_t>(proc(e) + abi::processor::ActiveThread, IdleThread);
        k.put<int32_t>(proc(e) + abi::processor::State,
                       variant == 1 ? abi::processor::Running : abi::processor::Dispatching);
        k.setCore(e, 0, PerfIdle);
        k.setPset(PsetP, 0x01, 0x0f, 0);
        k.put<int32_t>(proc(0) + abi::processor::State, abi::processor::Idle);
        k.clock += 4000;
        k.resetCounts();
        balance(k, 0);
        CHECK(k.asts == (variant == 3 ? std::vector<int> {} : std::vector<int> {e}));
        CHECK(k.cpus[0].spilledTo == 0);
        if (variant == 3) continue;
        CHECK(k.cpus[0].requests[InEnforce][unsigned(PClass::Interactive)][ToP] == 1);
        // Once the target runs the subject, the AST's H2 answers: the subject leaves for P0.
        k.setRunning(e, Thread);
        k.setCore(e, 37, PerfUI);
        k.setThread(37, 37, 11007);
        CHECK(avoid(k, e) && k.cpus[e].requestAnswered[InEnforce] == 1);
        // Once only: P0's next idle entry finds no mark; in the K=2 order it now asks E4 for its own thread.
        k.resetCounts();
        k.put<int32_t>(proc(e) + abi::processor::State, abi::processor::Dispatching);
        balance(k, 0);
        CHECK(k.asts == (variant == 2 ? std::vector<int> {4} : std::vector<int> {}));
    }
}

// #463 r15 directed up K=2 6335568373 (7.557 ms): P core 0, preempted by a kernel thread at 81, sent the subject
// (Interactive, 37) to E core 5, which ran a background thread at 4; E core 4 took the subject from the E pset's
// shared run queue first. P0 went idle 1 us later and asked E5, its remembered target, whose H2 kept the
// background thread; the subject ran on E4 until P0 woke for an unrelated thread. The target is asked first only
// while DISPATCHING, running the spilled thread or running with the idle thread's class; else the scan decides.
void spilledElsewhere() {
    PolicySnapshot s = balanced();
    const uint64_t Other = Thread + 0x7100;
    // 0: E5 runs its background thread, the subject runs on E4 (the r15 order); 1: E5 runs the subject (asked).
    for (int variant = 0; variant < 2; ++variant) {
        Kernel k = enforcing(s);
        for (int c = 1; c < 4; ++c) k.setCore(c, 37, PerfUI);
        k.setCore(0, 81, PerfKernel);
        k.setThread(37, 37, 9232);
        k.setPset(PsetP, 0, 0x0f, 0);
        k.setPset(PsetE, 0, 0xf0, 0);
        k.stock = proc(5);
        k.cpuNumber = 0;
        CHECK(call(k, 0, PsetP) == proc(5) && k.cpus[0].spilledTo == 6);
        const int subjectOn = variant == 0 ? 4 : 5;
        k.setRunning(subjectOn, Thread);
        k.setCore(subjectOn, 37, PerfUI);
        if (variant == 0) k.setRunning(5, Other);   // E5 keeps its background thread (4, PerfBackground)
        k.setPset(PsetP, 0x01, 0x0f, 0);
        k.put<int32_t>(proc(0) + abi::processor::State, abi::processor::Idle);
        k.clock += 1000;
        k.resetCounts();
        balance(k, 0);
        CHECK(k.asts == (std::vector<int> {subjectOn}));
        CHECK(k.cpus[0].spilledTo == 0);
        // The subject's core answers with a leave for P0.
        CHECK(avoid(k, subjectOn) && k.cpus[subjectOn].requestAnswered[InEnforce] == 1);
    }
}

// #463 r15 directed up: an idle P core's request was answered with a leave, but the thread went to the shared P
// run queue and another P core took it; the asker stayed idle (no H3 runs on an idle x86 core) while the
// subject, on another E core and never asked, ran to its quantum. K=1 1829643349 (9.934 ms): P2 asked E4
// (9234, lowest fresh), 9234 landed on P3 (preempting a background thread), the subject on E7 was fresh.
// K=1 7328861947 (8.948 ms): P1 asked E7, 9232 landed on P0; the subject on E4 had answered P3's request 55 us
// earlier with a stay. K=2 7870659066 (9.956 ms): P1 asked E4, 9300 landed on P0; the subject on E6 had answered
// P1's previous request 17 us earlier with a leave, lost its P core to a wake-up and was dispatched again.
// The E core whose thread left goes idle within ipi_min and passes the request on once.
void leftElsewhere() {
    PolicySnapshot s = balanced();
    const uint64_t Moved = Thread + 0x7200;
    struct Episode { int asker, asked, subject, before; bool beforeLeft; };
    const Episode eps[] = {{2, 4, 7, -1, false}, {1, 7, 4, 3, false}, {1, 4, 6, 1, true}};
    for (const Episode &ep : eps) {
        Kernel k = enforcing(s);
        for (int c = 0; c < 4; ++c) k.setCore(c, 37, PerfUI);   // the other spinners and their wakers on P
        k.setThread(37, 37, 9233);
        // The subject's earlier request: answered with a stay (P3 had been refilled) or a leave whose H1 kept
        // it on E (P1 had been taken by a wake-up).
        k.setRunning(ep.subject, Thread);
        k.setCore(ep.subject, 37, PerfUI);
        if (ep.before >= 0) {
            k.setPset(PsetP, bit(ep.before), 0x0f, 0);
            k.put<int32_t>(proc(ep.before) + abi::processor::State, abi::processor::Idle);
            balance(k, ep.before);
            CHECK(k.asts == (std::vector<int> {ep.subject}));
            k.setPset(PsetP, ep.beforeLeft ? bit(ep.before) : 0, 0x0f, 0);
            CHECK(avoid(k, ep.subject) == ep.beforeLeft);
            k.setRunning(ep.before, Thread + 0x300);
            k.clock += 20000;
        }
        // The asker goes idle and asks the other E core running an Interactive spinner.
        k.setRunning(ep.asked, Moved);
        k.setCore(ep.asked, 37, PerfUI);
        k.setPset(PsetP, bit(ep.asker), 0x0f, 0);
        k.put<int32_t>(proc(ep.asker) + abi::processor::State, abi::processor::Idle);
        k.resetCounts();
        balance(k, ep.asker);
        CHECK(k.asts == (std::vector<int> {ep.asked}));
        // Its H2 answers with a leave (the asker is idle); another P core takes the thread, the asker stays idle.
        k.setThread(37, 37, 9234);
        k.setRunning(ep.asked, Thread);
        CHECK(avoid(k, ep.asked));
        k.setThread(37, 37, 9233);
        k.setRunning(ep.asked, Moved);
        k.put<int32_t>(proc(ep.asked) + abi::processor::State, abi::processor::Idle);
        k.setCore(ep.asked, 0, PerfIdle);
        k.setPset(PsetE, bit(ep.asked), 0xf0, 0);
        k.clock += 6000;
        balance(k, ep.asked);
        CHECK(k.asts == (std::vector<int> {ep.asked, ep.subject}));
        CHECK(k.cpus[ep.asked].ipiLeft == 0);
        // The subject's H2 sees the asker idle: it leaves.
        CHECK(avoid(k, ep.subject));
        // Once only: the next idle entry on that E core passes nothing on.
        k.clock += 4000;
        k.resetCounts();
        balance(k, ep.asked);
        CHECK(k.asts.empty());
    }
}

// The processor argument is the current CPU's (2.4); anything else switches enforce off (shadow: an error).
void stage4SelfOff() {
    PolicySnapshot s = balanced();
    Kernel k = enforcing(s);
    k.setThread(47, 47, 9);
    k.setPset(PsetP, 0x04, 0x0f, 0);
    k.cpuNumber = 5;
    k.locked = PsetE;
    CHECK(!hookAvoid(k, proc(4), Thread, 0) && k.lastOff == Violation::ForeignProcessor && k.state == Enable::Off);
    k.state = Enable::Shadow;
    CHECK(!hookAvoid(k, proc(4), Thread, 0) && k.cpus[5].shadowErrors == 1 && k.offCalls == 1);
    k.state = Enable::Enforce;
    k.setCore(6, 47, PerfUI);
    k.cpuNumber = 1;
    k.locked = PsetP;
    hookBalance(k, proc(0), PsetP);
    CHECK(k.locked == 0 && k.astCalls == 0 && k.offCalls == 2 && k.state == Enable::Off);
    CHECK(std::string(violationName(Violation::ForeignProcessor)) != "?");
}

// H2 runs at every context-switch check and every thread_select: its common exits are bounded hard.
void stage4Budgets() {
    PolicySnapshot s = balanced();
    // off: the original, the CPU number, the enable word.
    {
        Kernel k = enforcing(s);
        k.state = Enable::Off;
        avoid(k, 5);
        CHECK(k.loads == 0 && k.calls() == 1 && k.enableLoads == 1 && k.snapshotLoads == 0);
    }
    // enforce, no idle core in the other cluster (the common case under load): the other pset's idle word.
    {
        Kernel k = enforcing(s);
        avoid(k, 5);
        CHECK(k.loads == 3 && k.calls() == 1 && k.snapshotLoads == 1 && k.enableLoads == 1);
    }
    // enforce, the thread is where it belongs (interactive on P, an E core idle): no clock.
    {
        Kernel k = enforcing(s);
        k.setThread(47, 47, 9);
        k.setPset(PsetE, 0x10, 0xf0, 0);
        avoid(k, 1);
        // 3 idle word + sched_pri + bound + state + base_pri; original, class, 2 TSC reads.
        CHECK(k.loads == 7 && k.calls() == 4 && k.nowCalls == 0);
    }
    // enforce, a leave with its ring record and an override lookup: the most H2 does.
    {
        PolicySnapshot o = balanced();
        insert(o, 0x1234, Override::Perf);
        o.overrides = 1;
        Kernel k = enforcing(o);
        k.setThread(31, 31, 9);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        CHECK(avoid(k, 5) && k.rings[5].write == 1);
        // + thread id; + get_threadtask and the clock.
        CHECK(k.loads == 8 && k.calls() == 6 && k.taskCalls == 1 && k.nowCalls == 1);
    }
    // H3 enforce, all four cores of the other cluster running, one IPI, a ring record: the most H3 does.
    {
        Kernel k = enforcing(s);
        k.setCore(7, 47, PerfUI);
        balance(k, 1);
        // recommended + 4 x (state, active_thread, current_pri, class); original, 2 TSC reads, clock, the IPI.
        CHECK(k.loads == 17 && k.calls() == 5 && k.astCalls == 1 && k.rings[1].write == 1);
    }
}

void routeSets() {
    const uint8_t jump[2] = {0xe9, 0x10}, prologue[2] = {0x55, 0x48};
    const uint64_t all[RouteTargets] = {0x1000, 0x2000, 0x3000, 0x4000};
    const uint8_t routedHeads[RouteTargets][2] = {{jump[0], jump[1]}, {jump[0], jump[1]}, {0xff, 0x25}, {jump[0], jump[1]}};
    RouteSet r = routeSet(true, all, routedHeads);
    CHECK(r.installed && r.textChanged && firstFailed(r) == RouteTargets);
    // routeMultiple stopped at H2: H1 is routed, the set is not installed, the boot is a routed boot.
    const uint64_t first[RouteTargets] = {0x1000, 0, 0};
    const uint8_t firstHeads[RouteTargets][2] = {{jump[0], jump[1]}, {prologue[0], prologue[1]}, {prologue[0], prologue[1]}};
    r = routeSet(false, first, firstHeads);
    CHECK(!r.installed && r.textChanged && firstFailed(r) == RouteAvoid && r.each[RouteChoose] == Route::Installed);
    CHECK(r.each[RouteAvoid] == Route::Refused);
    // Nothing routed: as clean as before.
    const uint64_t none[RouteTargets] = {0, 0, 0};
    const uint8_t cleanHeads[RouteTargets][2] = {{prologue[0], prologue[1]}, {prologue[0], prologue[1]}, {prologue[0], prologue[1]}};
    r = routeSet(false, none, cleanHeads);
    CHECK(!r.installed && !r.textChanged && firstFailed(r) == RouteChoose);
    // Lilu said yes but H3 holds no jump (its wrapper path failed after the trampoline).
    const uint8_t noJump[RouteTargets][2] = {{jump[0], jump[1]}, {jump[0], jump[1]}, {prologue[0], prologue[1]}};
    r = routeSet(true, all, noJump);
    CHECK(!r.installed && r.textChanged && firstFailed(r) == RouteBalance && r.each[RouteBalance] == Route::NoJump);
}

// #39 F3: enforce with the previous-core preference. The thread's last CPU (1) runs a DEFAULT thread at a lower
// priority while P core 2 is idle: that processor is returned under the P lock without the original; from an
// E start, after the one hand-over. Gone from the available set: the original decides, as without F3.
void enforcePrevious() {
    PolicySnapshot s = table(PolicyMode::Performance);
    s.knobs.prevCore = 1;
    for (uint64_t start : {PsetP, PsetE}) {
        Kernel k;
        enforcing(k, s);
        k.mask = 15;
        k.cpus[0].sampled = 1;
        k.setPset(PsetP, 0x04, 0x0f, 0);
        k.setCore(1, 31, PerfNonUI);
        k.setThread(47, 47, 9);
        k.stock = proc(2);
        CHECK(call(k, proc(1), start) == proc(1));
        CHECK(k.origCalls == 0 && k.offCalls == 0 && k.cpus[0].out[InEnforce][unsigned(PClass::Interactive)].exact == 1);
        CHECK(k.cpus[0].counters.wake[unsigned(PClass::Interactive)][unsigned(WakeOutcome::Displaced)] == 1);
        // Budget: 2 thread priorities + 3 idle-word + 1 queue + 1 hint + 2 previous core + 2 available set;
        // class and 3 TSC reads, no original; from E one unlock and one lock more.
        CHECK(k.loads <= 11 && k.perfCalls == 1 && k.tickCalls == 3 && k.calls() == (start == PsetP ? 4u : 6u));
        CHECK(start == PsetP ? (k.events == Events {}) : (k.events == Events {"unlock E", "lock P"}));
        // Sampled record: displaced onto the previous core.
        k.resetCounts();
        k.mask = 0;
        CHECK(call(k, proc(1), start) == proc(1));
        const TraceRecord &r = k.rings[0].record[k.rings[0].write - 1];
        CHECK((r.flags & (TraceDisplace | TraceHintKept)) == (TraceDisplace | TraceHintKept) && chosenCpuOf(r) == 1);
        // CPU 1 no longer available: the original picks inside P.
        k.resetCounts();
        k.put<uint64_t>(PsetP + abi::pset::AvailableMap, 0x0d);
        CHECK(call(k, proc(1), start) == proc(2) && k.origCalls == 1 && k.offCalls == 0);
        // Available again, but non-urgent (<47) Interactive thread takes idle core 2 instead of preempting hint 1.
        k.resetCounts();
        k.mask = 15;
        k.cpus[0].sampled = 1;
        k.put<uint64_t>(PsetP + abi::pset::AvailableMap, 0x0f);
        k.setThread(37, 37, 9);
        CHECK(call(k, proc(1), start) == proc(2) && k.origCalls == 1 && k.loads <= 8);
    }
    // Switch off, same inputs: the original's idle core, the budget of the common case.
    Kernel k;
    PolicySnapshot off = table(PolicyMode::Performance);
    enforcing(k, off);
    k.mask = 15;
    k.cpus[0].sampled = 1;
    k.setPset(PsetP, 0x04, 0x0f, 0);
    k.setCore(1, 31, PerfNonUI);
    k.setThread(47, 47, 9);
    k.stock = proc(2);
    // 2 thread priorities + 3 idle-word + 1 queue + 1 hint + 1 result CPU.
    CHECK(call(k, proc(1)) == proc(2) && k.origCalls == 1 && k.loads <= 8);
}

// #39 F3: WindowServer's main thread (ABOVEUI, fixed 79) under enforce: passed without the aboveUI switch, placed
// on an idle P core with it.
void enforceAboveUi() {
    for (uint8_t on = 0; on < 2; ++on) {
        PolicySnapshot s = table(PolicyMode::Performance);
        s.knobs.aboveUI = on;
        Kernel k;
        enforcing(k, s);
        k.perfctl = PerfAboveUI;
        k.setThread(79, 79, 3);
        k.setPset(PsetP, 0x04, 0x0f, 0);
        k.stock = on ? proc(2) : proc(5);
        const uint64_t got = call(k, proc(5), PsetE);
        if (on) CHECK(got == proc(2) && (k.events == Events {"unlock E", "lock P", "orig P"}) &&
                      k.cpus[0].counters.wake[unsigned(PClass::Interactive)][unsigned(WakeOutcome::Preferred)] == 1);
        else CHECK(got == proc(5) && (k.events == Events {"orig E"}) && k.cpus[0].pass[PassClass] == 1);
    }
}

// #39 F3: Link::interactiveCpus for each enable state and each mode table, and the lookup of the link block.
void linkMask() {
    for (PolicyMode m : {PolicyMode::Performance, PolicyMode::Balanced, PolicyMode::Saver}) {
        const PolicySnapshot s = table(m);
        CHECK(linkInteractiveCpus(Enable::Off, &s) == 0 && linkInteractiveCpus(Enable::Shadow, &s) == 0);
        // Every table sends INTERACTIVE to P. The link names its unparked cores.
        CHECK(linkInteractiveCpus(Enable::Enforce, &s) == (m == PolicyMode::Saver ? 0x03 : 0x0f));
    }
    CHECK(linkInteractiveCpus(Enable::Enforce, nullptr) == 0);
    PolicySnapshot s = table(PolicyMode::Performance);
    s.enabled = 0;
    CHECK(linkInteractiveCpus(Enable::Enforce, &s) == 0);
    s.enabled = 1;
    s.knobs.parked = 0x0c;
    CHECK(linkInteractiveCpus(Enable::Enforce, &s) == 0x03);
    s.knobs.parked = 0x0f;
    CHECK(linkInteractiveCpus(Enable::Enforce, &s) == 0x0f);
    s.knobs.parked = 0;
    s.rules[row(PClass::Interactive)].prefer = Prefer::E;
    CHECK(linkInteractiveCpus(Enable::Enforce, &s) == 0xf0);
    s.rules[row(PClass::Interactive)].prefer = Prefer::Any;
    CHECK(linkInteractiveCpus(Enable::Enforce, &s) == 0);
    const PolicySnapshot swapped = table(PolicyMode::Balanced, {0xf0, 0x0f});
    CHECK(linkInteractiveCpus(Enable::Enforce, &swapped) == 0xf0);

    // The channel stamps the kext's switch into what it publishes.
    static Channel c;
    Sync sync;
    c.prevCore = 1;
    c.builtin(DefaultTopology, uint8_t(Layout::B), 1, 1, sync);
    CHECK(c.published && c.published->knobs.prevCore == 1);
}

bsp::Link linkBlock {bsp::LinkVersion, sizeof(bsp::Link), nullptr, 0, 0, {}, {}, 0};
int linkError = 0;
bsp::offcore::Block offCoreBlockDouble {bsp::offcore::Version, sizeof(bsp::offcore::Block), 0, nullptr};
int offCoreHandler(sysctl_oid *, void *, int, sysctl_req *req) {
    if (req->newptr) return 1;
    const uint64_t a = reinterpret_cast<uintptr_t>(&offCoreBlockDouble);
    return req->oldfunc(req, &a, sizeof(a));
}
unsigned linkCalls = 0;
// BigSurfPower's linkSysctl: SYSCTL_OUT of the block's address.
int linkHandler(sysctl_oid *, void *, int, sysctl_req *req) {
    ++linkCalls;
    if (linkError) return linkError;
    if (req->newptr) return 1;
    const uint64_t a = reinterpret_cast<uintptr_t>(&linkBlock);
    return req->oldfunc(req, &a, sizeof(a));
}

void linkLookup() {
    sysctl_oid_list kern {}, kernMutable {}, powerChildren {};
    sysctl_oid anchor {}, node {}, mode {}, link {}, offcore {};
    anchor.oid_number = SysctlMutableAnchor;
    anchor.oid_arg1 = &kernMutable;
    node = {&kernMutable, {nullptr}, 101, SysctlTypeNode, &powerChildren, 0, "bigsurf_power", nullptr, "N", "", 1, 0};
    mode = {&powerChildren, {&link}, 100, SysctlTypeString, nullptr, 0, "mode", statusHandler, "A", "", 1, 0};
    link = {&powerChildren, {&offcore}, 101, SysctlTypeOpaque, nullptr, 0, "link", linkHandler, "Q", "", 1, 0};
    offcore = {&powerChildren, {nullptr}, 102, SysctlTypeOpaque, nullptr, 0, "offcore", offCoreHandler, "Q", "", 1, 0};
    kern.slh_first = &anchor;
    kernMutable.slh_first = &node;
    powerChildren.slh_first = &mode;
    auto find = [&] { return powerLink<sysctl_oid_list, sysctl_req>(&kern); };
    auto findOffCore = [&] { return powerOffCore<sysctl_oid_list, sysctl_req>(&kern); };
    CHECK(find() == &linkBlock && linkCalls == 1);
    // #746: the off-core block, by its own OID; another layout is not used.
    CHECK(findOffCore() == &offCoreBlockDouble);
    offCoreBlockDouble.size = 8;
    CHECK(findOffCore() == nullptr);
    offCoreBlockDouble.size = sizeof(bsp::offcore::Block);
    link.oid_link.sle_next = nullptr;           // a BigSurfPower without the OID
    CHECK(findOffCore() == nullptr && find() == &linkBlock);
    link.oid_link.sle_next = &offcore;
    linkBlock.version = 2;                      // another layout: not used
    CHECK(find() == nullptr);
    linkBlock.version = bsp::LinkVersion;
    linkBlock.size = 8;
    CHECK(find() == nullptr);
    linkBlock.size = sizeof(bsp::Link);
    linkError = 1;                              // refused (EPERM)
    CHECK(find() == nullptr);
    linkError = 0;
    link.oid_kind = SysctlTypeString;           // something else under that name
    CHECK(find() == nullptr);
    link.oid_kind = SysctlTypeOpaque;
    mode.oid_link.sle_next = nullptr;           // BigSurfPower without bsp-link=1
    const unsigned calls = linkCalls;
    CHECK(find() == nullptr && linkCalls == calls);
    kernMutable.slh_first = nullptr;            // BigSurfPower not loaded
    CHECK(find() == nullptr && findOffCore() == nullptr);
}
}  // namespace


// ---- #698 per-dispatch bind ----
uint64_t boundOf(const Kernel &k, uint64_t thread = Thread) { return k.peek<uint64_t>(thread + abi::thread::BoundProcessor); }
void setIdle(Kernel &k, int c) { k.put<int32_t>(proc(c) + abi::processor::State, abi::processor::Idle); }
// thread_dispatch's callout on CPU `cpu` for `thread`: the CPU the thread ran on.
void offCore(Kernel &k, unsigned cpu, bool terminating = false, uint64_t thread = Thread) {
    k.cpuNumber = cpu;
    hookOffCore(k, thread, terminating);
    k.cpuNumber = 0;
}
BindStats bindStats(const Kernel &k) {
    BindStats b;
    sumBind(b, k.cpus, PolicyCPUs);
    return b;
}
// An Interactive aboveUI wake-up from E with P core 2 idle (models WindowServer ws_main_thread for #369).
Kernel *bindReady(Kernel &k, PolicySnapshot &s) {
    s.knobs.aboveUI = 1;
    enforcing(k, s);
    k.bindSwitch = true;
    k.perfctl = PerfAboveUI;
    k.setThread(79, 79, 1);
    k.setThreadState(abi::thread::Run, 0);
    k.setPset(PsetP, 0x04, 0x0f, 0);
    setIdle(k, 2);
    k.stock = proc(2);
    return &k;
}

void bindSetOnlyWhenOn() {
    PolicySnapshot s = table(PolicyMode::Balanced);
    {   // switch on, enforce, aboveUI Interactive, P core idle: bound to it, recorded in that core's list.
        Kernel k;
        bindReady(k, s);
        CHECK(call(k, 0, PsetE) == proc(2));
        CHECK(boundOf(k) == proc(2) && k.boundStores == 1 && k.cpus[0].binds == 1);
        CHECK(k.cpus[2].boundUsed == 1 && k.cpus[2].boundThread[0] == Thread);
        // The store happens before H1 returns, with the result's pset locked (call() checks the contract).
        CHECK((k.events == Events {"unlock E", "lock P", "orig P"}));
        // Budget over the same call without the bind (enforceBalanced): one switch read, one core-state load.
        CHECK(k.bindChecks == 1 && k.loads <= 9);
    }
    {   // regular Interactive (base_pri <= 63, even if boosted >= 64) placed on P: NOT bound (#116 M1).
        Kernel k;
        bindReady(k, s);
        k.perfctl = PerfUI;
        k.setThread(47, 47, 1);
        CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == 0 && k.boundStores == 0 && k.bindChecks == 0);
        k.setThread(37, 79, 1);
        CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == 0 && k.boundStores == 0 && k.bindChecks == 0);
    }
    {   // switch off: same placement, nothing written, no core state read.
        Kernel k;
        bindReady(k, s);
        k.bindSwitch = false;
        CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == 0 && k.boundStores == 0 && k.cpus[2].boundUsed == 0);
        CHECK(k.bindChecks == 1 && k.cpus[0].binds == 0);
    }
    {   // shadow and off: H1 never binds, the switch is not even read.
        for (Enable e : {Enable::Shadow, Enable::Off}) {
            Kernel k;
            bindReady(k, s);
            k.state = e;
            call(k, 0, PsetE);
            CHECK(boundOf(k) == 0 && k.boundStores == 0 && k.bindChecks == 0);
        }
    }
    {   // the policy put an Interactive thread on E (no P core idle, E core 5 idle): not bound.
        Kernel k;
        bindReady(k, s);
        k.setPset(PsetP, 0, 0x0f, 1);
        k.setPset(PsetE, 0x20, 0xf0, 0);
        k.stock = proc(5);
        CHECK(call(k, 0, PsetP) == proc(5) && boundOf(k) == 0 && k.boundStores == 0 && k.bindChecks == 0);
    }
    {   // a class other than Interactive placed on P (custom rule: Default prefers P): not bound.
        Kernel k;
        PolicySnapshot perf = table(PolicyMode::Performance);
        perf.rules[row(PClass::Default)] = {Prefer::P, Spill::Now, 0, 1};
        bindReady(k, perf);
        k.setThread(31, 31, 1);
        k.perfctl = PerfNonUI;
        const uint64_t r = call(k, 0, PsetE);
        CHECK(r == proc(2) && boundOf(k) == 0 && k.boundStores == 0 && k.bindChecks == 0);
    }
    {   // real-time: passed to the original before anything else, never bound (thread_bind_internal asserts it).
        Kernel k;
        bindReady(k, s);
        k.setThread(97, 97, 1);
        call(k, 0, PsetP);
        CHECK(boundOf(k) == 0 && k.boundStores == 0 && k.bindChecks == 0);
    }
    {   // the chosen P core runs a thread of equal priority: left unbound (another P core may take it first).
        Kernel k;
        bindReady(k, s);
        k.setRunning(2, Thread + 0x300);
        k.setCore(2, 79, PerfAboveUI);
        CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == 0 && k.cpus[0].bindSkip[BindSkipBusy] == 1);
        // A lower priority there: the thread preempts it, so it is bound.
        k.setCore(2, 31, PerfNonUI);
        CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == proc(2) && k.cpus[0].binds == 1);
    }
    {   // the chosen core already holds BindSlots binds not yet cleared: left unbound.
        Kernel k;
        bindReady(k, s);
        for (unsigned i = 0; i < BindSlots; ++i) k.cpus[2].boundThread[i] = Thread + 0x10 * (i + 1);
        k.cpus[2].boundUsed = 0xff;
        CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == 0 && k.cpus[0].bindSkip[BindSkipFull] == 1);
    }
}

void bindClearedAtOffCore() {
    PolicySnapshot s = table(PolicyMode::Balanced);
    Kernel k;
    bindReady(k, s);
    CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == proc(2));
    // Another thread leaving CPU 2, and this one leaving another CPU's list: nothing touched.
    k.resetCounts();
    offCore(k, 2, false, Thread + 0x500);
    offCore(k, 3);
    CHECK(boundOf(k) == proc(2) && k.cpus[2].boundUsed == 1 && k.boundStores == 0);
    // Budget of a switch with nothing pending on its CPU: one load of the list word, no kernel load.
    CHECK(k.loads == 0);
    // It leaves CPU 2 (blocks, or is preempted and goes back to thread_setrun): cleared, record gone.
    offCore(k, 2);
    CHECK(boundOf(k) == 0 && k.cpus[2].boundUsed == 0 && k.cpus[2].boundThread[0] == 0);
    CHECK(k.cpus[2].clears[ClearEnforce] == 1 && k.loads == 1 && k.boundStores == 1);
    BindStats b = bindStats(k);
    CHECK(b.binds == 1 && b.clears[ClearEnforce] == 1 && b.outlived == 0 && b.dropped == 0 && b.pending == 0);
    // A second off-core of the same thread on CPU 2 finds nothing to do.
    offCore(k, 2);
    CHECK(bindStats(k).clears[ClearEnforce] == 1);

    // The next wake-up chooses again: P core 3 idle now, core 2 busy at a higher priority. No fixed pin.
    k.setPset(PsetP, 0x08, 0x0f, 0);
    setIdle(k, 3);
    k.setRunning(2, Thread + 0x300);
    k.setCore(2, 81, PerfKernel);
    k.stock = proc(3);
    CHECK(call(k, proc(2), PsetP) == proc(3) && boundOf(k) == proc(3) && k.cpus[3].boundUsed == 1);
    offCore(k, 3);
    b = bindStats(k);
    CHECK(boundOf(k) == 0 && b.binds == 2 && b.clears[ClearEnforce] == 2 && b.pending == 0 && b.outlived == 0);

    // A thread XNU bound itself (thread_bind, not in any list) keeps its binding through the callout.
    k.setThreadState(abi::thread::Run, proc(2));
    offCore(k, 2);
    CHECK(boundOf(k) == proc(2) && bindStats(k).clears[ClearEnforce] == 2);
}

void bindExitPaths() {
    PolicySnapshot s = table(PolicyMode::Balanced);
    {   // enforce switched off (a request, self-off or sleep) while the thread waits bound on core 2's queue:
        // no new bind, and the pending one is cleared when that thread leaves core 2.
        Kernel k;
        bindReady(k, s);
        call(k, 0, PsetE);
        k.state = Enable::Off;
        offCore(k, 2);
        CHECK(boundOf(k) == 0 && k.cpus[2].clears[ClearSteppedDown] == 1 && k.cpus[2].boundUsed == 0);
        k.setThreadState(abi::thread::Run, 0);
        call(k, 0, PsetE);
        CHECK(boundOf(k) == 0 && bindStats(k).binds == 1);
        // Shadow: the same.
        Kernel k2;
        bindReady(k2, s);
        call(k2, 0, PsetE);
        k2.state = Enable::Shadow;
        offCore(k2, 2);
        CHECK(boundOf(k2) == 0 && k2.cpus[2].clears[ClearSteppedDown] == 1);
    }
    {   // self-off by a violation on another wake-up while the thread is bound: cleared at its off-core.
        Kernel k;
        bindReady(k, s);
        call(k, 0, PsetE);
        k.selfOff(Violation::NullResult);
        offCore(k, 2);
        CHECK(boundOf(k) == 0 && k.cpus[2].clears[ClearSteppedDown] == 1 && bindStats(k).outlived == 0);
    }
    {   // the thread terminates while bound: its last switch (thread_terminating) clears it and empties the
        // slot, so a later thread at the same address finds no record.
        Kernel k;
        bindReady(k, s);
        call(k, 0, PsetE);
        offCore(k, 2, true);
        CHECK(boundOf(k) == 0 && k.cpus[2].clears[ClearTerminate] == 1 && k.cpus[2].boundUsed == 0);
        k.setThreadState(abi::thread::Run, proc(2));   // a new thread there, bound by thread_bind
        offCore(k, 2);
        CHECK(boundOf(k) == proc(2) && bindStats(k).clears[ClearTerminate] == 1);
    }
    {   // a thread_bind() caller replaced our binding before the switch (thread_bind_internal on self): left
        // alone and counted as outlived; unbound by someone (NULL): dropped. Neither is written.
        Kernel k;
        bindReady(k, s);
        call(k, 0, PsetE);
        k.setThreadState(abi::thread::Run, proc(6));
        k.resetCounts();
        offCore(k, 2);
        CHECK(boundOf(k) == proc(6) && k.boundStores == 0 && k.cpus[2].bindOutlived == 1 && k.cpus[2].boundUsed == 0);
        k.setThreadState(abi::thread::Run, 0);
        call(k, 0, PsetE);
        k.setThreadState(abi::thread::Run, 0);
        offCore(k, 2);
        CHECK(k.cpus[2].bindDropped == 1 && k.cpus[2].boundUsed == 0);
    }
}

void bindCoreUnavailable() {
    PolicySnapshot s = table(PolicyMode::Performance);
    s.knobs.prevCore = 1;
    {   // previous core 1 (running a lower priority) no longer available: not returned, so not bound there;
        // the original's idle core 2 is bound instead.
        Kernel k;
        bindReady(k, s);
        k.setCore(1, 31, PerfNonUI);
        k.put<uint64_t>(PsetP + abi::pset::AvailableMap, 0x0d);
        CHECK(call(k, proc(1), PsetP) == proc(2) && boundOf(k) == proc(2) && k.cpus[1].boundUsed == 0);
        offCore(k, 2);
        // Available again: the displacement onto core 1 preempts its lower-priority thread, so it is bound.
        k.put<uint64_t>(PsetP + abi::pset::AvailableMap, 0x0f);
        CHECK(call(k, proc(1), PsetP) == proc(1) && boundOf(k) == proc(1) && k.cpus[1].boundUsed == 1);
        offCore(k, 1);
        CHECK(boundOf(k) == 0 && bindStats(k).pending == 0);
    }
    {   // core 2 is derecommended or taken offline after the bind, with the thread on its queue: XNU keeps a
        // bound thread for its processor (thread_select runs bound threads on a derecommended core,
        // sched_prim.c:2495, 2811). Other CPUs' switches leave the record alone; it is cleared when the thread
        // leaves core 2, and a new wake-up meanwhile is not placed or bound there by the original.
        Kernel k;
        PolicySnapshot b = table(PolicyMode::Balanced);
        bindReady(k, b);
        call(k, 0, PsetE);
        k.setPset(PsetP, 0x08, 0x0b, 0);
        for (unsigned c = 0; c < PolicyCPUs; ++c)
            if (c != 2) offCore(k, c);
        CHECK(boundOf(k) == proc(2) && k.cpus[2].boundUsed == 1 && bindStats(k).pending == 1);
        offCore(k, 2);
        CHECK(boundOf(k) == 0 && bindStats(k).pending == 0 && bindStats(k).outlived == 0);
    }
}

void stockOffCoreDouble(uint64_t, int, uint64_t, int) {}
// #746: the callout is BigSurfPower's off-core client. The kext's offCoreClient, against this suite's kernel.
Kernel *clientKernel;
unsigned clientCalls;
bool clientUnregisters;
bsp::offcore::Block powerBlockDouble;
void clientDouble(uint64_t thread, int terminating, uint64_t, int) {
    ++clientCalls;
    hookOffCore(*clientKernel, thread, terminating != 0);
    // The control path unregisters while this CPU is inside the callout: the call ends normally.
    if (clientUnregisters) CHECK(bsp::offcore::unregisterClient(&powerBlockDouble, &clientDouble));
}
// BigSurfPower's offCoreEntry on CPU `cpu`.
void powerSwitch(Kernel &k, unsigned cpu, uint64_t thread = Thread) {
    k.cpuNumber = cpu;
    bsp::offcore::forward(powerBlockDouble, thread, 0, 1000, 1);
    k.cpuNumber = 0;
}

void bindArming() {
    using bsp::offcore::Block;
    powerBlockDouble = Block {bsp::offcore::Version, sizeof(Block), 0, nullptr};
    CHECK(armBindClient(false, &powerBlockDouble, &clientDouble) == BindArm::NotRequested && !powerBlockDouble.client);
    CHECK(armBindClient(true, nullptr, &clientDouble) == BindArm::NoPower);  // BigSurfPower absent or no bsp-link=1
    // BigSurfPower registered no table, or pmInitComplete has not run: refused, nothing stored.
    CHECK(armBindClient(true, &powerBlockDouble, &clientDouble) == BindArm::NotForwarding && !powerBlockDouble.client);
    powerBlockDouble.forwarding = 1;
    CHECK(armBindClient(true, &powerBlockDouble, &clientDouble) == BindArm::Armed && powerBlockDouble.client == &clientDouble);
    // A second registration, the same callout or another, is refused and leaves the first in place.
    CHECK(armBindClient(true, &powerBlockDouble, &clientDouble) == BindArm::Taken);
    CHECK(bsp::offcore::registerClient(&powerBlockDouble, &stockOffCoreDouble) == bsp::offcore::Reg::Taken);
    CHECK(powerBlockDouble.client == &clientDouble);
    CHECK(std::string(bindArmName(BindArm::Armed)) == "on (BigSurfPower off-core client)");

    // A bind made by H1 is cleared by BigSurfPower's forward of that thread's switch off its core.
    PolicySnapshot s = table(PolicyMode::Balanced);
    Kernel k;
    clientKernel = &k;
    clientCalls = 0;
    bindReady(k, s);
    CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == proc(2));
    powerSwitch(k, 3);                      // the thread's record is on CPU 2's list: nothing touched
    CHECK(clientCalls == 1 && boundOf(k) == proc(2));
    powerSwitch(k, 2);
    CHECK(clientCalls == 2 && boundOf(k) == 0);
    BindStats b = bindStats(k);
    CHECK(b.binds == 1 && b.clears[ClearEnforce] == 1 && b.outlived == 0 && b.pending == 0);

    // Unregistered with a call in flight: that call clears its bind; later switches no longer reach the callout.
    CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == proc(2));
    clientUnregisters = true;
    powerSwitch(k, 2);
    clientUnregisters = false;
    CHECK(clientCalls == 3 && boundOf(k) == 0 && !powerBlockDouble.client);
    powerSwitch(k, 2);
    CHECK(clientCalls == 3);
    b = bindStats(k);
    CHECK(b.binds == 2 && b.clears[ClearEnforce] == 2 && b.outlived == 0 && b.pending == 0);
    clientKernel = nullptr;
}

// Runtime dark standby (bsp::Link::standby != 0, #1041) keeps H1 (decide / enforcePlace) active on the published
// PolicySnapshot rules (Interactive -> Lion Cove P-cores with bindChosen skipped, Background/Utility -> Skymont LP
// E-cores without PassMode bypass), suppresses H2 forced leaves (retiring pre-standby leftThread/lastIpi) and H3
// cause_ast_check (0xde) IPIs (clearing spilledTo) while preserving all pset lock contracts, leaves InShadow
// untouched, and restores bindChosen, H2 and H3 immediately on wake.
void standbyPlacementAndIpiSuppression() {
    PolicySnapshot s = table(PolicyMode::Balanced);
    s.knobs.prevCore = 1;
    s.knobs.aboveUI = 1;
    s.kernelTask = 0x9999;

    bsp::Link peer {bsp::LinkVersion, sizeof(bsp::Link), nullptr, 0x0f, 0, {}, {}, 0};
    Kernel k;
    bindReady(k, s);
    k.link = &peer;
    k.setPset(PsetP, 0x0f, 0x0f, 0);
    k.setPset(PsetE, 0x20, 0xf0, 0);
    setIdle(k, 1);
    setIdle(k, 5);

    // Enter dark standby via peer Link::standby = 1.
    __atomic_store_n(&peer.standby, uint8_t(1), __ATOMIC_RELEASE);
    CHECK(bsp::linkStandby(&peer) && k.standby());

    // Interactive (aboveUI 79 and UI 47) from E start: H1 hands over to PsetP and places on P-core 1, while
    // bindChosen skips one-dispatch P-core binding (boundOf == 0, bindChecks == 0, boundStores == 0).
    for (const auto &ia : {std::pair<int, uint8_t>{79, PerfAboveUI}, std::pair<int, uint8_t>{47, PerfUI}}) {
        const uint64_t agreeBefore = k.cpus[0].out[InEnforce][unsigned(PClass::Interactive)].agree;
        k.setThread(ia.first, ia.first, 0x77);
        k.perfctl = ia.second;
        k.stock = proc(1);
        k.resetCounts();
        CHECK(call(k, 0, PsetE) == proc(1));
        CHECK((k.events == Events{"unlock E", "lock P", "orig P"}));
        CHECK(k.cpus[0].out[InEnforce][unsigned(PClass::Interactive)].agree == agreeBefore + 1);
        CHECK(k.cpus[0].pass[PassMode] == 0);
        CHECK(k.standbyLoads == 1 && boundOf(k) == 0 && k.bindChecks == 0 && k.boundStores == 0 && bindStats(k).binds == 0);
    }

    // prevCore displacement on aboveUI Interactive returns P-core hint directly and still skips bindChosen.
    k.setPset(PsetP, 0x04, 0x0f, 0);
    k.setRunning(1, Thread + 0x200);
    k.setCore(1, 31, PerfNonUI);
    k.setThread(79, 79, 0x78);
    k.perfctl = PerfAboveUI;
    k.resetCounts();
    CHECK(call(k, proc(1), PsetE) == proc(1));
    CHECK((k.events == Events{"unlock E", "lock P"}) && k.origCalls == 0);
    CHECK(k.standbyLoads == 1 && boundOf(k) == 0 && k.bindChecks == 0 && k.boundStores == 0);
    setIdle(k, 1);
    k.setPset(PsetP, 0x0f, 0x0f, 0);

    // Background (4, PerfBackground) and Utility (20, PerfUtility) from P start: steered to E-core 5 via PsetE;
    // Background Spill::Never pulls back to E when stock spills to P.
    for (const auto &bgUt : {std::pair<int, uint8_t>{4, PerfBackground}, std::pair<int, uint8_t>{20, PerfUtility}}) {
        const PClass cls = bgUt.first == 4 ? PClass::Background : PClass::Utility;
        const uint64_t agreeBefore = k.cpus[0].out[InEnforce][unsigned(cls)].agree;
        k.setThread(bgUt.first, bgUt.first, 0x79);
        k.perfctl = bgUt.second;
        k.stock = proc(5);
        k.resetCounts();
        CHECK(call(k, 0, PsetP) == proc(5));
        CHECK((k.events == Events{"unlock P", "lock E", "orig E"}));
        CHECK(k.cpus[0].out[InEnforce][unsigned(cls)].agree == agreeBefore + 1 && k.cpus[0].pass[PassMode] == 0);
        CHECK(k.standbyLoads == 1 && boundOf(k) == 0 && k.bindChecks == 0 && k.boundStores == 0);
    }
    k.setPset(PsetE, 0, 0xf0, 2);
    for (int c = 4; c < 8; ++c) k.setCore(c, 20, PerfUtility);
    k.setCore(6, 4, PerfBackground);
    k.setThread(4, 4, 0x7a);
    k.perfctl = PerfBackground;
    k.stock = proc(1);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(6) && k.cpus[0].pulledBack == 1);
    CHECK((k.events == Events{"unlock P", "lock E", "orig E", "unlock P", "lock E"}));
    k.setPset(PsetE, 0x20, 0xf0, 0);

    // Performance table during dark standby: Interactive -> P (unbound), Background -> E, Default/Utility -> stock.
    PolicySnapshot perf = table(PolicyMode::Performance);
    perf.knobs.aboveUI = 1;
    perf.kernelTask = 0x9999;
    k.snap = &perf;
    k.setThread(79, 79, 0x7b);
    k.perfctl = PerfAboveUI;
    k.stock = proc(1);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(1) && (k.events == Events{"unlock E", "lock P", "orig P"}));
    CHECK(boundOf(k) == 0 && k.bindChecks == 0 && k.boundStores == 0);
    k.setThread(4, 4, 0x7c);
    k.perfctl = PerfBackground;
    k.stock = proc(5);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(5) && (k.events == Events{"unlock P", "lock E", "orig E"}));
    k.setThread(20, 20, 0x7d);
    k.perfctl = PerfUtility;
    k.stock = proc(3);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(3) && (k.events == Events{"orig P"}) && k.standbyLoads == 0);

    // Kernel and real-time work keeps its stock destination in dark standby.
    k.setThread(80, 80, 0x7e);
    k.perfctl = PerfKernel;
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(3) && k.cpus[0].pass[PassClass] == 1 && k.standbyLoads == 0);
    k.taskKey = 0x9999;
    k.setThread(31, 31, 0x7f);
    k.perfctl = PerfNonUI;
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(3) && k.cpus[0].pass[PassClass] == 2 && k.standbyLoads == 0);
    k.taskKey = 0x1234;
    const PolicySnapshot saver = table(PolicyMode::Saver);
    k.snap = &saver;
    k.resetCounts();
    k.stock = proc(5);
    CHECK(call(k, 0, PsetP) == proc(5) && (k.events == Events{"unlock P", "lock E", "orig E"}));
    k.snap = &perf;

    const uint64_t passRtBefore = k.cpus[0].pass[PassRealtime];
    k.stock = proc(0);
    k.setThread(97, 97, 1);
    k.perfctl = PerfRealtime;
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(0) && k.standbyLoads == 0 && k.cpus[0].pass[PassRealtime] == passRtBefore + 1 &&
          (k.events == Events{"orig P"}));

    // A pre-standby H2 leftThread re-dispatched as standby begins places onto its preferred P cluster and records leaveLanded.
    k.cpus[0].leftThread = Thread;
    k.cpus[0].leftCluster = 0x0f;
    k.setThread(47, 47, 2);
    k.perfctl = PerfUI;
    k.stock = proc(1);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(1) && k.cpus[0].leftThread == 0 && k.cpus[0].leaveLanded == 1 &&
          (k.events == Events{"unlock E", "lock P", "orig P"}));

    // Interactive spill to E during standby sets spilledTo, and H3 in standby retires spilledTo without sending 0xde IPIs.
    k.setPset(PsetP, 0, 0x0f, 1);
    k.setPset(PsetE, 0x20, 0xf0, 0);
    k.stock = proc(5);
    k.cpuNumber = 1;
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(5) && k.cpus[1].spilledTo == 6);
    k.cpuNumber = 0;

    // H2 (hookAvoid) and H3 (hookBalance) in Enforce during standby: zero forced leaves, zero remote scans,
    // zero cause_ast_check (0xde) IPIs, pset lock contracts kept, pending leftThread/lastIpi/ipiLeft/spilledTo retired.
    k.setPset(PsetP, 0x0f, 0x0f, 0);
    k.setPset(PsetE, 0x10, 0xf0, 0);
    k.setThread(47, 47, 5);
    k.perfctl = PerfUI;
    k.cpus[5].leftThread = Thread;
    k.cpus[5].lastIpi = 900000;
    k.cpus[5].ipiLeft = 900000;
    k.resetCounts();
    CHECK(!avoid(k, 5));
    CHECK(k.loads == 0 && k.calls() == 1 && k.snapshotLoads == 0 && k.cpus[5].leftThread == 0 &&
          k.cpus[5].ipiLeft == 0 && k.cpus[5].ipiSeen == 900000 && k.cpus[5].avoidPass[AvoidMode] == 1);

    k.setCore(7, 47, PerfUI);
    CHECK(k.cpus[1].spilledTo == 6);
    k.resetCounts();
    CHECK(!balance(k, 1));
    CHECK(k.loads == 0 && k.calls() == 1 && k.astCalls == 0 && k.snapshotLoads == 0 &&
          k.cpus[1].spilledTo == 0 && k.cpus[1].balancePass[BalanceMode] == 1);

    // Shadow probation while display is asleep: InShadow ignores Link::standby across H1, H2, and H3 so
    // shadowDecisions count cleanly with shadowErrors == 0 and standbyLoads == 0 in H1.
    k.cpuNumber = 0;
    const uint64_t shadowBefore = k.cpus[0].decisions[InShadow];
    const uint64_t avoidShadowBefore = k.cpus[5].avoidDecisions[InShadow];
    const uint64_t balanceShadowBefore = k.cpus[1].balanceDecisions[InShadow];
    k.state = Enable::Shadow;
    k.stock = proc(2);
    k.resetCounts();
    CHECK(call(k, 0, PsetP) == proc(2) && k.standbyLoads == 0 && k.cpus[0].shadowErrors == 0 &&
          k.cpus[0].decisions[InShadow] == shadowBefore + 1);
    CHECK(!avoid(k, 5) && k.cpus[5].shadowErrors == 0 && k.cpus[5].avoidDecisions[InShadow] == avoidShadowBefore + 1);
    CHECK(!balance(k, 1) && k.astCalls == 0 && k.cpus[1].shadowErrors == 0 &&
          k.cpus[1].balanceDecisions[InShadow] == balanceShadowBefore + 1);
    k.state = Enable::Enforce;

    // Wake clears peer Link::standby = 0: Performance immediately restores bindChosen, H2 and H3.
    __atomic_store_n(&peer.standby, uint8_t(0), __ATOMIC_RELEASE);
    k.setPset(PsetP, 0x04, 0x0f, 0);
    setIdle(k, 2);
    k.setThread(79, 79, 6);
    k.perfctl = PerfAboveUI;
    k.stock = proc(2);
    k.resetCounts();
    CHECK(call(k, 0, PsetE) == proc(2) && boundOf(k) == proc(2) && k.boundStores == 1);
    CHECK((k.events == Events{"unlock E", "lock P", "orig P"}));
    offCore(k, 2);
    CHECK(boundOf(k) == 0);

    k.setThread(47, 47, 7);
    k.perfctl = PerfUI;
    k.clock = 100000000;
    CHECK(avoid(k, 5));
    k.setCore(7, 47, PerfUI);
    k.clock += 1000000;
    balance(k, 2);
    CHECK(k.astCalls == 1);
}

int main() {
    budgets();
    passThrough();
    comparison();
    traceDump();
    install();
    guardRecords();
    enable();
    thermalParking();
    hfiRanking();
    enforceBalanced();
    enforcePerformance();
    enforceSaver();
    saverMigration();
    saverSpillRace();
    saverLostSpill();
    saverAnyLeave();
    saverDequeue();
    hfiStandbyDequeue();
    enforceSwappedLayout();
    selfOff();
    lazyView();
    watchdogRead();
    channelFallback();
    leaveDecisions();
    leavePassThrough();
    balanceDecisions();
    migrationChain();
    interactiveIdleRetry();
    interactiveRequestNotHeld();
    interactiveRequestSpread();
    forwardedRequest();
    spilledToDispatching();
    spilledElsewhere();
    leftElsewhere();
    stage4SelfOff();
    stage4Budgets();
    routeSets();
    enforcePrevious();
    enforceAboveUi();
    linkMask();
    linkLookup();
    bindSetOnlyWhenOn();
    bindClearedAtOffCore();
    bindExitPaths();
    bindCoreUnavailable();
    bindArming();
    standbyPlacementAndIpiSuppression();
    printf("HookTests: %u checks passed\n", checks);
    return 0;
}
