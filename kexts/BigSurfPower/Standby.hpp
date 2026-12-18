#pragma once
#include <stdint.h>
#include <stddef.h>
#include "BigSurfXeStandbyABI.h"
#include "PmtRequirements.hpp"

// The runtime standby controller owns interval identity, legal transitions and the terminal report. The kext calls it
// only under its IOCommandGate; the type deliberately has no lock of its own, so timer and sysctl paths cannot create
// a second serialization domain. Hardware snapshots are inputs: this layer never changes display, CPU or device power.
namespace bsp { namespace standby {

constexpr unsigned PackageResidencies = 3;
constexpr uint32_t PackageResidencyMSR[PackageResidencies] {0x60d, 0x3f9, 0x632};  // PC2, PC6, PC10
constexpr unsigned StandbyCPUs = 8;
constexpr unsigned BlockerCount = 105;
constexpr unsigned LpmStatusWords = 14;
constexpr unsigned LtrWords = 30;  // S0ix.hpp LtrRegisters

// Bus-0 PCI functions sampled at entry (after unbound/peer D3 parking) and exit (before restore) so the standby
// report directly shows every Lunar Lake SoC endpoint's PMCSR D-state across the dark interval (#1052).
struct PciFunctionId {
    uint8_t device;
    uint8_t function;
};
constexpr unsigned StandbyPciFunctions = 22;
constexpr PciFunctionId StandbyPciBdf[StandbyPciFunctions] = {
    {0x02, 0},  // GFX0  Xe GPU
    {0x05, 0},  // IPU0  IPU
    {0x07, 0},  // TRP0  Thunderbolt PCIe root port 0
    {0x07, 1},  // TRP1  Thunderbolt PCIe root port 1
    {0x0a, 0},  // VSEC  PMT telemetry
    {0x0b, 0},  // NPU0  NPU
    {0x0d, 0},  // TXHC  Type-C xHCI
    {0x0d, 2},  // TDM0  Thunderbolt/USB4 NHI 0
    {0x10, 0},  // THC0  Touch Host Controller 0
    {0x10, 1},  // THC1  Touch Host Controller 1
    {0x13, 0},  // OSE0  OSSE
    {0x14, 0},  // XHCI  PCH xHCI
    {0x14, 3},  // CNVW  CNVi Wi-Fi
    {0x14, 7},  // BTPC  CNVi Bluetooth
    {0x15, 0},  // I2C0  LPSS I2C0
    {0x15, 3},  // I2C3  LPSS I2C3
    {0x16, 0},  // HECI  CSME HECI1
    {0x19, 0},  // I2C4  LPSS I2C4 touchscreen/pen
    {0x19, 1},  // I2C5  LPSS I2C5
    {0x1c, 0},  // RP01  SPA NVMe root port
    {0x1e, 0},  // UA00  LPSS UART0 SAM
    {0x1f, 3},  // HDAS  ACE audio
};
constexpr int standbyPciSlot(uint8_t bus, uint8_t device, uint8_t function) {
    if (bus != 0) return -1;
    for (unsigned i = 0; i < StandbyPciFunctions; ++i)
        if (StandbyPciBdf[i].device == device && StandbyPciBdf[i].function == function) return int(i);
    return -1;
}
// The RAPL energy counters read beside the package's (MSR_PKG_ENERGY_STATUS 0x611), in report order. Linux
// drivers/powercap/intel_rapl_msr.c lists them for every client processor, Lunar Lake included
// (rapl_defaults_core), and rapl_check_domain keeps a domain only when its counter reads without a fault and
// is not 0. The package counter covers PP0 and PP1; the platform counter covers the package.
constexpr unsigned EnergyDomains = 3;
constexpr uint32_t EnergyDomainMSR[EnergyDomains] = {
    0x639,  // MSR_PP0_ENERGY_STATUS: the cores
    0x641,  // MSR_PP1_ENERGY_STATUS: the graphics
    0x64d,  // MSR_PLATFORM_ENERGY_STATUS (psys): what the board's power delivery feeds, if the board wires it
};
// The package's C0 residency counters Linux turbostat reads on Lunar Lake beside the package C-state ones
// (has_ext_cst_msrs; its Totl%C0, Any%C0, GFX%C0 and CPUGFX% columns), in report order. They count at the same
// rate as the C-state residency counters. While any core is in C0 the package is in C0 whatever the others do.
constexpr unsigned PackageC0Counters = 4;
constexpr uint32_t PackageC0MSR[PackageC0Counters] = {
    0x658,  // MSR_PKG_WEIGHTED_CORE_C0_RES: summed over the cores, so it can exceed the elapsed count
    0x659,  // MSR_PKG_ANY_CORE_C0_RES: at least one core in C0
    0x65a,  // MSR_PKG_ANY_GFXE_C0_RES: the graphics engine out of RC6
    0x65b,  // MSR_PKG_BOTH_CORE_GFXE_C0_RES: a core in C0 and the graphics engine out of RC6 at once
};
constexpr const char *PackageC0Name[PackageC0Counters] = {"wtd_core", "any_core", "any_gfx", "core_and_gfx"};

// Both the live sysctl and standby sample these package-wide MSRs on the calling CPU.
// As in turbostat's get_counters, a faulted MSR contributes no reading. The validity
// mask keeps it distinct from a counter that spent the whole interval at zero.
template<class Io, unsigned N>
uint8_t readPackageCounters(Io &io, const uint32_t (&msrs)[N], uint64_t (&ticks)[N]) {
    uint8_t valid = 0;
    static_assert(N <= 8, "one validity bit per counter");
    for (unsigned i = 0; i < N; ++i)
        if (io.read(msrs[i], ticks[i])) valid |= uint8_t(1U << i);
    return valid;
}

// Interrupt vectors pending when an idle wait ended, grouped. XNU places its local APIC vectors at
// LAPIC_DEFAULT_INTERRUPT_BASE 0xd0 plus an offset (osfmk/i386/lapic.h: timer 0xd, interprocessor 0xe,
// PM 0x7, kick 0x6); it uses another base only when the firmware left the local APIC disabled. Vectors below
// the base are device interrupts (IOAPIC pins and MSI).
constexpr unsigned WakeVectors = 256;
constexpr unsigned LapicVectorBase = 0xd0;
enum WakeClass : unsigned { WakeTimer, WakeSignal, WakeDevice, WakeOther, WakeClasses };
constexpr WakeClass wakeClass(unsigned vector) {
    return vector < LapicVectorBase ? WakeDevice :
           vector == LapicVectorBase + 0xd ? WakeTimer :
           (vector == LapicVectorBase + 0xe || vector == LapicVectorBase + 0x7 || vector == LapicVectorBase + 0x6)
               ? WakeSignal : WakeOther;
}
constexpr uint32_t FirstBlocker = 0x2004;
constexpr uint32_t LastBlocker = 0x21a8;
constexpr uint32_t GpioCom5SecondSlot = 0x20fc;
constexpr uint64_t SlpS0StepUS = 122;
constexpr uint64_t MaxIntervalMS = 600000;  // the longest interval `arm` accepts
// No bound: Policy::maxIntervalNS under the everyday policy, and the deadline of an interval begun under it.
constexpr uint64_t UnboundedNS = UINT64_MAX;

enum class State : uint8_t { Active, Entering, Standby, Exiting };
enum class Trigger : uint8_t { Explicit, Display, Clamshell, PowerKey, Timeout, Cancel, Failure, Inactive };
enum class WakeCause : uint8_t { None, Explicit, Display, Clamshell, PowerKey, Timeout, Cancel, Failure };
enum class Outcome : uint8_t { None, Completed, TimedOut, Cancelled, Failed, Disarmed };
enum class Failure : uint8_t { None, Snapshot, RuntimeDeep, Lifecycle, Drain, Timer, Publish,
                               XeDisplayOff, XeSnapshot, XeDisplayOn, PepdEntry, PepdExit };
enum class Result : uint8_t { Accepted, Completed, Aborted, Disarmed, TriggerDisabled, Duplicate, Illegal, Stale };

constexpr uint32_t triggerBit(Trigger trigger) {
    return trigger == Trigger::Display ? 1U : trigger == Trigger::Clamshell ? 2U :
           trigger == Trigger::PowerKey ? 4U : 0U;
}

constexpr uint32_t blockerOffset(unsigned index) {
    uint32_t offset = FirstBlocker;
    for (unsigned i = 0; i < index && offset <= LastBlocker; ++i) {
        offset += 4;
        if (offset == GpioCom5SecondSlot) offset += 4;
    }
    return offset;
}
static_assert(blockerOffset(BlockerCount - 1) == LastBlocker, "Lunar Lake blocker order");

struct Observation {
    int32_t displayState {};
    uint32_t powerKeyCount {};
    bool displayValid {}, displayOn {};
    bool clamshellValid {}, clamshellClosed {};
    bool powerKeyValid {}, powerKeyCapable {};
};

// BigSurfXe publishes one generation per display resume. A first-flip value belongs to this interval only when the
// generation advances between the two snapshots; this excludes a stale flip left by an earlier system resume.
struct FlipPublication {
    uint64_t microseconds {};
    uint32_t generation {};
    int32_t rc {};
    bool valid {}, published {};
};

// MSR_PKG_CST_CONFIG_CONTROL (0xe2) auto-demotion and undemotion bits:
//   bit 25  NHM_C3_AUTO_DEMOTE / ATM_LNC_C6_AUTO_DEMOTE (Linux arch/x86/include/asm/msr-index.h)
//   bit 26  NHM_C1_AUTO_DEMOTE
//   bit 27  SNB_C3_AUTO_UNDEMOTE
//   bit 28  SNB_C1_AUTO_UNDEMOTE
//   bit 29  PKG_C_STATE_DEMOTE (Intel SDM vol. 4, MSR_PKG_CST_CONFIG_CONTROL)
//   bit 30  PKG_C_STATE_UNDEMOTE
// Bit 15 (CFG_LOCK) locks bits 15:0 until reset and leaves bits 30:25 writable.
//
// Linux intel_idle (drivers/idle/intel_idle.c: intel_idle_ids, auto_demotion_disable, intel_c1_demotion_toggle)
// has no native Lunar Lake table, so Lunar Lake falls back to ACPI _CST with auto_demotion_disable_flags = 0 and
// leaves firmware's 0xe2 value (0x74008008 on Surface Lunar Lake) in place; s2idle freezes user space and timers,
// keeping idle windows long enough that hardware demotion does not trap cores in C1. Runtime standby runs with
// macOS live (~250-450 wakes/s on the Skymont LP E-cores), where bits 26 and 28..30 demote MWAIT 0x60 (C10)
// requests to C1 and keep CPU_C10_REQ_STS unmet (#1041). Clearing bits 30:25 only across the dark interval and
// restoring each modified CPU's saved value on exit or abort preserves firmware's active-session settings while
// the display is lit.
constexpr uint32_t PkgCstConfigControlMSR = 0xe2;
constexpr uint64_t CstDemoteMask = UINT64_C(0x7e000000);

// MSR_UNCORE_RATIO_LIMIT (0x620) die/package uncore frequency bounds in 100 MHz units:
//   bits  6:0  UNCORE_MAX_RATIO_MASK (Linux drivers/platform/x86/intel/uncore-frequency/uncore-frequency.c)
//   bits 14:8  UNCORE_MIN_RATIO_MASK
// Linux matches INTEL_LUNARLAKE_M in intel_uncore_cpu_ids (uncore_read_control_freq, uncore_write_control_freq,
// uncore_pm_notify) and leaves 0x620 unchanged across s2idle because frozen tasks stop ring/fabric traffic. Runtime
// dark standby runs with macOS background daemons live on Lunar Lake 0xb06d1 (25G241, firmware 0x42c = 400..4400 MHz),
// where short wake bursts otherwise scale uncore/fabric up toward 4.4 GHz turbo. Clamping bits 6:0 to
// max(minRatio, UncoreStandbyMaxRatio) (800 MHz, matching Lunar Lake's Vmin efficiency floor alongside GT0 fused
// RPe = 800 MHz) when minRatio > 0 and targetMax < maxRatio caps fabric voltage/frequency 5.5x below 4.4 GHz turbo
// without failing standby on #GP or pre-clamped firmware values; not minRatio (0x04 = 400 MHz), because a 400 MHz
// ring/LLC/fabric ceiling stretches LLC/fabric drain during PC0 -> PC2 -> PC10 transitions and holds the package in
// PC2 (#1041).
constexpr uint32_t UncoreRatioLimitMSR = 0x620;
constexpr uint64_t UncoreMaxRatioMask = UINT64_C(0x7f);
constexpr unsigned UncoreMinRatioShift = 8;
constexpr uint64_t UncoreStandbyMaxRatio = UINT64_C(8);
constexpr uint32_t LunarLakeSignature = 0xb06d1;

// MSR_IA32_ENERGY_PERF_BIAS (0x1b0) per-CPU energy-efficiency bias (arch/x86/include/asm/msr-index.h
// ENERGY_PERF_BIAS_POWERSAVE = 15; arch/x86/include/asm/cpufeatures.h X86_FEATURE_EPB = CPUID.06H:ECX[3], captured
// in CPU::perfFeatures). Linux preserves per-CPU EPB across offline/suspend while user policy owns the bias; on macOS
// (25G241) without XCPM, holding bits 3:0 at 15 across the dark interval on every online CPU advertising EPB biases
// Pcode efficiency heuristics toward power saving alongside StandbyRow EPP 192 (#1041).
constexpr uint32_t EnergyPerfBiasMSR = 0x1b0;
constexpr uint64_t EnergyPerfBiasMask = UINT64_C(0xf);
constexpr uint64_t EnergyPerfBiasPowersave = UINT64_C(15);
constexpr uint32_t CpuPerfFeatureEpb = 1U << 3;

constexpr unsigned popcount8(uint8_t mask) {
    unsigned count = 0;
    for (unsigned i = 0; i < 8; ++i) count += (mask >> i) & 1U;
    return count;
}

// Report summary of one interval's 0xe2 auto-demotion hold and restore, recorded when the hold is released.
struct CstDemoteSummary {
    uint64_t cpu0Saved {}, cpu0Held {};
    uint64_t cpu4Saved {}, cpu4Held {};
    uint8_t validMask {};     // CPUs where entry read and, if written, post-write readback succeeded
    uint8_t wroteMask {};     // CPUs whose saved value had CstDemoteMask bits set and whose clear write succeeded
    uint8_t clearedMask {};   // CPUs in validMask whose held value has all CstDemoteMask bits clear
    uint8_t restoredMask {};  // CPUs in wroteMask whose exit restore write succeeded
    uint8_t faultMask {};     // CPUs where entry read, clear write, readback or restore write faulted
    bool active {};           // a hold was taken for this interval
};

// Report summary of one interval's package MSR_UNCORE_RATIO_LIMIT (0x620) standby ceiling clamp and restore (#1041).
struct UncoreLimitSummary {
    uint64_t saved {}, held {};
    bool active {};
    bool readOk {};
    bool wrote {};
    bool restored {};
    bool fault {};
};

// Report summary of one interval's per-CPU MSR_IA32_ENERGY_PERF_BIAS (0x1b0) powersave hold and restore (#1041).
struct StandbyEpbSummary {
    uint64_t cpu0Saved {}, cpu0Held {};
    uint64_t cpu4Saved {}, cpu4Held {};
    uint8_t validMask {};     // CPUs where entry read and, if written, post-write readback succeeded
    uint8_t wroteMask {};     // CPUs whose saved[3:0] != 15 and whose powersave write succeeded
    uint8_t restoredMask {};  // CPUs in wroteMask whose exit restore write succeeded
    uint8_t faultMask {};     // CPUs where entry read, powersave write, readback or restore write faulted
    bool active {};           // a hold was taken for this interval
};

enum class StandbyHwpMode : uint8_t {
    Off = 0,
    Performance = 1,
    Balanced = 2,
    Saver = 3,
    Static = 4,
    Stopped = 5,
    Standby = 6,
};

inline const char *standbyHwpModeName(StandbyHwpMode mode) {
    switch (mode) {
        case StandbyHwpMode::Off: return "off";
        case StandbyHwpMode::Performance: return "performance";
        case StandbyHwpMode::Balanced: return "balanced";
        case StandbyHwpMode::Saver: return "saver";
        case StandbyHwpMode::Static: return "static";
        case StandbyHwpMode::Stopped: return "stopped";
        case StandbyHwpMode::Standby: return "standby";
    }
    return "invalid";
}

// Report summary of one interval's HWP StandbyRow transition and wake restore (#1041).
struct StandbyHwpSummary {
    uint64_t cpu0Written {}, cpu4Written {};
    StandbyHwpMode preMode {StandbyHwpMode::Off};
    StandbyHwpMode standbyMode {StandbyHwpMode::Off};
    StandbyHwpMode restoredMode {StandbyHwpMode::Off};
    bool applied {};
};

// Report summary of -bsp-telemetry suppression across the interval (#1041).
struct TelemetryPauseSummary {
    uint32_t skippedSamples {};
    bool paused {};
};

// Counter units follow their hardware sources: the residency MSRs count at a constant rate that Linux turbostat
// takes as the base frequency (MSR_PLATFORM_INFO bits 15:8 x 100 MHz) and scales the TSC to; SLP_S0 is 122 us per
// tick; blocker and RAPL energy registers are wrapping 32-bit counters; LPM live values are raw PMC status DWORDs.
struct Snapshot {
    uint64_t timeNS {};
    uint64_t package[PackageResidencies] {};
    uint64_t coreC6[StandbyCPUs] {}, coreC7[StandbyCPUs] {};
    uint64_t energyUnit {};
    uint32_t slpS0Ticks {};
    uint32_t blockers[BlockerCount] {};
    uint32_t lpmLatchMode {};
    uint32_t lpmLatched[LpmStatusWords] {};
    uint32_t lpmLive[LpmStatusWords] {};
    uint16_t pciPmcsr[StandbyPciFunctions] {};
    uint8_t pciPmcsrKind[StandbyPciFunctions] {};  // UnboundD3.hpp PciPmcsrKind
    bool pciPmcsrValid {};
    // The PMC's latency tolerance registers in S0ix.hpp LtrOffset order, and LTR_IGN. The entry sample is taken
    // before the interval's LTR hold and the exit sample before its release (StandbyB2.hpp), so ltrIgnore reads
    // the running system's value at the entry and the held value at the exit.
    uint32_t ltr[LtrWords] {};
    uint32_t ltrIgnore {};
    uint32_t packageEnergy {}, coreValidMask {};
    // The counters of EnergyDomainMSR, bits 31:0, in energyUnit's unit (rapl_get_domain_unit: a client
    // processor has no per-domain unit). Bit i of domainEnergyRead: counter i was read without a fault.
    uint32_t domainEnergy[EnergyDomains] {};
    uint8_t domainEnergyRead {};
    // Per CPU since boot, from BigSurfPower's idle callback: idle entries, those that asked for a state deeper
    // than C1 (an MWAIT hint from the firmware's _CST), and the time spent inside the callback in nanoseconds.
    // An idle entry ends at an interrupt, so the entries of an interval are that CPU's wake-ups in it.
    uint64_t idleCalls[StandbyCPUs] {}, deepCalls[StandbyCPUs] {}, idleNS[StandbyCPUs] {};
    // The same entries by what they asked for: C1 (MWAIT hint 0), the firmware's C10 row (hint 0x60), and those
    // that found no timer armed on the CPU, which the standby sends to the C10 row. Entries that asked for
    // the firmware's middle row are deepCalls - c10Calls; entries that did not wait at all, because an
    // interrupt was already pending, are idleCalls - c1Calls - deepCalls.
    uint64_t c1Calls[StandbyCPUs] {}, c10Calls[StandbyCPUs] {}, untimedCalls[StandbyCPUs] {};
    // Per CPU, read on that CPU beside coreC6 and coreC7 (the thread counters of Linux turbostat's Lunar Lake
    // list): the TSC, IA32_MPERF (0xe7), which counts while the CPU is in C0, and MSR_CORE_C1_RES (0x660), which
    // counts while it is in C1 or C1E. Bit i of threadValidMask: CPU i read both MSRs without a fault. Over an
    // interval mperf + C1 + C6 + C7 is the elapsed count, so the four deltas say where a CPU's idle time went.
    // coreC6 of an E-core counts C6 and every deeper core state (turbostat subtracts C7 from it there).
    uint64_t tsc[StandbyCPUs] {}, mperf[StandbyCPUs] {}, coreC1[StandbyCPUs] {};
    uint32_t threadValidMask {};
    uint8_t cpuType[StandbyCPUs] {};  // CPUID.1AH:EAX[31:24]: 0x20 an E-core, 0x40 a P-core
    // PackageC0MSR's counters with the TSC of the CPU that read them; bit i of packageC0Read: counter i was read
    // without a fault. platformInfo is MSR_PLATFORM_INFO (0xce): bits 15:8 times 100 MHz is the rate the
    // residency counters and MPERF count at, which turbostat scales the TSC by (tsc_tweak).
    uint64_t packageC0[PackageC0Counters] {}, packageTsc {}, platformInfo {};
    uint8_t packageC0Read {};
    bool platformInfoValid {};
    // Vectors pending in the local APIC when an idle wait of the standby ended, since boot: wakeVector summed
    // over the CPUs, wakeCpu per CPU by WakeClass. They move only while the standby admits C10 requests.
    // wakeValid: the kernel offers the reading (addWakes).
    uint32_t wakeVector[WakeVectors] {};
    uint32_t wakeCpu[StandbyCPUs][WakeClasses] {};
    bool wakeValid {};
    bool packageValid {}, slpS0Valid {}, blockersValid {}, lpmLatchedValid {}, lpmLiveValid {}, energyValid {}, ltrValid {};
    pmt::IntervalState pmt {};
    uint32_t lpmTicks[pmt::Modes] {};
    // Stored on the terminal sample. Bit positions follow S0ixFirmware.hpp DsmPairs.
    uint32_t pepdAttempted {}, pepdPending {};
    int32_t pepdEntryRc {}, pepdExitRc {};
    bsxe_standby_snapshot xeBefore {}, xeAfter {};
    // The BigSurfXe display call made at this boundary (BigSurfXeStandbyABI.h): its snapshots and results.
    int32_t xeRc {};
    uint32_t xeTransitioned {};
    int32_t xeRecoveryRc {};
    int32_t xeGtRc {};  // the call's GT step: the GT let into RC6 at the entry, put back at the exit
    uint32_t xeHeadsChanged {}, xeHeadsHeld {};
    uint32_t xeHeadsAsleep {};  // entry: heads macOS display sleep kept dark through their framebuffers
    uint32_t xeGtReleased {};   // the GT was in the standby's state, or owed its return, when the call ended
    Observation observation {};
    FlipPublication flip {};
    CstDemoteSummary cstDemote {};
    StandbyHwpSummary standbyHwp {};
    TelemetryPauseSummary telemetryPause {};
    UncoreLimitSummary uncoreLimit {};
    StandbyEpbSummary standbyEpb {};
};

// A value-initialized T in constant storage, for resetting a large object where it stands: `object = initial<T>()`.
// Not `object = T {}`: that builds the value on the stack first, and the kext's compile (Apple clang 21, -O2,
// -fno-builtin) keeps the temporary, which for a Snapshot or a Report is 2.6 or 7 KiB of a 16 KiB kernel stack.
template <class T> inline const T &initial() {
    static constexpr T value {};
    return value;
}

// Per-CPU MSR_PKG_CST_CONFIG_CONTROL (0xe2) auto-demotion hold state across a standby interval; the caller holds
// standbyGate around holdCstDemote and releaseCstDemote, and runs the per-CPU helpers in an all-CPU rendezvous
// with interrupts disabled.
//
// Entry splits saving from clearing into two rendezvous passes because 0xe2 combines core/module-scoped auto-demote
// bits (28:25, shared across the four Skymont LP E-cores) with package-scoped demote bits (30:29): reading all
// CPUs before any CPU writes prevents an earlier CPU's clear from making a peer CPU save an already-cleared value
// and clobber the restore on exit. Restore writes only CPUs in wroteMask, leaving untouched CPUs and faulted reads
// alone.
struct CstDemoteHold {
    uint64_t saved[StandbyCPUs] {};
    uint64_t held[StandbyCPUs] {};
    uint32_t savedMask {};
    uint32_t validMask {};
    uint32_t wroteMask {};
    uint32_t clearedMask {};
    uint32_t restoredMask {};
    uint32_t faultMask {};
    bool active {};
};

template <class Io>
inline void saveCstDemoteCpu(CstDemoteHold &hold, unsigned cpu, Io &io) {
    if (cpu >= StandbyCPUs) return;
    const uint32_t bit = 1U << cpu;
    uint64_t saved = 0;
    if (!io.read(PkgCstConfigControlMSR, saved)) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    hold.saved[cpu] = saved;
    __atomic_fetch_or(&hold.savedMask, bit, __ATOMIC_RELEASE);
    if ((saved & CstDemoteMask) == 0) {
        hold.held[cpu] = saved;
        __atomic_fetch_or(&hold.validMask, bit, __ATOMIC_RELEASE);
        __atomic_fetch_or(&hold.clearedMask, bit, __ATOMIC_RELEASE);
    }
}

template <class Io>
inline void applyCstDemoteCpu(CstDemoteHold &hold, unsigned cpu, Io &io) {
    if (cpu >= StandbyCPUs) return;
    const uint32_t bit = 1U << cpu;
    if (!(__atomic_load_n(&hold.savedMask, __ATOMIC_ACQUIRE) & bit)) return;
    const uint64_t saved = hold.saved[cpu];
    if ((saved & CstDemoteMask) == 0) return;
    if (!io.write(PkgCstConfigControlMSR, saved & ~CstDemoteMask)) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_or(&hold.wroteMask, bit, __ATOMIC_RELEASE);
    uint64_t held = 0;
    if (!io.read(PkgCstConfigControlMSR, held)) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    hold.held[cpu] = held;
    __atomic_fetch_or(&hold.validMask, bit, __ATOMIC_RELEASE);
    if ((held & CstDemoteMask) == 0) __atomic_fetch_or(&hold.clearedMask, bit, __ATOMIC_RELEASE);
}

template <class Io>
inline void restoreCstDemoteCpu(CstDemoteHold &hold, unsigned cpu, Io &io) {
    if (cpu >= StandbyCPUs) return;
    const uint32_t bit = 1U << cpu;
    if (!(__atomic_load_n(&hold.wroteMask, __ATOMIC_ACQUIRE) & bit)) return;
    if (!io.write(PkgCstConfigControlMSR, hold.saved[cpu])) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_or(&hold.restoredMask, bit, __ATOMIC_RELEASE);
}

template <class SavePass, class ApplyPass>
inline void holdCstDemote(CstDemoteHold &hold, SavePass &&savePass, ApplyPass &&applyPass) {
    if (hold.active) return;
    hold = initial<CstDemoteHold>();
    hold.active = true;
    savePass();
    const uint32_t savedMask = __atomic_load_n(&hold.savedMask, __ATOMIC_ACQUIRE);
    bool needWrite = false;
    for (unsigned i = 0; i < StandbyCPUs; ++i)
        if ((savedMask & (1U << i)) && (hold.saved[i] & CstDemoteMask)) needWrite = true;
    if (needWrite) applyPass();
}

inline void finishCstDemoteSummary(CstDemoteHold &hold, CstDemoteSummary &out) {
    out = {};
    if (!hold.active) return;
    out.active = true;
    out.validMask = uint8_t(__atomic_load_n(&hold.validMask, __ATOMIC_ACQUIRE));
    out.wroteMask = uint8_t(__atomic_load_n(&hold.wroteMask, __ATOMIC_ACQUIRE));
    out.clearedMask = uint8_t(__atomic_load_n(&hold.clearedMask, __ATOMIC_ACQUIRE));
    out.restoredMask = uint8_t(__atomic_load_n(&hold.restoredMask, __ATOMIC_ACQUIRE));
    out.faultMask = uint8_t(__atomic_load_n(&hold.faultMask, __ATOMIC_ACQUIRE));
    out.cpu0Saved = hold.saved[0];
    out.cpu0Held = hold.held[0];
    out.cpu4Saved = hold.saved[4];
    out.cpu4Held = hold.held[4];
    hold.active = false;
}

template <class RestorePass>
inline void releaseCstDemote(CstDemoteHold &hold, CstDemoteSummary &out, RestorePass &&restorePass) {
    out = {};
    if (!hold.active) return;
    if (__atomic_load_n(&hold.wroteMask, __ATOMIC_ACQUIRE)) restorePass();
    finishCstDemoteSummary(hold, out);
}

// Per-CPU MSR_IA32_ENERGY_PERF_BIAS (0x1b0) hold state across a standby interval; serialized by standbyGate and
// piggybacked onto the same save/apply/restore rendezvous passes as CstDemoteHold so zero extra cross-CPU IPI passes
// run (#1041). Saving all CPUs before any CPU writes also protects against module-shared bias implementations.
struct StandbyEpbHold {
    uint64_t saved[StandbyCPUs] {};
    uint64_t held[StandbyCPUs] {};
    uint32_t savedMask {};
    uint32_t validMask {};
    uint32_t wroteMask {};
    uint32_t restoredMask {};
    uint32_t faultMask {};
    bool active {};
};

template <class Io>
inline void saveStandbyEpbCpu(StandbyEpbHold &hold, unsigned cpu, bool supported, Io &io) {
    if (cpu >= StandbyCPUs || !supported) return;
    const uint32_t bit = 1U << cpu;
    uint64_t saved = 0;
    if (!io.read(EnergyPerfBiasMSR, saved)) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    hold.saved[cpu] = saved;
    __atomic_fetch_or(&hold.savedMask, bit, __ATOMIC_RELEASE);
    if ((saved & EnergyPerfBiasMask) == EnergyPerfBiasPowersave) {
        hold.held[cpu] = saved;
        __atomic_fetch_or(&hold.validMask, bit, __ATOMIC_RELEASE);
    }
}

template <class Io>
inline void applyStandbyEpbCpu(StandbyEpbHold &hold, unsigned cpu, bool supported, Io &io) {
    if (cpu >= StandbyCPUs || !supported) return;
    const uint32_t bit = 1U << cpu;
    if (!(__atomic_load_n(&hold.savedMask, __ATOMIC_ACQUIRE) & bit)) return;
    const uint64_t saved = hold.saved[cpu];
    if ((saved & EnergyPerfBiasMask) == EnergyPerfBiasPowersave) return;
    if (!io.write(EnergyPerfBiasMSR, (saved & ~EnergyPerfBiasMask) | EnergyPerfBiasPowersave)) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_or(&hold.wroteMask, bit, __ATOMIC_RELEASE);
    uint64_t held = 0;
    if (!io.read(EnergyPerfBiasMSR, held)) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    hold.held[cpu] = held;
    __atomic_fetch_or(&hold.validMask, bit, __ATOMIC_RELEASE);
}

template <class Io>
inline void restoreStandbyEpbCpu(StandbyEpbHold &hold, unsigned cpu, Io &io) {
    if (cpu >= StandbyCPUs) return;
    const uint32_t bit = 1U << cpu;
    if (!(__atomic_load_n(&hold.wroteMask, __ATOMIC_ACQUIRE) & bit)) return;
    if (!io.write(EnergyPerfBiasMSR, hold.saved[cpu])) {
        __atomic_fetch_or(&hold.faultMask, bit, __ATOMIC_RELAXED);
        return;
    }
    __atomic_fetch_or(&hold.restoredMask, bit, __ATOMIC_RELEASE);
}

inline void finishStandbyEpbSummary(StandbyEpbHold &hold, StandbyEpbSummary &out) {
    out = {};
    if (!hold.active) return;
    out.active = true;
    out.validMask = uint8_t(__atomic_load_n(&hold.validMask, __ATOMIC_ACQUIRE));
    out.wroteMask = uint8_t(__atomic_load_n(&hold.wroteMask, __ATOMIC_ACQUIRE));
    out.restoredMask = uint8_t(__atomic_load_n(&hold.restoredMask, __ATOMIC_ACQUIRE));
    out.faultMask = uint8_t(__atomic_load_n(&hold.faultMask, __ATOMIC_ACQUIRE));
    out.cpu0Saved = hold.saved[0];
    out.cpu0Held = hold.held[0];
    out.cpu4Saved = hold.saved[4];
    out.cpu4Held = hold.held[4];
    hold.active = false;
}

template <class SavePass, class ApplyPass>
inline void holdStandbyCpuMsrs(CstDemoteHold &cst, StandbyEpbHold &epb, SavePass &&savePass, ApplyPass &&applyPass) {
    if (cst.active || epb.active) return;
    cst = initial<CstDemoteHold>();
    epb = initial<StandbyEpbHold>();
    cst.active = true;
    epb.active = true;
    savePass();
    const uint32_t cstSaved = __atomic_load_n(&cst.savedMask, __ATOMIC_ACQUIRE);
    const uint32_t epbSaved = __atomic_load_n(&epb.savedMask, __ATOMIC_ACQUIRE);
    bool needWrite = false;
    for (unsigned i = 0; i < StandbyCPUs; ++i) {
        const uint32_t bit = 1U << i;
        if ((cstSaved & bit) && (cst.saved[i] & CstDemoteMask)) needWrite = true;
        if ((epbSaved & bit) && (epb.saved[i] & EnergyPerfBiasMask) != EnergyPerfBiasPowersave) needWrite = true;
    }
    if (needWrite) applyPass();
}

template <class RestorePass>
inline void releaseStandbyCpuMsrs(CstDemoteHold &cst, CstDemoteSummary &cstOut,
                                  StandbyEpbHold &epb, StandbyEpbSummary &epbOut,
                                  RestorePass &&restorePass) {
    if (!cst.active && !epb.active) {
        cstOut = {};
        epbOut = {};
        return;
    }
    const bool needRestore = (cst.active && __atomic_load_n(&cst.wroteMask, __ATOMIC_ACQUIRE) != 0) ||
                             (epb.active && __atomic_load_n(&epb.wroteMask, __ATOMIC_ACQUIRE) != 0);
    if (needRestore) restorePass();
    finishCstDemoteSummary(cst, cstOut);
    finishStandbyEpbSummary(epb, epbOut);
}

// Package/die MSR_UNCORE_RATIO_LIMIT (0x620) standby ceiling hold across a standby interval (#1041). Serialized by
// standbyGate on the calling CPU; advisory only, so MSR faults or pre-clamped/out-of-order ratios leave 0x620
// untouched and never fail the interval.
struct UncoreLimitHold {
    uint64_t saved {}, held {};
    bool active {};
    bool readOk {};
    bool wrote {};
    bool restored {};
    bool fault {};
};

template <class Io>
inline void holdUncoreLimit(UncoreLimitHold &hold, bool eligible, Io &io) {
    if (hold.active) return;
    hold = initial<UncoreLimitHold>();
    if (!eligible) return;
    hold.active = true;
    uint64_t saved = 0;
    if (!io.read(UncoreRatioLimitMSR, saved)) {
        hold.fault = true;
        return;
    }
    hold.saved = saved;
    hold.held = saved;
    hold.readOk = true;
    const uint64_t minRatio = (saved >> UncoreMinRatioShift) & UncoreMaxRatioMask;
    const uint64_t maxRatio = saved & UncoreMaxRatioMask;
    const uint64_t targetMax = minRatio > UncoreStandbyMaxRatio ? minRatio : UncoreStandbyMaxRatio;
    if (minRatio == 0 || targetMax >= maxRatio) return;
    if (!io.write(UncoreRatioLimitMSR, (saved & ~UncoreMaxRatioMask) | targetMax)) {
        hold.held = 0;
        hold.fault = true;
        return;
    }
    hold.wrote = true;
    uint64_t held = 0;
    if (!io.read(UncoreRatioLimitMSR, held)) {
        hold.held = 0;
        hold.fault = true;
        return;
    }
    hold.held = held;
}

template <class Io>
inline void releaseUncoreLimit(UncoreLimitHold &hold, UncoreLimitSummary &out, Io &io) {
    out = {};
    if (!hold.active) return;
    if (hold.wrote) {
        if (io.write(UncoreRatioLimitMSR, hold.saved)) hold.restored = true;
        else hold.fault = true;
    }
    out.active = true;
    out.readOk = hold.readOk;
    out.wrote = hold.wrote;
    out.restored = hold.restored;
    out.fault = hold.fault;
    out.saved = hold.saved;
    out.held = hold.held;
    hold.active = false;
}

struct Delta64 { uint64_t value {}; bool valid {}; };
struct EnergyDelta {
    uint64_t microjoules {};
    uint32_t rawDelta {};
    uint8_t esu {};
    bool valid {};
};

struct Report {
    uint64_t generation {}, interval {}, startedNS {}, endedNS {}, durationNS {}, deadlineNS {};
    Trigger entryReason {Trigger::Explicit}, exitReason {Trigger::Explicit};
    WakeCause wakeCause {WakeCause::None};
    Outcome outcome {Outcome::None};
    Failure failure {Failure::None};
    Snapshot entry {}, exit {};
    Delta64 packageDelta[PackageResidencies] {};
    Delta64 coreC6Delta[StandbyCPUs] {}, coreC7Delta[StandbyCPUs] {};
    Delta64 slpS0Delta {};
    uint64_t slpS0US {};
    Delta64 blockerDelta[BlockerCount] {};
    EnergyDelta energy {};
    EnergyDelta domainEnergy[EnergyDomains] {};
    FlipPublication firstFlip {};
};

struct Policy {
    uint64_t generation {}, maxIntervalNS {};
    uint32_t passiveTriggers {};
    bool armed {};
    bool everyday {};  // armed by Controller::armEveryday: the display trigger alone, UnboundedNS
};

// The everyday mode: every macOS display sleep starts an interval and the display wake ends it, for as long as the
// display stays asleep, cycle after cycle. `enabled` makes the everyday policy the one the controller returns to
// when an explicit `arm` ends (the caller re-arms it after `inactive`); it stays set while an explicit `arm` is in
// force. The first interval of the mode that fails ends it: `failed` is never cleared, so the mode stays off until
// the next boot and the fault is not entered again at every display sleep.
struct Everyday {
    bool enabled {}, failed {};
    uint32_t failures {};
    Failure lastFailure {Failure::None};
    uint64_t failedInterval {};
    uint64_t intervals {};  // intervals begun under the everyday policy
};

inline Delta64 delta64(uint64_t before, uint64_t after, bool valid) {
    return {after - before, valid};
}
inline Delta64 delta32(uint32_t before, uint32_t after, bool valid) {
    return {uint32_t(after - before), valid};
}

// The energy between two readings of one wrapping 32-bit RAPL counter, both samples having read the unit.
inline EnergyDelta counterEnergy(const Snapshot &before, const Snapshot &after, uint32_t rawBefore, uint32_t rawAfter) {
    EnergyDelta out;
    if (!before.energyValid || !after.energyValid || before.energyUnit != after.energyUnit) return out;
    const unsigned esu = unsigned((after.energyUnit >> 8) & 0x1f);
    if (!esu) return out;
    out.rawDelta = uint32_t(rawAfter - rawBefore);
    out.esu = uint8_t(esu);
    out.microjoules = (uint64_t(out.rawDelta) * 1000000) >> esu;
    out.valid = true;
    return out;
}
inline EnergyDelta energyDelta(const Snapshot &before, const Snapshot &after) {
    return counterEnergy(before, after, before.packageEnergy, after.packageEnergy);
}
// Domain `domain` of EnergyDomainMSR. Not valid when either read faulted, or when the counter is 0 at both
// samples: that is a counter the processor does not implement or the board does not feed (rapl_check_domain),
// and its 0 is not a measured 0 J.
inline EnergyDelta domainEnergyDelta(const Snapshot &before, const Snapshot &after, unsigned domain) {
    if (!(before.domainEnergyRead & after.domainEnergyRead & (1U << domain)) ||
        !(before.domainEnergy[domain] | after.domainEnergy[domain])) return {};
    return counterEnergy(before, after, before.domainEnergy[domain], after.domainEnergy[domain]);
}

// One CPU's wake counters into a sample: `counts` is the array XNU's lapic_interrupt_counts fills for that
// CPU, one 64-bit count per vector. The sample keeps the low 32 bits; an interval's difference is taken modulo
// 2^32 (wakeVectorDelta), which holds below 4 billion wake-ups in an interval.
inline void addWakes(Snapshot &snapshot, unsigned cpu, const uint64_t counts[WakeVectors]) {
    if (cpu >= StandbyCPUs) return;
    for (unsigned vector = 0; vector < WakeVectors; ++vector) {
        const uint32_t count = uint32_t(counts[vector]);
        snapshot.wakeVector[vector] += count;
        snapshot.wakeCpu[cpu][wakeClass(vector)] += count;
    }
}
inline Delta64 wakeVectorDelta(const Snapshot &before, const Snapshot &after, unsigned vector) {
    return delta32(before.wakeVector[vector], after.wakeVector[vector], before.wakeValid && after.wakeValid);
}
inline Delta64 wakeCpuDelta(const Snapshot &before, const Snapshot &after, unsigned cpu, WakeClass kind) {
    return delta32(before.wakeCpu[cpu][kind], after.wakeCpu[cpu][kind], before.wakeValid && after.wakeValid);
}

// A CPU's elapsed, C0 and C1 counts between two samples. Not valid when either sample's MSR reads faulted on
// that CPU; the TSC difference is filled in either way.
struct ThreadDelta { uint64_t tsc {}, mperf {}, c1 {}; bool valid {}; };
inline ThreadDelta threadDelta(const Snapshot &before, const Snapshot &after, unsigned cpu) {
    ThreadDelta out;
    out.tsc = after.tsc[cpu] - before.tsc[cpu];
    out.valid = (before.threadValidMask & after.threadValidMask & (1U << cpu)) != 0;
    if (out.valid) {
        out.mperf = after.mperf[cpu] - before.mperf[cpu];
        out.c1 = after.coreC1[cpu] - before.coreC1[cpu];
    }
    return out;
}
// Counter `index` of PackageC0MSR between two samples. Not valid when either read faulted.
inline Delta64 packageC0Delta(const Snapshot &before, const Snapshot &after, unsigned index) {
    const bool valid = (before.packageC0Read & after.packageC0Read & (1U << index)) != 0;
    return {valid ? after.packageC0[index] - before.packageC0[index] : 0, valid};
}

// Writes the interval's report into `report`, which is neither `entry` nor `exit`. It is filled where it stands and
// not returned: a Report is about 7 KiB, and the kext builds it on a 16 KiB kernel stack that the control sysctl
// and BigSurfXe's display commit share (build-power.py holds the frame budget).
inline void makeReport(Report &report, uint64_t generation, uint64_t interval, Trigger entryReason,
                       Trigger exitReason, WakeCause wakeCause, Outcome outcome, Failure failure,
                       uint64_t deadlineNS, const Snapshot &entry, const Snapshot &exit) {
    report = initial<Report>();
    report.generation = generation;
    report.interval = interval;
    report.startedNS = entry.timeNS;
    report.endedNS = exit.timeNS;
    report.durationNS = exit.timeNS - entry.timeNS;
    report.deadlineNS = deadlineNS;
    report.entryReason = entryReason;
    report.exitReason = exitReason;
    report.wakeCause = wakeCause;
    report.outcome = outcome;
    report.failure = failure;
    report.entry = entry;
    report.exit = exit;
    for (unsigned i = 0; i < PackageResidencies; ++i)
        report.packageDelta[i] = delta64(entry.package[i], exit.package[i], entry.packageValid && exit.packageValid);
    for (unsigned i = 0; i < StandbyCPUs; ++i) {
        const bool valid = (entry.coreValidMask & exit.coreValidMask & (1U << i)) != 0;
        report.coreC6Delta[i] = delta64(entry.coreC6[i], exit.coreC6[i], valid);
        report.coreC7Delta[i] = delta64(entry.coreC7[i], exit.coreC7[i], valid);
    }
    report.slpS0Delta = delta32(entry.slpS0Ticks, exit.slpS0Ticks, entry.slpS0Valid && exit.slpS0Valid);
    if (report.slpS0Delta.valid) report.slpS0US = report.slpS0Delta.value * SlpS0StepUS;
    for (unsigned i = 0; i < BlockerCount; ++i)
        report.blockerDelta[i] = delta32(entry.blockers[i], exit.blockers[i], entry.blockersValid && exit.blockersValid);
    report.energy = energyDelta(entry, exit);
    for (unsigned i = 0; i < EnergyDomains; ++i) report.domainEnergy[i] = domainEnergyDelta(entry, exit, i);
    if (entry.flip.valid && exit.flip.valid && exit.flip.published && exit.flip.generation != entry.flip.generation) {
        report.firstFlip = exit.flip;
        report.firstFlip.valid = true;
    }
}

class Controller {
public:
    State state() const { return state_; }
    const Policy &policy() const { return policy_; }
    uint64_t interval() const { return interval_; }
    uint64_t deadlineNS() const { return deadlineNS_; }
    bool hasReport() const { return hasReport_; }
    const Report &report() const { return report_; }
    uint64_t reportSequence() const { return reportSequence_; }
    const Everyday &everyday() const { return everyday_; }
    // The interval that is running, or the last one, had a deadline for the caller's timer.
    bool bounded() const { return deadlineNS_ != UnboundedNS; }

