// Pure decision logic of the stage-0 probe (#116): boot-argument, kernel-profile check and the layout verdict.
// Shared by BigSurfSched.cpp and the host tests; no kernel headers.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace bss {
constexpr unsigned MaxCPUs = 64;          // _processor_array: 0x200 bytes of pointers before the next symbol
constexpr unsigned MaxPsets = 64;         // _pset_array: 0x200 bytes of pointers before the next symbol
constexpr unsigned ExpectedCPUs = 8;      // 4 P + 4 E, no SMT
constexpr uint8_t CoreTypeAtom = 0x20;    // CPUID.1A EAX[31:24]
constexpr uint8_t CoreTypeCore = 0x40;
constexpr size_t UUIDLength = 37;         // "XXXXXXXX-...-XXXXXXXXXXXX" + NUL, as _kernel_uuid_string holds it

// One kernel address the probe relies on. name == nullptr: an unnamed function, found by address + slide.
struct Target { const char *name; uint64_t address; };
// Bytes the running kernel must hold at Targets[target].address + slide + offset.
struct Check { uint16_t target; uint16_t length; uint32_t offset; uint32_t byteIndex; };
// sched_dualq_dispatch slot that must point at Targets[target].
struct DispatchSlot { uint32_t offset; uint16_t target; };

// bigsurf-sched= : "0" does nothing and registers nothing; "observe" keeps the read-only probe and the
// policy channel and never routes H1; absent or "1" lets the patcher-load callback route H1 (stage 2).
// Unknown values fall back to observe and are reported.
enum class Mode : uint8_t { Off, Observe, Hook };
struct Argument { Mode mode; bool invalid; };
inline bool same(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return *a == *b;
}
inline Argument parseArgument(const char *value) {
    if (!value || same(value, "1")) return {Mode::Hook, false};
    if (same(value, "0")) return {Mode::Off, false};
    if (same(value, "observe")) return {Mode::Observe, false};
    return {Mode::Observe, true};
}

enum class ProfileResult : uint8_t { Ok, MissingSymbol, UUIDMismatch, SlideMismatch, BytesMismatch };
struct ProfileVerdict { ProfileResult result; unsigned target; uint32_t offset; uint64_t slide; };

inline const char *profileName(ProfileResult r) {
    switch (r) {
    case ProfileResult::Ok: return "ok";
    case ProfileResult::MissingSymbol: return "missing-symbol";
    case ProfileResult::UUIDMismatch: return "uuid-mismatch";
    case ProfileResult::SlideMismatch: return "slide-mismatch";
    case ProfileResult::BytesMismatch: return "bytes-mismatch";
    }
    return "?";
}

// Memory: bool equal(uint64_t address, const uint8_t *expected, size_t length). Called first for the UUID
// string only; code bytes are compared only once the UUID and a single slide for every named symbol hold,
// because the unnamed targets are located by that slide.
template <class Memory>
ProfileVerdict verifyProfile(const char *uuid, unsigned uuidTarget, const Target *targets, unsigned count,
                             const uint64_t *resolved, const Check *checks, unsigned checkCount, const uint8_t *bytes,
                             Memory &memory) {
    for (unsigned i = 0; i < count; ++i)
        if (targets[i].name && resolved[i] < UINT64_C(0xffff800000000000)) return {ProfileResult::MissingSymbol, i, 0, 0};
    if (!memory.equal(resolved[uuidTarget], reinterpret_cast<const uint8_t *>(uuid), UUIDLength))
        return {ProfileResult::UUIDMismatch, uuidTarget, 0, 0};
    const uint64_t slide = resolved[uuidTarget] - targets[uuidTarget].address;
    for (unsigned i = 0; i < count; ++i)
        if (targets[i].name && resolved[i] - targets[i].address != slide) return {ProfileResult::SlideMismatch, i, 0, slide};
    for (unsigned i = 0; i < checkCount; ++i) {
        const Check &c = checks[i];
        if (!memory.equal(targets[c.target].address + slide + c.offset, bytes + c.byteIndex, c.length))
            return {ProfileResult::BytesMismatch, c.target, c.offset, slide};
    }
    return {ProfileResult::Ok, 0, 0, slide};
}

