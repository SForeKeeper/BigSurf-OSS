// SPDX-License-Identifier: GPL-2.0-or-later
// The policy snapshot contains the supplied rules (PolicyInput), their validation,
// the policy and atomic HFI word the hooks read (PolicySnapshot, with the 64-slot task hash), the kext's
// built-in balanced snapshot, and the report the kext gives back (PolicyReport).
//
// Pure: no kernel header. Validation and building run in the kext's sysctl handler (thread context, under its
// lock); lookup() is the only part the hooks will call and is bounded to HashProbes probes.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "Policy.hpp"

namespace bss {
constexpr uint32_t PolicyInputVersion = 2;
constexpr unsigned MaxOverrides = 48;
constexpr unsigned HashSlots = 64, HashProbes = 4;
constexpr uint32_t MaxIntervalUs = 1000000;
constexpr Topology DefaultTopology {0x0f, 0xf0};   // P = CPUs 0-3, E = CPUs 4-7

// One owner override resolved by the daemon: the unique id survives exec, while the image version changes.
struct OverrideEntry { int32_t pid, idVersion; uint64_t uniqueId; Override value; uint8_t reserved[7]; };
static_assert(sizeof(OverrideEntry) == 24, "OverrideEntry layout");

// One complete, active BigSurfPowerHFI registry publication, indexed by logical CPU.
struct HfiTable { uint8_t perf[PolicyCPUs], eff[PolicyCPUs], active; };

// A hook reads this entire decision with one aligned x86_64 load. The status
// reader and the sole writer access the original byte pairs under the policy lock.
struct HfiPlacement {
    CpuOrder order;
    CpuMask unusable, excluded;
    uint8_t reserved[2];
};
static_assert(sizeof(HfiPlacement) == sizeof(uint64_t), "HFI placement must fit one atomic word");

inline bool hfiByte(const char *&p, uint8_t &out) {
    if (*p < '0' || *p > '9') return false;
    unsigned n = 0;
    do {
        n = 10 * n + unsigned(*p++ - '0');
        if (n > 255) return false;
    } while (*p >= '0' && *p <= '9');
    out = uint8_t(n);
    return true;
}

// BigSurfPower::reportHfi replaces a single registry string under engineLock.
// The reader retains that string through both columns and honors its lifecycle
// state because the producer keeps the last score bytes across suspend.
inline HfiTable hfiFromRegistry(const char *text) {
    HfiTable table {};
    if (!text || __builtin_strncmp(text, "state=active ", 13)) return table;
    const char *p = text + 12;
    while (*p && __builtin_strncmp(p, " cpu0=", 6)) ++p;
    for (unsigned cpu = 0; cpu < PolicyCPUs; ++cpu) {
        if (__builtin_strncmp(p, " cpu", 4) || p[4] != '0' + int(cpu) || p[5] != '=') return {};
        p += 6;
        if (!hfiByte(p, table.perf[cpu]) || *p++ != '/' || !hfiByte(p, table.eff[cpu])) return {};
    }
    table.active = 1;
    return table;
}

// Written by the daemon to kern.bigsurf_sched.policy. One mode's table: the daemon chooses the mode.
struct PolicyInput {
    uint32_t version, size;          // PolicyInputVersion, sizeof(PolicyInput)
    uint32_t generation;             // the daemon's counter, echoed in the report
    PolicyMode mode;
    uint8_t enabled;                 // 0: every hook passes through
    CpuMask parked;
    uint8_t unparkQueue;
    Rule rules[RuleClasses];
    uint32_t leaveMinUs, ipiMinUs;
    uint32_t overrideCount, reserved;
    OverrideEntry overrides[MaxOverrides];
};
static_assert(sizeof(PolicyInput) == 48 + 24 * MaxOverrides, "PolicyInput layout");

enum class InputError : uint8_t {
    None, Size, Version, Mode, Enabled, Rule, Topology, Parked, Unpark, Interval, Reserved, OverrideCount, Override,
    Duplicate
};
inline const char *inputErrorName(InputError e) {
    static const char *const names[] = {"none", "size", "version", "mode", "enabled", "rule", "topology", "parked",
                                        "unpark", "interval", "reserved", "override-count", "override", "duplicate"};
    return unsigned(e) < sizeof(names) / sizeof(names[0]) ? names[unsigned(e)] : "?";
}

inline bool validTopology(const Topology &t) { return t.p && t.e && !(t.p & t.e); }

inline InputError validateRules(const Rule *rules) {
    for (unsigned i = 0; i < RuleClasses; ++i) {
        const Rule &r = rules[i];
        if (uint8_t(r.prefer) > uint8_t(Prefer::E) || uint8_t(r.spill) > uint8_t(Spill::Never) || r.displace > 1 ||
            r.leave > 1)
            return InputError::Rule;
    }
    return InputError::None;
}

// A parked set may only name CPUs of the topology and must leave each cluster an unparked core.
inline InputError validateParked(CpuMask parked, const Topology &t) {
    if (parked & CpuMask(~(t.p | t.e))) return InputError::Parked;
    if (!(t.p & CpuMask(~parked)) || !(t.e & CpuMask(~parked))) return InputError::Parked;
    return InputError::None;
}

// Everything the kext checks before it builds a snapshot from daemon input. length is what the caller wrote.
inline InputError validateInput(const PolicyInput &in, size_t length, const Topology &t) {
    if (length != sizeof(PolicyInput) || in.size != sizeof(PolicyInput)) return InputError::Size;
    if (in.version != PolicyInputVersion) return InputError::Version;
    if (uint8_t(in.mode) >= ModeCount) return InputError::Mode;
    if (in.enabled > 1) return InputError::Enabled;
    InputError e = validateRules(in.rules);
    if (e != InputError::None) return e;
    if (!validTopology(t)) return InputError::Topology;
    e = validateParked(in.parked, t);
    if (e != InputError::None) return e;
    if (in.unparkQueue < 1 || in.unparkQueue > 64) return InputError::Unpark;
    if (in.leaveMinUs > MaxIntervalUs || in.ipiMinUs > MaxIntervalUs) return InputError::Interval;
    if (in.reserved) return InputError::Reserved;
    if (in.overrideCount > MaxOverrides) return InputError::OverrideCount;
    for (unsigned i = 0; i < in.overrideCount; ++i) {
        const OverrideEntry &o = in.overrides[i];
        if (o.pid <= 0 || o.uniqueId == 0 || (o.value != Override::Perf && o.value != Override::Eco))
            return InputError::Override;
        for (auto byte : o.reserved) if (byte) return InputError::Reserved;
        for (unsigned j = 0; j < i; ++j)
            if (in.overrides[j].pid == o.pid) return InputError::Duplicate;
    }
    return InputError::None;
}

enum class SnapshotSource : uint8_t { None, Builtin, Daemon };
struct TaskSlot { uint64_t key; Override value; };

// After publication only the aligned HFI word can change. key: the task pointer as an opaque value, never dereferenced.
struct PolicySnapshot {
    uint32_t generation;
    SnapshotSource source;
    PolicyMode mode;
    uint8_t enabled, layout;         // opaque layout identifier
    Topology topology;
    Knobs knobs;
    uint64_t hfiWord;
    uint32_t leaveMinUs, ipiMinUs;
    uint64_t kernelTask;             // kernel_task opaque pointer, always PASS even when base_pri <= 47
    Rule rules[RuleClasses];
    uint16_t overrides, stale, dropped;   // stored; pid gone or reused; no slot within HashProbes
    TaskSlot slot[HashSlots];
};

inline unsigned slotOf(uint64_t key) { return unsigned((key * UINT64_C(0x9e3779b97f4a7c15)) >> 58); }

// Called under the policy lock for a complete BigSurfPowerHFI publication.
// Compare rows off the scheduler path. Rank, soft parking and hard exclusion
// then become visible together, including when the active table is withdrawn.
inline void updateHfi(PolicySnapshot &s, const HfiTable &table) {
    HfiPlacement placement {};
    if (table.active) {
        placement.order.active = 1;
        const uint8_t *score = s.mode == PolicyMode::Saver ? table.eff : table.perf;
        for (unsigned cpu = 0; cpu < PolicyCPUs; ++cpu) {
            const CpuMask here = bit(int(cpu));
            if (!table.perf[cpu]) placement.unusable |= here;
            if (!table.perf[cpu] && !table.eff[cpu]) placement.excluded |= here;
            unsigned ordinal = 0;
            for (unsigned other = 0; other < PolicyCPUs; ++other)
                ordinal += score[other] < score[cpu];
            for (unsigned i = 0; i < 3; ++i)
                if (ordinal & (1u << i)) placement.order.plane[i] |= here;
        }
    }
    uint64_t word;
    __builtin_memcpy(&word, &placement, sizeof(word));
    __atomic_store_n(&s.hfiWord, word, __ATOMIC_RELEASE);
}

// At most HashProbes probes; slots are never removed, so an empty slot ends the search.
inline Override lookup(const PolicySnapshot &s, uint64_t key) {
    if (!key) return Override::Auto;
    const unsigned h = slotOf(key);
    for (unsigned i = 0; i < HashProbes; ++i) {
        const TaskSlot &e = s.slot[(h + i) % HashSlots];
        if (e.key == key) return e.value;
        if (!e.key) break;
    }
    return Override::Auto;
}

// Returns false when the key needs more than HashProbes probes; a key already present takes the new value.
inline bool insert(PolicySnapshot &s, uint64_t key, Override value) {
    const unsigned h = slotOf(key);
    for (unsigned i = 0; i < HashProbes; ++i) {
        TaskSlot &e = s.slot[(h + i) % HashSlots];
        if (!e.key || e.key == key) { e.key = key; e.value = value; return true; }
    }
    return false;
}

// mach_absolute_time ticks for a microsecond count; timebase as mach_timebase_info (ticks * numer / denom = ns).
inline uint64_t usToTicks(uint32_t us, uint32_t numer, uint32_t denom) {
    return numer ? uint64_t(us) * 1000 * denom / numer : uint64_t(us) * 1000;
}

inline void clear(PolicySnapshot &s) {
    uint8_t *p = reinterpret_cast<uint8_t *>(&s);
    for (size_t i = 0; i < sizeof(s); ++i) p[i] = 0;
}

inline void fill(PolicySnapshot &s, const Topology &t, uint8_t layout, PolicyMode mode, const Rule *rules,
                 CpuMask parked, uint8_t unparkQueue, uint32_t leaveUs, uint32_t ipiUs, uint32_t numer, uint32_t denom) {
    clear(s);
    s.mode = mode;
    s.enabled = 1;
    s.layout = layout;
    s.topology = t;
    s.knobs = {parked, unparkQueue, usToTicks(leaveUs, numer, denom), usToTicks(ipiUs, numer, denom), 0, 0};
    s.leaveMinUs = leaveUs;
    s.ipiMinUs = ipiUs;
    for (unsigned i = 0; i < RuleClasses; ++i) s.rules[i] = rules[i];
}

// The kext's own table: balanced, no overrides.
inline void builtinSnapshot(PolicySnapshot &s, const Topology &t, uint8_t layout, uint32_t numer, uint32_t denom) {
    const ModeTable &b = DefaultTables[unsigned(PolicyMode::Balanced)];
    fill(s, t, layout, PolicyMode::Balanced, b.rule, b.parked, DefaultUnparkQueue, DefaultLeaveMinUs, DefaultIpiMinUs,
         numer, denom);
    s.source = SnapshotSource::Builtin;
}

// Validates and builds. resolve returns the task key of the named executable image, or zero after exit, PID reuse or exec;
// such entries are counted as stale, not stored.
template <class Resolve>
InputError buildSnapshot(PolicySnapshot &s, const PolicyInput &in, size_t length, const Topology &t, uint8_t layout,
                         uint32_t numer, uint32_t denom, Resolve &resolve) {
    const InputError e = validateInput(in, length, t);
    if (e != InputError::None) return e;
    fill(s, t, layout, in.mode, in.rules, in.parked, in.unparkQueue, in.leaveMinUs, in.ipiMinUs, numer, denom);
    s.generation = in.generation;
    s.source = SnapshotSource::Daemon;
    s.enabled = in.enabled;
    for (unsigned i = 0; i < in.overrideCount; ++i) {
        const uint64_t key = resolve(in.overrides[i].pid, in.overrides[i].uniqueId, in.overrides[i].idVersion);
        if (!key) ++s.stale;
        else if (insert(s, key, in.overrides[i].value)) ++s.overrides;
        else ++s.dropped;
    }
    return InputError::None;
}

// Read from kern.bigsurf_sched.policy or returned at publication. acting reflects enforcement at that instant.
constexpr uint32_t PolicyReportVersion = 1;
struct PolicyReport {
    uint32_t version, generation;
    SnapshotSource source;
    PolicyMode mode;
    uint8_t enabled, layout;
    Topology topology;
    CpuMask parked;
    uint8_t unparkQueue;
    Rule rules[RuleClasses];
    uint32_t leaveMinUs, ipiMinUs;
    uint16_t overrides, stale, dropped;
    InputError lastError;            // of the last write; None when it was published
    uint8_t acting;
    uint32_t publications, rejections;
};

inline void report(PolicyReport &r, const PolicySnapshot &s) {
    r.version = PolicyReportVersion;
    r.generation = s.generation;
    r.source = s.source;
    r.mode = s.mode;
    r.enabled = s.enabled;
    r.layout = s.layout;
    r.topology = s.topology;
    r.parked = s.knobs.parked;
    r.unparkQueue = s.knobs.unparkQueue;
    for (unsigned i = 0; i < RuleClasses; ++i) r.rules[i] = s.rules[i];
    r.leaveMinUs = s.leaveMinUs;
    r.ipiMinUs = s.ipiMinUs;
    r.overrides = s.overrides;
    r.stale = s.stale;
    r.dropped = s.dropped;
}
}  // namespace bss