    // The explicit policy of the control sysctl's `arm`. It replaces the everyday policy while it is in force.
    Result arm(uint64_t maxIntervalNS, uint32_t passiveTriggers) {
        if (state_ != State::Active || !maxIntervalNS || passiveTriggers & ~7U) return Result::Illegal;
        ++policy_.generation;
        policy_.maxIntervalNS = maxIntervalNS;
        policy_.passiveTriggers = passiveTriggers;
        policy_.armed = true;
        policy_.everyday = false;
        return Result::Accepted;
    }

    // The everyday policy, and the mode with it. Disarmed once an interval of the mode has failed in this boot.
    Result armEveryday() {
        if (everyday_.failed) return Result::Disarmed;
        const Result result = arm(UnboundedNS, triggerBit(Trigger::Display));
        if (result != Result::Accepted) return result;
        policy_.everyday = true;
        everyday_.enabled = true;
        return result;
    }

    // The mode is switched off. A policy it armed stays until the caller's disarm, which follows under the same
    // gate.
    void disableEveryday() { everyday_.enabled = false; }

    // Ends the mode for the boot and disarms the policy it armed. finish() calls it for an interval of the mode
    // whose report is a failure; B2Cycle calls it when a display sleep finds the last interval's DISPLAY_ON still
    // owed (StandbyB2.hpp enter). The caller disarms the runtime-C10 admission that was armed with the policy.
    // Nothing happens when the mode is not on.
    void failEveryday(Failure failure) {
        if (!everyday_.enabled) return;
        everyday_.enabled = false;
        everyday_.failed = true;
        ++everyday_.failures;
        everyday_.lastFailure = failure;
        everyday_.failedInterval = interval_;
        if (policy_.everyday) clearPolicy();
    }

