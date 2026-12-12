// SPDX-License-Identifier: GPL-2.0-or-later
// Placement trace records, per-CPU rings and counters.
//
// Pure: no kernel header. A ring has one writer, the hook on the CPU it belongs to with interrupts off, so it
// needs no lock: the record is stored first and the write index published after it. The reader copies the
// ring between two reads of the index and keeps only records the writer cannot have overwritten meanwhile;
// loss is acceptable, blocking a hook is not. Counters are plain per-CPU increments summed by the reader.
#pragma once
#include <stdint.h>
#include "Policy.hpp"

namespace bss {
// Shadow: H1 computed the decision and returned the stock result. Its record's "last CPU" nibble
// holds the CPU the stock function chose and the "chosen CPU" nibble the policy's; TraceDisagree is set when
// the stock CPU is outside the cluster the policy would hand to the original.
enum class TraceKind : uint8_t { Place, Leave, Ipi, Shadow };
enum : uint8_t {
    TraceOverride = 1, TraceSpill = 2, TraceDisplace = 4, TraceHintKept = 8, TraceParked = 16, TraceQueued = 32,
    TraceDisagree = 64, TraceRetry = 128, TraceLoadUnpark = 128  // Place: queue threshold; Leave/Ipi: retry
};
constexpr uint8_t NoCPU = 0xf;

// 16 bytes: time (us, low 32 bits), thread id (low 32 bits of thread_tid), kind:2 class:3 mode:2, last CPU
// and chosen CPU (4 bits each, NoCPU for none), sched_pri, flags, hook time in TSC ticks.
struct TraceRecord {
    uint32_t timeUs, tid;
    uint8_t kindClassMode, cpus, schedPri, flags;
    uint32_t hookTicks;
};
static_assert(sizeof(TraceRecord) == 16, "TraceRecord layout");

inline uint8_t cpuNibble(int cpu) { return cpu >= 0 && cpu < int(NoCPU) ? uint8_t(cpu) : NoCPU; }
inline TraceRecord makeRecord(TraceKind kind, PClass cls, PolicyMode mode, int lastCpu, int chosenCpu, uint64_t tid,
                              int schedPri, uint8_t flags, uint64_t timeUs, uint32_t hookTicks) {
    return {uint32_t(timeUs), uint32_t(tid),
            uint8_t((uint8_t(kind) & 3) | (uint8_t(cls) & 7) << 2 | (uint8_t(mode) & 3) << 5),
            uint8_t(cpuNibble(lastCpu) | cpuNibble(chosenCpu) << 4), uint8_t(schedPri), flags, hookTicks};
}
inline TraceKind kindOf(const TraceRecord &r) { return TraceKind(r.kindClassMode & 3); }
inline PClass classOf(const TraceRecord &r) { return PClass(r.kindClassMode >> 2 & 7); }
inline PolicyMode modeOf(const TraceRecord &r) { return PolicyMode(r.kindClassMode >> 5 & 3); }
inline int lastCpuOf(const TraceRecord &r) { return (r.cpus & 0xf) == NoCPU ? -1 : r.cpus & 0xf; }
inline int chosenCpuOf(const TraceRecord &r) { return (r.cpus >> 4) == NoCPU ? -1 : r.cpus >> 4; }

constexpr uint32_t RingRecords = 4096;   // a power of two: sequence numbers wrap with the slot index
struct TraceRing {
    uint32_t write, reserved;            // sequence number of the next record
    TraceRecord record[RingRecords];
};

// Writer: the hook on the ring's own CPU, interrupts off.
inline void push(TraceRing &r, const TraceRecord &x) {
    const uint32_t w = r.write;
    r.record[w % RingRecords] = x;
    __atomic_store_n(&r.write, w + 1, __ATOMIC_RELEASE);
}

// Reader: before and after are the write index read before and after copying the ring. The writer may have
// stored sequences before..after-1 and be storing `after` while the copy ran, which overwrote the slots of
// sequences up to after + 1 - RingRecords. Returns the sequences [first, end) of the copy that are newer
// than `since` and intact, and how many newer ones were lost.
struct TraceRange { uint32_t first, end, lost; };
inline TraceRange readable(uint32_t since, uint32_t before, uint32_t after) {
    const uint32_t oldest = after + 1 - RingRecords;
    uint32_t first = since, lost = 0;
    if (int32_t(oldest - first) > 0) { lost = oldest - first; first = oldest; }
    if (int32_t(before - first) < 0) first = before;   // the whole range was overwritten during the copy
    return {first, before, lost};
}

struct Counters {
    uint32_t wake[RuleClasses + 1][WakeOutcomes];   // by PClass x WakeOutcome
    uint32_t leave[RuleClasses + 1][2];             // by PClass x (up, down)
    uint32_t ipi;
};
inline void countWake(Counters &c, PClass cls, WakeOutcome o) { ++c.wake[unsigned(cls)][unsigned(o)]; }
inline void countLeave(Counters &c, PClass cls, bool up) { ++c.leave[unsigned(cls)][up ? 0 : 1]; }
inline void sum(Counters &out, const Counters *perCpu, unsigned cpus) {
    out = Counters {};
    for (unsigned n = 0; n < cpus; ++n) {
        for (unsigned i = 0; i <= RuleClasses; ++i) {
            for (unsigned j = 0; j < WakeOutcomes; ++j) out.wake[i][j] += perCpu[n].wake[i][j];
            out.leave[i][0] += perCpu[n].leave[i][0];
            out.leave[i][1] += perCpu[n].leave[i][1];
        }
        out.ipi += perCpu[n].ipi;
    }
}
}  // namespace bss
