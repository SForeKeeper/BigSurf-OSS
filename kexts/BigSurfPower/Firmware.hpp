// Processor discovery maps enabled MADT entries to per-CPU _CST rows for XNU idle entry.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "IdlePolicy.hpp"
namespace bsp { namespace firmware {
constexpr unsigned MaxMappings=64, MaxStates=16;
inline uint32_t u32(const uint8_t *p) {return uint32_t(p[0])|(uint32_t(p[1])<<8)|(uint32_t(p[2])<<16)|(uint32_t(p[3])<<24);}
inline void put32(uint8_t *p,uint32_t v) {p[0]=uint8_t(v);p[1]=uint8_t(v>>8);p[2]=uint8_t(v>>16);p[3]=uint8_t(v>>24);}
// Linux arch/x86/include/asm/acpi.h:arch_acpi_set_proc_cap_bits with the bits of
// include/acpi/proc_cap_intel.h, advertised via _OSC/_PDC before _CST so firmware
// (Surface SSDT9 GCAP -> \PF00..\PF07, SSDT4 _CST) exposes FFixedHW MWAIT
// descriptors instead of latching SystemIO fallbacks on first _CST read.
// On this CPU (EST, ACPI, HWP, MWAIT) the value is 0x1bbf, as on Linux.
constexpr uint32_t ProcCapCCapabilitySMP=0x031a, ProcCapSMPTSWCoord=0x0080;
constexpr uint32_t ProcCapESTCapabilitySWSMP=0x082b, ProcCapTFFH=0x0004, ProcCapCollabProcPerf=0x1000;
constexpr uint32_t ProcCapC1FFH=0x0100, ProcCapC2C3FFH=0x0200;
constexpr uint8_t ProcessorOSCUUID[16]={
    0x16,0xa6,0x77,0x40,0x0c,0x29,0xbe,0x47,0x9e,0xbd,0xd8,0x70,0x58,0x71,0x39,0x53
};
inline uint32_t processorCapabilities(const CPU &cpu) {
    uint32_t cap=ProcCapCCapabilitySMP|ProcCapSMPTSWCoord;
    if(cpu.leaf1c&(1U<<7))cap|=ProcCapESTCapabilitySWSMP;   // EST
    if(cpu.leaf1d&(1U<<22))cap|=ProcCapTFFH;                // ACPI thermal MSRs
    if(cpu.features&(1U<<7))cap|=ProcCapCollabProcPerf;     // HWP
    if(!(cpu.leaf1c&(1U<<3)))cap&=~(ProcCapC1FFH|ProcCapC2C3FFH); // no MWAIT
    return cap;
}
inline void buildOSCBuffer(uint32_t cap,uint8_t (&out)[8]) {put32(out,0);put32(out+4,cap);}
inline void buildPDCBuffer(uint32_t cap,uint8_t (&out)[12]) {put32(out,1);put32(out+4,1);put32(out+8,cap);}
// Linux acpi_run_osc/acpi_osc_error_check: the reply must be as long as the request;
// in commit mode only "invalid UUID" (bit 2) fails, other error bits are tolerated.
inline bool oscStatusOK(const uint8_t *p,size_t size) {return p && size==8 && !(u32(p)&0x04U);}
struct Mapping {uint32_t uid {},apic {};};
struct Map {Mapping entries[MaxMappings] {};unsigned count {};};
inline bool parseMADT(const uint8_t *p,size_t size,Map &out) {
    Map value;
    if (!p || size<44 || size>65536 || p[0]!='A' || p[1]!='P' || p[2]!='I' || p[3]!='C' || u32(p+4)!=size) return false;
    unsigned checksum=0;for(size_t i=0;i<size;++i)checksum+=p[i];if(checksum&255)return false;
    for(size_t off=44;off<size;) {
        if(size-off<2 || p[off+1]<2 || p[off+1]>size-off)return false;
        const auto *r=p+off;const unsigned length=r[1];Mapping entry;bool enabled=false;
        if(r[0]==0) {if(length!=8)return false;entry.uid=r[2];entry.apic=r[3];enabled=(u32(r+4)&1)!=0;}
        if(r[0]==9) {if(length!=16)return false;entry.apic=u32(r+4);enabled=(u32(r+8)&1)!=0;entry.uid=u32(r+12);}
        // Linux map_lapic_id and map_x2apic_id skip disabled firmware slots, which may reuse IDs.
        if(enabled) {
            if(value.count==MaxMappings)return false;
            for(unsigned i=0;i<value.count;++i)
                if(value.entries[i].uid==entry.uid || value.entries[i].apic==entry.apic)return false;
            value.entries[value.count++]=entry;
        }
        off+=length;
    }
    if(!value.count)return false;out=value;return true;
}
inline bool mapUID(const Map &map,uint32_t uid,uint32_t &apic) {
    for(unsigned i=0;i<map.count;++i) if(map.entries[i].uid==uid) {apic=map.entries[i].apic;return true;}
    return false;
}
struct Candidate {
    unsigned hint {}, type {}, latencyUS {}, powerMW {};
    bool busMasterCheck {},valid {};
};
struct CPUTable {
    const char *firmwareStatus {"unavailable: opt-in required"};
    Candidate states[MaxStates] {};
    unsigned stateCount {};
    bool firmwareMapped {};
};
struct Inventory {
    CPUTable tables[MaxCPUs] {};
    uint32_t c10Mask {};  // Set only when every standby CPU qualifies.
};

// Startup probes before installing MachineIdle. A deferred first arm probes under standbyGate.
// AML may block while telemetry reads. Publish once, after the final CPU and mask are ready.
class Discovery {
    Inventory inventory {};
    const Inventory *published {};
public:
    const Inventory *read() const { return __atomic_load_n(&published,__ATOMIC_ACQUIRE); }