    Result disarm(const Snapshot &snapshot) {
        Result result = Result::Accepted;
        if (state_ != State::Active)
            result = finish(Trigger::Inactive, WakeCause::Cancel, Outcome::Disarmed, Failure::None, snapshot);
        clearPolicy();
        return result;
    }

    Result begin(Trigger reason, const Snapshot &snapshot) {
        if (!policy_.armed) return Result::Disarmed;
        if (state_ != State::Active) return Result::Duplicate;
        const uint32_t bit = triggerBit(reason);
        if (bit && !(policy_.passiveTriggers & bit)) return Result::TriggerDisabled;
        if (reason != Trigger::Explicit && !bit) return Result::Illegal;
        // The everyday policy has no deadline, and macOS display wake is what ends its intervals. The sysctl's
        // `enter` turns the heads off behind a display macOS holds lit, so no wake would follow and the panel
        // would stay dark until an `exit`.
        if (policy_.everyday && reason != Trigger::Display) return Result::TriggerDisabled;
        state_ = State::Entering;
        interval_ = ++nextInterval_;
        intervalGeneration_ = policy_.generation;
        entryReason_ = reason;
        entry_ = snapshot;
        // UnboundedNS as the policy's bound gives UnboundedNS as the deadline for every start time.
        deadlineNS_ = UINT64_MAX - snapshot.timeNS < policy_.maxIntervalNS ? UINT64_MAX :
                      snapshot.timeNS + policy_.maxIntervalNS;
        if (policy_.everyday) ++everyday_.intervals;
        return Result::Accepted;
    }

