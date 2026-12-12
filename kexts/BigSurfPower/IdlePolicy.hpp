// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "Policy.hpp"
namespace bsp {
// Coordinates startup idle publication against XNU's PM callbacks (osfmk/i386/pmCPU.c:pmTimerSave,
// pmTimerRestore, pmMarkAllCPUsOff) and root-domain sleep notifications.
// Once pmKextRegister and initComplete publish the dispatch table, those callbacks can arrive on any CPU
// while initialize() is still finishing on its startup thread_call. Invalid is terminal: publishIdle()
// transitions Initializing -> IdleReady only when generation matches the pre-registration boot generation
// and rechecks valid() after the compare-exchange, so an invalidation before, during, or after startup
// leaves MWAIT permanently closed.
struct IdleLifecycle {
    enum : uint32_t { Invalid=0, Initializing=1, IdleReady=2, Sleeping=3, SleepingIdleReady=4 };
    uint32_t generation {1}, active {Initializing};
    void invalidate() {
        __atomic_store_n(&active,uint32_t(Invalid),__ATOMIC_RELEASE);
        __atomic_add_fetch(&generation,1,__ATOMIC_ACQ_REL);
    }
    bool idleReady() const {
        return __atomic_load_n(&active,__ATOMIC_ACQUIRE)==IdleReady;
    }
    bool publishIdle(uint32_t expectedGeneration=1) {
        if(__atomic_load_n(&generation,__ATOMIC_ACQUIRE)!=expectedGeneration)return false;
        uint32_t expected=Initializing;
        if(!__atomic_compare_exchange_n(&active,&expected,uint32_t(IdleReady),false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return false;
        return valid(expectedGeneration);
    }
    bool running() const {
        const auto state=__atomic_load_n(&active,__ATOMIC_ACQUIRE);
        return state==Initializing || state==IdleReady;
    }
    bool sleeping() const {
        const auto state=__atomic_load_n(&active,__ATOMIC_ACQUIRE);
        return state==Sleeping || state==SleepingIdleReady;
    }
    bool suspend() {
        uint32_t state=__atomic_load_n(&active,__ATOMIC_ACQUIRE);
        if(state!=Initializing && state!=IdleReady)return false;
        const uint32_t paused=state==IdleReady?SleepingIdleReady:Sleeping;
        if(!__atomic_compare_exchange_n(&active,&state,paused,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return false;
        __atomic_add_fetch(&generation,1,__ATOMIC_ACQ_REL);
        return true;
    }
    bool resume() {
        uint32_t state=__atomic_load_n(&active,__ATOMIC_ACQUIRE);
        if(state!=Sleeping && state!=SleepingIdleReady)return false;
        const uint32_t next=state==SleepingIdleReady?IdleReady:Initializing;
        return __atomic_compare_exchange_n(&active,&state,next,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    bool valid(uint32_t g) const {
        return idleReady() &&
            __atomic_load_n(&generation,__ATOMIC_ACQUIRE)==g &&
            idleReady();
    }
};

constexpr const char *RuntimeIdleAbsent="unavailable: idle opt-in absent";
inline bool runtimeIdleOptIn(bool c1,bool deep) {return c1 || deep;}

// Initialization keeps eligibility private until the idle lifecycle and root-domain will-sleep notifier both exist.
// This release/acquire publication is the only readiness contract used by concurrent sysctl arm and enter requests.
struct RuntimeDeepBackend {
    enum State : uint32_t {Initializing=0,Ready=1,Closed=2};
    uint32_t state {Initializing};
    bool ready() const {return __atomic_load_n(&state,__ATOMIC_ACQUIRE)==Ready;}
    bool publish(bool eligible,bool notifierRegistered,bool lifecyclePublished) {
        if(!eligible || !notifierRegistered || !lifecyclePublished)return false;
        uint32_t expected=Initializing;
        return __atomic_compare_exchange_n(&state,&expected,uint32_t(Ready),false,
                                           __ATOMIC_RELEASE,__ATOMIC_ACQUIRE);
    }
    void revoke() {__atomic_store_n(&state,uint32_t(Closed),__ATOMIC_RELEASE);}
    bool permits(uint32_t expectedLifecycle,uint32_t observedLifecycle,bool lifecycleValid) const {
        return ready() && lifecycleValid && expectedLifecycle==observedLifecycle;
    }
};

// Runtime C10 is a second gate inside the immutable boot-installed MachineIdle callback. All command-side transitions
// run under standbyGate; callback entry uses the atomic state/generation pair and an in-flight count. Closing changes
// the generation before the all-CPU drain, so a stale callback ticket cannot become admitted after close.
struct RuntimeDeepAdmission {
    enum State : uint32_t {Disarmed=0,Armed=1,Active=2,Closing=3};
    struct Entry {uint64_t generation {};uint32_t lifecycle {};bool counted {};};
    static constexpr uint64_t CountOne=UINT64_C(1)<<32;
    static State wordState(uint64_t word) {return State(uint32_t(word));}
    static uint32_t wordCount(uint64_t word) {return uint32_t(word>>32);}
    static constexpr uint64_t word(State state,uint32_t count=0) {return uint64_t(state)|(uint64_t(count)<<32);}

    uint64_t admission {word(Disarmed)},generation {1},closedGeneration {},entries {},entryAfterClose {},drainFailures {};
    uint32_t lifecycleGeneration {},invalidated {};

    uint64_t admissionWord() const {return __atomic_load_n(&admission,__ATOMIC_ACQUIRE);}
    State current() const {return wordState(admissionWord());}
    uint64_t currentGeneration() const {return __atomic_load_n(&generation,__ATOMIC_ACQUIRE);}
    uint32_t boundLifecycle() const {return __atomic_load_n(&lifecycleGeneration,__ATOMIC_ACQUIRE);}
    uint32_t inFlightCount() const {return wordCount(admissionWord());}
    uint64_t lastClosedGeneration() const {return __atomic_load_n(&closedGeneration,__ATOMIC_ACQUIRE);}
    uint64_t entryCount() const {return __atomic_load_n(&entries,__ATOMIC_ACQUIRE);}
    uint64_t entryAfterCloseCount() const {return __atomic_load_n(&entryAfterClose,__ATOMIC_ACQUIRE);}
    uint64_t drainFailureCount() const {return __atomic_load_n(&drainFailures,__ATOMIC_ACQUIRE);}
    bool quiesced() const {const auto value=admissionWord();const auto state=wordState(value);return (state==Disarmed || state==Armed) && !wordCount(value);}

    bool arm(uint32_t expectedLifecycle,uint32_t observedLifecycle,bool lifecycleValid) {
        if(__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE) || !lifecycleValid ||
           expectedLifecycle!=observedLifecycle || admissionWord()!=word(Disarmed))return false;
        uint64_t expected=word(Disarmed);
        __atomic_store_n(&lifecycleGeneration,expectedLifecycle,__ATOMIC_RELEASE);
        __atomic_add_fetch(&generation,1,__ATOMIC_ACQ_REL);
        if(__atomic_compare_exchange_n(&admission,&expected,word(Armed),false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE)) {
            if(!__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE))return true;
            invalidate();
            return false;
        }
        __atomic_store_n(&lifecycleGeneration,0u,__ATOMIC_RELEASE);
        return false;
    }
    bool activate(uint32_t expectedLifecycle,uint32_t observedLifecycle,bool lifecycleValid) {
        if(__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE) || !lifecycleValid ||
           expectedLifecycle!=observedLifecycle || boundLifecycle()!=expectedLifecycle ||
           admissionWord()!=word(Armed))return false;
        uint64_t expected=word(Armed);
        __atomic_add_fetch(&generation,1,__ATOMIC_ACQ_REL);
        if(!__atomic_compare_exchange_n(&admission,&expected,word(Active),false,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE))return false;
        if(!__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE))return true;
        invalidate();
        return false;
    }
    Entry beginEntry(uint32_t lifecycle) {
        Entry entry;
        if(__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE) || boundLifecycle()!=lifecycle)return entry;
        uint64_t expected=admissionWord();
        while(wordState(expected)==Active) {
            if(wordCount(expected)==UINT32_MAX)return entry;
            if(__atomic_compare_exchange_n(&admission,&expected,expected+CountOne,true,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                entry.generation=currentGeneration();entry.lifecycle=lifecycle;entry.counted=true;return entry;
            }
        }
        return entry;
    }
    bool commitEntry(Entry &entry) {
        if(!entry.counted)return false;
        const uint64_t before=admissionWord();
        const uint64_t closed=lastClosedGeneration();
        const bool valid=!__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE) &&
            wordState(before)==Active && currentGeneration()==entry.generation &&
            boundLifecycle()==entry.lifecycle && entry.generation>closed && admissionWord()==before;
        if(!valid) {leave(entry);return false;}
        __atomic_add_fetch(&entries,UINT64_C(1),__ATOMIC_RELAXED);
        if(entry.generation<=closed)__atomic_add_fetch(&entryAfterClose,UINT64_C(1),__ATOMIC_RELAXED);
        return true;
    }
    bool valid(uint64_t admitted,uint32_t lifecycle) const {
        return admitted && !__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE) &&
            current()==Active && currentGeneration()==admitted && boundLifecycle()==lifecycle &&
            admitted>lastClosedGeneration();
    }
    void leave(Entry &entry) {
        if(!entry.counted)return;
        entry.counted=false;
        const uint64_t after=__atomic_sub_fetch(&admission,CountOne,__ATOMIC_ACQ_REL);
        if(after==word(Closing) && __atomic_load_n(&invalidated,__ATOMIC_ACQUIRE)) {
            uint64_t expected=word(Closing);
            if(__atomic_compare_exchange_n(&admission,&expected,word(Disarmed),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
                __atomic_store_n(&lifecycleGeneration,0u,__ATOMIC_RELEASE);
        }
    }
    bool beginClose() {
        uint64_t expected=admissionWord();
        while(wordState(expected)!=Disarmed && wordState(expected)!=Closing) {
            const uint64_t closing=word(Closing,wordCount(expected));
            if(__atomic_compare_exchange_n(&admission,&expected,closing,true,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                const uint64_t old=__atomic_fetch_add(&generation,UINT64_C(1),__ATOMIC_ACQ_REL);
                __atomic_store_n(&closedGeneration,old,__ATOMIC_RELEASE);
                return true;
            }
        }
        return false;
    }
    // Closes runtime C10 admission without an all-CPU rendezvous for paths where XNU cannot run one:
    // acpi_sleep_kernel invokes pmTimerSave after pmCPUExitHaltToOff and lapic_shutdown, and invokes
    // pmMarkAllCPUsOff and pmTimerRestore on wake before APs restart (osfmk/i386/acpi.c). Transitions
    // Armed/Active to Closing (revoking tickets via generation/closedGeneration), completes Disarmed
    // immediately when inFlightCount is zero, and lets leave() complete Disarmed if a non-sleep fault
    // path invalidated while another CPU was still inside machineIdle.
    void invalidate() {
        __atomic_store_n(&invalidated,1u,__ATOMIC_RELEASE);
        beginClose();
        uint64_t expected=word(Closing);
        if(__atomic_compare_exchange_n(&admission,&expected,word(Disarmed),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))
            __atomic_store_n(&lifecycleGeneration,0u,__ATOMIC_RELEASE);
    }
    bool finishClose(bool disarm) {
        const bool terminal=__atomic_load_n(&invalidated,__ATOMIC_ACQUIRE)!=0;
        if(terminal)disarm=true;
        uint64_t expected=word(Closing);
        if(!__atomic_compare_exchange_n(&admission,&expected,word(disarm?Disarmed:Armed),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            if(terminal && expected==word(Disarmed))return true;
            __atomic_add_fetch(&drainFailures,UINT64_C(1),__ATOMIC_RELAXED);return false;
        }
        if(disarm)__atomic_store_n(&lifecycleGeneration,0u,__ATOMIC_RELEASE);
        return true;
    }
};

// Shared terminal invalidator for XNU PM callbacks (pmTimerStateSave, pmTimerStateRestore,
// markAllCPUsOff) and runtime topology/HWP fault paths. Runs with interrupts disabled and slave CPUs
// offline on the acpi_sleep_kernel path, so it never blocks or issues an all-CPU rendezvous.
inline void invalidateIdleLifecycle(IdleLifecycle &lifecycle,RuntimeDeepBackend &backend,
                                    RuntimeDeepAdmission &admission,uint32_t &pinReady,
                                    uint64_t &lateLifecycle) {
    backend.revoke();
    __atomic_store_n(&pinReady,0u,__ATOMIC_RELEASE);
    if(admission.current()!=RuntimeDeepAdmission::Disarmed || admission.inFlightCount())
        __atomic_add_fetch(&lateLifecycle,UINT64_C(1),__ATOMIC_RELAXED);
    admission.invalidate();
    lifecycle.invalidate();
}

inline bool idleAdmissionValid(const IdleLifecycle &lifecycle,uint32_t generation,
                               const RuntimeDeepAdmission &admission,bool requiresRuntime,
                               uint64_t runtimeToken,uint32_t runtimeLifecycle) {
    return lifecycle.valid(generation) &&
        (!requiresRuntime || admission.valid(runtimeToken,runtimeLifecycle));
}

struct StartupPublication {
    bool live {};
    bool idlePublished {};
    bool backendPublished {};
};

// Finalizes startup after pmKextRegister and initComplete made the PM callbacks live.
// Rechecks that the lifecycle is still running in `bootGeneration` before and after publishing
// IdleReady and RuntimeDeepBackend; if a PM callback invalidated the lifecycle during startup,
// revokes backend/pin readiness and returns live=false so the reset-required state stays intact.
inline StartupPublication finishStartupLifecycle(IdleLifecycle &lifecycle,uint32_t bootGeneration,
                                                 bool success,bool idleOptIn,
                                                 bool runtimeDeepEligible,bool sleepNotifierReady,
                                                 RuntimeDeepBackend &backend,uint32_t &pinReady) {
    StartupPublication out {};
    if(!success || !lifecycle.running() ||
       __atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE)!=bootGeneration) {
        backend.revoke();
        __atomic_store_n(&pinReady,0u,__ATOMIC_RELEASE);
        return out;
    }
    if(idleOptIn) {
        out.idlePublished=lifecycle.publishIdle(bootGeneration);
        if(!out.idlePublished) {
            backend.revoke();
            __atomic_store_n(&pinReady,0u,__ATOMIC_RELEASE);
            return out;
        }
    }
    out.backendPublished=backend.publish(runtimeDeepEligible,sleepNotifierReady,out.idlePublished);
    out.live=lifecycle.running() &&
        __atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE)==bootGeneration &&
        (!idleOptIn || lifecycle.valid(bootGeneration));
    if(!out.live) {
        backend.revoke();
        __atomic_store_n(&pinReady,0u,__ATOMIC_RELEASE);
        out.idlePublished=false;
        out.backendPublished=false;
    }
    return out;
}
// System sleep: the 1 s sample (an all-CPU rendezvous and registry writes) and the engine
// tick (MSR commits) must not run while the CPUs go down for sleep or the hibernation image write.
// The root domain's priority will-sleep ends them: invalidation is terminal, so each call's next run
// sees Invalid and does not re-arm, and no new per-CPU local sample starts. Before this, only
// pmTimerStateSave/markAllCPUsOff invalidated, inside acpi_sleep_kernel with the other CPUs off.
// Linux intel_pstate_suspend likewise marks the CPU suspended and cancels its pending work.
// Returns whether a live lifecycle was ended.
inline bool quiesceForSleep(IdleLifecycle &l,uint32_t &localSampling) {
    const bool live=l.running();
    __atomic_store_n(&localSampling,0u,__ATOMIC_RELEASE);
    if(live)l.invalidate();
    return live;
}
inline bool mwaitHint(uint32_t substates,unsigned hint) {
    if (hint>255) return false;
    const unsigned encoding=(hint>>4)+1;
    if (encoding>7) return false;
    const unsigned count=(substates>>(encoding*4))&15;
    return count && (hint&15)<count;
}
inline bool c1Supported(const CPU &c) {
    return c.seen && (c.leaf1c&(1U<<3)) && (c.monitorFlags&3)==3 &&
        c.monitorMin && c.monitorMin<=c.monitorMax && c.monitorMax<=64 &&
        mwaitHint(c.mwait,0);
}
struct DeepEvidence {
    bool firmware {}, mapped {}, busMasterSafe {}, arat {}, deadline {}, tlb {}, lifecycle {};
};
inline bool deepEligible(const CPU &c,unsigned hint,uint64_t budgetUS,uint64_t latencyUS,
                         uint64_t minimumUS,const DeepEvidence &e) {
    return hint>=0x10 && c1Supported(c) && mwaitHint(c.mwait,hint) &&
        e.firmware && e.mapped && e.busMasterSafe && e.arat && e.deadline && e.tlb && e.lifecycle &&
        latencyUS<=budgetUS && minimumUS<=budgetUS-latencyUS;
}
}
namespace bsp {
// The same bounded sequence is exercised by the host event-order harness.
// Transport::halt must be one contiguous sti;hlt;cli sequence.
template<class T> bool idleOnce(T &transport,bool capable,uint32_t generation) {
    if (!transport.interruptsDisabled()) return false;
    if (!capable || !transport.lifecycleValid(generation)) {transport.halt();return false;}
    transport.monitor();
    if (transport.pending() || !transport.lifecycleValid(generation)) return false;
    transport.mwait(); // hint=0, ECX=1, IF remains zero
    return true;
}
}

namespace bsp {
// XNU setPop (osfmk/i386/rtclock.c) records EndOfAllTime and a zero LAPIC pop on disarm.
// An interrupt ends an untimed MWAIT with ECX[0] set, so every qualified row fits.
// Both callers are inside deep admission and re-read these absolute nanosecond times on this CPU.
constexpr uint64_t UntimedBudgetUS=UINT64_MAX;
constexpr uint64_t TimerClear=UINT64_MAX;
inline uint64_t deadlineBudgetUS(uint64_t requested,uint64_t actual,uint64_t now) {
    if(requested==TimerClear && !actual)return UntimedBudgetUS;
    if(!requested || requested==TimerClear || !actual || actual==UINT64_MAX)return 0;
    const uint64_t deadline=requested<actual?requested:actual;
    return deadline>now?(deadline-now)/1000:0;
}
template<class T> bool idleHintOnce(T &transport,bool capable,uint32_t generation,unsigned hint) {
    if(!transport.interruptsDisabled())return false;
    if(!capable || !transport.lifecycleValid(generation)){transport.halt();return false;}
    transport.monitor();
    if(transport.pending() || !transport.lifecycleValid(generation))return false;
    // Recheck the timer budget after MONITOR, immediately before the selected deep hint.
    if(hint && !transport.deepBudgetValid(hint))hint=0;
    if(!transport.lifecycleValid(generation))return false;
    transport.mwaitHint(hint);return true;
}

struct MachineIdleTicket {
    RuntimeDeepAdmission::Entry runtimeEntry {};
    uint64_t runtimeToken {};
    uint32_t generation {};
    bool runtimeDeep {};
    bool useDeep {};
    bool requiresRuntime {};
};

inline MachineIdleTicket beginMachineIdle(const IdleLifecycle &lifecycle,
                                          RuntimeDeepAdmission &admission,
                                          bool bootDeep) {
    MachineIdleTicket ticket {};
    ticket.generation=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    ticket.runtimeEntry=admission.beginEntry(ticket.generation);
    ticket.runtimeDeep=admission.commitEntry(ticket.runtimeEntry);
    ticket.runtimeToken=ticket.runtimeDeep?ticket.runtimeEntry.generation:0;
    ticket.useDeep=bootDeep || ticket.runtimeDeep;
    ticket.requiresRuntime=ticket.runtimeDeep && !bootDeep;
    return ticket;
}

template<class T>
inline bool executeMachineIdle(T &transport,const MachineIdleTicket &ticket,
                               bool bootC1,bool capable,unsigned hint) {
    if(ticket.useDeep)return idleHintOnce(transport,capable,ticket.generation,hint);
    if(bootC1)return idleOnce(transport,capable,ticket.generation);
    transport.halt(); // The inactive runtime policy keeps XNU's ordinary pal_hlt behavior.
    return false;
}
}
