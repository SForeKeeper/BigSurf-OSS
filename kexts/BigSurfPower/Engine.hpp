// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include "Policy.hpp"
// The engine composes one HWP request per CPU from its cluster's row and the thermal cap.
// The caller supplies the clock and register transport. Boost.hpp selects the active row.
namespace bsp { namespace engine {
enum class Mode : uint8_t { Performance, Balanced, Saver };
constexpr unsigned ModeCount = 3, Clusters = 2;
enum class Max : uint8_t { Highest, Guaranteed, Explicit };
// min 0 selects IA32_HWP_CAPABILITIES[31:24] (arch/x86/include/asm/msr-index.h HWP_LOWEST_PERF).
// EPP is written only where CPUID.06H:EAX[10] (HWP_ENERGY_PERF_PREFERENCE_BIT) is set.
struct Row { unsigned min {}; Max max {Max::Highest}; unsigned maxValue {}; unsigned epp {}; };
// Runtime standby limits requests to the guaranteed ceiling with balance-power EPP.
constexpr Row StandbyRow {0, Max::Guaranteed, 0, 192};
struct Table { Row rows[ModeCount][Clusters] {}; };
inline unsigned cluster(const CPU &c) {return c.type==0x40?0:1;}
inline const char *modeName(Mode m) {
    return m==Mode::Performance?"performance":m==Mode::Balanced?"balanced":"saver";
}
inline bool parseMode(const char *s,unsigned n,Mode &out,bool allowAuto) {
    while (n && (s[n-1]==0 || s[n-1]=='\n')) --n;
    if (equalKey(s,n,"performance") || (allowAuto && equalKey(s,n,"auto"))) {out=Mode::Performance;return true;}
    if (equalKey(s,n,"balanced")) {out=Mode::Balanced;return true;}
    if (equalKey(s,n,"saver")) {out=Mode::Saver;return true;}
    return false;
}
// The performance row defaults to the highest maximum and EPP 0.
inline Options startupOptions(Options o) {
    if (!o.turboSpecified) o.turbo=true;
    if (!o.p.eppSpecified) o.p.epp=0;
    if (!o.e.eppSpecified) o.e.epp=0;
    o.clearInterrupt=true;
    return o;
}
// Boot arguments as the kext reads them (lilu_get_boot_args; a string that filled its buffer is
// truncated). The default is performance mode with the engine enabled.
struct Boot {
    bool hwp {}, telemetry {};
    bool engineSet {}, linkSet {}, boostSet {};
    uint32_t engine {}, link {}, boost {}, hfi {};
    const char *mode {}; unsigned modeLength {};   // bsp-mode=, nullptr when absent
    const char *policy {};                         // bsp-policy=, nullptr when absent
    bool truncated {};
};
struct Config { bool engine {}, hwp {}, link {}, boost {}, hfi {}; Options options {}; Mode mode {Mode::Performance}; };
inline bool configure(const Boot &b,Config &c) {
    c=Config{};
    if (b.truncated || (b.engineSet && b.engine>1) || (b.linkSet && b.link>1) || (b.boostSet && b.boost>1)) return false;
    c.engine=!b.engineSet || b.engine==1;
    if (b.hfi > 1 || (b.hfi && !c.engine)) return false;
    c.hfi=b.hfi==1;
    c.hwp=b.hwp || c.engine;
    c.link=b.linkSet ? b.link==1 : c.hfi;
    c.boost=b.boostSet && b.boost==1;
    // bsp-boost=1 (F4) needs the engine and the link; bsp-policy=hold= needs bsp-boost=1.
    if (c.boost && (!c.engine || !c.link)) return false;
    if (b.policy && (!parseOptions(b.policy,c.options) || (!c.hwp && c.options.hwpSpecified) ||
        (!b.telemetry && c.options.sampleSpecified) || (!c.engine && c.options.capSpecified) ||
        (!c.boost && c.options.holdSpecified))) return false;
    if (b.mode && (!c.engine || !parseMode(b.mode,b.modeLength,c.mode,true))) return false;
    if (c.engine) c.options=startupOptions(c.options);
    return true;
}
inline Row performanceRow(const Bounds &b,bool turbo) {
    Row r; r.min=b.minimum; r.epp=b.epp;
    if (b.maximum) {r.max=Max::Explicit;r.maxValue=b.maximum;} else r.max=turbo?Max::Highest:Max::Guaranteed;
    return r;
}
// Performance lo/hi/0 (with the startup overrides), balanced lo/hi/128 (Linux's
// balance_performance), saver lo/g/192 (balance_power); both clusters alike.
inline Table table(const Options &startup) {
    Table t;
    t.rows[0][0]=performanceRow(startup.p,startup.turbo); t.rows[0][1]=performanceRow(startup.e,startup.turbo);
    for (unsigned k=0;k<Clusters;++k) {
        t.rows[1][k]=Row{0,Max::Highest,0,128};
        t.rows[2][k]=Row{0,Max::Guaranteed,0,192};
    }
    return t;
}
// The request a CPU is told: the row clamped to the capabilities read at this commit, desired 0,
// unowned bits as captured at startup (CPU::original/ownedMask). Capped: max at most guaranteed.
// 0 = the capabilities are unusable (zero highest or a zero maximum).
inline uint64_t compose(const Row &r,bool capped,const CPU &c,uint64_t caps) {
    const unsigned high=caps&255, guaranteed=(caps>>8)&255, low=(caps>>24)&255;
    if (!high) return 0;
    unsigned maximum=r.max==Max::Highest?high:r.max==Max::Guaranteed?guaranteed:r.maxValue;
    if (maximum>high) maximum=high;
    if (capped && guaranteed && maximum>guaranteed) maximum=guaranteed;
    if (!maximum) return 0;
    unsigned minimum=r.min?r.min:low;
    if (minimum<low) minimum=low;
    if (minimum>maximum) minimum=maximum;
    uint64_t fields=minimum|(uint64_t(maximum)<<8);
    if (c.features&(1U<<10)) fields|=uint64_t(r.epp&255)<<24;
    return (c.original&~c.ownedMask)|fields;
}
// Thermal cap with adjustable thresholds.
// capped after 3 consecutive ticks at or above trip, or at once with PROCHOT; released after 10
// consecutive ticks at or below release. trip or release 0 = off.
// Sensor loss: the package status MSR read faulting on 3 consecutive ticks caps, because
// PROCHOT comes from the same register and the engine then sees neither input; a single failed
// read changes nothing. Release needs the same 10 valid ticks at or below release.
constexpr unsigned TripTicks = 3, ReleaseTicks = 10, LossTicks = 3;
struct Cap {
    unsigned trip {95}, release {85};
    bool capped {};
    unsigned hot {}, cool {}, lost {};
    uint32_t trips {}, losses {};
    uint64_t lastTripNS {}, lastReleaseNS {};
    int lastTripC {};
    bool lastTripProchot {};
};
inline uint32_t packCap(unsigned trip,unsigned release) {return trip|(release<<8);}
inline unsigned capTrip(uint32_t packed) {return packed&255;}
inline unsigned capRelease(uint32_t packed) {return (packed>>8)&255;}
// Returns true when capped changed.
inline bool capStep(Cap &c,bool valid,int celsius,bool prochot,uint64_t now) {
    if (!c.trip || !c.release) {
        c.hot=c.cool=0;
        if (!c.capped) return false;
        c.capped=false;c.lastReleaseNS=now;return true;
    }
    if (!valid) {
        if (++c.lost<LossTicks || c.capped) return false;
        c.capped=true;c.hot=c.cool=0;++c.losses;c.lastTripNS=now;
        return true;
    }
    c.lost=0;
    if (!c.capped) {
        c.cool=0;
        if (!prochot && celsius<int(c.trip)) {c.hot=0;return false;}
        if (++c.hot<TripTicks && !prochot) return false;
        c.capped=true;c.hot=0;++c.trips;c.lastTripNS=now;c.lastTripC=celsius;c.lastTripProchot=prochot;
        return true;
    }
    c.hot=0;
    if (prochot || celsius>int(c.release)) {c.cool=0;return false;}
    if (++c.cool<ReleaseTicks) return false;
    c.capped=false;c.cool=0;c.lastReleaseNS=now;
    return true;
}
enum class State : uint8_t { Off, Dynamic, Static, Stopped };
inline const char *stateName(State s) {
    return s==State::Off?"off":s==State::Dynamic?"dynamic":s==State::Static?"static":"stopped";
}
// Per CPU: what the engine last wrote there, what the commit found, and the commit's result.
struct PerCPU {
    uint64_t written {}, seen {}, caps {};
    // Diagnostic only: the observation immediately after the last successful request write.
    // It does not replace the precommit ownership observation, or measure idle residency.
    uint64_t seenAfter {};
    bool seenAfterValid {}, seenAfterReadFailed {};
    uint32_t postWriteReads {}, eppMismatches {};
    bool foreign {}, fault {};
    uint32_t reads {}, writes {};
};
// On this CPU after a successful write, exactly one read, with no retry or policy consequence.
// Preserve the full raw request; compare EPP only when CPUID advertises it. A failed read
// clears validity rather than presenting the previous write's observation as the latest one.
template<class IO> void observeAfterWrite(PerCPU &p,const CPU &c,IO &io) {
    p.seenAfter=0;p.seenAfterValid=false;
    ++p.reads;++p.postWriteReads;
    p.seenAfterReadFailed=!io.read(Request,p.seenAfter);
    p.seenAfterValid=!p.seenAfterReadFailed;
    if (p.seenAfterValid && (c.features&(1U<<10)) && ((p.seenAfter^p.written)&UINT64_C(0xff000000)))
        ++p.eppMismatches;
}
// Engine::commit for one CPU, inside the mode-commit rendezvous on that CPU:
// read the request and compare it with the last value written here (the single-writer check of
// 2.7), re-read the capabilities, compose, write if different. The next commit's compare still
// owns the policy decision; the post-write read is diagnostic only. Budget: 2 reads plus exactly
// 1 post-read per successful write, at most 1 write.
template<class IO> void commit(PerCPU &p,const CPU &c,IO &io,const Row &row,bool capped) {
    p.foreign=p.fault=false;
    uint64_t now=0, caps=0;
    ++p.reads;
    if (!io.read(Request,now)) {p.fault=true;return;}
    p.seen=now;
    if (now!=p.written) {p.foreign=true;return;}
    ++p.reads;
    if (!io.read(Capabilities,caps)) {p.fault=true;return;}
    p.caps=caps;
    const uint64_t value=compose(row,capped,c,caps);
    if (!value) {p.fault=true;return;}
    if (value==now) return;
    ++p.writes;
    if (!writeRequest(io,value)) {p.fault=true;return;}
    p.written=value;
    observeAfterWrite(p,c,io);
}
// The static fallback (2.6): the validated startup request on this CPU, written once.
template<class IO> void commitStatic(PerCPU &p,const CPU &c,IO &io) {
    ++p.writes;
    if (writeRequest(io,c.proposed)) {
        p.written=c.proposed;p.fault=false;observeAfterWrite(p,c,io);
    } else p.fault=true;
}
// S0 is a retained hardware transition. Before making another policy write, prove the CPU
// still holds our pre-sleep request and that its HWP bounds can still describe that request.
template<class IO> bool retainedRequest(IO &io,uint64_t expected,uint64_t &caps) {
    uint64_t enable=0,request=0;
    if(!io.read(Enable,enable) || !(enable&1) || !io.read(Request,request) || request!=expected ||
       !io.read(Capabilities,caps)) return false;
    const auto minimum=request&255,maximum=(request>>8)&255;
    return maximum && minimum<=maximum && minimum>=((caps>>24)&255) && maximum<=(caps&255);
}
struct Engine {
    State state {State::Off};
    Mode mode {Mode::Performance}, target {Mode::Performance};
    Table rows {};
    Cap cap {};
    PerCPU cpu[MaxCPUs] {};
    bool capApplied {};               // the cap state the CPUs hold
    bool standbyTarget {};            // commit composes StandbyRow instead of rows[target]
    bool standbyApplied {};           // the CPUs hold StandbyRow rather than rows[mode]
    uint32_t commits {}, statics {};
    int faultCPU {-1}, foreignCPU {-1};
    uint64_t foreignValue {}, lastCommitNS {};
};
inline const char *policyName(const Engine &e) {
    return e.standbyApplied?"standby":modeName(e.mode);
}
constexpr uint64_t CommitIntervalNS = 1000000000ULL;
// After startup's apply() succeeded on every CPU: the engine owns the request it wrote there.
inline void start(Engine &e,const CPU *cpus,const Options &startup,Mode boot) {
    e.rows=table(startup);e.mode=Mode::Performance;e.target=boot;
    e.standbyTarget=e.standbyApplied=false;
    e.cap.trip=startup.capTrip;e.cap.release=startup.capRelease;
    for (unsigned i=0;i<MaxCPUs;++i) if (cpus[i].seen) e.cpu[i].written=cpus[i].readback;
    e.state=State::Dynamic;
}
// Whether the tick commits now: the target mode, standby row or cap differs from what the CPUs hold,
// at most once per second.
inline bool due(const Engine &e,uint64_t now) {
    if (e.state!=State::Dynamic) return false;
    const bool same=e.standbyTarget==e.standbyApplied && (e.standbyTarget || e.target==e.mode) &&
                    e.cap.capped==e.capApplied;
    if (same) return false;
    return !e.commits || now-e.lastCommitNS>=CommitIntervalNS;
}
inline const Row &row(const Engine &e,const CPU &c) {
    return e.standbyTarget?StandbyRow:e.rows.rows[unsigned(e.target)][cluster(c)];
}
// After the commit rendezvous. True = every CPU holds the engine's request; false = a fault or a
// foreign value somewhere: the engine goes static and the caller runs the static rendezvous.
inline bool finish(Engine &e,const CPU *cpus,uint64_t now) {
    ++e.commits;e.lastCommitNS=now;
    for (unsigned i=0;i<MaxCPUs;++i) if (cpus[i].seen) {
        const auto &p=e.cpu[i];
        if (p.foreign && e.foreignCPU<0) {e.foreignCPU=int(i);e.foreignValue=p.seen;}
        if (p.fault && e.faultCPU<0) e.faultCPU=int(i);
    }
    if (e.foreignCPU>=0 || e.faultCPU>=0) {e.state=State::Static;++e.statics;return false;}
    e.standbyApplied=e.standbyTarget;
    if (!e.standbyTarget) e.mode=e.target;
    e.capApplied=e.cap.capped;
    return true;
}
// Runtime standby HWP hold: switches a dynamic engine to StandbyRow (min 0 -> HWP_LOWEST_PERF, Max::Guaranteed,
// EPP 192) for the dark interval and restores the requested mode before BigSurfXe relights the display, using the
// single-writer commit path so PerCPU::written stays authoritative and Engine::commit never observes a foreign
// IA32_HWP_REQUEST write.
// Linux correspondence (drivers/cpufreq/intel_pstate.c epp_values, intel_pstate_hwp_set, intel_cpufreq_adjust_perf,
// intel_pstate_suspend; arch/x86/include/asm/msr-index.h HWP_LOWEST_PERF, HWP_GUARANTEED_PERF, HWP_MOSTEFFICIENT_PERF,
// HWP_EPP_BALANCE_POWERSAVE): Linux maps EPP_INDEX_BALANCE_POWERSAVE ("balance_power") to HWP_EPP_BALANCE_POWERSAVE
// (0xc0 = 192) on Lunar Lake, caps non-turbo ceiling at HWP_GUARANTEED_PERF, keeps minimum at HWP_LOWEST_PERF, and
// leaves MSR_HWP_REQUEST unchanged across s2idle because userspace tasks are frozen before entering cpuidle C10.
// Runtime standby keeps work runnable, so the engine applies StandbyRow explicitly and
// tracks it separately from the requested mode to restore that mode on wake.
// The caller serializes enterStandby, leaveStandby and engineTick under engineLock.
struct StandbyHold {
    uint32_t active {};  // atomic: checked by engineTick, boostMarkActive and boostInputs
    bool applied {};
    bool preStandby {}, standbyHeld {};
    State preState {State::Off};
    State standbyState {State::Off};
    Mode preMode {Mode::Performance};
    Mode standbyMode {Mode::Performance};
    uint64_t cpu0Written {}, cpu4Written {};
};
inline bool standbyActive(const StandbyHold &hold) {
    return __atomic_load_n(&hold.active,__ATOMIC_SEQ_CST)!=0;
}
template<class CommitFn,class QuiesceFn>
inline void enterStandby(Engine &e,StandbyHold &hold,bool lifecycleRunning,uint64_t now,
                         CommitFn &&commitNow,QuiesceFn &&quiesceAfterActive) {
    if (__atomic_load_n(&hold.active,__ATOMIC_ACQUIRE)) return;
    hold.applied=false;
    hold.preStandby=e.standbyApplied;
    hold.standbyHeld=e.standbyApplied;
    hold.preState=e.state;
    hold.standbyState=e.state;
    hold.preMode=e.mode;
    hold.standbyMode=e.mode;
    hold.cpu0Written=e.cpu[0].written;
    hold.cpu4Written=e.cpu[4].written;
    __atomic_store_n(&hold.active,1u,__ATOMIC_SEQ_CST);
    const bool boostDirty=quiesceAfterActive();
    if (e.state!=State::Dynamic || !lifecycleRunning) return;
    __atomic_store_n(&e.standbyTarget,true,__ATOMIC_RELEASE);
    if (!e.standbyApplied || e.cap.capped!=e.capApplied || boostDirty) commitNow(now);
    hold.applied=e.state==State::Dynamic && e.standbyApplied;
    hold.standbyHeld=e.standbyApplied;
    hold.standbyState=e.state;
    hold.standbyMode=e.mode;
    hold.cpu0Written=e.cpu[0].written;
    hold.cpu4Written=e.cpu[4].written;
}
template<class CommitFn>
inline void enterStandby(Engine &e,StandbyHold &hold,bool lifecycleRunning,uint64_t now,CommitFn &&commitNow) {
    enterStandby(e,hold,lifecycleRunning,now,commitNow,[]{return false;});
}
struct StandbyLeave {
    bool wasActive {}, applied {}, resumeTick {};
    bool preStandby {}, standbyHeld {}, restoredStandby {};
    State preState {State::Off}, standbyState {State::Off}, restoredState {State::Off};
    Mode preMode {Mode::Performance}, standbyMode {Mode::Performance}, restoredMode {Mode::Performance};
    uint64_t cpu0Written {}, cpu4Written {};
};
template<class CommitFn>
inline void leaveStandby(Engine &e,StandbyHold &hold,Mode requested,bool lifecycleRunning,uint64_t now,
                         StandbyLeave &out,CommitFn &&commitNow) {
    out={};
    if (!__atomic_load_n(&hold.active,__ATOMIC_ACQUIRE)) {
        out.preStandby=out.standbyHeld=out.restoredStandby=e.standbyApplied;
        out.preState=out.standbyState=out.restoredState=e.state;
        out.preMode=out.standbyMode=out.restoredMode=e.mode;
        out.cpu0Written=e.cpu[0].written;
        out.cpu4Written=e.cpu[4].written;
        return;
    }
    __atomic_store_n(&hold.active,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&e.standbyTarget,false,__ATOMIC_RELEASE);
    out.wasActive=true;
    out.applied=hold.applied;
    out.preStandby=hold.preStandby;
    out.standbyHeld=hold.standbyHeld;
    out.preState=hold.preState;
    out.standbyState=hold.standbyState;
    out.preMode=hold.preMode;
    out.standbyMode=hold.standbyMode;
    out.cpu0Written=hold.cpu0Written;
    out.cpu4Written=hold.cpu4Written;
    if (e.state==State::Dynamic && lifecycleRunning) {
        __atomic_store_n(reinterpret_cast<uint8_t*>(&e.target),uint8_t(requested),__ATOMIC_RELEASE);
        if (e.standbyApplied || e.target!=e.mode || e.cap.capped!=e.capApplied) commitNow(now);
        out.resumeTick=e.state==State::Dynamic && lifecycleRunning;
    }
    out.restoredStandby=e.standbyApplied;
    out.restoredState=e.state;
    out.restoredMode=e.mode;
}
}}