    // The display-off entry establishes interval identity before BigSurfXe's commits, then replaces the placeholder
    // with the first package/PMC sample taken with the display off. The deadline stays anchored at the begin.
    Result replaceEntry(uint64_t interval, const Snapshot &snapshot) {
        if (interval != interval_) return inactiveResult(interval);
        if (state_ != State::Entering) return inactiveResult(interval);
        entry_ = snapshot;
        return Result::Accepted;
    }

    Result commit(uint64_t interval) {
        if (interval != interval_) return inactiveResult(interval);
        if (state_ == State::Standby) return Result::Duplicate;
        if (state_ != State::Entering) return inactiveResult(interval);
        state_ = State::Standby;
        return Result::Accepted;
    }

    Result exit(uint64_t interval, Trigger reason, WakeCause wake, const Snapshot &snapshot) {
        if (interval != interval_) return inactiveResult(interval);
        if (state_ != State::Entering && state_ != State::Standby) return inactiveResult(interval);
        if (reason != Trigger::Explicit && !triggerBit(reason)) return Result::Illegal;
        return finish(reason, wake, Outcome::Completed, Failure::None, snapshot);
    }

    Result cancel(uint64_t interval, const Snapshot &snapshot) {
        if (interval != interval_) return inactiveResult(interval);
        if (state_ != State::Entering && state_ != State::Standby) return inactiveResult(interval);
        return finish(Trigger::Cancel, WakeCause::Cancel, Outcome::Cancelled, Failure::None, snapshot);
    }