// What the probe read for one populated pset_array slot. pset_array is indexed by pset_id, and on x86 the ids
// are not dense: cpu_topology_start increments sched_num_psets before it passes it to pset_create_smp, so the
// boot pset is id 0 and the second pset id 2 (KC ffffff80004c10c0-ffffff80004c10f9), and pset_init stores
// pset_array[pset_id] (ffffff8000384b80). slot: the pset_array index the pointer was read from.
struct PsetView { uint64_t address; uint8_t slot, id; int32_t online, low, hi, count; uint64_t cpuMask, recommended; };
struct CpuView {
    bool present;        // processor_array[c] != NULL and its fields were readable
    uint64_t pset;       // processor->processor_set
    int32_t cpuId;
    bool primarySelf, recommended;
    uint8_t coreType;    // CPUID.1A on the CPU whose cpu_number() == c; 0 if that CPU did not answer
};

enum class Layout : uint8_t { A, B, Other, Incomplete };
struct LayoutVerdict { Layout layout; const char *reason; uint64_t pMask, eMask; };

inline const char *layoutName(Layout l) {
    switch (l) {
    case Layout::A: return "A";
    case Layout::B: return "B";
    case Layout::Other: return "other";
    case Layout::Incomplete: return "incomplete";
    }
    return "?";
}

// Layout A: one pset holding all 8 CPUs. Layout B: two psets, one holding exactly the P cores and the other
// exactly the E cores. psets: the populated pset_array slots; numPsets: sched_num_psets, which must count them.
// A pset's cpu_bitmask must agree with the processors that name it. The core-type masks are complete before
// any pset verdict, so they never stop at the first CPU that fails a later test.
inline LayoutVerdict classifyLayout(const PsetView *psets, unsigned psetCount, unsigned numPsets, const CpuView *cpus,
                                    unsigned cpuCount) {
    uint64_t pMask = 0, eMask = 0;
    if (cpuCount != ExpectedCPUs) return {Layout::Other, "cpu count is not 8", 0, 0};
    for (unsigned c = 0; c < cpuCount; ++c) {
        const CpuView &cpu = cpus[c];
        if (!cpu.present) return {Layout::Incomplete, "processor_array entry missing", 0, 0};
        if (cpu.cpuId != int32_t(c)) return {Layout::Other, "cpu_id differs from processor_array index", 0, 0};
        if (cpu.coreType == CoreTypeCore) pMask |= UINT64_C(1) << c;
        else if (cpu.coreType == CoreTypeAtom) eMask |= UINT64_C(1) << c;
        else return {Layout::Incomplete, "core type missing", 0, 0};
    }
    if (psetCount == 0 || psetCount > MaxPsets) return {Layout::Incomplete, "no pset", pMask, eMask};
    if (psetCount != numPsets) return {Layout::Other, "sched_num_psets differs from the populated pset_array slots", pMask, eMask};
    for (unsigned p = 0; p < psetCount; ++p)
        if (psets[p].id != psets[p].slot) return {Layout::Other, "pset_id differs from its pset_array slot", pMask, eMask};
    uint64_t members[MaxPsets] = {};
    for (unsigned c = 0; c < cpuCount; ++c) {
        unsigned p = 0;
        while (p < psetCount && psets[p].address != cpus[c].pset) ++p;
        if (p == psetCount) return {Layout::Other, "processor_set not in pset_array", pMask, eMask};
        members[p] |= UINT64_C(1) << c;
    }
    for (unsigned p = 0; p < psetCount; ++p) {
        if (psets[p].cpuMask != members[p]) return {Layout::Other, "cpu_bitmask disagrees with processor_set", pMask, eMask};
        if (!members[p]) return {Layout::Other, "a pset holds no CPU", pMask, eMask};
    }
    if (psetCount == 1) return {Layout::A, "one pset holds all CPUs", pMask, eMask};
    if (psetCount == 2 && ((members[0] == pMask && members[1] == eMask) || (members[0] == eMask && members[1] == pMask)) &&
        pMask && eMask)
        return {Layout::B, "one P pset and one E pset", pMask, eMask};
    return {Layout::Other, psetCount == 2 ? "a pset mixes P and E cores" : "more than two psets", pMask, eMask};
}

