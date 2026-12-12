#pragma once
#include <stdint.h>
namespace bsp {
struct Sample {
    uint64_t aperf {}, mperf {}, tsc {}, timeNS {};
    uint32_t generation {}, apic {};
    bool valid {}, topologyValid {}, online {};
};
struct Counter {
    uint64_t raw {},delta {};
    uint32_t generation {};
    bool valid {},deltaValid {};
};
inline Counter counterSample(const Counter &previous,uint64_t raw,bool valid,uint32_t generation,bool sameCPU) {
    Counter out;out.raw=raw;out.valid=valid;out.generation=generation;
    out.deltaValid=valid && previous.valid && sameCPU && generation==previous.generation && raw>=previous.raw;
    if(out.deltaValid)out.delta=raw-previous.raw;
    return out;
}
struct Interval {
    uint64_t aperf {}, mperf {}, tsc {}, timeNS {}, activeRatioPPM {}, wallRatioPPM {};
    bool valid {};
};
// Overflow-free scaled ratio, saturating only the published fixed-point ratio.
inline uint64_t ratioPPM(uint64_t numerator,uint64_t denominator) {
    if (!denominator) return 0;
    const uint64_t whole=numerator/denominator;
    if (whole>UINT64_MAX/1000000) return UINT64_MAX;
    uint64_t rem=numerator%denominator, fraction=0;
    // decimal long division avoids 128-bit division helpers in the kernel.
    for (unsigned digit=0;digit<6;++digit) {
        unsigned next=0; uint64_t sum=0;
        for (unsigned j=0;j<10;++j) {
            if (sum>=denominator-rem) {sum-=denominator-rem; ++next;} else sum+=rem;
        }
        rem=sum; fraction=fraction*10+next;
    }
    const uint64_t base=whole*1000000;
    return base>UINT64_MAX-fraction?UINT64_MAX:base+fraction;
}
inline Interval interval(const Sample &previous,const Sample &current) {
    Interval out;
    if (!previous.valid || !current.valid || !previous.topologyValid || !current.topologyValid ||
        !previous.online || !current.online || previous.generation!=current.generation ||
        previous.apic!=current.apic || current.timeNS<=previous.timeNS || current.tsc<=previous.tsc ||
        current.aperf<previous.aperf || current.mperf<=previous.mperf) return out;
    out.aperf=current.aperf-previous.aperf;out.mperf=current.mperf-previous.mperf;
    out.tsc=current.tsc-previous.tsc;out.timeNS=current.timeNS-previous.timeNS;
    out.activeRatioPPM=ratioPPM(out.aperf,out.mperf);
    out.wallRatioPPM=ratioPPM(out.aperf,out.tsc);out.valid=true;return out;
}
// Linux drivers/hwmon/coretemp.c and drivers/thermal/intel/x86_pkg_temp_thermal.c:
// TjMax is MSR_IA32_TEMPERATURE_TARGET[23:16]; IA32_(PACKAGE_)THERM_STATUS[22:16]
// is degrees below TjMax, valid only when bit 31 is set (package status has no valid bit).
struct Thermal { int celsius {}; bool valid {}, prochot {}, critical {}, powerLimit {}; };
inline Thermal thermal(uint64_t target,uint64_t status,bool requireValidBit) {
    Thermal out;const unsigned tjmax=(target>>16)&0xff;
    out.prochot=status&1;out.critical=(status>>4)&1;out.powerLimit=(status>>10)&1;
    out.valid=tjmax && (!requireValidBit || (status>>31)&1);
    if(out.valid)out.celsius=int(tjmax)-int((status>>16)&0x7f);
    return out;
}
// Linux drivers/powercap/intel_rapl_common.c: energy unit is 1/2^ESU J with
// ESU=MSR_RAPL_POWER_UNIT[12:8]; MSR_PKG_ENERGY_STATUS[31:0] wraps.
inline uint64_t packageMilliwatts(uint64_t unit,uint32_t previous,uint32_t current,uint64_t intervalNS) {
    const unsigned esu=(unit>>8)&0x1f;
    if(!intervalNS || !esu)return 0;
    const uint64_t delta=uint32_t(current-previous);
    const uint64_t microjoules=(delta*1000000)>>esu;
    return microjoules*1000000/intervalNS; // fits 64 bits for a full 32-bit delta only when ESU>=8; Lunar Lake reports 14
}
// Package and platform power for kern.bigsurf_power.energy (#1048). The policy engine samples two
// RAPL energy counters, once when it starts and then in its 1 s tick, and the sysctl reports each as
// a state and the milliwatts over the last tick interval.
//  - MSR_PKG_ENERGY_STATUS 0x611: the processor package (cores, graphics and the rest of the SoC).
//  - MSR_PLATFORM_ENERGY_STATUS 0x64d ("psys"): every device the board's power delivery feeds. It
//    counts only where the board and its firmware supply the measurement, and reads 0 otherwise
//    (Intel SDM vol. 4, MSR 64DH MSR_PLATFORM_ENERGY_COUNTER).
// Linux drivers/powercap/intel_rapl_msr.c and intel_rapl_common.c, for this CPU (rapl_ids:
// INTEL_LUNARLAKE_M with rapl_defaults_core):
//  - both counters are bits 31:0 (ENERGY_STATUS_MASK) and wrap. Both use the energy unit of
//    MSR_RAPL_POWER_UNIT, read once (rapl_default_check_unit); rapl_defaults_core has no
//    psys_domain_energy_unit, which only the Sapphire Rapids server defaults set.
//  - rapl_check_domain reads each counter once at probe and drops a domain whose read fails or
//    returns 0. energyStart is that probe.
// Where this differs from Linux:
//  - Linux exports the cumulative energy and user space takes the rate (powercap energy_uj, perf
//    energy-psys, turbostat). Here the tick divides by its own interval, so one sysctl read gives a
//    rate and the reader needs no clock or earlier sample.
//  - A counter that the probe found non-zero and that then stays at one value is reported as
//    Stalled. Linux does not look for it; a platform counter that is implemented and not fed would
//    otherwise show as 0 W.
constexpr uint32_t RaplUnitMSR=0x606, PackageEnergyMSR=0x611, PlatformEnergyMSR=0x64d;
enum class EnergyState : uint8_t {
    Priming,  // one sample: no earlier one in this run to take a difference from
    Counting, // milliwatts is the rate over the last interval
    Zero,     // the counter reads 0
    Stalled,  // non-zero and equal to the previous sample
    Fault     // the read faulted, or the unit register is unusable
};
inline const char *energyStateName(EnergyState s) {
    switch(s) {
    case EnergyState::Priming:return "priming";
    case EnergyState::Counting:return "counting";
    case EnergyState::Zero:return "zero";
    case EnergyState::Stalled:return "stalled";
    case EnergyState::Fault:return "fault";
    }
    return "fault";
}
struct EnergyDomain {
    uint32_t raw {};         // the counter at the last sample
    uint64_t milliwatts {};  // 0 unless state is Counting
    EnergyState state {EnergyState::Priming};
    bool present {};         // the start probe read it non-zero; an absent domain is never read again
    bool primed {};          // raw is a sample the next one may take a difference from
};
// One sample of one counter. intervalNS is the time since the sample that left d.raw, or 0 when
// that sample cannot start an interval (see energySample).
inline void energyDomainStep(EnergyDomain &d,bool readOK,uint64_t value,uint64_t unit,uint64_t intervalNS) {
    const uint32_t raw=uint32_t(value),previous=d.raw;
    const bool difference=d.primed && intervalNS;
    d.raw=raw;d.milliwatts=0;d.primed=readOK && raw;
    if(!readOK)d.state=EnergyState::Fault;
    else if(!raw)d.state=EnergyState::Zero;
    else if(!difference)d.state=EnergyState::Priming;
    else if(raw==previous)d.state=EnergyState::Stalled;
    else {d.state=EnergyState::Counting;d.milliwatts=packageMilliwatts(unit,previous,raw,intervalNS);}
}
// One writer at a time (engine start, then the tick); a reader on another thread takes its copy
// under a Seq.
struct EnergyMeter {
    uint64_t unit {};        // MSR_RAPL_POWER_UNIT as read at start
    uint64_t timeNS {};      // clock of the last sample
    uint64_t intervalNS {};  // what the Counting rates were divided by; 0 when the sample only primed
    uint32_t generation {};  // the caller's run counter at the last sample
    bool unitOK {};
    EnergyDomain package, platform;
};
// The MSR reads below are package scope on a single-package machine, so they run on whichever CPU
// the caller is on (Linux rapl_msr_read_raw: "Package-scoped MSRs are readable from any CPU in the
// package"). io.read must return false for an MSR that raises #GP instead of taking the fault:
// Linux reads these with rdmsrq_safe_on_cpu, and the platform counter is not implemented on
// every machine.
//
// The probe, once at engine start: the unit, then each counter once (three reads; one when the
// unit is unusable). A unit read that fails leaves both domains at Fault, as Linux fails the whole
// package. ESU 0 (1 J per count) is refused too, because packageMilliwatts returns 0 for it and
// the domains would report 0 mW as a measurement. The probe is also the first sample.
template<class IO> void energyStart(EnergyMeter &m,IO &io,uint64_t now,uint32_t generation) {
    m=EnergyMeter {};
    m.unitOK=io.read(RaplUnitMSR,m.unit) && ((m.unit>>8)&0x1f);
    m.timeNS=now;m.generation=generation;
    const uint32_t msrs[]={PackageEnergyMSR,PlatformEnergyMSR};
    EnergyDomain *domains[]={&m.package,&m.platform};
    for(unsigned i=0;i<2;++i) {
        uint64_t value=0;
        energyDomainStep(*domains[i],m.unitOK && io.read(msrs[i],value),value,m.unit,0);
        domains[i]->present=domains[i]->primed;
    }
}
// One tick: one read per present domain, so at most two and none on a machine without RAPL
// (tests/TelemetryTests.cpp holds these counts). `generation` changes across a sleep. A sample
// from another generation, or one the clock is not past, does not start an interval: the energy
// spent asleep is not the rate of the tick after the wake, so that tick only primes.
template<class IO> void energySample(EnergyMeter &m,IO &io,uint64_t now,uint32_t generation) {
    const uint64_t interval=generation==m.generation && now>m.timeNS?now-m.timeNS:0;
    const uint32_t msrs[]={PackageEnergyMSR,PlatformEnergyMSR};
    EnergyDomain *domains[]={&m.package,&m.platform};
    for(unsigned i=0;i<2;++i)if(domains[i]->present) {
        uint64_t value=0;const bool ok=io.read(msrs[i],value);
        energyDomainStep(*domains[i],ok,value,m.unit,interval);
    }
    m.timeNS=now;m.intervalNS=interval;m.generation=generation;
}
// #680: each CPU samples itself on its own context switches (XNU pmThreadGoingOffCore, called on
// the switching CPU with the outgoing thread [X osfmk/i386/pmCPU.c:815-827, kern/sched_prim.c:3642,
// 3725]), at most once per period. That is Linux's design: intel_pstate samples APERF/MPERF on the
// local CPU from the scheduler's update_util hook once sample_time has passed
// [L drivers/cpufreq/intel_pstate.c intel_pstate_update_util, intel_pstate_sample], and turbostat
// reads each CPU on that CPU. No IPI: an idle CPU is not woken and keeps its last sample, whose
// interval runs to its next sample. Only the owning CPU writes `last`.
inline bool sampleDue(uint64_t &last,uint64_t now,uint64_t periodNS) {
    if (last && now>=last && now-last<periodNS) return false;
    last=now;
    return true;
}
// The all-CPU rendezvous runs once, for the first publish: it seeds every CPU and checks that all
// registered CPUs answer. Later publishes read what each CPU last sampled.
inline bool publishRendezvous(unsigned publishes) {return publishes==0;}
// Runtime standby telemetry gate (#1041): suppresses -bsp-telemetry's 1 Hz IORegistry publisher and
// per-switch local CPUID/RDMSR sampling across the dark interval while leaving OffCore.hpp's peer
// client forward untouched. A 65+ s gap while localSampling is live leaves each CPU's last sample.topologyValid
// intact and advances localLast on the next post-wake switch without resetting publishes or invalidating
// the idle lifecycle.
struct StandbyTelemetryGate {
    uint32_t quiet {};    // atomic: non-zero suppresses telemetryOffCore and sample()
    uint32_t skipped {};  // atomic: sample() runs that returned early while quiet was set
    bool paused {};       // telemetry was enabled when the standby hold began
};
inline bool telemetryQuieted(const StandbyTelemetryGate &gate) {
    return __atomic_load_n(&gate.quiet,__ATOMIC_ACQUIRE)!=0;
}
inline void pauseTelemetry(StandbyTelemetryGate &gate,bool telemetryEnabled) {
    if (__atomic_load_n(&gate.quiet,__ATOMIC_ACQUIRE)) return;
    gate.paused=telemetryEnabled;
    __atomic_store_n(&gate.skipped,0u,__ATOMIC_RELAXED);
    __atomic_store_n(&gate.quiet,1u,__ATOMIC_RELEASE);
}
inline bool skipTelemetrySample(StandbyTelemetryGate &gate) {
    if (!__atomic_load_n(&gate.quiet,__ATOMIC_ACQUIRE)) return false;
    __atomic_add_fetch(&gate.skipped,1u,__ATOMIC_RELAXED);
    return true;
}
struct TelemetryResume {
    bool wasQuiet {}, paused {}, scheduleCall {};
    uint32_t skipped {};
};
inline void resumeTelemetry(StandbyTelemetryGate &gate,bool telemetryEnabled,bool lifecycleRunning,TelemetryResume &out) {
    out={};
    if (!__atomic_load_n(&gate.quiet,__ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&gate.quiet,0u,__ATOMIC_RELEASE);
    out.wasQuiet=true;
    out.paused=gate.paused;
    out.skipped=__atomic_load_n(&gate.skipped,__ATOMIC_RELAXED);
    out.scheduleCall=telemetryEnabled && lifecycleRunning;
    gate.paused=false;
}
// One writer (the CPU itself, interrupts off), any number of readers (the publishing thread call).
struct Seq { uint32_t value {}; };
inline void writeBegin(Seq &s) {
    __atomic_store_n(&s.value,__atomic_load_n(&s.value,__ATOMIC_RELAXED)+1,__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
}
inline void writeEnd(Seq &s) {__atomic_store_n(&s.value,__atomic_load_n(&s.value,__ATOMIC_RELAXED)+1,__ATOMIC_RELEASE);}
// True: `copy` ran over a state no writer touched meanwhile. False after `tries` collisions; the
// caller keeps what it published last.
template<class Copy> bool readConsistent(const Seq &s,Copy copy,unsigned tries=8) {
    for (unsigned i=0;i<tries;++i) {
        const uint32_t before=__atomic_load_n(&s.value,__ATOMIC_ACQUIRE);
        if (before&1) continue;
        copy();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s.value,__ATOMIC_RELAXED)==before) return true;
    }
    return false;
}
}