    bool due(uint64_t nowNS) const {
        return (state_ == State::Entering || state_ == State::Standby) && nowNS >= deadlineNS_;
    }

    Result timeout(uint64_t interval, const Snapshot &snapshot) {
        if (interval != interval_) return inactiveResult(interval);
        if (state_ != State::Entering && state_ != State::Standby) return inactiveResult(interval);
        if (snapshot.timeNS < deadlineNS_) return Result::Illegal;
        return finish(Trigger::Timeout, WakeCause::Timeout, Outcome::TimedOut, Failure::None, snapshot);
    }

    Result fail(uint64_t interval, Failure failure, const Snapshot &snapshot) {
        if (interval != interval_) return inactiveResult(interval);
        if (state_ != State::Entering && state_ != State::Standby) return inactiveResult(interval);
        if (failure == Failure::None) return Result::Illegal;
        return finish(Trigger::Failure, WakeCause::Failure, Outcome::Failed, failure, snapshot);
    }

private:
    void clearPolicy() {
        policy_.armed = false;
        policy_.everyday = false;
        policy_.passiveTriggers = 0;
        policy_.maxIntervalNS = 0;
        ++policy_.generation;
    }

    Result inactiveResult(uint64_t interval) const {
        if (hasReport_ && report_.interval == interval) return Result::Duplicate;
        if (interval && interval < nextInterval_) return Result::Stale;
        return state_ == State::Active ? Result::Illegal : Result::Stale;
    }