// Package-scope RAPL energy MSRs read on demand by kern.bigsurf_sched.energy (#907).
// Linux drivers/powercap/intel_rapl_msr.c (rapl_msr_priv_intel, INTEL_LUNARLAKE_M -> rapl_defaults_core)
// and drivers/powercap/intel_rapl_common.c (ENERGY_STATUS_MASK, rapl_check_domain, rapl_default_check_unit):
//  - MSR_RAPL_POWER_UNIT 0x606 holds the energy unit in bits 12:8, shared by the package, PP0, PP1 and
//    platform counters on client parts (rapl_defaults_core leaves psys_domain_energy_unit 0).
//  - MSR_PKG_ENERGY_STATUS 0x611, MSR_PP0_ENERGY_STATUS 0x639 (cores), MSR_PP1_ENERGY_STATUS 0x641 (GT) and
//    MSR_PLATFORM_ENERGY_STATUS 0x64d (PSys) are 32-bit wrapping counters in bits 31:0 (ENERGY_STATUS_MASK;
//    Intel SDM vol. 4 64DH places a timestamp in bits 63:32).
//  - rapl_check_domain drops a domain whose counter read faults or returns 0 in bits 31:0.
// Deliberate differences from Linux:
//  - Linux probes domains once at load (rapl_detect_domains) and reads on the package's lead CPU; here all
//    CPUs belong to one package (intel_rapl_msr.c rapl_msr_read_raw) and energySysctl carries no persistent
//    domain state, so each read samples the three optional domains on the calling CPU and keeps those whose
//    rdmsr_carefully succeeds and whose bits 31:0 are non-zero.
//  - ok requires fault-free reads of 0x606 and 0x611; user-space consumers read ESU from 0x606 bits 12:8 and
//    accumulate 32-bit wraps.
constexpr unsigned EnergyDomainCount = 3;
constexpr uint32_t RaplUnitMsr = 0x606;
constexpr uint32_t PackageEnergyMsr = 0x611;
constexpr uint32_t EnergyDomainMsrs[EnergyDomainCount] = {
    0x639,  // MSR_PP0_ENERGY_STATUS: cores
    0x641,  // MSR_PP1_ENERGY_STATUS: graphics
    0x64d,  // MSR_PLATFORM_ENERGY_STATUS: PSys (board power delivery, when wired)
};

struct EnergySample {
    bool ok;                             // 0x606 and 0x611 both read without #GP
    uint64_t unit;                       // MSR 0x606 raw
    uint32_t pkg;                        // MSR 0x611 bits 31:0
    uint8_t domainMask;                  // bit i set when EnergyDomainMsrs[i] read without #GP and bits 31:0 != 0
    uint32_t domain[EnergyDomainCount];  // EnergyDomainMsrs[i] bits 31:0 when bit i is set, else 0
};

// Reader: bool read(uint32_t msr, uint64_t &value), fault-safe (rdmsr_carefully). Stops immediately when
// 0x606 or 0x611 faults; otherwise reads the three optional domains in EnergyDomainMsrs order.
template <class Reader>
EnergySample readEnergy(Reader &reader) {
    EnergySample s = {};
    uint64_t raw = 0;
    if (!reader.read(RaplUnitMsr, s.unit) || !reader.read(PackageEnergyMsr, raw)) return s;
    s.ok = true;
    s.pkg = uint32_t(raw);
    for (unsigned i = 0; i < EnergyDomainCount; ++i) {
        if (reader.read(EnergyDomainMsrs[i], raw) && uint32_t(raw) != 0) {
            s.domainMask |= uint8_t(1u << i);
            s.domain[i] = uint32_t(raw);
        }
    }
    return s;
}
}  // namespace bss