    template<class Inspect> const Inventory &probe(Inspect inspect) {
        if (!read()) {
            inspect(inventory);
            __atomic_store_n(&published,static_cast<const Inventory *>(&inventory),__ATOMIC_RELEASE);
        }
        return inventory;
    }
};
enum class MappingResult { Selected, Ignored, Ambiguous };
struct MappingChoice {
    unsigned priority {};
    bool ambiguous {};
    MappingResult consider(bool processorDevice) {
        const unsigned incoming=processorDevice?2:1;
        if(incoming<priority)return MappingResult::Ignored;
        if(incoming>priority) {
            priority=incoming;ambiguous=false;return MappingResult::Selected;
        }
        ambiguous=true;return MappingResult::Ambiguous;
    }
};
// Only a single ACPI Generic Register resource (large item 0x82, payload12)
// followed by EndTag is accepted. Intel native MWAIT uses GAS bit_offset=2.
inline bool parseCSTResource(const uint8_t *p,size_t size,Candidate &out) {
    if(!p || size!=17 || p[0]!=0x82 || p[1]!=12 || p[2]!=0 || p[15]!=0x79 ||
       p[3]!=0x7f || p[5]!=2)return false;
    if(p[16]) {unsigned sum=0;for(size_t i=0;i<size;++i)sum+=p[i];if(sum&255)return false;}
    for(unsigned i=8;i<15;++i)if(p[i])return false;
    out.hint=p[7];out.busMasterCheck=(p[6]&2)!=0;out.valid=true;return true;
}
// The _CST reader retains rows independently, as in Linux acpi_processor_evaluate_cst.
// acpi_processor_ffh_cstate_probe_cpu requires interrupt-break MWAIT on the target CPU.
// XNU's MachineIdle also needs hint 0 for its short-deadline fallback and a monitor range
// that fits our per-CPU line. The probe uses CPUID captured on the CPU named by the MADT.
inline bool appendCST(const CPU &cpu,const uint8_t *resource,size_t size,
                      uint64_t type,uint64_t latency,uint64_t power,
                      Candidate *states,unsigned &count) {
    if(count>=MaxStates || !type || type>3 || latency>UINT32_MAX || power>UINT32_MAX)return false;
    Candidate value;
    if(!c1Supported(cpu) || !parseCSTResource(resource,size,value) || !mwaitHint(cpu.mwait,value.hint))return false;
    value.type=unsigned(type);value.latencyUS=unsigned(latency);value.powerMW=unsigned(power);
    // Multiple firmware rows may advertise the same MWAIT hint with distinct
    // latency/BM requirements. Preserve them; selection checks each row.
    states[count++]=value;return true;
}
// XNU IOService::requireMaxInterruptDelay (iokit/Kernel/IOService.cpp:requireMaxCpuDelay, 25G241)
// forwards the tightest active UInt32 nanosecond cap through ml_set_maxintdelay and passes -1U
// (UINT32_MAX) when the last holder clears its cap; pmCPU.c starts at DELAY_UNSET (UINT64_MAX).
// Linux drivers/cpuidle/cpuidle.c:find_deepest_state and cpuidle_governor_latency_req reject rows
// whose exit_latency_ns exceeds the active cap even when no local timer is armed.
constexpr uint64_t UnrestrictedMaxIntDelayNS=UINT32_MAX;
constexpr uint64_t UnsetMaxIntDelayNS=UINT64_MAX;
inline bool maxIntDelayAllowed(unsigned latencyUS,uint64_t maxIntDelayNS) {
    return maxIntDelayNS>=UnrestrictedMaxIntDelayNS || uint64_t(latencyUS)*UINT64_C(1000)<=maxIntDelayNS;
}
inline int selectDeep(const CPU &cpu,const Candidate *states,unsigned count,uint64_t budgetUS,
                      const DeepEvidence &e,uint64_t maxIntDelayNS=UnsetMaxIntDelayNS) {
    if(count>MaxStates)return -1;
    // intel_idle_init_cstates_acpi_cst registers states in firmware order. The hint is an opcode.
    while(count) {
        const auto &s=states[--count];
        if(s.valid && s.type>1 && s.latencyUS && !s.busMasterCheck &&
           maxIntDelayAllowed(s.latencyUS,maxIntDelayNS) &&
           deepEligible(cpu,s.hint,budgetUS,s.latencyUS,uint64_t(s.latencyUS)*3,e))return int(count);
    }
    return -1;
}
inline int deepestUntimed(const CPU &cpu,const Candidate *states,unsigned count) {
    DeepEvidence evidence {true,true,true,true,true,true,true};
    evidence.arat=(cpu.features&(1U<<2)) && cpu.invariantTSC;
    return selectDeep(cpu,states,count,UntimedBudgetUS,evidence);
}
// Static firmware capability on one CPU, distinct from completed MWAIT request evidence (#409).
inline int qualifiedDeep(const CPU &cpu,const CPUTable &table) {
    return table.firmwareMapped?deepestUntimed(cpu,table.states,table.stateCount):-1;
}
// Keep the per-row tolerance of acpi_processor_evaluate_cst. A mixed table can supply
// usable FFH rows because MachineIdle handles each hint independently of the omitted methods.
template<class PublishSource> bool acceptCST(const CPU &cpu,CPUTable &table,PublishSource publishSource) {
    if(deepestUntimed(cpu,table.states,table.stateCount)<0) {
        table.stateCount=0;
        return false;
    }
    publishSource();
    return true;
}
// Runtime standby advertises C10 only when its ordinary selection on an untimed CPU requests that hint.
constexpr unsigned C10Hint=0x60;
inline bool runtimeC10Qualified(const CPU &cpu,const Candidate *states,unsigned count) {
    const int selected=deepestUntimed(cpu,states,count);
    return selected>=0 && states[selected].hint==C10Hint;
}
inline bool selectedBudgetValid(const Candidate *states,unsigned count,int selected,
                                unsigned hint,uint64_t budgetUS,
                                uint64_t maxIntDelayNS=UnsetMaxIntDelayNS) {
    if(selected<0 || count>MaxStates || unsigned(selected)>=count)return false;
    const auto &s=states[selected];
    return s.valid && s.type>1 && s.hint==hint && s.latencyUS && !s.busMasterCheck &&
        maxIntDelayAllowed(s.latencyUS,maxIntDelayNS) &&
        budgetUS>=10 && uint64_t(s.latencyUS)*4<=budgetUS-10;
}
// Last completed deep FFH MWAIT request on one CPU, tagged with the IdleLifecycle generation and
// RuntimeDeepAdmission generation (0 for boot-deep entry outside an active standby interval) (#409).
// Written only on the owning CPU inside machineIdle with IF=0 after mwaitHint returns; read by
// publishCpuIdleState under the odd/even sequence count so row and generations never tear.
struct DeepSelection {
    uint32_t seq {};
    int row {-1};
    uint32_t lifecycleGeneration {};
    uint64_t runtimeGeneration {};
};
struct DeepSelectionSnapshot {
    int row {-1};
    uint32_t lifecycleGeneration {};
    uint64_t runtimeGeneration {};
    bool consistent {};
};
inline void recordEnteredDeep(DeepSelection &sel,int selected,
                              uint32_t lifecycleGeneration,uint64_t runtimeGeneration) {
    const uint32_t s=__atomic_load_n(&sel.seq,__ATOMIC_RELAXED);
    __atomic_store_n(&sel.seq,s+1U,__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&sel.row,selected,__ATOMIC_RELAXED);
    __atomic_store_n(&sel.lifecycleGeneration,lifecycleGeneration,__ATOMIC_RELAXED);
    __atomic_store_n(&sel.runtimeGeneration,runtimeGeneration,__ATOMIC_RELAXED);
    __atomic_store_n(&sel.seq,s+2U,__ATOMIC_RELEASE);
}
inline DeepSelectionSnapshot readDeepSelection(const DeepSelection &sel,unsigned tries=8) {
    for(unsigned i=0;i<tries;++i) {
        const uint32_t before=__atomic_load_n(&sel.seq,__ATOMIC_ACQUIRE);
        if(before&1U)continue;
        DeepSelectionSnapshot out;
        out.row=__atomic_load_n(&sel.row,__ATOMIC_RELAXED);
        out.lifecycleGeneration=__atomic_load_n(&sel.lifecycleGeneration,__ATOMIC_RELAXED);
        out.runtimeGeneration=__atomic_load_n(&sel.runtimeGeneration,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(__atomic_load_n(&sel.seq,__ATOMIC_RELAXED)==before) {
            out.consistent=true;
            return out;
        }
    }
    return {};
}
// Per-CPU software idle counters and last-deep-request state shared by machineIdle, standby
// snapshots, and IORegistry publication. cstCalls[j] tracks completed deep MWAIT requests for
// CPUTable::states[j] (matching Linux drivers/cpuidle/cpuidle.c:cpuidle_enter_state usage++),
// while deepSelection records the most recent completed deep row in the active epoch (#402, #409).
struct IdleCounters {
    uint64_t idleCalls {}, mwaitCalls {}, hltCalls {}, deepCalls {}, softwareIdleNS {};
    uint64_t c10Calls {}, untimedCalls {};
    uint64_t cstCalls[MaxStates] {};
    DeepSelection deepSelection {};
};
// Shared per-CPU idle entry pipeline called from machineIdle with IF=0 (#402, #409):
// 1. Acquire a generation-bound MachineIdleTicket from lifecycle and runtimeDeepAdmission.
// 2. When deep entry is permitted and _CST is mapped, evaluate deadline and maxIntDelayNS against
//    the CPU's _CST rows. Linux intel_idle_init holds a 20 us QoS cap until device_initcall_sync;
//    here IdleLifecycle::Initializing keeps all MWAIT closed until finishStartupLifecycle publishes
//    IdleReady, and XNU's live setMaxIntDelay cap bounds exit latency afterwards.
// 3. Run executeMachineIdle (MONITOR, pending-IRQ and lifecycle recheck, post-MONITOR budget/latency
//    recheck, MWAIT or contiguous sti;hlt;cli fallback).
// 4. Account completed C1 or deep MWAIT requests before publishing deepSelection so any reader that
//    observes selected_deep >= 0 also observes deepCalls >= 1 and cstCalls[selected_deep] >= 1.
// 5. Run transport post-wait cleanup, release the runtime admission ticket, and account elapsed time.
template<class Transport>
inline uint64_t runMachineIdle(Transport &io,IdleCounters &counters,
                               const CPU &cpu,const Inventory *inventory,
                               const IdleLifecycle &lifecycle,
                               RuntimeDeepAdmission &admission,
                               bool bootC1,bool bootDeep,uint64_t startTime) {
    auto ticket=beginMachineIdle(lifecycle,admission,bootDeep);
    io.bindTicket(ticket);
    unsigned hint=0;
    const auto *firmware=ticket.useDeep?inventory:nullptr;
    if(firmware && io.cpu<MaxCPUs && firmware->tables[io.cpu].firmwareMapped &&
       io.bindTable(firmware->tables[io.cpu])) {
        const uint64_t budget=io.budgetAt(startTime);
        if(ticket.runtimeDeep && budget==UntimedBudgetUS)
            __atomic_fetch_add(&counters.untimedCalls,UINT64_C(1),__ATOMIC_RELAXED);
        DeepEvidence evidence;
        evidence.firmware=true;evidence.mapped=true;evidence.busMasterSafe=true;
        evidence.arat=(cpu.features&(1U<<2)) && cpu.invariantTSC;
        evidence.deadline=budget>10;evidence.tlb=true;
        evidence.lifecycle=io.lifecycleValid(ticket.generation);
        const auto &table=firmware->tables[io.cpu];
        io.selected=selectDeep(cpu,table.states,table.stateCount,
                               budget>10?budget-10:0,evidence,io.readMaxIntDelayNS());
        if(io.selected>=0)hint=table.states[io.selected].hint;
    }
    const bool used=executeMachineIdle(io,ticket,bootC1,c1Supported(cpu),hint);
    if(used && io.enteredHint && io.selected>=0 && unsigned(io.selected)<MaxStates) {
        __atomic_fetch_add(&counters.cstCalls[io.selected],UINT64_C(1),__ATOMIC_RELAXED);
        if(io.enteredHint==C10Hint)
            __atomic_fetch_add(&counters.c10Calls,UINT64_C(1),__ATOMIC_RELAXED);
        __atomic_fetch_add(&counters.deepCalls,UINT64_C(1),__ATOMIC_RELEASE);
        recordEnteredDeep(counters.deepSelection,io.selected,ticket.generation,
                          ticket.runtimeDeep?ticket.runtimeToken:UINT64_C(0));
    }
    __atomic_fetch_add(&counters.idleCalls,UINT64_C(1),__ATOMIC_RELAXED);
    if(used && !io.enteredHint)
        __atomic_fetch_add(&counters.mwaitCalls,UINT64_C(1),__ATOMIC_RELAXED);
    io.afterWait(ticket);
    if(io.halted)
        __atomic_fetch_add(&counters.hltCalls,UINT64_C(1),__ATOMIC_RELAXED);
    const uint64_t endTime=io.now();
    admission.leave(ticket.runtimeEntry);
    const uint64_t elapsed=endTime>=startTime?endTime-startTime:0;
    if(elapsed)
        __atomic_fetch_add(&counters.softwareIdleNS,elapsed,__ATOMIC_RELAXED);
    return elapsed;
}
// Enforces the epoch lifetime of last-request evidence (#409): selected_deep reports sel.row only
// while lifecycleState is IdleReady in sel.lifecycleGeneration (retiring pre-sleep rows on S0ix
// resume and all rows on Initializing/Sleeping/Invalid), and while sel.runtimeGeneration matches
// the active RuntimeDeepAdmission generation during standby or 0 under boot-deep outside standby.
inline int publishedSelectedDeep(bool bootDeep,unsigned stateCount,
                                 uint32_t lifecycleState,uint32_t lifecycleGeneration,
                                 RuntimeDeepAdmission::State runtimeState,uint64_t runtimeGeneration,
                                 uint32_t boundLifecycle,uint64_t lastClosedGeneration,
                                 bool runtimeInvalidated,const DeepSelectionSnapshot &sel) {
    if(!sel.consistent || sel.row<0 || stateCount>MaxStates || unsigned(sel.row)>=stateCount)return -1;
    if(lifecycleState!=IdleLifecycle::IdleReady || sel.lifecycleGeneration!=lifecycleGeneration)return -1;
    if(runtimeState==RuntimeDeepAdmission::Active) {
        if(runtimeInvalidated || !runtimeGeneration || runtimeGeneration<=lastClosedGeneration ||
           boundLifecycle!=lifecycleGeneration)return -1;
        return sel.runtimeGeneration==runtimeGeneration?sel.row:-1;
    }
    if(!bootDeep)return -1;
    return sel.runtimeGeneration==0?sel.row:-1;
}
struct CpuIdlePublication {
    uint64_t idleCalls {}, mwaitCalls {}, deepCalls {}, hltCalls {}, softwareIdleNS {};
    uint64_t cstCalls[MaxStates] {};
    uint64_t runtimeGeneration {};
    uint64_t maxIntDelayNS {UnsetMaxIntDelayNS};
    uint32_t lifecycleGeneration {};
    uint32_t lifecycleState {};
    uint32_t inFlightCount {};
    RuntimeDeepAdmission::State runtimeState {RuntimeDeepAdmission::Disarmed};
    int qualifiedDeep {-1};
    int selectedDeep {-1};
    bool lifecycleRunning {};
    bool snapshotConsistent {};
};
// Captures one consistent per-CPU publication snapshot across IdleLifecycle, RuntimeDeepAdmission,
// DeepSelection, and IdleCounters so a single BigSurfPowerCPU<n> IORegistry row never straddles a
// lifecycle or standby transition (#409). Reads deepSelection before deepCalls/cstCalls to pair
// with runMachineIdle's release order; fails closed to selectedDeep = -1 on repeated contention.
inline CpuIdlePublication publishCpuIdleState(const CPU &cpu,const CPUTable &table,
                                              const IdleCounters &counters,
                                              const IdleLifecycle &lifecycle,
                                              const RuntimeDeepAdmission &admission,
                                              bool bootDeep,
                                              uint64_t maxIntDelayNS=UnsetMaxIntDelayNS,
                                              unsigned tries=8) {
    CpuIdlePublication out;
    out.qualifiedDeep=qualifiedDeep(cpu,table);
    out.maxIntDelayNS=maxIntDelayNS;
    for(unsigned attempt=0;attempt<tries;++attempt) {
        const uint32_t lifeState1=__atomic_load_n(&lifecycle.active,__ATOMIC_ACQUIRE);
        const uint32_t lifeGen1=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
        const uint64_t admWord1=admission.admissionWord();
        const uint64_t admGen1=admission.currentGeneration();
        const uint32_t admBound1=admission.boundLifecycle();
        const uint64_t admClosed1=admission.lastClosedGeneration();
        const uint32_t admInv1=__atomic_load_n(&admission.invalidated,__ATOMIC_ACQUIRE);
        const auto sel=readDeepSelection(counters.deepSelection,tries);
        const uint32_t lifeState2=__atomic_load_n(&lifecycle.active,__ATOMIC_ACQUIRE);
        const uint32_t lifeGen2=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
        const uint64_t admWord2=admission.admissionWord();
        const uint64_t admGen2=admission.currentGeneration();
        const uint32_t admBound2=admission.boundLifecycle();
        const uint64_t admClosed2=admission.lastClosedGeneration();
        const uint32_t admInv2=__atomic_load_n(&admission.invalidated,__ATOMIC_ACQUIRE);
        out.lifecycleState=lifeState2;
        out.lifecycleGeneration=lifeGen2;
        out.lifecycleRunning=lifeState2==IdleLifecycle::Initializing || lifeState2==IdleLifecycle::IdleReady;
        out.runtimeState=RuntimeDeepAdmission::wordState(admWord2);
        out.inFlightCount=RuntimeDeepAdmission::wordCount(admWord2);
        out.runtimeGeneration=admGen2;
        if(sel.consistent && lifeState1==lifeState2 && lifeGen1==lifeGen2 &&
           RuntimeDeepAdmission::wordState(admWord1)==out.runtimeState &&
           admGen1==admGen2 && admBound1==admBound2 && admClosed1==admClosed2 && admInv1==admInv2) {
            out.snapshotConsistent=true;
            out.selectedDeep=publishedSelectedDeep(
                bootDeep,table.stateCount,lifeState1,lifeGen1,out.runtimeState,
                admGen1,admBound1,admClosed1,admInv1!=0,sel);
            break;
        }
    }
    out.deepCalls=__atomic_load_n(&counters.deepCalls,__ATOMIC_ACQUIRE);
    for(unsigned j=0;j<MaxStates;++j)
        out.cstCalls[j]=__atomic_load_n(&counters.cstCalls[j],__ATOMIC_RELAXED);
    out.idleCalls=__atomic_load_n(&counters.idleCalls,__ATOMIC_RELAXED);
    out.mwaitCalls=__atomic_load_n(&counters.mwaitCalls,__ATOMIC_RELAXED);
    out.hltCalls=__atomic_load_n(&counters.hltCalls,__ATOMIC_RELAXED);
    out.softwareIdleNS=__atomic_load_n(&counters.softwareIdleNS,__ATOMIC_RELAXED);
    return out;
}
}}