    Result finish(Trigger reason, WakeCause wake, Outcome outcome, Failure failure, const Snapshot &snapshot) {
        state_ = State::Exiting;
        makeReport(report_, intervalGeneration_, interval_, entryReason_, reason, wake, outcome, failure,
                   deadlineNS_, entry_, snapshot);
        hasReport_ = true;
        ++reportSequence_;
        state_ = State::Active;
        if (outcome == Outcome::Failed && policy_.everyday) failEveryday(failure);
        return outcome == Outcome::Completed ? Result::Completed : Result::Aborted;
    }

    State state_ {State::Active};
    Policy policy_ {};
    Everyday everyday_ {};
    uint64_t nextInterval_ {}, interval_ {}, intervalGeneration_ {}, deadlineNS_ {}, reportSequence_ {};
    Trigger entryReason_ {Trigger::Explicit};
    Snapshot entry_ {};
    Report report_ {};
    bool hasReport_ {};
};

enum class CommandKind : uint8_t { Invalid, Arm, Inactive, Enter, Exit, Cancel, Everyday };
struct Command {
    CommandKind kind {CommandKind::Invalid};
    uint64_t durationMS {}, interval {};
    uint32_t triggerMask {};
    bool everyday {};  // CommandKind::Everyday: on or off
};

inline bool parseUnsigned(const char *text, size_t length, size_t &position, uint64_t &value) {
    if (position >= length || text[position] < '0' || text[position] > '9') return false;
    value = 0;
    while (position < length && text[position] >= '0' && text[position] <= '9') {
        const unsigned digit = unsigned(text[position++] - '0');
        if (value > (UINT64_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return true;
}
inline bool token(const char *text, size_t length, const char *word, size_t wordLength) {
    if (length != wordLength) return false;
    for (size_t i = 0; i < length; ++i) if (text[i] != word[i]) return false;
    return true;
}

// The sysctl accepts only these commands; in particular, there is no command that requests display sleep, session
// locking, system sleep or a device power transition. `arm` bounds its intervals by MaxIntervalMS; `everyday 1`
// sets no bound, and its intervals last as long as macOS keeps the display asleep.
inline bool parseCommand(const char *text, size_t length, Command &command) {
    command = {};
    if (!text || !length) return false;
    if (text[length - 1] == '\0') --length;
    if (!length) return false;
    if (token(text, length, "inactive", 8)) { command.kind = CommandKind::Inactive; return true; }
    if (token(text, length, "enter", 5)) { command.kind = CommandKind::Enter; return true; }
    if (token(text, length, "everyday 1", 10) || token(text, length, "everyday 0", 10)) {
        command.kind = CommandKind::Everyday;
        command.everyday = text[9] == '1';
        return true;
    }
    if (length > 5 && token(text, 5, "exit ", 5)) {
        size_t p = 5;
        if (!parseUnsigned(text, length, p, command.interval) || p != length || !command.interval) return false;
        command.kind = CommandKind::Exit;
        return true;
    }
    if (length > 7 && token(text, 7, "cancel ", 7)) {
        size_t p = 7;
        if (!parseUnsigned(text, length, p, command.interval) || p != length || !command.interval) return false;
        command.kind = CommandKind::Cancel;
        return true;
    }
    if (length > 6 && token(text, 4, "arm ", 4)) {
        size_t p = 4;
        if (!parseUnsigned(text, length, p, command.durationMS) || !command.durationMS || command.durationMS > MaxIntervalMS ||
            p >= length || text[p++] != ' ') return false;
        uint64_t mask = 0;
        if (!parseUnsigned(text, length, p, mask) || p != length || mask > 7) return false;
        command.kind = CommandKind::Arm;
        command.triggerMask = uint32_t(mask);
        return true;
    }
    return false;
}

inline const char *stateName(State state) {
    switch (state) { case State::Active: return "active"; case State::Entering: return "entering";
                     case State::Standby: return "standby"; case State::Exiting: return "exiting"; }
    return "invalid";
}
inline const char *triggerName(Trigger trigger) {
    switch (trigger) { case Trigger::Explicit: return "explicit"; case Trigger::Display: return "display";
        case Trigger::Clamshell: return "clamshell"; case Trigger::PowerKey: return "power_key";
        case Trigger::Timeout: return "timeout"; case Trigger::Cancel: return "cancel";
        case Trigger::Failure: return "failure"; case Trigger::Inactive: return "inactive"; }
    return "invalid";
}
inline const char *wakeName(WakeCause wake) {
    switch (wake) { case WakeCause::None: return "none"; case WakeCause::Explicit: return "explicit";
        case WakeCause::Display: return "display"; case WakeCause::Clamshell: return "clamshell";
        case WakeCause::PowerKey: return "power_key"; case WakeCause::Timeout: return "timeout";
        case WakeCause::Cancel: return "cancel"; case WakeCause::Failure: return "failure"; }
    return "invalid";
}
inline const char *outcomeName(Outcome outcome) {
    switch (outcome) { case Outcome::None: return "none"; case Outcome::Completed: return "completed";
        case Outcome::TimedOut: return "timed_out"; case Outcome::Cancelled: return "cancelled";
        case Outcome::Failed: return "failed"; case Outcome::Disarmed: return "disarmed"; }
    return "invalid";
}
inline const char *failureName(Failure failure) {
    switch (failure) { case Failure::None: return "none"; case Failure::Snapshot: return "snapshot";
        case Failure::RuntimeDeep: return "runtime_deep"; case Failure::Lifecycle: return "lifecycle";
        case Failure::Drain: return "drain"; case Failure::Timer: return "timer"; case Failure::Publish: return "publish";
        case Failure::XeDisplayOff: return "xe_display_off"; case Failure::XeSnapshot: return "xe_snapshot";
        case Failure::XeDisplayOn: return "xe_display_on";
        case Failure::PepdEntry: return "pepd_entry"; case Failure::PepdExit: return "pepd_exit"; }
    return "invalid";
}

} }
