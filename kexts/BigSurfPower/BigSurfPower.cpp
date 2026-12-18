#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/libkern.h>
#include <architecture/i386/pio.h>
#include <mach/mach_time.h>
#include <kern/thread_call.h>
#include <stdarg.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include <VirtualSMCSDK/kern_vsmcapi.hpp>
#include "KernelContract.hpp"
#include "Policy.hpp"
#include "Engine.hpp"
#include "HFI.hpp"
#include "Boost.hpp"
#include "SMCKeys.hpp"
#include "PMABI.hpp"
#include "Telemetry.hpp"
#include "Firmware.hpp"
#include "RTCWake.hpp"
#include "S0ix.hpp"
#include "S0ixHandoff.hpp"
#include "Standby.hpp"
#include "StandbyB2.hpp"
#include "S0ixPlatform.hpp"
#include "UnboundPci.hpp"
#include "Pinning.hpp"
#include "PinningKernel.hpp"
#include "Link.hpp"
#include "StandbyPeer.hpp"
#include "OffCore.hpp"

namespace {
uintptr_t symbols[contract::SymbolCount] {};
bsp::CPU cpus[bsp::MaxCPUs] {};
bsp::pm::Callbacks callbacks {};
bsp::pm::Dispatch dispatch {};
bsp::Options options {};
using Read=int(*)(uint32_t,uint32_t*,uint32_t*);
using Write=int(*)(uint32_t,uint64_t);
using Action=void(*)(void*);
using Rendezvous=void(*)(Action,void*);
using Register=void(*)(uint32_t,bsp::pm::Dispatch*,bsp::pm::Callbacks*);
using Copy=uint64_t(*)(uint64_t,uint64_t,uint64_t);
bool hwp {}, telemetry {}, c1 {}, deep {}, firmwareEnabled {}, optionsPresent {}, pinning {}, smc {}, engineOn {}, linkOn {}, boostOn {}, hfiOn {};
bsp::firmware::Discovery idleFirmware;
constexpr bsp::firmware::CPUTable unprobedCPU {};
bsp::RuntimeDeepBackend runtimeDeepBackend;
bsp::RuntimeDeepAdmission runtimeDeepAdmission;
const char *runtimeDeepStatus {bsp::RuntimeIdleAbsent};
uint64_t runtimeLateLifecycle {};
bool s0ixOn {};
bool s0ixRuntimeManaged {}, s0ixSawCpuBoundary {}, s0ixPinWasReady {};
uint32_t pinReady {}, pinGate {};
void *pinProcessors[8] {};
unsigned phase {}, overflow {}, sampleEpoch {}, publishes {};
// #680: set after the first publish's rendezvous seeded every CPU; from then each CPU samples itself.
uint32_t localSampling {};
uint64_t samplePeriodNS {};
bsp::StandbyTelemetryGate standbyTelemetry {};
bsp::IdleLifecycle lifecycle;
void *recurringCall {};
struct alignas(64) MonitorLine {uint64_t value;uint8_t padding[56];};
MonitorLine monitorLines[bsp::MaxCPUs] {};
// Wake-up sources of the runtime standby, per CPU and vector: XNU's lapic_interrupt_counts (the PM callback
// InterruptStats) adds one to the entry of every vector pending in that CPU's local APIC. machineIdle calls it
// on its own CPU when an idle wait that the standby admitted ends, so each row has one writer, and the standby
// sample reads the rows without a lock: a count in flight is in the next sample. A row is 2 KiB, a multiple
// of the 64-byte line, so two CPUs do not share a line.
alignas(64) uint64_t wakeVectors[bsp::standby::StandbyCPUs][bsp::standby::WakeVectors] {};
static_assert(sizeof(MonitorLine)==64 && alignof(MonitorLine)==64,"isolated monitor lines");
struct TelemetrySample {
    bsp::Sample previous {},sample {};
    bsp::Interval delta {};
    bsp::Counter residency[6] {};
    unsigned epoch {};
    // Read-only thermal and package-energy telemetry (-bsp-telemetry).
    uint64_t target {}, therm {}, packageTherm {}, raplUnit {}, powerLimit {}, energyNS {}, previousEnergyNS {};
    uint32_t energy {}, previousEnergy {};
    bool targetOK {}, thermOK {}, packageThermOK {}, raplOK {}, energyOK {}, previousEnergyOK {};
};
// Active XNU interrupt-latency tolerance in nanoseconds (osfmk/i386/pmCPU.c:ml_set_maxintdelay,
// iokit/Kernel/IOService.cpp:requireMaxCpuDelay, 25G241); UnsetMaxIntDelayNS / UINT32_MAX mean unrestricted.
uint64_t maxIntDelayNS {bsp::firmware::UnsetMaxIntDelayNS};
struct Runtime : TelemetrySample, bsp::firmware::IdleCounters {
    bsp::Seq seq {};          // #680: the CPU's own sample writes are bracketed by it
    uint64_t localLast {};    // written only on this CPU (Telemetry.hpp sampleDue)
};
Runtime runtime[bsp::MaxCPUs] {};

struct Transport {
    bool read(uint32_t msr,uint64_t &value) {
        uint32_t lo=0,hi=0;
        if (reinterpret_cast<Read>(symbols[contract::ReadMSR])(msr,&lo,&hi)) return false;
        value=(uint64_t(hi)<<32)|lo;return true;
    }
    bool write(uint32_t msr,uint64_t value) {return reinterpret_cast<Write>(symbols[contract::WriteMSR])(msr,value)==0;}
};
void cpuid(uint32_t leaf,uint32_t sub,uint32_t &a,uint32_t &b,uint32_t &c,uint32_t &d) {
    asm volatile("cpuid":"=a"(a),"=b"(b),"=c"(c),"=d"(d):"a"(leaf),"c"(sub));
}
unsigned cpuNumber() {return reinterpret_cast<unsigned(*)()>(symbols[contract::CpuNumber])();}
uint64_t readTSC() {
    uint32_t lo,hi;asm volatile("lfence; rdtsc":"=a"(lo),"=d"(hi)::"memory");
    return (uint64_t(hi)<<32)|lo;
}
void status(const char *text) {
    IOLog("BigSurfPower: build=%s %s\n",BSP_BUILD_ID,text);
    auto root=IORegistryEntry::getRegistryRoot();if(root)root->setProperty("BigSurfPower",text);
}
bool readMemory(unsigned sym,void *out,size_t size) {
    return reinterpret_cast<Copy>(symbols[contract::CopyNofault])(symbols[sym],reinterpret_cast<uintptr_t>(out),size)==size;
}
bool ownerFree() {
    uintptr_t owner=1;uint32_t xcpm=1;
    return readMemory(contract::Owner,&owner,sizeof(owner)) && readMemory(contract::XCPM,&xcpm,sizeof(xcpm)) && !owner && !xcpm;
}
void invalidateLifecycle() {
    bsp::invalidateIdleLifecycle(lifecycle,runtimeDeepBackend,runtimeDeepAdmission,pinReady,runtimeLateLifecycle);
}
// XNU PM dispatch callbacks (osfmk/i386/pmCPU.c:pmTimerSave, pmTimerRestore, pmMarkAllCPUsOff, invoked from
// osfmk/i386/acpi.c:acpi_sleep_kernel). Run on the boot CPU with interrupts disabled and slave CPUs offline,
// and may arrive once pmKextRegister publishes `dispatch`, before `initialize` finishes; never sleep or
// issue an all-CPU rendezvous.
void timerSave() {invalidateLifecycle();}
void timerRestore() {invalidateLifecycle();} // No unverified S3/S4 resume/reapply support.
void allOff() {invalidateLifecycle();}
// XNU PM dispatch callbacks (osfmk/i386/pmCPU.c:ml_set_maxintdelay, ml_get_maxintdelay, 25G241).
// Invoked from iokit/Kernel/IOService.cpp:requireMaxCpuDelay under sCpuDelayLock, or replayed in
// pmCPU.c:machine_idle with IF=0 once pmInitDone is set; never sleep, allocate, or acquire locks.
void setMaxIntDelay(uint64_t ns) {__atomic_store_n(&maxIntDelayNS,ns,__ATOMIC_RELEASE);}
uint64_t getMaxIntDelay() {return __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE);}
struct IdleTransport {
    unsigned cpu;
    bool halted {};
    unsigned enteredHint {};
    uint64_t runtimeToken {};
    uint32_t runtimeLifecycle {};
    bool requiresRuntime {};
    bsp::pm::LCPU *lcpu {};
    const bsp::firmware::CPUTable *table {};
    int selected {-1};
    void bindTicket(const bsp::MachineIdleTicket &ticket) {
        runtimeToken=ticket.runtimeToken;
        runtimeLifecycle=ticket.generation;
        requiresRuntime=ticket.requiresRuntime;
    }
    bool bindTable(const bsp::firmware::CPUTable &t) {
        table=&t;
        lcpu=callbacks.GetMyLCPU?callbacks.GetMyLCPU():nullptr;
        return lcpu!=nullptr;
    }
    uint64_t readMaxIntDelayNS() const {
        return __atomic_load_n(&maxIntDelayNS,__ATOMIC_ACQUIRE);
    }
    bool interruptsDisabled() {
        uint64_t flags;asm volatile("pushfq; popq %0":"=r"(flags));return !(flags&0x200);
    }
    bool lifecycleValid(uint32_t g) {
        return bsp::idleAdmissionValid(lifecycle,g,runtimeDeepAdmission,requiresRuntime,runtimeToken,runtimeLifecycle);
    }
    void monitor() {
        asm volatile("monitor"::"a"(&monitorLines[cpu].value),"c"(0),"d"(0):"memory");
    }
    bool pending() {return !callbacks.InterruptPending || callbacks.InterruptPending();}
    void mwait() {mwaitHint(0);}
    void mwaitHint(unsigned hint) {enteredHint=hint;asm volatile("mwait"::"a"(hint),"c"(1):"memory");}
    uint64_t budgetAt(uint64_t nowTime) const {
        const uint64_t requested=__atomic_load_n(&lcpu->rtcDeadline,__ATOMIC_RELAXED);
        const uint64_t actual=__atomic_load_n(&lcpu->rtcPop,__ATOMIC_RELAXED);
        return bsp::deadlineBudgetUS(requested,actual,nowTime);
    }
    // IF stays clear on this CPU from selection through MWAIT. Recheck both the refreshed
    // LCPU timer budget and XNU's live maxIntDelayNS cap immediately before MWAIT.
    bool deepBudgetValid(unsigned hint) {
        const uint64_t budget=budgetAt(mach_absolute_time());
        return bsp::firmware::selectedBudgetValid(table->states,table->stateCount,selected,hint,budget,readMaxIntDelayNS());
    }
    void halt() {halted=true;asm volatile("sti; hlt; cli":::"memory");}
    void afterWait(const bsp::MachineIdleTicket &ticket) {
        // Always return IF=0, including a defensive rejection of an unexpected IF=1 entry.
        asm volatile("cli":::"memory");
        // What ended this wait, for the standby's report: MWAIT with ECX[0]=1 returned with interrupts off, so
        // the interrupt that broke it is still pending in the local APIC, and so is one that arrived before the
        // wait and made it return at once. Only for an entry the standby admitted: 16 local APIC register reads,
        // which the everyday idle path does not pay.
        if(ticket.runtimeDeep && cpu<bsp::standby::StandbyCPUs && callbacks.InterruptStats)
            callbacks.InterruptStats(wakeVectors[cpu]);
    }
    uint64_t now() const {return mach_absolute_time();}
};
// XNU PM dispatch callback (osfmk/i386/pmCPU.c:machine_idle). Runs on the idling CPU with interrupts
// disabled (IF=0) as soon as initComplete sets pmInitDone, including while `initialize` is still finishing;
// never sleeps and returns with IF=0.
uint64_t machineIdle(uint64_t) {
    const unsigned n=cpuNumber();
    if (n>=bsp::MaxCPUs) {asm volatile("sti; hlt; cli":::"memory");return 0;}
    const uint64_t start=mach_absolute_time();
    IdleTransport io {n};
    return bsp::firmware::runMachineIdle(
        io,runtime[n],cpus[n],idleFirmware.read(),lifecycle,runtimeDeepAdmission,c1,deep,start);
}
bsp::pm::Boolean exitIdle(bsp::pm::LCPU*) {return 1;} // Always preserve scheduler wake IPIs.

void collect(bsp::CPU &cpu,Transport &io) {
    cpu.seen=true;uint32_t a,b,c,d;cpuid(0,0,a,b,c,d);
    if(a<0x1f || b!=0x756e6547 || d!=0x49656e69 || c!=0x6c65746e)return;
    cpuid(1,0,a,b,c,d);cpu.signature=a;cpu.leaf1c=c;cpu.leaf1d=d;
    cpuid(5,0,a,b,c,d);cpu.monitorMin=a;cpu.monitorMax=b;cpu.monitorFlags=c;cpu.mwait=d;
    cpuid(6,0,a,b,c,d);cpu.features=a;cpu.perfFeatures=c;cpu.hfiLeaf=d;
    cpuid(0x1a,0,a,b,c,d);cpu.type=a>>24;
    cpuid(0x16,0,a,b,c,d);cpu.baseMHz=a&0xffff;
    cpuid(0x80000000,0,a,b,c,d);
    if(a>=0x80000007){cpuid(0x80000007,0,a,b,c,d);cpu.invariantTSC=(d&(1U<<8))!=0;}
    unsigned smtShift=0,packageShift=0;
    for(unsigned sub=0;sub<8;++sub) {
        cpuid(0x1f,sub,a,b,c,d);
        if(!b || !((c>>8)&255))break;
        cpu.apic=d;packageShift=a&31;
        if(((c>>8)&255)==1)smtShift=a&31;
    }
    cpu.topologyIDValid=packageShift>0 && smtShift<=packageShift;
    cpu.packageID=cpu.apic>>packageShift;cpu.coreID=cpu.apic>>smtShift;
    if(!(cpu.features&(1U<<7))){cpu.error=10;return;}
    // Capture codes 11-13 name the HWP register whose read faulted. With HWP
    // disabled (as firmware leaves it), CAPABILITIES and REQUEST fault until enable.
    if(!io.read(bsp::Enable,cpu.enable)){cpu.error=11;return;}
    if(!(cpu.enable&1)){cpu.valid=true;return;}
    if(!io.read(bsp::Capabilities,cpu.caps)){cpu.error=12;return;}
    if(!io.read(bsp::Request,cpu.original)){cpu.error=13;return;}
    cpu.valid=cpu.capsKnown=cpu.requestKnown=true;
}
// Engine phases come in the rendezvous argument, so the engine tick never shares `phase` with
// the telemetry sample.
constexpr unsigned PhaseCommit=4, PhaseStatic=5;
bsp::engine::Engine engine {};
bsp::boost::Inputs boostInputs(uint64_t now);
// With bsp-boost=1 a commit composes with the window's state, so a mode or cap commit while the
// window is open keeps the boost on its targets (Boost.hpp row()).
const bsp::engine::Row &commitRow(const bsp::CPU &cpu,unsigned n) {
    if(!boostOn)return bsp::engine::row(engine,cpu);
    return bsp::boost::row(engine,boostInputs(mach_absolute_time()),n,cpu);
}
void sampleLocal(unsigned n);
void action(void *arg) {
    const unsigned n=cpuNumber();
    if(n>=bsp::MaxCPUs){__atomic_store_n(&overflow,1,__ATOMIC_RELAXED);return;}
    auto &cpu=cpus[n];auto &r=runtime[n];Transport io;
    const unsigned step=arg?*static_cast<const unsigned*>(arg):phase;
    if(step==PhaseCommit){bsp::engine::commit(engine.cpu[n],cpu,io,commitRow(cpu,n),engine.cap.capped);return;}
    if(step==PhaseStatic){bsp::engine::commitStatic(engine.cpu[n],cpu,io);return;}
    if(step==1){bsp::apply(cpu,io,options);return;}
    if(step==2){bsp::restore(cpu,io);return;}
    if(step==0){collect(cpu,io);return;}
    (void)r;sampleLocal(n);
}
void sampleBody(bsp::CPU &cpu,Runtime &r,Transport &io) {
    r.epoch=sampleEpoch;r.previous=r.sample;r.sample={};r.delta={};
    auto &s=r.sample;s.generation=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    uint32_t a,b,c,d;cpuid(0x1f,0,a,b,c,d);s.apic=d;
    s.online=true;s.topologyValid=cpu.seen && d==cpu.apic && lifecycle.running();
    // Re-read direct signature/type/features so a changed CPU slot never inherits an interval.
    cpuid(1,0,a,b,c,d);s.topologyValid=s.topologyValid && a==cpu.signature;
    cpuid(0x1a,0,a,b,c,d);s.topologyValid=s.topologyValid && (a>>24)==cpu.type;
    cpuid(6,0,a,b,c,d);s.topologyValid=s.topologyValid && a==cpu.features && c==cpu.perfFeatures;
    if(!s.topologyValid || !(c&1)) {
        for(auto &counter:r.residency){counter.valid=false;counter.deltaValid=false;}
        return;
    }
    s.tsc=readTSC();s.timeNS=mach_absolute_time();
    s.valid=io.read(0xe8,s.aperf) && io.read(0xe7,s.mperf);
    if(s.generation!=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE))s.valid=false;
    r.delta=bsp::interval(r.previous,s);
    constexpr uint32_t msrs[]={0x660,0x3fd,0x3fe,0x60d,0x3f9,0x632};
    for(unsigned i=0;i<6;++i) {
        const bool scope=i==0 || (i<3?cpu.coreRepresentative:cpu.packageRepresentative);
        uint64_t raw=0;
        const bool good=s.topologyValid && cpu.topologyIDValid && cpu.signature==0xb06d1 && scope && io.read(msrs[i],raw);
        r.residency[i]=bsp::counterSample(r.residency[i],raw,good,s.generation,
            r.previous.topologyValid && r.previous.online && r.previous.apic==s.apic && s.timeNS>r.previous.timeNS);
    }
    // Linux coretemp.c reads TEMPERATURE_TARGET and THERM_STATUS per core;
    // x86_pkg_temp_thermal.c and intel_rapl_msr.c read the package MSRs once.
    uint64_t raw=0;
    r.targetOK=io.read(0x1a2,r.target);r.thermOK=io.read(0x19c,r.therm);
    r.previousEnergy=r.energy;r.previousEnergyNS=r.energyNS;
    r.previousEnergyOK=r.energyOK && r.previous.generation==s.generation;
    r.packageThermOK=r.raplOK=r.energyOK=false;
    if(cpu.packageRepresentative && cpu.topologyIDValid) {
        r.packageThermOK=io.read(0x1b1,r.packageTherm);
        r.raplOK=io.read(0x606,r.raplUnit) && io.read(0x610,r.powerLimit);
        r.energyOK=io.read(0x611,raw);r.energy=uint32_t(raw);r.energyNS=s.timeNS;
    }
    if(s.generation!=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE)) {
        s.valid=false;s.topologyValid=false;r.delta={};
        for(auto &counter:r.residency){counter.valid=false;counter.deltaValid=false;}
    }
}
// On CPU n with interrupts off: in the seeding rendezvous, or in its own context switch.
void sampleLocal(unsigned n) {
    auto &r=runtime[n];Transport io;
    bsp::writeBegin(r.seq);sampleBody(cpus[n],r,io);bsp::writeEnd(r.seq);
}
// #680: dispatch.pmThreadGoingOffCore, on the switching CPU (last_dispatch is mach_absolute_time).
// While standby quiets telemetry: one atomic load and no MSR or CPUID access; within the period
// outside standby: three atomic loads and a compare.
void telemetryOffCore(bsp::pm::Thread*,bsp::pm::Boolean,uint64_t lastDispatch,bsp::pm::Boolean) {
    if(bsp::telemetryQuieted(standbyTelemetry))return;
    if(!__atomic_load_n(&localSampling,__ATOMIC_ACQUIRE) || !lifecycle.running())return;
    const unsigned n=cpuNumber();
    if(n>=bsp::MaxCPUs || !cpus[n].seen)return;
    if(!bsp::sampleDue(runtime[n].localLast,lastDispatch,samplePeriodNS))return;
    sampleLocal(n);
}
// #746: this kext alone writes dispatch.pmThreadGoingOffCore. Its entry forwards each call to the client a peer
// registered in offCoreBlock (BigSurfSched's bind clear, #698), then samples telemetry. Installed with
// -bsp-telemetry or bsp-link=1; forwarding is published to the peers only with bsp-link=1 (the OID's switch).
bsp::offcore::Block offCoreBlock {bsp::offcore::Version,sizeof(bsp::offcore::Block),0,nullptr};
void offCoreEntry(bsp::pm::Thread *thread,bsp::pm::Boolean terminating,uint64_t lastDispatch,bsp::pm::Boolean runnable) {
    bsp::offcore::forward(offCoreBlock,reinterpret_cast<uintptr_t>(thread),terminating,lastDispatch,runnable);
    telemetryOffCore(thread,terminating,lastDispatch,runnable);
}

void readCSTRows(OSObject *object,bsp::firmware::CPUTable &r,const bsp::CPU &cpu) {
    r.stateCount=0;
    auto list=OSDynamicCast(OSArray,object);
    if(!list || list->getCount()<2)return;
    auto count=OSDynamicCast(OSNumber,list->getObject(0));
    if(!count || count->unsigned64BitValue()!=list->getCount()-1)return;
    // Follow acpi_processor_evaluate_cst for malformed rows. MachineIdle can use only FFH,
    // so SystemIO entries consume no space in the per-CPU table.
    for(unsigned i=1;i<list->getCount() && r.stateCount<bsp::firmware::MaxStates;++i) {
        auto row=OSDynamicCast(OSArray,list->getObject(i));
        if(!row || row->getCount()!=4)continue;
        auto reg=OSDynamicCast(OSData,row->getObject(0));auto type=OSDynamicCast(OSNumber,row->getObject(1));
        auto latency=OSDynamicCast(OSNumber,row->getObject(2));auto power=OSDynamicCast(OSNumber,row->getObject(3));
        if(!reg || !type || !latency || !power)continue;
        bsp::firmware::appendCST(cpu,static_cast<const uint8_t*>(reg->getBytesNoCopy()),reg->getLength(),
            type->unsigned64BitValue(),latency->unsigned64BitValue(),power->unsigned64BitValue(),r.states,r.stateCount);
    }
}
// Linux drivers/acpi/processor_pdc.c:acpi_processor_eval_pdc and
// drivers/acpi/acpi_processor.c:acpi_processor_osc negotiate processor
// capability bits before _CST is evaluated. On the Surface (SSDT9 GCAP,
// SSDT4 _CST), \PF00..\PF07 default to 0x80000000 and _CST permanently latches
// CSTF=Ones on first evaluation; without _OSC/_PDC setting bits 8-9 (0x300),
// _CST leaves C6/C7/CD as SystemIO and C1 at GAS bit_offset=0.
// Returns whether _OSC was accepted (acpi_osc_error_check, commit mode) and its status DWORD.
bool runProcessorOSC(IOACPIPlatformDevice *device,uint32_t cap,uint32_t &status) {
    status=UINT32_MAX;
    uint8_t oscBytes[8] {};bsp::firmware::buildOSCBuffer(cap,oscBytes);
    auto uuid=OSData::withBytes(bsp::firmware::ProcessorOSCUUID,sizeof(bsp::firmware::ProcessorOSCUUID));
    auto rev=OSNumber::withNumber(1ULL,32);auto count=OSNumber::withNumber(2ULL,32);
    auto oscData=OSData::withBytes(oscBytes,sizeof(oscBytes));
    bool oscOK=false;
    if(uuid && rev && count && oscData) {
        OSObject *args[4]={uuid,rev,count,oscData};OSObject *out=nullptr;
        if(device->evaluateObject("_OSC",&out,args,4)==kIOReturnSuccess && out) {
            auto data=OSDynamicCast(OSData,out);
            if(data && data->getLength()>=4)status=bsp::firmware::u32(static_cast<const uint8_t*>(data->getBytesNoCopy()));
            oscOK=data && bsp::firmware::oscStatusOK(static_cast<const uint8_t*>(data->getBytesNoCopy()),data->getLength());
        }
        if(out)out->release();
    }
    if(uuid)uuid->release();if(rev)rev->release();if(count)count->release();if(oscData)oscData->release();
    return oscOK;
}
void runProcessorPDC(IOACPIPlatformDevice *device,uint32_t cap) {
    uint8_t pdcBytes[12] {};bsp::firmware::buildPDCBuffer(cap,pdcBytes);
    if(auto pdcData=OSData::withBytes(pdcBytes,sizeof(pdcBytes))) {
        OSObject *arg=pdcData,*out=nullptr;
        device->evaluateObject("_PDC",&out,&arg,1);
        if(out)out->release();
        pdcData->release();
    }
}
// On the startup thread before dispatch registration, or under standbyGate on the first arm.
// Resolve MADT identities, negotiate on all winners, then read their tables and qualify C10.
void inspectFirmware(bsp::firmware::Inventory &inventory) {
    for(auto &r:inventory.tables)r.firmwareStatus="unavailable: no uniquely mapped CPU device";
    auto matching=IOService::serviceMatching("IOACPIPlatformDevice");if(!matching)return;
    auto iterator=IOService::getMatchingServices(matching);matching->release();if(!iterator)return;
    bsp::firmware::Map map;bool haveMap=false,mapBad=false;unsigned examined=0;
    // Use only a checksummed, bounded MADT; AML executes exclusively in this normal thread context.
    while(auto object=iterator->getNextObject()) {
        if(++examined>1024){mapBad=true;break;}
        auto device=OSDynamicCast(IOACPIPlatformDevice,object);if(!device)continue;
        auto table=device->getACPITableData("APIC",0);
        if(table) {
            haveMap=bsp::firmware::parseMADT(static_cast<const uint8_t*>(table->getBytesNoCopy()),table->getLength(),map);
            if(!haveMap)mapBad=true;
            break;
        }
    }
    iterator->reset();bsp::firmware::MappingChoice choices[bsp::MaxCPUs] {};
    IOACPIPlatformDevice *matched[bsp::MaxCPUs] {};
    if(haveMap && !mapBad) while(auto object=iterator->getNextObject()) {
        if(++examined>2048){mapBad=true;break;}
        auto device=OSDynamicCast(IOACPIPlatformDevice,object);if(!device)continue;
        if((device->getDeviceStatus()&0x3U)!=0x3U)continue;
        const bool legacy=device->getDeviceType()==IOACPIPlatformDevice::kTypeProcessor;
        bool processorDevice=false;
        if(!legacy) {
            OSObject *hid=nullptr;
            if(device->evaluateObject("_HID",&hid)==kIOReturnSuccess && hid) {
                auto string=OSDynamicCast(OSString,hid);processorDevice=string && string->isEqualTo("ACPI0007");
            }
            if(hid)hid->release();
        }
        if(!legacy && !processorDevice)continue;
        UInt64 uid=0;uint32_t apic=0;bool haveUID=device->evaluateInteger("_UID",&uid)==kIOReturnSuccess;
        if(!haveUID && legacy) {
            if(auto prop=OSDynamicCast(OSNumber,device->getProperty("processor-id"))) {uid=prop->unsigned64BitValue();haveUID=true;}
        }
        if(!haveUID || uid>UINT32_MAX || !bsp::firmware::mapUID(map,uint32_t(uid),apic))continue;
        unsigned slot=bsp::MaxCPUs;
        for(unsigned i=0;i<bsp::MaxCPUs;++i)if(cpus[i].seen && cpus[i].apic==apic)slot=i;
        if(slot==bsp::MaxCPUs)continue;
        auto &r=inventory.tables[slot];
        // Linux acpi_processor_set_per_cpu rejects ambiguous CPU identities.
        // This machine additionally has SSDT-PLUG-ALT legacy Processor aliases
        // beside firmware ACPI0007 devices. Prefer the firmware device in either
        // enumeration order; retain ambiguity rejection within the same kind.
        const auto choice=choices[slot].consider(processorDevice);
        if(choice==bsp::firmware::MappingResult::Ignored)continue;
        r.stateCount=0;
        if(choice==bsp::firmware::MappingResult::Ambiguous) {matched[slot]=nullptr;r.firmwareMapped=false;r.firmwareStatus="rejected: duplicate ACPI mapping";continue;}
        matched[slot]=device;r.firmwareMapped=true;
    }
    if(haveMap && !mapBad) {
        // Pass 2: negotiate _OSC/_PDC on all mapped CPU devices before any _CST
        // evaluation so shared/delegated _CST tables latch FFH MWAIT descriptors.
        // Linux acpi_processor_osc: _OSC per processor; if any is rejected, use
        // _PDC on all of them instead (acpi_processor_set_pdc fallback).
        unsigned mapped=0,accepted=0;uint32_t cap=0,firstStatus=UINT32_MAX;
        for(unsigned slot=0;slot<bsp::MaxCPUs;++slot)if(matched[slot]) {
            cap=bsp::firmware::processorCapabilities(cpus[slot]);uint32_t status;
            ++mapped;if(runProcessorOSC(matched[slot],cap,status))++accepted;
            if(firstStatus==UINT32_MAX)firstStatus=status;
        }
        const bool pdc=mapped && accepted!=mapped;
        if(pdc)for(unsigned slot=0;slot<bsp::MaxCPUs;++slot)
            if(matched[slot])runProcessorPDC(matched[slot],bsp::firmware::processorCapabilities(cpus[slot]));
        char handshake[128];
        snprintf(handshake,sizeof(handshake),"cap=0x%x method=%s osc_accepted=%u/%u osc_status=0x%x",cap,pdc?"_PDC":"_OSC",accepted,mapped,firstStatus);
        if(auto root=IORegistryEntry::getRegistryRoot())root->setProperty("BigSurfPowerCapabilityHandshake",handshake);
        // Pass 3: evaluate _CST on the winning device for each CPU slot.
        for(unsigned slot=0;slot<bsp::MaxCPUs;++slot)if(auto device=matched[slot]) {
            auto &r=inventory.tables[slot];OSObject *states=nullptr;
            if(device->evaluateObject("_CST",&states)!=kIOReturnSuccess || !states)r.firmwareStatus="unavailable: _CST evaluation failed; _LPI hierarchy unsupported";
            else {
                readCSTRows(states,r,cpus[slot]);
                const bool hasDeepState=bsp::firmware::acceptCST(cpus[slot],r,[&] {
                    device->setProperty("BigSurfPowerCSTCPU",uint64_t(slot),32);
                });
                if(!hasDeepState)r.firmwareStatus="rejected: _CST has no usable deep FFH state";
                else r.firmwareStatus=deep?"validated FFH candidates: boot deep and runtime deadline/lifecycle gated":"validated FFH candidates: runtime standby admission required";
            }
            if(states)states->release();
        }
    }
    iterator->release();
    if(mapBad || !haveMap)for(auto &r:inventory.tables){r.firmwareMapped=false;r.stateCount=0;r.firmwareStatus="rejected: missing, malformed or oversized MADT/device inventory";}
    uint32_t mask=0;
    for(unsigned i=0;i<bsp::standby::StandbyCPUs;++i) {
        const auto &table=inventory.tables[i];
        if(!table.firmwareMapped || !bsp::firmware::runtimeC10Qualified(cpus[i],table.states,table.stateCount))return;
        mask|=1U<<i;
    }
    inventory.c10Mask=mask;
}

void report(bool samples) {
    auto root=IORegistryEntry::getRegistryRoot();
    const uint64_t now=mach_absolute_time();
    const auto *inventory=idleFirmware.read();
    const bool runtimeDeepAvailable=inventory && inventory->c10Mask;
    for(unsigned i=0;i<bsp::MaxCPUs;++i)if(cpus[i].seen) {
        const auto &table=inventory?inventory->tables[i]:unprobedCPU;
        const auto &live=runtime[i];
        const auto &c=cpus[i];TelemetrySample snapshot;char key[48],text[1024];
        // #680: a copy no sample of CPU i overlapped; after repeated collisions keep last round's values.
        if(!bsp::readConsistent(runtime[i].seq,[&]{snapshot=static_cast<const TelemetrySample &>(live);}) && samples)continue;
        const auto &r=snapshot;
        const auto pub=bsp::firmware::publishCpuIdleState(
            c,table,live,lifecycle,runtimeDeepAdmission,deep,getMaxIntDelay());
        snprintf(key,sizeof(key),"BigSurfPowerCPU%u",i);
        snprintf(text,sizeof(text),"apic=%u type=%x cpuid=%x features=%x mwait=%x monitor=%u/%u/%x valid=%u enable=%llx caps=%llx original=%llx proposed=%llx readback=%llx owned=%llx touched=%u applied=%u restored=%u error=%u c1_capable=%u software_idle_calls=%llu requested_c1_mwait=%llu requested_deep_mwait=%llu fallback_hlt=%llu software_callback_ns=%llu generation=%u lifecycle_active=%u firmware=%s candidates=%u qualified_deep=%d selected_deep=%d hardware_residency=opt_in_raw deep_boot_opt_in=%u runtime_deep_available=%u idle_callback_installed=%u runtime_deep_state=%u runtime_deep_generation=%llu runtime_deep_in_flight=%u max_int_delay_ns=%llu",
            c.apic,c.type,c.signature,c.features,c.mwait,c.monitorMin,c.monitorMax,c.monitorFlags,c.valid,c.enable,c.caps,c.original,c.proposed,c.readback,c.ownedMask,c.touched,c.applied,c.restored,c.error,bsp::c1Supported(c),
            pub.idleCalls,pub.mwaitCalls,pub.deepCalls,pub.hltCalls,pub.softwareIdleNS,
            pub.lifecycleGeneration,unsigned(pub.lifecycleRunning),table.firmwareStatus,table.stateCount,pub.qualifiedDeep,pub.selectedDeep,deep,runtimeDeepAvailable,unsigned(dispatch.MachineIdle==machineIdle && dispatch.exitIdle==exitIdle),unsigned(pub.runtimeState),pub.runtimeGeneration,pub.inFlightCount,pub.maxIntDelayNS);
        if(root)root->setProperty(key,text);if(!samples)IOLog("%s: %s\n",key,text);
        for(unsigned j=0;j<table.stateCount;++j) {
            const auto &s=table.states[j];
            snprintf(key,sizeof(key),"BigSurfPowerCPU%uCST%u",i,j);
            snprintf(text,sizeof(text),"hint=%x acpi_type=%u latency_us=%u power_mw=%u bus_master_check=%u mapped=%u deep_boot_opt_in=%u runtime_deep_available=%u runtime_deep_state=%u requested_deep_mwait=%llu",s.hint,s.type,s.latencyUS,s.powerMW,s.busMasterCheck,table.firmwareMapped,deep,runtimeDeepAvailable,unsigned(pub.runtimeState),j<bsp::firmware::MaxStates?pub.cstCalls[j]:0ULL);
            if(root)root->setProperty(key,text);
        }
        if(samples) {
            snprintf(key,sizeof(key),"BigSurfPowerSample%u",i);
            const bool estimateValid=r.delta.valid && c.baseMHz && r.delta.activeRatioPPM<=UINT64_MAX/c.baseMHz;
            const uint64_t estimate=estimateValid?r.delta.activeRatioPPM*c.baseMHz/1000000:0;
            snprintf(text,sizeof(text),"raw_valid=%u interval_valid=%u topology_valid=%u online=%u generation=%u apic=%u aperf=%llu mperf=%llu tsc=%llu time_ns=%llu delta_aperf=%llu delta_mperf=%llu delta_tsc=%llu interval_ns=%llu aperf_mperf_ppm=%llu aperf_tsc_ppm=%llu linux_turbostat_busy_mhz_estimate=%llu estimate_valid=%u nominal_source=direct_cpuid16 base_mhz=%u hardware_residency=separate_raw_properties age_ms=%llu",
                r.sample.valid,r.delta.valid,r.sample.topologyValid,r.sample.online,r.sample.generation,r.sample.apic,r.sample.aperf,r.sample.mperf,r.sample.tsc,r.sample.timeNS,r.delta.aperf,r.delta.mperf,r.delta.tsc,r.delta.timeNS,r.delta.activeRatioPPM,r.delta.wallRatioPPM,estimate,estimateValid,c.baseMHz,
                r.sample.timeNS && now>=r.sample.timeNS?(now-r.sample.timeNS)/1000000:0);
            if(root)root->setProperty(key,text);
            constexpr const char *names[]={"thread_c1_660","core_c6_3fd","core_c7_3fe","package_c2_60d","package_c6_3f9","package_c10_632"};
            for(unsigned j=0;j<6;++j) {
                const auto &counter=r.residency[j];
                snprintf(key,sizeof(key),"BigSurfPowerResidency%u_%u",i,j);
                snprintf(text,sizeof(text),"source=linux_turbostat_lunarlake name=%s raw=%llu valid=%u delta=%llu delta_valid=%u generation=%u package_id=%u core_id=%u core_representative=%u package_representative=%u scope_topology_valid=%u lp_e_c6_includes_deeper=%u unit=raw_counter_ticks percentage=unavailable base_mhz_cpuid16=%u requested_deep_mwait=%llu",
                    names[j],counter.raw,counter.valid,counter.delta,counter.deltaValid,counter.generation,c.packageID,c.coreID,c.coreRepresentative,c.packageRepresentative,c.topologyIDValid,c.type==0x20 && j==1,c.baseMHz,pub.deepCalls);
                if(root)root->setProperty(key,text);
            }
            const auto core=bsp::thermal(r.target,r.therm,true);
            snprintf(key,sizeof(key),"BigSurfPowerThermal%u",i);
            snprintf(text,sizeof(text),"source=linux_coretemp apic=%u target_raw=%llx therm_raw=%llx read_ok=%u valid=%u celsius=%d prochot=%u critical=%u power_limit=%u",
                c.apic,r.target,r.therm,r.targetOK && r.thermOK,r.targetOK && r.thermOK && core.valid,core.celsius,core.prochot,core.critical,core.powerLimit);
            if(root)root->setProperty(key,text);
            if(c.packageRepresentative) {
                const auto package=bsp::thermal(r.target,r.packageTherm,false);
                const bool powerValid=r.raplOK && r.energyOK && r.previousEnergyOK && r.energyNS>r.previousEnergyNS;
                const uint64_t mw=powerValid?bsp::packageMilliwatts(r.raplUnit,r.previousEnergy,r.energy,r.energyNS-r.previousEnergyNS):0;
                snprintf(text,sizeof(text),"source=linux_x86_pkg_temp_intel_rapl apic=%u package_therm_raw=%llx valid=%u celsius=%d prochot=%u power_limit=%u rapl_unit_raw=%llx pkg_power_limit_raw=%llx energy_raw=%u power_valid=%u package_mw=%llu",
                    c.apic,r.packageTherm,r.targetOK && r.packageThermOK && package.valid,package.celsius,package.prochot,package.powerLimit,r.raplUnit,r.powerLimit,r.energy,powerValid,mw);
                if(root)root->setProperty("BigSurfPowerPackage",text);
            }
        }
    }
}
void schedule(void *call,unsigned ms) {
    uint64_t deadline=0;
    reinterpret_cast<void(*)(uint32_t,uint32_t,uint64_t*)>(symbols[contract::Deadline])(ms,1000000,&deadline);
    reinterpret_cast<int(*)(void*,uint64_t)>(symbols[contract::ScheduleCall])(call,deadline);
}
void sample(void*,void*) {
    if(!lifecycle.running()) {
        if(lifecycle.sleeping())return;
        for(auto &r:runtime) {
            r.sample.valid=false;r.sample.topologyValid=false;r.sample.online=false;r.delta={};
            for(auto &counter:r.residency){counter.valid=false;counter.deltaValid=false;}
        }
        report(true);status("inactive after lifecycle transition: RESET required; no resume support");return;
    }
    if(bsp::skipTelemetrySample(standbyTelemetry))return;
    // #680: one all-CPU rendezvous seeds every CPU and proves all registered CPUs answer; then
    // each CPU samples itself (telemetryOffCore) and this call only publishes.
    const bool seed=bsp::publishRendezvous(publishes);
    if(seed) {
        ++sampleEpoch;phase=3;
        reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(action,nullptr);
    }
    uint32_t registered=0;unsigned observed=0;bool valid=readMemory(contract::Registered,&registered,sizeof(registered)) && !overflow;
    for(unsigned i=0;i<bsp::MaxCPUs;++i)if(cpus[i].seen) {
        auto &r=runtime[i];
        if(seed && r.epoch!=sampleEpoch) {r.sample={};r.delta={};for(auto &counter:r.residency){counter.valid=false;counter.deltaValid=false;}valid=false;}
        else {
            ++observed;bool topology=false;
            if(bsp::readConsistent(r.seq,[&]{topology=r.sample.topologyValid;}) && !topology)valid=false;
        }
    }
    if(!lifecycle.running())return; // The sleep notification stops this call and clears local sampling again.
    if(registered!=observed || registered!=8)valid=false;
    if(!valid) {
        __atomic_store_n(&localSampling,0,__ATOMIC_RELEASE);
        invalidateLifecycle();
        for(auto &r:runtime){r.sample.topologyValid=false;r.delta={};for(auto &counter:r.residency){counter.valid=false;counter.deltaValid=false;}}
        report(true);status("inactive: topology/lifecycle changed; RESET required");return;
    }
    if(seed)__atomic_store_n(&localSampling,1,__ATOMIC_RELEASE);
    ++publishes;
    report(true);if(lifecycle.running() && !bsp::telemetryQuieted(standbyTelemetry))schedule(recurringCall,options.sampleMS);
}
SYSCTL_NODE(_kern,OID_AUTO,bigsurf_power,CTLFLAG_RW|CTLFLAG_LOCKED,nullptr,"BigSurfPower controls and readouts");
bool powerNode {};
void registerPowerNode() {if(!powerNode){sysctl_register_oid(&sysctl__kern_bigsurf_power);powerNode=true;}}

// Immutable before registration. Retain the uncached map for the boot-resident readout and for the one register
// that is written, LTR_IGN: by the sleep path (ignoreLtrForSleep) and by the runtime standby (standbyLtr).
IOMemoryMap *pmcMap {};
IOLock *ltrLock {};  // Published with pmcMap. Serializes both LTR_IGN writers and the boundary readers.
bsp::s0ix::UnboundPci displayUnboundPci;
bsp::s0ix::LtrHold s0ixLtr;   // sleep and wake platform actions only
bool lidGpeAvailable {};
bsp::rtc::Layout s0ixRtc {};
uint32_t pmcMicrosoftMask {}, pmcIntelMask {};
const char *pmcState {};
const char *pepdState {"unavailable"};

constexpr unsigned S0ixCPUs = 8;
enum : uint32_t { LcpuHalt = 1 }; // lcpu_state_t and 25G241 pmCPUHalt's native fallback
bsp::s0ix::ParkSlot s0ixSlots[S0ixCPUs];
bsp::pm::LCPU *s0ixLcpus[S0ixCPUs] {};
unsigned s0ixBootCpu {};
const char *s0ixCpuStatus {"awaiting_pm_dispatch"};
bool s0ixArmed {};
uint64_t s0ixPowerOffTimeout {};
uint32_t s0ixCycle {}, s0ixParked {}, s0ixRestarted {};

struct S0ixSample {
    uint32_t ticks {};
    uint8_t status {}, enable {};
    uint32_t gpeStatus[bsp::s0ix::Gpe0Words] {}, gpeEnable[bsp::s0ix::Gpe0Words] {};
    uint16_t pm1Status {}, pm1Enable {};
    uint64_t pc10 {};
    bool pc10Valid {};
    bsp::s0ix::LpmSnapshot lpm {};
};
struct S0ixBoundary {
    const char *result {"none"};
    S0ixSample before {}, after {};
    uint64_t waitTime {};
    uint32_t vectors[8] {};
    bool vectorsValid {};
};
S0ixBoundary s0ixBoundary;
bsp::Seq s0ixBoundarySeq;
uint64_t s0ixVectorCounts[256]; // BSP-only, wired storage for the XNU InterruptStats callback.

uint32_t pmcRead(uintptr_t base, uint32_t offset) {
    return *reinterpret_cast<volatile const uint32_t *>(base + offset);
}

// The PMC aperture as holdLtr and releaseLtr use it (S0ix.hpp Io); `base` is pmcMap's virtual address.
struct PmcRegisters {
    uintptr_t base;
    uint32_t read(uint32_t offset) { return pmcRead(base, offset); }
    void write(uint32_t offset, uint32_t value) { *reinterpret_cast<volatile uint32_t *>(base + offset) = value; }
};

// Linux pmc_core_ltr_show snapshots LTR_IGN before the endpoint requests. Keep the
// mutex through these 30 reads so a system sleep cannot change the mask within a row.
void readPmcLtr(uintptr_t base, uint32_t (&ltr)[bsp::s0ix::LtrRegisters], uint32_t &ignore) {
    IOLockLock(ltrLock);
    bsp::s0ix::captureLtr(ltr, ignore, [base](uint32_t offset) { return pmcRead(base, offset); });
    IOLockUnlock(ltrLock);
}

void publishS0ixBoundary(const S0ixBoundary &boundary) {
    bsp::writeBegin(s0ixBoundarySeq);
    s0ixBoundary = boundary;
    bsp::writeEnd(s0ixBoundarySeq);
}

void s0ixCapture(uintptr_t base, S0ixSample &sample) {
    using namespace bsp::s0ix;
    sample.status = inb(LidGpeStatus);
    sample.enable = inb(LidGpeEnable);
    for (unsigned i = 0; i < Gpe0Words; ++i) {
        sample.gpeStatus[i] = inl(uint16_t(Gpe0Status + 4 * i));
        sample.gpeEnable[i] = inl(uint16_t(Gpe0Enable + 4 * i));
    }
    sample.ticks = pmcRead(base, SlpS0);
    if (s0ixRtc.pm1) {
        sample.pm1Status = inw(s0ixRtc.pm1a);
        sample.pm1Enable = inw(uint16_t(s0ixRtc.pm1a + s0ixRtc.pm1Length / 2));
    }
    sample.pc10Valid = Transport().read(0x632, sample.pc10); // MSR_PKG_C10_RESIDENCY
    captureLpm(sample.lpm, [base](uint32_t offset) { return pmcRead(base, offset); });
}

struct S0ixMonitor {
    void monitor(bsp::s0ix::ParkSlot &slot) {
        asm volatile("monitor" :: "a"(&slot.request), "c"(0), "d"(0) : "memory");
    }
    bool pending() { return callbacks.InterruptPending(); }
    void mwait(unsigned hint, unsigned extension) {
        asm volatile("mwait" :: "a"(hint), "c"(extension) : "memory");
    }
};

[[noreturn]] void s0ixLegacyHalt(bsp::pm::LCPU *lcpu, bsp::s0ix::ParkSlot *off = nullptr) {
    // Preserve the installed pmCPUHalt fallback and leave the next start to INIT/SIPI.
    asm volatile("wbinvd" ::: "memory");
    lcpu->state = LcpuHalt;
    if (off) off->store(bsp::s0ix::ParkRequest::PoweredOff);
    asm volatile("wbinvd; hlt" ::: "memory");
    panic("BigSurfPower: back from Halt");
}

void s0ixCpuHalt() {
    using namespace bsp::s0ix;
    const unsigned cpu = cpuNumber();
    const bool armed = __atomic_load_n(&s0ixArmed, __ATOMIC_ACQUIRE);
    if (cpu == s0ixBootCpu) {
        __atomic_store_n(&s0ixSawCpuBoundary, true, __ATOMIC_RELEASE);
        // Native acpi_idle_kernel calls here only after Apple's configured wake mask and callback.
        // An unarmed or failed attempt returns through Apple's normal S0 wake path immediately.
        if (!armed || !afterAppleS0Setup()) {
            publishS0ixBoundary({armed ? "wake_route_failed" : "unarmed"});
            return;
        }
        const auto base = pmcMap->getVirtualAddress();
        S0ixMonitor monitor;
        S0ixBoundary boundary;
        s0ixCapture(base, boundary.before);
        const auto start = mach_absolute_time();
        const bool waited = waitForInterrupt(s0ixSlots[cpu], SurfaceSuspendHint, monitor);
        boundary.waitTime = mach_absolute_time() - start; // Before acpi_idle_kernel rebases the clock.
        if (callbacks.InterruptStats) {
            callbacks.InterruptStats(s0ixVectorCounts);
            collectPendingVectors(s0ixVectorCounts, boundary.vectors);
            boundary.vectorsValid = true;
        }
        s0ixCapture(base, boundary.after);
        boundary.result = waited ? "mwait_returned" : "interrupt_pending";
        publishS0ixBoundary(boundary);
        return;
    }

    auto lcpu = callbacks.GetMyLCPU();
    if (!armed || cpu >= S0ixCPUs) s0ixLegacyHalt(lcpu);
    auto &slot = s0ixSlots[cpu];
    asm volatile("wbinvd" ::: "memory");
    __atomic_fetch_or(&s0ixParked, uint32_t(1) << cpu, __ATOMIC_RELAXED);
    lcpu->state = LcpuHalt; // Allows XNU cpu_exit_wait() to complete.
    S0ixMonitor monitor;
    if (waitForRestart(slot, SurfaceSuspendHint, monitor) != ParkRequest::Restart) s0ixLegacyHalt(lcpu, &slot);
    __atomic_fetch_or(&s0ixRestarted, uint32_t(1) << cpu, __ATOMIC_RELAXED);
    // Installed pmCPUHalt calls i386_init_slave_fast on an AP only after this return.
}

bsp::s0ix::ParkSlot *s0ixApSlot(const bsp::pm::LCPU *lcpu) {
    if (__atomic_load_n(&s0ixArmed, __ATOMIC_ACQUIRE)) {
        for (unsigned cpu = 0; cpu < S0ixCPUs; ++cpu)
            if (cpu != s0ixBootCpu && lcpu == s0ixLcpus[cpu]) return &s0ixSlots[cpu];
    }
    return nullptr;
}

int s0ixExitHalt(bsp::pm::LCPU *lcpu) {
    auto slot = s0ixApSlot(lcpu);
    return slot && slot->release(bsp::s0ix::ParkRequest::Restart) ? KERN_SUCCESS : KERN_INVALID_ARGUMENT;
}

int s0ixExitHaltToOff(bsp::pm::LCPU *lcpu) {
    using bsp::s0ix::ParkRequest;
    auto slot = s0ixApSlot(lcpu);
    if (!slot) return KERN_SUCCESS; // XNU's normal-offline fallback already halted this AP.
    if (!slot->release(ParkRequest::PowerOff)) return KERN_FAILURE;
    const auto start = mach_absolute_time();
    while (slot->load() != ParkRequest::PoweredOff) {
        if (mach_absolute_time() - start >= s0ixPowerOffTimeout) return KERN_OPERATION_TIMED_OUT;
        asm volatile("pause" ::: "memory");
    }
    return KERN_SUCCESS;
}

const char *configureS0ixCpu() {
    using namespace bsp::s0ix;
    if (!s0ixOn) return "disabled";
    if (!callbacks.GetMyLCPU || !callbacks.GetLCPU || !readMemory(contract::BootCpuID, &s0ixBootCpu, sizeof(s0ixBootCpu)) ||
        s0ixBootCpu >= S0ixCPUs) return "missing_pm_callbacks";

    // Publish three verified dispatch slots before registering PM ABI 102. The unarmed paths retain
    // Apple's AP fallback and return immediately from native BSP S0 if a notification could not arm it.
    dispatch.pmCPUHalt = s0ixCpuHalt;
    dispatch.exitHalt = s0ixExitHalt;
    dispatch.exitHaltToOff = s0ixExitHaltToOff;
    if (!pmcMap || !lidGpeAvailable) return "missing_pmc_or_gpe";
    if (!callbacks.InterruptPending) return "missing_interrupt_callback";
    const auto *inventory=idleFirmware.read();  // s0ixOn requests the startup probe.
    for (unsigned cpu = 0; cpu < S0ixCPUs; ++cpu) {
        const auto &table=inventory->tables[cpu];
        s0ixLcpus[cpu] = callbacks.GetLCPU(int(cpu));
        if (!s0ixLcpus[cpu] || !table.firmwareMapped ||
            !hasSuspendHint(cpus[cpu], table.states, table.stateCount)) return "missing_firmware_hint";
    }
    nanoseconds_to_absolutetime(1000000000ULL, &s0ixPowerOffTimeout);
    return "ready";
}

bool armS0ixCpu() {
    // IOPlatformSleepAction runs before AP offlining, while the kernel holds cluster_powerdown_lock.
    uintptr_t owner = 0;
    if (!lifecycle.sleeping() || strcmp(__atomic_load_n(&s0ixCpuStatus, __ATOMIC_ACQUIRE), "ready") ||
        !readMemory(contract::Owner, &owner, sizeof(owner)) || owner != reinterpret_cast<uintptr_t>(&dispatch) ||
        __atomic_load_n(&s0ixArmed, __ATOMIC_RELAXED)) return false;
    for (auto &slot : s0ixSlots) slot.store(bsp::s0ix::ParkRequest::Park);
    __atomic_fetch_add(&s0ixCycle, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&s0ixParked, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s0ixRestarted, 0u, __ATOMIC_RELAXED);
    publishS0ixBoundary({"armed"});
    __atomic_store_n(&s0ixArmed, true, __ATOMIC_RELEASE);
    return true;
}

int s0ixCpuReadout SYSCTL_HANDLER_ARGS {
    using namespace bsp::s0ix;
    S0ixBoundary boundary;
    if (!bsp::readConsistent(s0ixBoundarySeq, [&] { boundary = s0ixBoundary; })) return EAGAIN;
    char text[2048];
    uint64_t waitNS = 0;
    absolutetime_to_nanoseconds(boundary.waitTime, &waitNS);
    int n = snprintf(text, sizeof(text), "cpu=%s cpu_phase=%s cycle=%u result=%s ap_parked_mask=%#x ap_restarted_mask=%#x "
             "slp_s0_entry_ticks=%u slp_s0_exit_ticks=%u slp_s0_delta_us=%llu "
             "gpe_entry_sts=%#x gpe_entry_en=%#x gpe_wake_sts=%#x gpe_wake_en=%#x lid_gpe_wake=%u "
             "bsp_wait_ns=%llu pkg_c10_valid=%u pkg_c10_entry=%llu pkg_c10_exit=%llu vectors_valid=%u "
             "lpm_latch_mode_entry=%#x lpm_latch_mode_exit=%#x "
             "pm1_available=%u pm1_entry_sts=%#x pm1_entry_en=%#x pm1_wake_sts=%#x pm1_wake_en=%#x",
             __atomic_load_n(&s0ixCpuStatus, __ATOMIC_ACQUIRE),
             __atomic_load_n(&s0ixArmed, __ATOMIC_ACQUIRE) ? "armed" : "idle",
             __atomic_load_n(&s0ixCycle, __ATOMIC_RELAXED), boundary.result,
             __atomic_load_n(&s0ixParked, __ATOMIC_RELAXED), __atomic_load_n(&s0ixRestarted, __ATOMIC_RELAXED),
             boundary.before.ticks, boundary.after.ticks, microseconds(boundary.after.ticks - boundary.before.ticks),
             boundary.before.status, boundary.before.enable, boundary.after.status, boundary.after.enable,
             unsigned((boundary.after.status & ~boundary.before.status & LidGpeMask) != 0),
             waitNS, unsigned(boundary.before.pc10Valid && boundary.after.pc10Valid), boundary.before.pc10,
             boundary.after.pc10, unsigned(boundary.vectorsValid), boundary.before.lpm.latchMode,
             boundary.after.lpm.latchMode, unsigned(s0ixRtc.pm1), boundary.before.pm1Status,
             boundary.before.pm1Enable, boundary.after.pm1Status, boundary.after.pm1Enable);
    if (n < 0 || size_t(n) >= sizeof(text)) return EOVERFLOW;
    struct Group { const char *key; const uint32_t *words; unsigned count; };
    const Group groups[] {
        {"wake_vectors", boundary.vectors, 8},
        {"gpe0_entry_sts", boundary.before.gpeStatus, Gpe0Words},
        {"gpe0_entry_en", boundary.before.gpeEnable, Gpe0Words},
        {"gpe0_wake_sts", boundary.after.gpeStatus, Gpe0Words},
        {"gpe0_wake_en", boundary.after.gpeEnable, Gpe0Words},
        {"lpm_latched_entry", boundary.before.lpm.latched, LpmStatusWords},
        {"lpm_latched_exit", boundary.after.lpm.latched, LpmStatusWords},
        {"lpm_live_entry", boundary.before.lpm.live, LpmStatusWords},
        {"lpm_live_exit", boundary.after.lpm.live, LpmStatusWords}
    };
    for (auto &group : groups) {
        for (unsigned i = 0; i < group.count; ++i) {
            const size_t space = sizeof(text) - size_t(n);
            const int used = i ? snprintf(text + n, space, ",%08x", group.words[i])
                               : snprintf(text + n, space, " %s=%08x", group.key, group.words[i]);
            if (used < 0 || size_t(used) >= space) return EOVERFLOW;
            n += used;
        }
    }
    return SYSCTL_OUT(req, text, size_t(n) + 1);
}

int s0ixStatus SYSCTL_HANDLER_ARGS {
    using namespace bsp::s0ix;
    char text[256] {};
    int n = snprintf(text, sizeof(text), "pmc=%s pepd=%s dsm_microsoft=%#x dsm_intel=%#x",
                     pmcState, pepdState, pmcMicrosoftMask, pmcIntelMask);
    if (n < 0 || size_t(n) >= sizeof(text)) return EOVERFLOW;
    if (pmcMap && req->oldptr) {
        const auto base = pmcMap->getVirtualAddress();
        const uint32_t ticks = pmcRead(base, SlpS0);
        const auto pci = readPciPmcsr();
        snprintf(text + n, sizeof(text) - size_t(n), " base=%#x slp_s0_ticks=%u slp_s0_us=%llu lpm_enable=%#x "
                 "ipu_pmcsr=%#x npu_pmcsr=%#x ltr_ign=%#x", SurfacePwrmBase, ticks, microseconds(ticks),
                 pmcRead(base, LpmEnable), pci.ipu, pci.npu, pmcRead(base, LtrIgnore));
    }
    // Size-only sysctl reads need a buffer large enough for the live value.
    return SYSCTL_OUT(req, text, req->oldptr ? strlen(text) + 1 : sizeof(text));
}

int s0ixBlockers SYSCTL_HANDLER_ARGS {
    using namespace bsp::s0ix;
    if (!pmcMap) return ENXIO;
    char text[2560] {};
    if (!req->oldptr) return SYSCTL_OUT(req, text, sizeof(text));
    const auto base = pmcMap->getVirtualAddress();
    size_t n = 0;
    for (uint32_t offset = FirstBlocker; offset <= LastBlocker; offset += 4) {
        if (!isBlockerSlot(offset)) continue;
        int used = snprintf(text + n, sizeof(text) - n, "%sblk_%04x=%u", n ? " " : "", offset, pmcRead(base, offset));
        if (used < 0 || size_t(used) >= sizeof(text) - n) return EOVERFLOW;
        n += size_t(used);
    }
    return SYSCTL_OUT(req, text, n + 1);
}

SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,s0ix,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,s0ixStatus,"A","Surface Lunar Lake SLP_S0 and firmware capability");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,s0ix_blockers,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,s0ixBlockers,"A","Lunar Lake PMC blocker counters by PWRMBASE offset");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,s0ix_cpu,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,s0ixCpuReadout,"A","S0ix CPU readiness and last SLP_S0 and wake boundary");

// The standby gate serializes display edges, sysctls and the deadline. StandbyB2 orders xe,
// unbound PCI, PEPD and CPU admission while XNU keeps scheduling. Link changes notify the NHI.
IOWorkLoop *standbyLoop {};
IOCommandGate *standbyGate {};
IOTimerEventSource *standbyTimer {};
// macOS display sleep, as BigSurfXe reports it to standbyDisplayEdge. The edge is written on IOFramebuffer's power
// thread and read on standbyLoop: standbyDisplayAsleep holds the state after the newest edge and
// standbyDisplayEdges counts them. standbyDisplaySource carries the edge to standbyLoop, where
// standbyDisplayAction runs the transition; standbyDisplayWatched (standbyGate) says BigSurfXe accepted the
// registration.
IOInterruptEventSource *standbyDisplaySource {};
uint32_t standbyDisplayAsleep {};
uint32_t standbyDisplayEdges {};
bool standbyDisplayWatched {};
bsp::standby::Controller standbyController;
bsp::standby::B2Cycle standbyB2;
// The everyday mode (Standby.hpp Everyday, StandbyB2.hpp EverydayBoot) is switched by the boot argument
// bsp-standby=1 and by the control sysctl's `everyday 1` and `everyday 0`; the controller holds its policy state,
// and standbyEveryday tracks boot matching and why the mode is off for the status readout (standbyGate;
// configureBoot runs once, before the gate exists).
bsp::standby::EverydayBoot standbyEveryday;
// LTR_IGN as the running system has it, kept while a standby interval holds the all-ignore value (StandbyB2.hpp
// holdLtr and releaseLtr); standbyGate. It is not s0ixLtr: that one belongs to the sleep and wake platform
// actions, which run outside the gate. Each saves the running value because the holds do not overlap: a system
// sleep ends the interval, and with it this hold, in the root domain's priority will-sleep
// (standbyWillSleepAction), which also revokes the runtime-C10 backend an entry needs (enterRuntimeInterval);
// the sleep's hold is taken later, in the platform sleep action, and given back in the platform wake action.
bsp::s0ix::LtrHold standbyLtr;
static_assert(bsp::standby::LtrWords == bsp::s0ix::LtrRegisters, "the standby sample holds every LTR register");
// Per-CPU MSR_PKG_CST_CONFIG_CONTROL (0xe2) auto-demotion and MSR_IA32_ENERGY_PERF_BIAS (0x1b0) powersave holds,
// plus package MSR_UNCORE_RATIO_LIMIT (0x620) standby ceiling hold across a standby interval (Standby.hpp); standbyGate
// owns the hold and release transitions, and mp_rendezvous_no_intrs runs the three shared per-CPU callbacks with
// interrupts disabled so 0x1b0 adds zero extra cross-CPU rendezvous passes (#1041).
bsp::standby::CstDemoteHold standbyCstDemote;
bsp::standby::StandbyEpbHold standbyEpb;
bsp::standby::UncoreLimitHold standbyUncoreLimit;
void saveStandbyCpuMsrs(void *) {
    const unsigned cpu = cpuNumber();
    if (cpu >= bsp::standby::StandbyCPUs || !cpus[cpu].seen) return;
    Transport io;
    bsp::standby::saveCstDemoteCpu(standbyCstDemote, cpu, io);
    bsp::standby::saveStandbyEpbCpu(standbyEpb, cpu,
                                    (cpus[cpu].perfFeatures & bsp::standby::CpuPerfFeatureEpb) != 0, io);
}
void applyStandbyCpuMsrs(void *) {
    const unsigned cpu = cpuNumber();
    if (cpu >= bsp::standby::StandbyCPUs || !cpus[cpu].seen) return;
    Transport io;
    bsp::standby::applyCstDemoteCpu(standbyCstDemote, cpu, io);
    bsp::standby::applyStandbyEpbCpu(standbyEpb, cpu,
                                     (cpus[cpu].perfFeatures & bsp::standby::CpuPerfFeatureEpb) != 0, io);
}
void restoreStandbyCpuMsrs(void *) {
    const unsigned cpu = cpuNumber();
    if (cpu >= bsp::standby::StandbyCPUs || !cpus[cpu].seen) return;
    Transport io;
    bsp::standby::restoreCstDemoteCpu(standbyCstDemote, cpu, io);
    bsp::standby::restoreStandbyEpbCpu(standbyEpb, cpu, io);
}
inline void releaseResidualStandbyMsrs() {
    if (standbyCstDemote.active || standbyEpb.active) {
        if (__atomic_load_n(&standbyCstDemote.wroteMask, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&standbyEpb.wroteMask, __ATOMIC_ACQUIRE))
            reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(restoreStandbyCpuMsrs, nullptr);
        standbyCstDemote.active = false;
        standbyEpb.active = false;
    }
    if (standbyUncoreLimit.active) {
        if (standbyUncoreLimit.wrote) {
            Transport io;
            io.write(bsp::standby::UncoreRatioLimitMSR, standbyUncoreLimit.saved);
        }
        standbyUncoreLimit.active = false;
    }
}
void setLinkStandby(bool active);
int32_t enterStandbyPeers();
int32_t leaveStandbyPeers();
void standbyHoldPower();
void standbyReleasePower(bsp::standby::StandbyHwpSummary &summary);
// What the controller is handed where no boundary was sampled: a disarm with no interval running, and an exit or
// cancel that names an interval that is not the running one. The controller reads none of it in those cases.
const bsp::standby::Snapshot standbyNoSample {};
bsp::standby::Report standbyReport;
bsp::Seq standbyReportSeq;
uint64_t standbyPublishedSequence {};
constexpr size_t StandbyTextSize = 32768;

IOService *firstService(const char *className) {
    auto matching = IOService::serviceMatching(className);
    auto services = matching ? IOService::getMatchingServices(matching) : nullptr;
    if (matching) matching->release();
    auto service = OSDynamicCast(IOService, services ? services->getNextObject() : nullptr);
    if (service) service->retain();
    if (services) services->release();
    return service;
}

bool callXeStandby(uint32_t action, bsxe_standby_request &request) {
    auto *xe = firstService(bsp::standby::StandbyPlatformService);
    auto *function = OSSymbol::withCString(BSXE_STANDBY_FUNCTION);
    if (!xe || !function) {
        if (function) function->release();
        if (xe) xe->release();
        return false;
    }
    request.version = BSXE_STANDBY_ABI_VERSION;
    request.size = sizeof(request);
    request.action = action;
    const IOReturn rc = xe->callPlatformFunction(function, true, &request, nullptr, nullptr, nullptr);
    function->release();
    xe->release();
    return rc == kIOReturnSuccess;
}

bool dictionaryNumber(OSDictionary *dictionary, const char *key, uint64_t &value) {
    auto number = dictionary ? OSDynamicCast(OSNumber, dictionary->getObject(key)) : nullptr;
    if (!number) return false;
    value = number->unsigned64BitValue();
    return true;
}

void captureStandbyObservation(bsp::standby::Snapshot &snapshot) {
    using namespace bsp::standby;
    if (auto wrangler = firstService("IODisplayWrangler")) {
        auto power = OSDynamicCast(OSDictionary, wrangler->copyProperty("IOPowerManagement"));
        uint64_t state = 0;
        if (dictionaryNumber(power, "CurrentPowerState", state)) {
            snapshot.observation.displayValid = true;
            snapshot.observation.displayState = int32_t(state);
            // BigSurfField uses the same IODisplayWrangler threshold: state 3 and above has the display on.
            snapshot.observation.displayOn = state >= 3;
        }
        if (power) power->release();
        wrangler->release();
    }
    if (auto root = IOService::getPMRootDomain()) {
        auto clamshell = OSDynamicCast(OSBoolean, root->copyProperty(kAppleClamshellStateKey));
        if (clamshell) {
            snapshot.observation.clamshellValid = true;
            snapshot.observation.clamshellClosed = clamshell->isTrue();
            clamshell->release();
        }
    }
    if (auto gpio = firstService("BigSurfGPIO")) {
        auto capable = OSDynamicCast(OSBoolean, gpio->copyProperty("BigSurfGPIOPowerButtonWakeCapable"));
        auto count = OSDynamicCast(OSNumber, gpio->copyProperty("BigSurfGPIOPowerButtonWakeCount"));
        snapshot.observation.powerKeyCapable = capable && capable->isTrue();
        if (count) {
            snapshot.observation.powerKeyValid = true;
            snapshot.observation.powerKeyCount = count->unsigned32BitValue();
        }
        if (capable) capable->release();
        if (count) count->release();
        gpio->release();
    }
    if (auto xe = firstService(bsp::standby::StandbyPlatformService)) {
        auto display = OSDynamicCast(OSDictionary, xe->copyProperty("BigSurfXeDisplay"));
        uint64_t generation = 0, published = 0, rc = 0, microseconds = 0;
        // The standby's own relight generation and the first flip after it (BigSurfXeDisplay standby-* keys).
        if (dictionaryNumber(display, "standby-exits", generation) && dictionaryNumber(display, "standby-first-flip", published) &&
            dictionaryNumber(display, "standby-first-flip-rc", rc) && dictionaryNumber(display, "standby-first-flip-us", microseconds)) {
            snapshot.flip.valid = true;
            snapshot.flip.generation = uint32_t(generation);
            snapshot.flip.published = published != 0;
            snapshot.flip.rc = int32_t(uint32_t(rc));
            snapshot.flip.microseconds = microseconds;
        }
        if (display) display->release();
        xe->release();
    }
}

// mp_rendezvous_no_intrs calls this once on each logical CPU with interrupts disabled. Linux turbostat reads
// MSR_CORE_C6_RESIDENCY (0x3fd) and MSR_CORE_C7_RESIDENCY (0x3fe) in that CPU's context; each CPU writes only its
// own slots, and the atomic mask publishes a slot only after both reads succeed. The same holds for its thread
// counters: the TSC first, as turbostat's get_counters takes it, then IA32_MPERF (0xe7) and MSR_CORE_C1_RES
// (0x660), published by their own mask so that a processor without one of them still has a core row.
void captureStandbyCoreResidency(void *argument) {
    auto &snapshot=*static_cast<bsp::standby::Snapshot*>(argument);
    const unsigned cpu=cpuNumber();
    if(cpu>=bsp::standby::StandbyCPUs)return;
    Transport io;
    uint64_t c6=0,c7=0,mperf=0,c1Residency=0;
    snapshot.tsc[cpu]=readTSC();
    if(io.read(0xe7,mperf) && io.read(0x660,c1Residency)) {
        snapshot.mperf[cpu]=mperf;
        snapshot.coreC1[cpu]=c1Residency;
        __atomic_fetch_or(&snapshot.threadValidMask,1U<<cpu,__ATOMIC_RELEASE);
    }
    if(io.read(0x3fd,c6) && io.read(0x3fe,c7)) {
        snapshot.coreC6[cpu]=c6;
        snapshot.coreC7[cpu]=c7;
        __atomic_fetch_or(&snapshot.coreValidMask,1U<<cpu,__ATOMIC_RELEASE);
    }
}

// The caller holds standbyGate, which also excludes the timer callback, and passes a value-initialized snapshot.
// The PMC reads follow Linux lnl_socm_reg_map; blocker offsets are the 105 entries traversed by
// pmc_core_s0ix_blocker_show in lnl_blk_maps order, and LpmStatus (0x1700) records the hardware C10-latched words
// alongside LpmLiveStatus (0x175c).
bool captureStandbySnapshot(bsp::standby::Snapshot &snapshot) {
    using namespace bsp::standby;
    uint64_t absolute = mach_absolute_time();
    absolutetime_to_nanoseconds(absolute, &snapshot.timeNS);
    reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(captureStandbyCoreResidency,&snapshot);
    Transport io;
    snapshot.packageValid = readPackageCounters(io, PackageResidencyMSR, snapshot.package) ==
                            (1U << PackageResidencies) - 1;
    // The package's C0 counters and the rate the residency counters count at, on this CPU like the package
    // residencies above (package scope). Each read may fault on a processor without the counter.
    snapshot.packageTsc = readTSC();
    snapshot.packageC0Read = readPackageCounters(io, PackageC0MSR, snapshot.packageC0);
    snapshot.platformInfoValid = io.read(0xce, snapshot.platformInfo);
    uint64_t energy = 0;
    snapshot.energyValid = io.read(0x606, snapshot.energyUnit) && io.read(0x611, energy);
    snapshot.packageEnergy = uint32_t(energy);
    // Three more package-scope reads on this CPU. The transport returns false for a counter that raises #GP.
    snapshot.domainEnergyRead = 0;
    for (unsigned i = 0; i < bsp::standby::EnergyDomains; ++i) {
        const bool read = io.read(bsp::standby::EnergyDomainMSR[i], energy);
        snapshot.domainEnergy[i] = read ? uint32_t(energy) : 0;
        if (read) snapshot.domainEnergyRead |= uint8_t(1U << i);
    }
    if (pmcMap) {
        const auto base = pmcMap->getVirtualAddress();
        snapshot.slpS0Ticks = pmcRead(base, bsp::s0ix::SlpS0);
        snapshot.slpS0Valid = true;
        for (unsigned i = 0; i < BlockerCount; ++i)
            snapshot.blockers[i] = pmcRead(base, blockerOffset(i));
        snapshot.blockersValid = true;
        snapshot.lpmLatchMode = pmcRead(base, bsp::s0ix::LpmLatchMode);
        for (unsigned i = 0; i < LpmStatusWords; ++i) {
            snapshot.lpmLatched[i] = pmcRead(base, bsp::s0ix::LpmStatus + 4 * i);
            snapshot.lpmLive[i] = pmcRead(base, bsp::s0ix::LpmLiveStatus + 4 * i);
        }
        snapshot.lpmLatchedValid = true;
        snapshot.lpmLiveValid = true;
        // The PMT requirement masks only explain the live words. An endpoint that could not be decoded leaves
        // pmt.maskValid false in the report and does not fail the sample. The state is built inside the snapshot,
        // which the caller passes value-initialized: this frame is the last one above the IOKit lookups below.
        bsp::pmt::copyRequirements(snapshot.pmt.requirements);
        const uint32_t enable = pmcRead(base, bsp::s0ix::LpmEnable);
        bsp::s0ix::captureLpmResidency(enable, snapshot.lpmTicks,
            [base](uint32_t offset) { return pmcRead(base, offset); });
        const uint32_t priority = pmcRead(base, bsp::s0ix::LpmPriority);
        bsp::pmt::completeInterval(snapshot.pmt, enable, priority, snapshot.lpmLive, true);
        // Linux reads the same registers for its ltr_show file (pmc_core_ltr_show), under its PMC mutex against
        // a concurrent LTR_IGN write; here standbyGate holds off the standby's own write.
        readPmcLtr(base, snapshot.ltr, snapshot.ltrIgnore);
        snapshot.ltrValid = true;
    }
    // Each CPU's idle callback adds to its own counters with relaxed atomics (machineIdle); a sample taken while
    // a CPU is inside the callback misses that entry, which the next sample then has.
    for (unsigned i = 0; i < StandbyCPUs && i < bsp::MaxCPUs; ++i) {
        snapshot.idleCalls[i] = __atomic_load_n(&runtime[i].idleCalls, __ATOMIC_RELAXED);
        snapshot.deepCalls[i] = __atomic_load_n(&runtime[i].deepCalls, __ATOMIC_RELAXED);
        snapshot.idleNS[i] = __atomic_load_n(&runtime[i].softwareIdleNS, __ATOMIC_RELAXED);
        snapshot.c1Calls[i] = __atomic_load_n(&runtime[i].mwaitCalls, __ATOMIC_RELAXED);
        snapshot.c10Calls[i] = __atomic_load_n(&runtime[i].c10Calls, __ATOMIC_RELAXED);
        snapshot.untimedCalls[i] = __atomic_load_n(&runtime[i].untimedCalls, __ATOMIC_RELAXED);
        snapshot.cpuType[i] = uint8_t(cpus[i].type);
        addWakes(snapshot, i, wakeVectors[i]);
    }
    snapshot.wakeValid = callbacks.InterruptStats != nullptr;
    snapshot.pciPmcsrValid = bsp::s0ix::readBus0PciPmcsr(snapshot.pciPmcsr, snapshot.pciPmcsrKind);
    captureStandbyObservation(snapshot);
    return snapshot.packageValid && snapshot.coreValidMask==idleFirmware.read()->c10Mask && snapshot.energyValid &&
           snapshot.slpS0Valid && snapshot.blockersValid && snapshot.lpmLatchedValid && snapshot.lpmLiveValid;
}

bool appendStandby(char *text, size_t capacity, size_t &used, const char *format, ...) {
    if (used >= capacity) return false;
    va_list arguments;
    va_start(arguments, format);
    const int count = vsnprintf(text + used, capacity - used, format, arguments);
    va_end(arguments);
    if (count < 0 || size_t(count) >= capacity - used) return false;
    used += size_t(count);
    return true;
}

bool appendXeStandby(char *text, size_t capacity, size_t &used, const char *label,
                     const bsxe_standby_snapshot &snapshot) {
    // Bound the variadic argument area on the standby control thread's kernel stack.
    if (!appendStandby(text, capacity, used,
        " %s_valid=%#x %s_reads=%u %s_crtc_active=%u %s_active_pipes=%#x %s_vrr_committed=%u %s_vrr_hw=%u "
        "%s_psr_enabled=%u %s_psr_active=%u %s_dc_state_en=%08x %s_dc_state_sw=%08x %s_dc5=%u %s_dc6_allowed=%u",
        label, snapshot.valid, label, snapshot.read_ops,
        label, snapshot.crtc_active, label, snapshot.active_pipes, label, snapshot.vrr_committed,
        label, snapshot.vrr_hw_enabled, label, snapshot.psr_enabled, label, snapshot.psr_active,
        label, snapshot.dc_state_en, label, snapshot.dc_state_sw, label, snapshot.dmc_dc5_count,
        label, snapshot.dmc_dc6_allowed)) return false;
    if (!appendStandby(text, capacity, used,
        " %s_backlight_enabled=%u %s_backlight_level=%u %s_backlight_max=%u "
        "%s_link_trained=%u %s_link_status_rc=%d %s_link_ok=%u %s_link_status=%02x%02x%02x%02x",
        label, snapshot.backlight_enabled, label, snapshot.backlight_level,
        label, snapshot.backlight_max, label, snapshot.link_trained, label, snapshot.link_status_rc,
        label, snapshot.link_ok, label, snapshot.link_status[0], snapshot.link_status[1], snapshot.link_status[2],
        snapshot.link_status[3])) return false;
    if (!appendStandby(text, capacity, used,
        " %s_flips=%u %s_flips_failed=%u %s_standby_exits=%u %s_standby_held=%u "
        "%s_first_flip=%u %s_first_flip_rc=%d %s_first_flip_us=%llu "
        "%s_fb_asleep=%u %s_fb_sleeps=%u %s_fb_wakes=%u %s_fb_wake_rc=%d "
        "%s_rc6_policy=%u %s_gt_count=%u %s_rc6=",
        label, snapshot.flip_count, label, snapshot.flip_failed,
        label, snapshot.standby_exits, label, snapshot.standby_held, label, snapshot.first_flip,
        label, snapshot.first_flip_rc, label, snapshot.first_flip_us, label, snapshot.fb_asleep,
        label, snapshot.fb_sleeps, label, snapshot.fb_wakes, label, snapshot.fb_wake_rc, label, snapshot.rc6_policy,
        label, snapshot.gt_count, label)) return false;
    for (unsigned gt = 0; gt < snapshot.gt_count && gt < BSXE_STANDBY_MAX_GTS; ++gt)
        if (!appendStandby(text, capacity, used, "%s%u:%u:%llu", gt ? "," : "", gt,
            unsigned((snapshot.rc6_valid_mask & (1U << gt)) != 0), snapshot.rc6_residency[gt])) return false;
    // fw: per GT, the awake forcewake domains (hex mask) and the sum of their reference counts.
    if (!appendStandby(text, capacity, used, " %s_gpu_power=%u %s_gt_hold=%u %s_gt_standby=%u %s_execs=%llu %s_fw=",
        label, snapshot.gpu_power_level, label, snapshot.gt_hold, label, snapshot.gt_standby, label,
        snapshot.exec_calls, label)) return false;
    for (unsigned gt = 0; gt < snapshot.gt_count && gt < BSXE_STANDBY_MAX_GTS; ++gt)
        if (!appendStandby(text, capacity, used, "%s%u:%04x:%u", gt ? "," : "", gt, snapshot.fw_awake[gt],
            snapshot.fw_refs[gt])) return false;
    // rc: per GT, whether RC_CONTROL and RC_STATE were read, then the two registers in hex.
    // gt_c: per GT, whether the C state was read, then the state (0 C0, 6 C6, 255 neither).
    if (!appendStandby(text, capacity, used, " %s_rc=", label)) return false;
    for (unsigned gt = 0; gt < snapshot.gt_count && gt < BSXE_STANDBY_MAX_GTS; ++gt)
        if (!appendStandby(text, capacity, used, "%s%u:%u:%08x:%08x", gt ? "," : "", gt,
            unsigned((snapshot.rc_reg_valid_mask & (1U << gt)) != 0), snapshot.rc_control[gt],
            snapshot.rc_state[gt])) return false;
    if (!appendStandby(text, capacity, used, " %s_gt_c=", label)) return false;
    for (unsigned gt = 0; gt < snapshot.gt_count && gt < BSXE_STANDBY_MAX_GTS; ++gt)
        if (!appendStandby(text, capacity, used, "%s%u:%u:%u", gt ? "," : "", gt,
            unsigned((snapshot.gt_c_valid_mask & (1U << gt)) != 0), unsigned(snapshot.gt_c_state[gt]))) return false;
    return true;
}

// The GT over the dark interval, from the snapshot after the display went off to the one before it comes back:
// per GT, whether both readings exist and the RC6 time in microseconds; then the xe_exec_ioctl calls in between.
bool appendXeGtInterval(char *text, size_t capacity, size_t &used, const bsxe_standby_snapshot &from,
                        const bsxe_standby_snapshot &to) {
    if (!appendStandby(text, capacity, used, " xe_rc6_delta_us=")) return false;
    for (unsigned gt = 0; gt < from.gt_count && gt < BSXE_STANDBY_MAX_GTS; ++gt) {
        uint64_t microseconds = 0;
        const bool valid = bsp::standby::rc6ResidencyUs(from, to, gt, microseconds);
        if (!appendStandby(text, capacity, used, "%s%u:%u:%llu", gt ? "," : "", gt, unsigned(valid),
            microseconds)) return false;
    }
    uint64_t calls = 0;
    const bool valid = bsp::standby::execCalls(from, to, calls);
    return appendStandby(text, capacity, used, " xe_execs_valid=%u xe_execs_delta=%llu", unsigned(valid), calls);
}

// The PMC's latency tolerances at the two boundaries: LTR_IGN, then the 30 registers in S0ix.hpp LtrOffset order
// as raw hex (row i is the IP of LTR_IGN bit i; 28 and 29 are CURRENT_PLATFORM and AGGREGATED_SYSTEM). The entry
// values are the running system's; the exit values were read with the interval's hold still in force.
bool appendStandbyLtr(char *text, size_t capacity, size_t &used, const bsp::standby::Report &report) {
    if (!appendStandby(text, capacity, used, " ltr_valid=%u ltr_ign_entry=%08x ltr_ign_exit=%08x ltr_entry=",
        unsigned(report.entry.ltrValid && report.exit.ltrValid), report.entry.ltrIgnore, report.exit.ltrIgnore))
        return false;
    for (unsigned i = 0; i < bsp::standby::LtrWords; ++i)
        if (!appendStandby(text, capacity, used, "%s%08x", i ? "," : "", report.entry.ltr[i])) return false;
    if (!appendStandby(text, capacity, used, " ltr_exit=")) return false;
    for (unsigned i = 0; i < bsp::standby::LtrWords; ++i)
        if (!appendStandby(text, capacity, used, "%s%08x", i ? "," : "", report.exit.ltr[i])) return false;
    return true;
}

// The interval's energy by RAPL domain (Standby.hpp EnergyDomainMSR), beside the package's rapl_delta_uj:
// name:valid:entry:exit:microjoules, the counters raw. valid=0 with both counters 0 is a domain this machine
// does not have; valid=0 with rapl_valid=1 and a counter set is a read that faulted at the other sample.
bool appendStandbyEnergyDomains(char *text, size_t capacity, size_t &used, const bsp::standby::Report &report) {
    static const char *const name[bsp::standby::EnergyDomains] {"pp0", "pp1", "psys"};
    if (!appendStandby(text, capacity, used, " rapl_domains=")) return false;
    for (unsigned i = 0; i < bsp::standby::EnergyDomains; ++i)
        if (!appendStandby(text, capacity, used, "%s%s:%u:%u:%u:%llu", i ? "," : "", name[i],
            unsigned(report.domainEnergy[i].valid), report.entry.domainEnergy[i], report.exit.domainEnergy[i],
            report.domainEnergy[i].microjoules)) return false;
    return true;
}

// Per CPU over the interval: idle entries (that CPU's wake-ups), the entries that asked for a state deeper than
// C1, and the microseconds spent in the idle callback. The package can leave C0 only while every CPU is in a
// deep state at once, so a CPU with many entries or few deep ones is what holds it.
bool appendStandbyIdle(char *text, size_t capacity, size_t &used, const bsp::standby::Report &report) {
    if (!appendStandby(text, capacity, used, " idle=")) return false;
    for (unsigned i = 0; i < bsp::standby::StandbyCPUs; ++i)
        if (!appendStandby(text, capacity, used, "%s%u:%llu:%llu:%llu", i ? "," : "", i,
            report.exit.idleCalls[i] - report.entry.idleCalls[i], report.exit.deepCalls[i] - report.entry.deepCalls[i],
            (report.exit.idleNS[i] - report.entry.idleNS[i]) / 1000ULL)) return false;
    return true;
}

// Where each CPU's time went and what woke it, over the interval.
//  core_c0c1   cpu:type:valid:tsc:mperf:c1, counter differences. type is CPUID.1AH's core type (20 E-core,
//              40 P-core). With core_residency's C6 and C7, mperf + c1 + C6 + C7 is the elapsed count; mperf, c1
//              and the residencies count at base_ratio x 100 MHz, the TSC at its own rate.
//  pkg_c0      Standby.hpp PackageC0MSR as name:valid:difference, with pkg_tsc_delta from the same reads.
//  idle_hints  cpu:c1:c10:untimed, the idle row's entries by request (Standby.hpp Snapshot c1Calls).
//  wake_cpu    cpu:timer:signal:device:other, the vectors pending when that CPU's idle waits ended.
//  wake_vectors  vector:count in hexadecimal and decimal, summed over the CPUs, for every vector that counted.
bool appendStandbyCStates(char *text, size_t capacity, size_t &used, const bsp::standby::Report &report) {
    using namespace bsp::standby;
    const auto &entry = report.entry;
    const auto &exit = report.exit;
    if (!appendStandby(text, capacity, used, " core_c0c1=")) return false;
    for (unsigned i = 0; i < StandbyCPUs; ++i) {
        const auto delta = threadDelta(entry, exit, i);
        if (!appendStandby(text, capacity, used, "%s%u:%x:%u:%llu:%llu:%llu", i ? "," : "", i, exit.cpuType[i],
            unsigned(delta.valid), delta.tsc, delta.mperf, delta.c1)) return false;
    }
    if (!appendStandby(text, capacity, used, " pkg_tsc_delta=%llu base_ratio_valid=%u base_ratio=%u pkg_c0=",
        exit.packageTsc - entry.packageTsc, unsigned(exit.platformInfoValid),
        unsigned((exit.platformInfo >> 8) & 0xff))) return false;
    for (unsigned i = 0; i < PackageC0Counters; ++i) {
        const auto delta = packageC0Delta(entry, exit, i);
        if (!appendStandby(text, capacity, used, "%s%s:%u:%llu", i ? "," : "", PackageC0Name[i], unsigned(delta.valid),
            delta.value)) return false;
    }
    if (!appendStandby(text, capacity, used, " idle_hints=")) return false;
    for (unsigned i = 0; i < StandbyCPUs; ++i)
        if (!appendStandby(text, capacity, used, "%s%u:%llu:%llu:%llu", i ? "," : "", i,
            exit.c1Calls[i] - entry.c1Calls[i], exit.c10Calls[i] - entry.c10Calls[i],
            exit.untimedCalls[i] - entry.untimedCalls[i])) return false;
    if (!appendStandby(text, capacity, used, " wake_valid=%u wake_cpu=", unsigned(entry.wakeValid && exit.wakeValid)))
        return false;
    for (unsigned i = 0; i < StandbyCPUs; ++i)
        if (!appendStandby(text, capacity, used, "%s%u:%llu:%llu:%llu:%llu", i ? "," : "", i,
            wakeCpuDelta(entry, exit, i, WakeTimer).value, wakeCpuDelta(entry, exit, i, WakeSignal).value,
            wakeCpuDelta(entry, exit, i, WakeDevice).value, wakeCpuDelta(entry, exit, i, WakeOther).value))
            return false;
    if (!appendStandby(text, capacity, used, " wake_vectors=")) return false;
    bool first = true;
    for (unsigned vector = 0; vector < WakeVectors; ++vector) {
        const auto delta = wakeVectorDelta(entry, exit, vector);
        if (!delta.value) continue;
        if (!appendStandby(text, capacity, used, "%s%02x:%llu", first ? "" : ",", vector, delta.value)) return false;
        first = false;
    }
    return true;
}

// Who submitted GT work in the dark: the per-process xe_exec_ioctl counts of the snapshot taken before the
// display comes back, which BigSurfXe started counting when the standby took the GT (BigSurfXeStandbyABI.h
// exec_clients). pid:name:calls per process; the name's bytes outside [A-Za-z0-9._-] are written as '_'.
bool appendXeExecClients(char *text, size_t capacity, size_t &used, const bsxe_standby_snapshot &snapshot) {
    if (!appendStandby(text, capacity, used, " xe_exec_clients_valid=%u xe_exec_clients=",
        unsigned((snapshot.valid & BSXE_STANDBY_EXEC_CLIENTS_VALID) != 0))) return false;
    bool first = true;
    for (unsigned i = 0; i < BSXE_STANDBY_EXEC_CLIENTS; ++i) {
        const auto &client = snapshot.exec_clients[i];
        if (!client.calls) continue;
        char name[sizeof(client.comm)] {};
        for (unsigned k = 0; k + 1 < sizeof(name) && client.comm[k]; ++k) {
            const char c = client.comm[k];
            const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                               c == '.' || c == '_' || c == '-';
            name[k] = plain ? c : '_';
        }
        if (!appendStandby(text, capacity, used, "%s%u:%s:%u", first ? "" : ",", client.pid, name, client.calls))
            return false;
        first = false;
    }
    return appendStandby(text, capacity, used, " xe_exec_other=%u xe_exec_last_ns=%llu", snapshot.exec_other,
                         snapshot.exec_last_ns);
}

// Interval CPU, uncore and telemetry holds (#1041), recorded at exit before relight():
//  cst_demote       active:valid:wrote:cleared:restored_count/restored_mask:fault,cpu0:saved:held,cpu4:saved:held
//  standby_hwp      applied:pre_mode:standby_mode:restored_mode,cpu0:written,cpu4:written
//  telemetry_paused paused:skipped_samples
//  uncore_limit     active:read_ok:wrote:restored:fault:saved:held
//  standby_epb      active:valid:wrote:restored:fault,cpu0:saved:held,cpu4:saved:held
inline bool appendStandbyPciPmcsrList(char *text, size_t capacity, size_t &used, const bsp::standby::Snapshot &s) {
    using namespace bsp::standby;
    using bsp::s0ix::PciPmcsrKind;
    if (!s.pciPmcsrValid) return appendStandby(text, capacity, used, "unavailable");
    for (unsigned i = 0; i < StandbyPciFunctions; ++i) {
        const char *sep = i ? "," : "";
        const uint8_t dev = StandbyPciBdf[i].device, fn = StandbyPciBdf[i].function;
        const auto kind = static_cast<PciPmcsrKind>(s.pciPmcsrKind[i]);
        const bool ok = kind == PciPmcsrKind::Valid ?
            appendStandby(text, capacity, used, "%s00:%02x.%u:%04x", sep, dev, fn, s.pciPmcsr[i]) :
            appendStandby(text, capacity, used, "%s00:%02x.%u:%s", sep, dev, fn,
                          kind == PciPmcsrKind::Absent ? "absent" :
                          kind == PciPmcsrKind::NoPmCap ? "nopm" : "unreadable");
        if (!ok) return false;
    }
    return true;
}

inline bool appendStandbyTuning(char *text, size_t capacity, size_t &used, const bsp::standby::Report &report) {
    using namespace bsp::standby;
    const auto &cst = report.exit.cstDemote;
    const auto &hwpSummary = report.exit.standbyHwp;
    const auto &tel = report.exit.telemetryPause;
    const auto &unc = report.exit.uncoreLimit;
    const auto &epb = report.exit.standbyEpb;
    if (!(appendStandby(text, capacity, used,
              " cst_demote=%u:%02x:%02x:%02x:%u/%02x:%02x,cpu0:%08llx:%08llx,cpu4:%08llx:%08llx",
              unsigned(cst.active), cst.validMask, cst.wroteMask, cst.clearedMask,
              popcount8(cst.restoredMask), cst.restoredMask, cst.faultMask,
              cst.cpu0Saved, cst.cpu0Held, cst.cpu4Saved, cst.cpu4Held) &&
          appendStandby(text, capacity, used,
              " standby_hwp=%u:%s:%s:%s,cpu0:%llx,cpu4:%llx telemetry_paused=%u:%u",
              unsigned(hwpSummary.applied), standbyHwpModeName(hwpSummary.preMode),
              standbyHwpModeName(hwpSummary.standbyMode), standbyHwpModeName(hwpSummary.restoredMode),
              hwpSummary.cpu0Written, hwpSummary.cpu4Written,
              unsigned(tel.paused), tel.skippedSamples) &&
          appendStandby(text, capacity, used,
              " uncore_limit=%u:%u:%u:%u:%u:%llx:%llx",
              unsigned(unc.active), unsigned(unc.readOk), unsigned(unc.wrote),
              unsigned(unc.restored), unsigned(unc.fault), unc.saved, unc.held) &&
          appendStandby(text, capacity, used,
              " standby_epb=%u:%02x:%02x:%02x:%02x,cpu0:%llx:%llx,cpu4:%llx:%llx",
              unsigned(epb.active), epb.validMask, epb.wroteMask, epb.restoredMask, epb.faultMask,
              epb.cpu0Saved, epb.cpu0Held, epb.cpu4Saved, epb.cpu4Held) &&
          appendStandby(text, capacity, used, " pci_pmcsr_valid=%u pci_pmcsr_entry=",
              unsigned(report.entry.pciPmcsrValid && report.exit.pciPmcsrValid)) &&
          appendStandbyPciPmcsrList(text, capacity, used, report.entry) &&
          appendStandby(text, capacity, used, " pci_pmcsr_exit=") &&
          appendStandbyPciPmcsrList(text, capacity, used, report.exit))) return false;
    return true;
}

bool formatStandbyReport(const bsp::standby::Report &report, char *text, size_t capacity) {
    using namespace bsp::standby;
    size_t used = 0;
    if (!appendStandby(text, capacity, used,
        "generation=%llu interval=%llu outcome=%s state=active entry_reason=%s exit_reason=%s wake=%s failure=%s "
        "start_ns=%llu end_ns=%llu duration_ns=%llu deadline_ns=%llu "
        "pkg_c2_valid=%u pkg_c2_entry=%llu pkg_c2_exit=%llu pkg_c2_delta=%llu "
        "pkg_c6_valid=%u pkg_c6_entry=%llu pkg_c6_exit=%llu pkg_c6_delta=%llu "
        "pkg_c10_valid=%u pkg_c10_entry=%llu pkg_c10_exit=%llu pkg_c10_delta=%llu "
        "core_valid_entry=%#x core_valid_exit=%#x "
        "slp_s0_valid=%u slp_s0_entry_ticks=%u slp_s0_exit_ticks=%u slp_s0_delta_ticks=%llu slp_s0_delta_us=%llu "
        "rapl_valid=%u rapl_esu=%u rapl_entry=%u rapl_exit=%u rapl_delta=%u rapl_delta_uj=%llu "
        "display_entry_valid=%u display_entry_state=%d display_entry_on=%u display_exit_valid=%u display_exit_state=%d display_exit_on=%u "
        "clamshell_entry_valid=%u clamshell_entry_closed=%u clamshell_exit_valid=%u clamshell_exit_closed=%u "
        "power_key_entry_valid=%u power_key_entry_count=%u power_key_exit_valid=%u power_key_exit_count=%u "
        "first_flip_valid=%u first_flip_generation=%u first_flip_rc=%d first_flip_us=%llu blockers_valid=%u blockers=",
        report.generation, report.interval, outcomeName(report.outcome), triggerName(report.entryReason),
        triggerName(report.exitReason), wakeName(report.wakeCause), failureName(report.failure), report.startedNS,
        report.endedNS, report.durationNS, report.deadlineNS,
        unsigned(report.packageDelta[0].valid), report.entry.package[0], report.exit.package[0], report.packageDelta[0].value,
        unsigned(report.packageDelta[1].valid), report.entry.package[1], report.exit.package[1], report.packageDelta[1].value,
        unsigned(report.packageDelta[2].valid), report.entry.package[2], report.exit.package[2], report.packageDelta[2].value,
        report.entry.coreValidMask, report.exit.coreValidMask,
        unsigned(report.slpS0Delta.valid), report.entry.slpS0Ticks, report.exit.slpS0Ticks, report.slpS0Delta.value,
        report.slpS0US, unsigned(report.energy.valid), unsigned(report.energy.esu), report.entry.packageEnergy,
        report.exit.packageEnergy, report.energy.rawDelta, report.energy.microjoules,
        unsigned(report.entry.observation.displayValid), report.entry.observation.displayState,
        unsigned(report.entry.observation.displayOn), unsigned(report.exit.observation.displayValid),
        report.exit.observation.displayState, unsigned(report.exit.observation.displayOn),
        unsigned(report.entry.observation.clamshellValid), unsigned(report.entry.observation.clamshellClosed),
        unsigned(report.exit.observation.clamshellValid), unsigned(report.exit.observation.clamshellClosed),
        unsigned(report.entry.observation.powerKeyValid), report.entry.observation.powerKeyCount,
        unsigned(report.exit.observation.powerKeyValid), report.exit.observation.powerKeyCount,
        unsigned(report.firstFlip.valid), report.firstFlip.generation, report.firstFlip.rc,
        report.firstFlip.microseconds, unsigned(report.entry.blockersValid && report.exit.blockersValid))) return false;
    for (unsigned i = 0; i < BlockerCount; ++i)
        if (!appendStandby(text, capacity, used, "%s%04x:%u:%u:%llu", i ? "," : "", blockerOffset(i),
            report.entry.blockers[i], report.exit.blockers[i], report.blockerDelta[i].value)) return false;
    if (!appendStandby(text, capacity, used, " core_residency=")) return false;
    for (unsigned i = 0; i < StandbyCPUs; ++i)
        if (!appendStandby(text, capacity, used, "%s%u:%u:%llu:%llu:%llu:%llu:%llu:%llu", i ? "," : "", i,
            unsigned(report.coreC6Delta[i].valid && report.coreC7Delta[i].valid),
            report.entry.coreC6[i], report.exit.coreC6[i], report.coreC6Delta[i].value,
            report.entry.coreC7[i], report.exit.coreC7[i], report.coreC7Delta[i].value)) return false;
    const uint32_t enabled = report.entry.pmt.modes.enable & report.exit.pmt.modes.enable & 0xff;
    if (!appendStandby(text, capacity, used,
            " pepd_attempted=%#x pepd_entry_rc=%#x pepd_exit_rc=%#x pepd_pending=%#x lpm_residency_mask=%#x lpm_delta_us=",
            report.exit.pepdAttempted, unsigned(report.exit.pepdEntryRc), unsigned(report.exit.pepdExitRc),
            report.exit.pepdPending, enabled)) return false;
    for (unsigned i = 0; i < bsp::pmt::Modes; ++i)
        if (!appendStandby(text, capacity, used, "%s%llu", i ? "," : "",
            enabled & (1U << i) ? bsp::s0ix::lpmResidencyUS(report.entry.lpmTicks[i], report.exit.lpmTicks[i]) : 0ULL))
            return false;
    const auto latchSource = bsp::s0ix::classifyLpmLatch(
        report.entry.lpmLatchedValid, report.entry.lpmLatchMode,
        report.exit.lpmLatchedValid, report.exit.lpmLatchMode);
    const bool latchedFresh = bsp::s0ix::lpmLatchCapturedInInterval(
        latchSource, report.exit.lpmLatchMode, enabled,
        report.packageDelta[2].valid, report.entry.package[2], report.exit.package[2],
        report.entry.lpmTicks, report.exit.lpmTicks);
    if (!appendStandby(text, capacity, used,
        " lpm_latch_mode_entry=%08x lpm_latch_mode_exit=%08x lpm_latch_source=%s lpm_latched_fresh=%u lpm_latched_entry=",
        report.entry.lpmLatchMode, report.exit.lpmLatchMode,
        bsp::s0ix::lpmLatchSourceName(latchSource), unsigned(latchedFresh))) return false;
    for (unsigned i = 0; i < LpmStatusWords; ++i)
        if (!appendStandby(text, capacity, used, "%s%08x", i ? "," : "", report.entry.lpmLatched[i])) return false;
    if (!appendStandby(text, capacity, used, " lpm_latched_exit=")) return false;
    for (unsigned i = 0; i < LpmStatusWords; ++i)
        if (!appendStandby(text, capacity, used, "%s%08x", i ? "," : "", report.exit.lpmLatched[i])) return false;
    if (!appendStandby(text, capacity, used, " lpm_live_entry=")) return false;
    for (unsigned i = 0; i < LpmStatusWords; ++i)
        if (!appendStandby(text, capacity, used, "%s%08x", i ? "," : "", report.entry.lpmLive[i])) return false;
    if (!appendStandby(text, capacity, used, " lpm_live_exit=")) return false;
    for (unsigned i = 0; i < LpmStatusWords; ++i)
        if (!appendStandby(text, capacity, used, "%s%08x", i ? "," : "", report.exit.lpmLive[i])) return false;
    if (!appendStandby(text, capacity, used,
        " pmt_valid=%u pmt_endpoint_valid=%u pmt_blocks=%u pmt_reads=%u pmt_entries=%u pmt_entry_enable=%08x "
        "pmt_entry_priority=%08x pmt_entry_priority_valid=%u pmt_entry_modes=",
        unsigned(report.entry.pmt.maskValid && report.exit.pmt.maskValid),
        unsigned(report.entry.pmt.requirements.valid), unsigned(report.entry.pmt.requirements.blocks),
        report.entry.pmt.requirements.reads,
        report.entry.pmt.requirements.discoveryEntries, report.entry.pmt.modes.enable, report.entry.pmt.modes.priority,
        unsigned(report.entry.pmt.modes.priorityValid))) return false;
    for (unsigned i = 0; i < report.entry.pmt.modes.count; ++i)
        if (!appendStandby(text, capacity, used, "%s%u", i ? "," : "", report.entry.pmt.modes.order[i])) return false;
    if (!appendStandby(text, capacity, used, " pmt_exit_enable=%08x pmt_exit_priority=%08x "
        "pmt_exit_priority_valid=%u pmt_exit_modes=", report.exit.pmt.modes.enable, report.exit.pmt.modes.priority,
        unsigned(report.exit.pmt.modes.priorityValid))) return false;
    for (unsigned i = 0; i < report.exit.pmt.modes.count; ++i)
        if (!appendStandby(text, capacity, used, "%s%u", i ? "," : "", report.exit.pmt.modes.order[i])) return false;
    if (!appendStandby(text, capacity, used, " pmt_requirements=")) return false;
    for (unsigned mode = 0; mode < bsp::pmt::Modes; ++mode)
        for (unsigned map = 0; map < bsp::pmt::Maps; ++map)
            if (!appendStandby(text, capacity, used, "%s%u/%u:%08x", mode || map ? "," : "", mode, map,
                report.entry.pmt.mask[mode][map])) return false;
    if (!appendStandby(text, capacity, used, " pmt_unmet_entry=")) return false;
    for (unsigned mode = 0; mode < bsp::pmt::Modes; ++mode)
        for (unsigned map = 0; map < bsp::pmt::Maps; ++map)
            if (!appendStandby(text, capacity, used, "%s%u/%u:%08x", mode || map ? "," : "", mode, map,
                report.entry.pmt.unmet[mode][map])) return false;
    if (!appendStandby(text, capacity, used, " pmt_unmet_exit=")) return false;
    for (unsigned mode = 0; mode < bsp::pmt::Modes; ++mode)
        for (unsigned map = 0; map < bsp::pmt::Maps; ++map)
            if (!appendStandby(text, capacity, used, "%s%u/%u:%08x", mode || map ? "," : "", mode, map,
                report.exit.pmt.unmet[mode][map])) return false;
    const bool latchedValid = report.exit.pmt.maskValid && latchedFresh;
    if (!appendStandby(text, capacity, used, " pmt_unmet_latched_valid=%u pmt_unmet_latched=",
        unsigned(latchedValid))) return false;
    if (!latchedValid) {
        if (!appendStandby(text, capacity, used, "unavailable")) return false;
    } else {
        for (unsigned mode = 0; mode < bsp::pmt::Modes; ++mode)
            for (unsigned map = 0; map < bsp::pmt::Maps; ++map)
                if (!appendStandby(text, capacity, used, "%s%u/%u:%08x", mode || map ? "," : "", mode, map,
                    report.exit.pmt.mask[mode][map] & ~report.exit.lpmLatched[map])) return false;
    }
    if (!appendStandby(text, capacity, used,
        " xe_entry_rc=%d xe_entry_transitioned=%u xe_entry_recovery_rc=%d xe_entry_heads_off=%u xe_entry_heads_held=%u"
        " xe_entry_heads_asleep=%u xe_entry_gt_rc=%d xe_entry_gt_released=%u",
        report.entry.xeRc, report.entry.xeTransitioned, report.entry.xeRecoveryRc, report.entry.xeHeadsChanged,
        report.entry.xeHeadsHeld, report.entry.xeHeadsAsleep, report.entry.xeGtRc,
        report.entry.xeGtReleased)) return false;
    if (!appendXeStandby(text, capacity, used, "xe_entry_before", report.entry.xeBefore) ||
        !appendXeStandby(text, capacity, used, "xe_entry_after", report.entry.xeAfter)) return false;
    if (!appendStandby(text, capacity, used,
        " xe_exit_rc=%d xe_exit_transitioned=%u xe_exit_heads_on=%u xe_exit_heads_held=%u xe_exit_gt_rc=%d"
        " xe_exit_gt_released=%u",
        report.exit.xeRc, report.exit.xeTransitioned, report.exit.xeHeadsChanged,
        report.exit.xeHeadsHeld, report.exit.xeGtRc, report.exit.xeGtReleased)) return false;
    if (!appendXeStandby(text, capacity, used, "xe_exit_before", report.exit.xeBefore) ||
        !appendXeStandby(text, capacity, used, "xe_exit_after", report.exit.xeAfter)) return false;
    if (!appendXeGtInterval(text, capacity, used, report.entry.xeAfter, report.exit.xeBefore)) return false;
    return appendStandbyLtr(text, capacity, used, report) && appendStandbyIdle(text, capacity, used, report) &&
           appendXeExecClients(text, capacity, used, report.exit.xeBefore) &&
           appendStandbyEnergyDomains(text, capacity, used, report) &&
           appendStandbyCStates(text, capacity, used, report) &&
           appendStandbyTuning(text, capacity, used, report);
}

void publishStandbyReport() {
    const auto &report = standbyController.report();
    bsp::writeBegin(standbyReportSeq);
    standbyReport = report;
    bsp::writeEnd(standbyReportSeq);
    __atomic_store_n(&standbyPublishedSequence, standbyController.reportSequence(), __ATOMIC_RELEASE);
    auto text = static_cast<char *>(IOMalloc(StandbyTextSize));
    if (!text) return;
    if (formatStandbyReport(report, text, StandbyTextSize))
        if (auto root = IORegistryEntry::getRegistryRoot()) root->setProperty("BigSurfPowerStandbyReport", text);
    IOFree(text, StandbyTextSize);
}

struct StandbyGateRequest {
    bsp::standby::Command command {};
    bsp::standby::Result result {bsp::standby::Result::Illegal};
    char *text {};
    size_t capacity {};
};

void runtimeDeepExitBarrier(void *) {}

const char *runtimeDeepStateName(bsp::RuntimeDeepAdmission::State state) {
    using Gate=bsp::RuntimeDeepAdmission;
    switch(state) {case Gate::Disarmed:return "disarmed";case Gate::Armed:return "armed";
        case Gate::Active:return "active";case Gate::Closing:return "closing";}
    return "invalid";
}

bool startRuntimeDeep(uint32_t boundGeneration) {
    const uint32_t observed=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    const auto *inventory=idleFirmware.read();
    if(!inventory || !inventory->c10Mask ||
       !runtimeDeepBackend.permits(boundGeneration,observed,lifecycle.valid(boundGeneration)) ||
       !runtimeDeepAdmission.activate(boundGeneration,observed,true))return false;
    const uint32_t published=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    return runtimeDeepBackend.permits(boundGeneration,published,lifecycle.valid(boundGeneration));
}

bool quiesceRuntimeDeep(bool disarm) {
    const bool startedClose=runtimeDeepAdmission.beginClose();
    const bool closing=runtimeDeepAdmission.current()==bsp::RuntimeDeepAdmission::Closing;
    if(startedClose || closing || runtimeDeepAdmission.inFlightCount())
        reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(runtimeDeepExitBarrier,nullptr);
    if(runtimeDeepAdmission.current()==bsp::RuntimeDeepAdmission::Closing)
        return runtimeDeepAdmission.finishClose(disarm);
    return runtimeDeepAdmission.inFlightCount()==0 &&
        (!disarm || runtimeDeepAdmission.current()==bsp::RuntimeDeepAdmission::Disarmed);
}

class ProductionB2Seams final : public bsp::standby::B2Seams {
public:
    uint64_t nowNS() override {
        uint64_t result = 0;
        uint64_t absolute = mach_absolute_time();
        absolutetime_to_nanoseconds(absolute, &result);
        return result;
    }
    bool xe(uint32_t action, bsxe_standby_request &request) override { return callXeStandby(action, request); }
    bool capture(bsp::standby::Snapshot &snapshot) override { return captureStandbySnapshot(snapshot); }
    int32_t enterDisplayPlatform(uint32_t &attempted) override {
        if (!displayUnboundPci.setEnabled(true)) return kIOReturnNotReady;
        const int32_t peerRc = enterStandbyPeers();
        if (peerRc) return peerRc;
        return bsp::s0ix::enterDisplayPepd(attempted);
    }
    int32_t leaveDisplayPlatform(uint32_t &pending) override {
        int32_t pepdRc = bsp::s0ix::leaveDisplayPepd(pending);
        const int32_t peerRc = leaveStandbyPeers();
        if (pending) pepdRc = bsp::s0ix::leaveDisplayPepd(pending);
        const bool released = displayUnboundPci.setEnabled(false);
        return pepdRc ? pepdRc : peerRc ? peerRc : released ? kIOReturnSuccess : kIOReturnNotReady;
    }
    bsp::standby::Failure startRuntime() override {
        using bsp::standby::Failure;
        const uint32_t bound = runtimeDeepAdmission.boundLifecycle();
        const uint32_t before = __atomic_load_n(&lifecycle.generation, __ATOMIC_ACQUIRE);
        if (!runtimeDeepBackend.permits(bound, before, lifecycle.valid(bound))) return Failure::Lifecycle;
        if (!startRuntimeDeep(bound)) {
            const uint32_t failed = __atomic_load_n(&lifecycle.generation, __ATOMIC_ACQUIRE);
            return runtimeDeepBackend.permits(bound, failed, lifecycle.valid(bound)) ?
                   Failure::RuntimeDeep : Failure::Lifecycle;
        }
        const uint32_t after = __atomic_load_n(&lifecycle.generation, __ATOMIC_ACQUIRE);
        return runtimeDeepBackend.permits(bound, after, lifecycle.valid(bound)) ? Failure::None : Failure::Lifecycle;
    }
    bool stopRuntime(bool disarm) override { return quiesceRuntimeDeep(disarm); }
    // pmcMap exists whenever an interval runs: `arm` refuses without it.
    void holdLtr() override {
        if (!pmcMap) return;
        PmcRegisters pmc {pmcMap->getVirtualAddress()};
        IOLockLock(ltrLock);
        bsp::s0ix::holdLtr(standbyLtr, pmc);
        IOLockUnlock(ltrLock);
    }
    void releaseLtr() override {
        if (!pmcMap) return;
        PmcRegisters pmc {pmcMap->getVirtualAddress()};
        IOLockLock(ltrLock);
        bsp::s0ix::releaseLtr(standbyLtr, pmc);
        IOLockUnlock(ltrLock);
    }
    // Serialized under standbyGate on the calling thread (may sleep). Publishes Link::standby, and with it the
    // interval's edge to the StandbyPeer.hpp peer, before the cross-CPU 0xe2/0x1b0, package 0x620 and HWP holds,
    // and clears it on release ahead of restore and DISPLAY_ON.
    void holdTuning() override {
        setLinkStandby(true);
        auto rendezvous = reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous]);
        bsp::standby::holdStandbyCpuMsrs(
            standbyCstDemote, standbyEpb,
            [&] { rendezvous(saveStandbyCpuMsrs, nullptr); },
            [&] { rendezvous(applyStandbyCpuMsrs, nullptr); });
        Transport io;
        bsp::standby::holdUncoreLimit(
            standbyUncoreLimit, cpus[0].seen && cpus[0].signature == bsp::standby::LunarLakeSignature, io);
        standbyHoldPower();
        bsp::pauseTelemetry(standbyTelemetry, telemetry);
    }
    void releaseTuning(bsp::standby::Snapshot &snapshot) override {
        setLinkStandby(false);
        auto rendezvous = reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous]);
        bsp::standby::releaseStandbyCpuMsrs(
            standbyCstDemote, snapshot.cstDemote,
            standbyEpb, snapshot.standbyEpb,
            [&] { rendezvous(restoreStandbyCpuMsrs, nullptr); });
        Transport io;
        bsp::standby::releaseUncoreLimit(standbyUncoreLimit, snapshot.uncoreLimit, io);
        standbyReleasePower(snapshot.standbyHwp);
        bsp::TelemetryResume telOut;
        bsp::resumeTelemetry(standbyTelemetry, telemetry, lifecycle.running(), telOut);
        if (telOut.scheduleCall) schedule(recurringCall, options.sampleMS);
        snapshot.telemetryPause.paused = telOut.paused;
        snapshot.telemetryPause.skippedSamples = telOut.skipped;
    }
};

// BigSurfXe refused or failed the relight (StandbyB2.hpp retryDisplayOn): standbyTimerAction asks again after this
// long. A refusal lasts as long as the system sleep or unload that caused it, so the period only bounds how late
// the panel comes back after that ends.
constexpr UInt32 DisplayRetryMS = 1000;

void armDisplayRetry() {
    if (standbyB2.retryDue() || standbyB2.platformRetryDue()) standbyTimer->setTimeoutMS(DisplayRetryMS);
}

bool activeStandbyInterval(uint64_t interval) {
    using bsp::standby::State;
    return interval==standbyController.interval() &&
           (standbyController.state()==State::Entering || standbyController.state()==State::Standby);
}

using RuntimeFinish = bsp::standby::FinishKind;

// After a transition, under standbyGate; `failures` is the controller's everyday failure count from before it.
// A transition that ended the everyday mode disarmed the policy and the admission (StandbyB2.hpp), which the
// status string and the system log then say.
void standbyEverydayEnded(uint32_t failures) {
    const auto &everyday=standbyController.everyday();
    if(everyday.failures==failures)return;
    runtimeDeepStatus="inactive: a failed interval ended the everyday mode";
    IOLog("BigSurfPower: standby everyday mode off until the next boot: interval %llu failed (%s)\n",
          everyday.failedInterval,bsp::standby::failureName(everyday.lastFailure));
}

bsp::standby::Result finishRuntimeInterval(RuntimeFinish finish,uint64_t interval,bool disarm,
                                            bsp::standby::Failure failure=bsp::standby::Failure::None) {
    using namespace bsp::standby;
    standbyTimer->cancelTimeout();
    ProductionB2Seams seams;
    const uint32_t everydayFailures = standbyController.everyday().failures;
    const Result result = standbyB2.finish(standbyController, finish, interval, seams, disarm, failure);
    standbyEverydayEnded(everydayFailures);
    if(result==Result::Completed || result==Result::Aborted)publishStandbyReport();
    armDisplayRetry();
    return result;
}

// After an accepted entry, under standbyGate: the interval timer fires at the controller's deadline. An interval
// of the everyday policy has none and arms no timer; macOS display wake ends it.
void standbyArmDeadline() {
    if(!standbyController.bounded())return;
    uint64_t nowNS=0;
    uint64_t absolute=mach_absolute_time();
    absolutetime_to_nanoseconds(absolute,&nowNS);
    const uint64_t deadline=standbyController.deadlineNS();
    const uint64_t remaining=deadline>nowNS?deadline-nowNS:1;
    standbyTimer->setTimeoutMS(UInt32((remaining+999999)/1000000ULL));
}

// One entry through the display-off pipeline and what follows its result, under standbyGate: the control sysctl's
// `enter` (Trigger::Explicit) and macOS display sleep (Trigger::Display).
bsp::standby::Result enterRuntimeInterval(bsp::standby::Trigger trigger) {
    using namespace bsp::standby;
    const uint32_t bound=runtimeDeepAdmission.boundLifecycle();
    const uint32_t observed=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    if(!runtimeDeepBackend.permits(bound,observed,lifecycle.valid(bound)))return Result::Illegal;
    ProductionB2Seams seams;
    const uint32_t everydayFailures=standbyController.everyday().failures;
    const Result result=standbyB2.enter(standbyController,trigger,seams);
    standbyEverydayEnded(everydayFailures);
    if(result==Result::Accepted)standbyArmDeadline();
    else if(result==Result::Aborted) {
        publishStandbyReport();
        armDisplayRetry();
    }
    return result;
}

// BigSurfXe's display-sleep watcher (BigSurfXeStandbyABI.h bsxe_standby_display_fn), registered by `arm` with the
// display trigger. It runs on IOFramebuffer's power thread inside a framebuffer's power op, under a BigSurfXe
// lock, one call at a time in the order of the edges. It may not block or call BigSurfXe, so it records the edge
// and wakes standbyLoop; interruptOccurred only counts the event, without a lock of its own (XNU
// IOInterruptEventSource::normalInterruptOccurred), and signals the work loop's thread. BigSurfXe may call it at
// any time after the registration, also while nothing is armed; standbyDisplayAction decides then.
void standbyDisplayEdge(uint32_t asleep) {
    __atomic_store_n(&standbyDisplayAsleep,asleep?1U:0U,__ATOMIC_RELEASE);
    __atomic_fetch_add(&standbyDisplayEdges,1U,__ATOMIC_RELEASE);
    if(auto *source=standbyDisplaySource)source->interruptOccurred(nullptr,nullptr,0);
}

// On standbyLoop with its gate closed, as the timer action and the control sysctl's actions run: nothing else is
// between two of the controller's steps. It acts on the state after the newest edge (displayStep), so a wake that
// arrived while an entry was running ends that interval as soon as the entry returns.
void standbyDisplayAction(OSObject *,IOInterruptEventSource *,int) {
    using namespace bsp::standby;
    const bool asleep=__atomic_load_n(&standbyDisplayAsleep,__ATOMIC_ACQUIRE)!=0;
    switch(displayStep(standbyController,asleep)) {
        case DisplayStep::Enter:enterRuntimeInterval(Trigger::Display);break;
        case DisplayStep::Exit:
            finishRuntimeInterval(RuntimeFinish::DisplayWake,standbyController.interval(),false);break;
        case DisplayStep::None:break;
    }
}

// `arm` with the display trigger, under standbyGate: BigSurfXe is told where to report display sleep. The
// registration is kept for the boot, also across `inactive`: BigSurfPower is never unloaded, so the function stays
// callable, and an edge that finds the trigger disarmed starts nothing. False when BigSurfXe did not take it (not
// reachable, or built without its display code); `arm` then fails, because the trigger could never fire.
bool standbyWatchDisplay() {
    static bsxe_standby_request request;  // 1056 bytes kept off this path's kernel stack; standbyGate serializes
    request = bsp::standby::initial<bsxe_standby_request>();
    request.watch = standbyDisplayEdge;
    standbyDisplayWatched = callXeStandby(BSXE_STANDBY_WATCH, request) && request.rc == 0;
    return standbyDisplayWatched;
}

// Arms a policy, under standbyGate: `arm` with its bound and triggers, or the everyday policy (`everyday`, which
// ignores the two values). Both need the same things: the idle callback this boot installed, the PMC map, both
// BigSurfXe and BigSurfXeAccel (so BigSurfXe has opened its session past stage 0, #1041), a qualified C10 row on
// every CPU, a live idle lifecycle and, for the display trigger, BigSurfXe's watcher registration. `readyMatched`
// carries a live BigSurfXeAccel directly from standbyEverydayMatched's gIOMatchedNotification; post-boot callers
// pass false and resolve StandbyReadyService via firstService (IOService::getMatchingServices, which requires
// kIOServiceMatchedState). Accepted leaves the controller's policy and the runtime-C10 admission armed together.
// The admission must be disarmed at the call: a refusal after the controller took the policy disarms the controller
// again and leaves the admission as it was.
bsp::standby::Result standbyArm(uint64_t maxIntervalNS,uint32_t triggers,bool everyday,bool readyMatched=false) {
    using namespace bsp::standby;
    if(!bsp::runtimeIdleOptIn(c1,deep) || dispatch.MachineIdle!=machineIdle || dispatch.exitIdle!=exitIdle) {
        runtimeDeepStatus=bsp::RuntimeIdleAbsent;return Result::Illegal;
    }
    if(everyday)triggers=triggerBit(Trigger::Display);
    const uint32_t generation=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    auto *xe = firstService(StandbyPlatformService);
    const bool xePresent = xe != nullptr;
    if (xe) xe->release();
    const bool accelPresent = readyServicePresent(readyMatched, [] {
        auto *accel = firstService(StandbyReadyService);
        const bool active = matchedReadyService(accel);
        if (accel) accel->release();
        return active;
    });
    // The PMT requirement masks are a readout, not a condition: without them the report says pmt_valid=0.
    const bool ready=standbyPrerequisites(
        xePresent,accelPresent,triggers,
        [&]{return pmcMap && lifecycle.valid(generation) && idleFirmware.probe(inspectFirmware).c10Mask;},
        [&]{return standbyDisplaySource && standbyWatchDisplay();});
    const uint32_t beforeController=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    if(!ready || !runtimeDeepBackend.permits(generation,beforeController,lifecycle.valid(generation)))
        return Result::Illegal;
    const Result result=everyday?standbyController.armEveryday():standbyController.arm(maxIntervalNS,triggers);
    if(result!=Result::Accepted)return result;
    const uint32_t beforeAdmission=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    const bool mayAdmit=runtimeDeepBackend.permits(
        generation,beforeAdmission,lifecycle.valid(generation));
    const bool admitted=mayAdmit && runtimeDeepAdmission.arm(
        generation,beforeAdmission,true);
    const uint32_t published=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    if(!admitted || !runtimeDeepBackend.permits(
           generation,published,lifecycle.valid(generation))) {
        if(admitted)quiesceRuntimeDeep(true);
        standbyController.disarm(standbyNoSample);
        runtimeDeepStatus="unavailable: lifecycle or notifier changed";
        return Result::Illegal;
    }
    runtimeDeepStatus="ready: runtime C10 armed";
    return Result::Accepted;
}

// Switches the everyday mode on, under standbyGate with no interval running: `everyday 1`, the boot argument once
// BigSurfXeAccel is matched (`readyMatched`), and the return to the mode when an explicit arm ends. It replaces
// whatever is armed. If the newest edge BigSurfXe reported left the display asleep, the interval starts here: no
// further asleep edge comes before the wake.
bsp::standby::Result standbyEverydayArm(bool readyMatched=false) {
    using namespace bsp::standby;
    quiesceRuntimeDeep(true);
    if(standbyController.policy().armed)standbyController.disarm(standbyNoSample);
    const Result result=standbyArm(0,0,true,readyMatched);
    if(result!=Result::Accepted) {
        standbyController.disableEveryday();
        standbyEveryday.armRefused();
        return result;
    }
    standbyDisplayAction(nullptr,nullptr,0);
    return result;
}

// bsp-standby=1, under standbyGate, once BigSurfXeAccel is matched (standbyEverydayMatched). `argument` is the
// matched IOService * retained across runAction; matchedReadyService re-checks `!isInactive()` under standbyGate.
// A command that came first has chosen the policy already and is left alone.
IOReturn standbyEverydayBootAction(OSObject *,void *argument,void *,void *,void *) {
    const bool readyMatched=bsp::standby::matchedReadyService(static_cast<IOService *>(argument));
    if(standbyEveryday.consumeBootMatch(standbyController))standbyEverydayArm(readyMatched);
    return kIOReturnSuccess;
}

// IOKit's gIOMatchedNotification handler for BigSurfXeAccel, installed by initialize() when bsp-standby=1 was given:
// called on the thread that installs it when BigSurfXeAccel is already in kIOServiceMatchedState, else on the IOKit
// matching thread after uapiAccelApply opens BigSurfXe's userspace window (#1041). Not gIOFirstPublishNotification:
// XNU's IOService::doServiceMatch (xnu-12377.121.6) delivers gIOFirstPublishNotification under
// kIOServiceFirstPublishState before setting kIOServiceMatchedState, whereas IOService::getMatchingServices requires
// kIOServiceMatchedState. It may block, takes standbyGate, and retains a live `newService` across runAction so
// standbyEverydayBootAction receives the matched service directly. One call is all the boot needs, so the
// notification removes itself; XNU allows that inside the handler (IOService::installNotification keeps a reference
// "in case handler remove()s").
bool standbyEverydayMatched(void *,void *,IOService *newService,IONotifier *notifier) {
    IOService *matched=bsp::standby::matchedReadyService(newService)?newService:nullptr;
    if(matched)matched->retain();
    if(standbyGate)standbyGate->runAction(standbyEverydayBootAction,matched);
    if(matched)matched->release();
    notifier->remove();
    return true;
}

IOReturn standbyStatusAction(OSObject *, void *argument, void *, void *, void *) {
    using namespace bsp::standby;
    auto &request = *static_cast<StandbyGateRequest *>(argument);
    const auto &policy = standbyController.policy();
    const auto &everyday = standbyController.everyday();
    const auto *inventory=idleFirmware.read();
    const uint32_t runtimeDeepCpuMask=inventory?inventory->c10Mask:0;
    snprintf(request.text, request.capacity,
        "state=%s armed=%u generation=%llu interval=%llu deadline_ns=%llu max_interval_ms=%llu passive_triggers=%#x report_sequence=%llu runtime_deep_status=\"%s\" idle_callback_installed=%u runtime_deep_backend=%u runtime_deep_probed=%u runtime_deep_available=%u runtime_deep_state=%s runtime_deep_generation=%llu runtime_deep_lifecycle=%u runtime_deep_closed_generation=%llu runtime_deep_in_flight=%u runtime_deep_entries=%llu runtime_deep_entry_after_close=%llu runtime_deep_drain_failures=%llu runtime_deep_late_lifecycle=%llu runtime_deep_cpu_mask=%#x xe_display_held=%u xe_display_on_attempts=%u xe_gt_released=%u display_watch=%u display_asleep=%u display_edges=%u everyday=%u everyday_boot=%u everyday_status=\"%s\" everyday_intervals=%llu everyday_failures=%u everyday_last_failure=%s everyday_failed_interval=%llu",
        stateName(standbyController.state()), unsigned(policy.armed), policy.generation, standbyController.interval(),
        standbyController.deadlineNS(), policy.maxIntervalNS / 1000000ULL, policy.passiveTriggers,
        standbyController.reportSequence(),runtimeDeepStatus,unsigned(dispatch.MachineIdle==machineIdle && dispatch.exitIdle==exitIdle),
        unsigned(runtimeDeepBackend.ready()),unsigned(inventory!=nullptr),unsigned(runtimeDeepCpuMask!=0),
        runtimeDeepStateName(runtimeDeepAdmission.current()),runtimeDeepAdmission.currentGeneration(),runtimeDeepAdmission.boundLifecycle(),
        runtimeDeepAdmission.lastClosedGeneration(),runtimeDeepAdmission.inFlightCount(),runtimeDeepAdmission.entryCount(),
        runtimeDeepAdmission.entryAfterCloseCount(),runtimeDeepAdmission.drainFailureCount(),
        __atomic_load_n(&runtimeLateLifecycle,__ATOMIC_ACQUIRE),runtimeDeepCpuMask,unsigned(standbyB2.displayHeld()),
        standbyB2.relightAttempts(),unsigned(standbyB2.gtReleased()),unsigned(standbyDisplayWatched),
        __atomic_load_n(&standbyDisplayAsleep,__ATOMIC_ACQUIRE),__atomic_load_n(&standbyDisplayEdges,__ATOMIC_ACQUIRE),
        unsigned(everyday.enabled),unsigned(standbyEveryday.boot),standbyEveryday.status(standbyController),everyday.intervals,
        everyday.failures,failureName(everyday.lastFailure),everyday.failedInterval);
    return kIOReturnSuccess;
}

IOReturn standbyCommandAction(OSObject *, void *argument, void *, void *, void *) {
    using namespace bsp::standby;
    auto &request = *static_cast<StandbyGateRequest *>(argument);
    switch (request.command.kind) {
        case CommandKind::Arm: {
            // An explicit arm takes the place of the everyday policy until `inactive`. One that is refused leaves
            // the mode on.
            const bool everyday=standbyController.state()==State::Active && standbyController.policy().everyday;
            if(everyday) {
                quiesceRuntimeDeep(true);
                standbyController.disarm(standbyNoSample);
            }
            request.result=standbyArm(request.command.durationMS*1000000ULL,request.command.triggerMask,false);
            if(everyday && request.result!=Result::Accepted)standbyEverydayArm();
            break;
        }
        case CommandKind::Inactive:
            request.result=finishRuntimeInterval(RuntimeFinish::Disarm,standbyController.interval(),true);
            runtimeDeepStatus=bsp::runtimeIdleOptIn(c1,deep)?"inactive: runtime C10 disarmed":bsp::RuntimeIdleAbsent;
            // With the everyday mode on, the policy `inactive` returns to is the everyday one.
            if(standbyController.everyday().enabled)standbyEverydayArm();
            break;
        case CommandKind::Everyday:
            if(!request.command.everyday) {
                // Off ends an interval of the mode that is running, as `inactive` would, and leaves an explicit
                // arm alone.
                const bool armed=standbyController.policy().everyday;
                standbyController.disableEveryday();
                standbyEveryday.off();
                request.result=armed?finishRuntimeInterval(RuntimeFinish::Disarm,standbyController.interval(),true):
                                     Result::Accepted;
                if(armed)runtimeDeepStatus="inactive: runtime C10 disarmed";
            }
            else if(standbyController.everyday().failed)request.result=Result::Disarmed;
            else if(standbyController.policy().everyday)request.result=Result::Accepted;
            else request.result=standbyController.state()==State::Active?standbyEverydayArm():Result::Illegal;
            break;
        case CommandKind::Enter:
            request.result=enterRuntimeInterval(Trigger::Explicit);
            break;
        case CommandKind::Exit:
            request.result=activeStandbyInterval(request.command.interval)?
                finishRuntimeInterval(RuntimeFinish::Exit,request.command.interval,false):
                standbyController.exit(request.command.interval,Trigger::Explicit,WakeCause::Explicit,standbyNoSample);
            break;
        case CommandKind::Cancel:
            request.result=activeStandbyInterval(request.command.interval)?
                finishRuntimeInterval(RuntimeFinish::Cancel,request.command.interval,false):
                standbyController.cancel(request.command.interval,standbyNoSample);
            break;
        case CommandKind::Invalid:
            request.result=Result::Illegal;
            break;
    }
    return kIOReturnSuccess;
}

void standbyTimerAction(OSObject *, IOTimerEventSource *timer) {
    using namespace bsp::standby;
    if (standbyController.state() == State::Active) {
        // No interval is running, so this is a cancelled event already queued on the work loop, or the retry of a
        // PEPD/peer/PCI restore or BigSurfXe relight that failed when the last interval ended.
        if (standbyB2.platformRetryDue() || standbyB2.retryDue()) {
            ProductionB2Seams seams;
            if (standbyB2.platformRetryDue()) standbyB2.retryPlatformRestore(seams);
            if (standbyB2.retryDue()) standbyB2.retryDisplayOn(seams);
            armDisplayRetry();
        }
        return;
    }
    // An interval without a deadline armed no timer: this is a relight retry of the interval before it, armed
    // before that debt was settled.
    if (!standbyController.bounded()) return;
    uint64_t nowNS=0;
    uint64_t absolute=mach_absolute_time();
    absolutetime_to_nanoseconds(absolute,&nowNS);
    if (!standbyController.due(nowNS)) {
        const uint64_t remaining = standbyController.deadlineNS() - nowNS;
        timer->setTimeoutMS(UInt32((remaining + 999999) / 1000000));
        return;
    }
    finishRuntimeInterval(RuntimeFinish::Timeout,standbyController.interval(),false);
}

int standbyResultError(bsp::standby::Result result) {
    using bsp::standby::Result;
    switch (result) {
        case Result::Accepted: case Result::Completed: case Result::Aborted: return 0;
        case Result::Disarmed: return EPERM;
        case Result::TriggerDisabled: return EACCES;
        case Result::Duplicate: return EALREADY;
        case Result::Stale: return ESTALE;
        case Result::Illegal: return EINVAL;
    }
    return EINVAL;
}

int standbyControlSysctl SYSCTL_HANDLER_ARGS {
    if (!standbyGate) return ENXIO;
    char statusText[1024] {};
    StandbyGateRequest request; request.text = statusText; request.capacity = sizeof(statusText);
    if (standbyGate->runAction(standbyStatusAction, &request) != kIOReturnSuccess) return EIO;
    int error = SYSCTL_OUT(req, statusText, strlen(statusText) + 1);
    if (error || !req->newptr) return error;
    char commandText[64] {};
    if (!req->newlen || req->newlen >= sizeof(commandText)) return EINVAL;
    error = SYSCTL_IN(req, commandText, req->newlen);
    if (error) return error;
    if (!bsp::standby::parseCommand(commandText, req->newlen, request.command)) return EINVAL;
    if (standbyGate->runAction(standbyCommandAction, &request) != kIOReturnSuccess) return EIO;
    return standbyResultError(request.result);
}

int standbyReportSysctl SYSCTL_HANDLER_ARGS {
    if (!__atomic_load_n(&standbyPublishedSequence, __ATOMIC_ACQUIRE)) {
        const char text[] = "report=none";
        return SYSCTL_OUT(req, text, sizeof(text));
    }
    auto report = static_cast<bsp::standby::Report *>(IOMalloc(sizeof(bsp::standby::Report)));
    auto text = static_cast<char *>(IOMalloc(StandbyTextSize));
    if (!report || !text) {
        if (report) IOFree(report, sizeof(bsp::standby::Report));
        if (text) IOFree(text, StandbyTextSize);
        return ENOMEM;
    }
    const bool consistent = bsp::readConsistent(standbyReportSeq, [&] { *report = standbyReport; });
    const bool formatted = consistent && formatStandbyReport(*report, text, StandbyTextSize);
    int error = !consistent ? EAGAIN : !formatted ? EOVERFLOW : SYSCTL_OUT(req, text, strlen(text) + 1);
    IOFree(report, sizeof(bsp::standby::Report));
    IOFree(text, StandbyTextSize);
    return error;
}

constexpr size_t IdleTextSize = 2048;

// Called on demand from a sysctl thread. The package MSRs are shared across the Surface's
// CPUs. Timestamp the actual energy read so RAPL and elapsed time cover the same interval.
bool packageIdleText(char *text) {
    using namespace bsp::standby;
    using namespace bsp::s0ix;
    size_t used = 0;
    Transport io;
    uint64_t platform = 0, unit = 0, energy = 0, timeNS = 0;
    const bool baseValid = io.read(0xce, platform);
    uint32_t denominator, numerator, crystal, unused;
    cpuid(0x15, 0, denominator, numerator, crystal, unused);
    const uint64_t tscHz = denominator ? uint64_t(crystal) * numerator / denominator : 0;
    const uint64_t baseHz = baseValid ? ((platform >> 8) & 0xff) * 100000000ULL : 0;
    const uint32_t generation = __atomic_load_n(&lifecycle.generation, __ATOMIC_ACQUIRE);
    const bool unitValid = io.read(bsp::RaplUnitMSR, unit);
    absolutetime_to_nanoseconds(mach_absolute_time(), &timeNS);
    const bool energyValid = io.read(bsp::PackageEnergyMSR, energy) && unitValid;
    const uint64_t tsc = readTSC();
    uint64_t ticks[PackageC0Counters] {};
    const uint8_t valid = readPackageCounters(io, PackageC0MSR, ticks);
    if (!appendStandby(text, IdleTextSize, used, "time_ns=%llu generation=%u energy_valid=%u pkg_raw=%u esu=%u",
                       timeNS, generation, energyValid, uint32_t(energy), unsigned((unit >> 8) & 0x1f)) ||
        !appendStandby(text, IdleTextSize, used, " tsc=%llu base_hz=%llu tsc_hz=%llu c0_valid=%#x",
                       tsc, baseHz, tscHz, unsigned(valid))) return false;
    uint64_t residency[PackageResidencies] {};
    const uint8_t pcValid = readPackageCounters(io, PackageResidencyMSR, residency);
    if (!appendStandby(text, IdleTextSize, used, " pc_valid=%#x pc2=%llu pc6=%llu pc10=%llu",
                       unsigned(pcValid), residency[0], residency[1], residency[2])) return false;
    for (unsigned i = 0; i < PackageC0Counters; ++i)
        if (!appendStandby(text, IdleTextSize, used, " %s=%llu", PackageC0Name[i], ticks[i]))
            return false;
    if (!pmcMap)
        return appendStandby(text, IdleTextSize, used, " ltr_valid=0");

    uint32_t ltr[LtrRegisters], ignore;
    const auto base = pmcMap->getVirtualAddress();
    readPmcLtr(base, ltr, ignore);
    if (!appendStandby(text, IdleTextSize, used, " ltr_valid=1 ltr_ign=%08x ltr=", ignore))
        return false;
    for (unsigned i = 0; i < LtrRegisters; ++i)
        if (!appendStandby(text, IdleTextSize, used, "%s%08x", i ? "," : "", ltr[i]))
            return false;
    return true;
}

// A size query does no I/O. The buffer is private to this reader through copyout.
int packageIdleSysctl SYSCTL_HANDLER_ARGS {
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, IdleTextSize);
    auto text = static_cast<char *>(IOMalloc(IdleTextSize));
    if (!text) return ENOMEM;
    const int error = packageIdleText(text) ? SYSCTL_OUT(req, text, strlen(text) + 1) : EOVERFLOW;
    IOFree(text, IdleTextSize);
    return error;
}

SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,package_idle,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,
            packageIdleSysctl,"A","Live package energy, C0 counters and PMC latency tolerances");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,standby_control,CTLTYPE_STRING|CTLFLAG_RW|CTLFLAG_LOCKED,nullptr,0,
            standbyControlSysctl,"A","Runtime-armed evidence-only standby interval control");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,standby_report,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,
            standbyReportSysctl,"A","Last completed or aborted runtime standby interval");

bool standbyStart() {
    auto root = IORegistryEntry::getRegistryRoot();
    standbyLoop = root ? IOWorkLoop::workLoop() : nullptr;
    standbyGate = root ? IOCommandGate::commandGate(root) : nullptr;
    standbyTimer = root ? IOTimerEventSource::timerEventSource(root, standbyTimerAction) : nullptr;
    bool gateAdded = false, timerAdded = false;
    if (standbyLoop && standbyGate)
        gateAdded = standbyLoop->addEventSource(standbyGate) == kIOReturnSuccess;
    if (gateAdded && standbyTimer)
        timerAdded = standbyLoop->addEventSource(standbyTimer) == kIOReturnSuccess;
    if (timerAdded) {
        // Without the source the display trigger cannot be armed (standbyCommandAction); the sysctl one still can.
        auto *source = IOInterruptEventSource::interruptEventSource(root, standbyDisplayAction);
        if (source && standbyLoop->addEventSource(source) == kIOReturnSuccess) standbyDisplaySource = source;
        else if (source) source->release();
    }
    if (!timerAdded) {
        if (gateAdded) standbyLoop->removeEventSource(standbyGate);
        if (standbyTimer) { standbyTimer->release(); standbyTimer = nullptr; }
        if (standbyGate) { standbyGate->release(); standbyGate = nullptr; }
        if (standbyLoop) { standbyLoop->release(); standbyLoop = nullptr; }
        return false;
    }
    sysctl_register_oid(&sysctl__kern_bigsurf_power_standby_control);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_standby_report);
    return true;
}

const char *configureS0ix(IOACPIPlatformDevice &device, IOACPIPlatformDevice *pepd) {
    using namespace bsp::s0ix;
    auto fadt = device.getACPITableData("FACP", 0);
    if (!fadt || !hasLowPowerS0(static_cast<const uint8_t *>(fadt->getBytesNoCopy()), fadt->getLength()))
        return "fadt_unqualified";
    lidGpeAvailable = surfaceWakeFadt(static_cast<const uint8_t *>(fadt->getBytesNoCopy()), fadt->getLength());
    bsp::rtc::parseFADT(static_cast<const uint8_t *>(fadt->getBytesNoCopy()), fadt->getLength(), s0ixRtc);

    if (pepd) {
        configureDisplayPepd(*pepd, pmcIntelMask, pmcMicrosoftMask);
        pepdState = pmcMicrosoftMask || pmcIntelMask ? "queried" : "query_failed";
    }

    auto lpit = device.getACPITableData("LPIT", 0);
    const auto base = lpit ? pwrmBase(static_cast<const uint8_t *>(lpit->getBytesNoCopy()), lpit->getLength()) : 0;
    if (!base) return "lpit_unqualified";

    ltrLock = IOLockAlloc();
    if (!ltrLock) return "ltr_lock_failed";
    auto mmio = IODeviceMemory::withRange(base, PwrmLength);
    if (mmio) {
        pmcMap = mmio->map(kIOMapAnywhere | kIOMapInhibitCache);
        mmio->release();
    }
    if (!pmcMap) { IOLockFree(ltrLock); ltrLock = nullptr; }
    return pmcMap ? "mapped" : "map_failed";
}

const char *locateS0ix() {
    uint32_t a, b, c, d;
    cpuid(0, 0, a, b, c, d);
    if (a < 1 || b != 0x756e6547 || d != 0x49656e69 || c != 0x6c65746e) return "unsupported_cpu";
    cpuid(1, 0, a, b, c, d);
    if (a != 0xb06d1) return "unsupported_cpu";

    auto entry = IORegistryEntry::fromPath("IOACPIPlane:/_SB/PEPD");
    auto pepd = OSDynamicCast(IOACPIPlatformDevice, entry);
    if (pepd) {
        const char *result = configureS0ix(*pepd, pepd);
        pepd->release();
        return result;
    }
    if (entry) entry->release();

    // AppleACPIPlatform supplies the same table dictionary through any ACPI device.
    auto matching = IOService::serviceMatching("IOACPIPlatformDevice");
    auto services = matching ? IOService::getMatchingServices(matching) : nullptr;
    if (matching) matching->release();
    auto device = OSDynamicCast(IOACPIPlatformDevice, services ? services->getNextObject() : nullptr);
    const char *result = device ? configureS0ix(*device, nullptr) : "acpi_unavailable";
    if (services) services->release();
    return result;
}

void s0ixStart() {
    pmcState = locateS0ix();
    // The system sleep service owns these nubs when its actions are enabled. On a runtime-only
    // boot, install the matching observers before standbyGate opens; the first display interval
    // activates the policy, so an observe-only boot never puts a function in D3.
    if (pmcMap && bsp::runtimeIdleOptIn(c1, deep) && !bsp::s0ix::systemSleepPlatformEnabled())
        displayUnboundPci.start(false);
    registerPowerNode();
    sysctl_register_oid(&sysctl__kern_bigsurf_power_s0ix);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_s0ix_blockers);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_package_idle);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_s0ix_cpu);
    if (!standbyStart()) IOLog("BigSurfPower: runtime standby controller unavailable\n");
}

#include "SMCPlugin.hpp"
// --- Policy engine (on unless bsp-engine=0; PLAN-freq.md F2) ---
// Inputs the sysctl handlers store; engineLock serializes the 1 s tick and runtime standby's StandbyRow
// hold/restore (lock order: standbyGate -> engineLock), and S0ix resume commits only after drainRuntimeCalls
// cancelled engineCall.
uint32_t engineRequested {}, engineCapParams {};
void *engineCall {};
IOLock *engineLock {};
bsp::engine::StandbyHold standbyPower {};
uint64_t engineTarget {}, engineTicks {};
struct EngineReading { int celsius; bool valid, prochot, powerLimit; } engineLast {};
// Package and platform power for kern.bigsurf_power.energy (Telemetry.hpp EnergyMeter, #1048).
// engineStart probes it and the 1 s tick samples it; they never run at the same time, and each
// stores a whole meter between writeBegin and writeEnd so the sysctl handler copies a consistent one.
bsp::EnergyMeter energyMeter {};
bsp::Seq energySeq {};
void energyStore(const bsp::EnergyMeter &next) {bsp::writeBegin(energySeq);energyMeter=next;bsp::writeEnd(energySeq);}
// In the tick, on whichever CPU runs the thread call: one MSR read per energy domain the start
// probe found, through rdmsr_carefully (Transport). Its own clock read, taken next to the counter
// reads, so the interval is the time between the reads and not between tick starts.
void energyTick() {
    Transport io;bsp::EnergyMeter next=energyMeter;
    bsp::energySample(next,io,mach_absolute_time(),__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE));
    energyStore(next);
}
// The scheduler only reads the live link. All HFI bookkeeping and registry publication
// run on sleepable threads under engineLock, or on a drained managed resume.
bsp::Link link {bsp::LinkVersion,sizeof(bsp::Link),nullptr,0,0,{},{},0};
bsp::hfi::Layout hfiLayout {};
bsp::hfi::Feedback hfiFeedback {};
bsp::hfi::Registers hfiRegs {};
IOBufferMemoryDescriptor *hfiBuffer {};
uint64_t hfiPhysical {}, hfiEnabledAt {}, hfiFirstMS {}, thermalHandlerKC {}, hfiReadFaults {};
bool thermalSlotRead {}, hfiActive {}, hfiSuspended {};
IONotifier *sleepInterest {};
const char *hfiState = "off";

void reportHfi() {
    char text[640];
    int n = snprintf(text, sizeof(text),
        "state=%s bytes=%u ptr_match=%u ptr_valid=%u config_read=%#llx intr_read=%#llx "
        "timestamp=%llu first_ms=%llu updates=%llu acks=%llu ack_faults=%llu status_faults=%llu "
        "unusable=%#x parked_updates=%llu thermal_slot_read=%u thermal_handler_kc=%#llx",
        hfiState, hfiLayout.bytes, hfiRegs.programmed && hfiRegs.ptr == (hfiPhysical | 1), unsigned(hfiRegs.ptr & 1), hfiRegs.config, hfiRegs.intr,
        hfiFeedback.timestamp, hfiFirstMS, hfiFeedback.updates, hfiFeedback.acks, hfiFeedback.ackFaults,
        hfiReadFaults, link.hfiUnusable, hfiFeedback.parkedUpdates, thermalSlotRead, thermalHandlerKC);
    for (unsigned i = 0; i < bsp::hfi::CPUs; ++i)
        n += snprintf(text + n, sizeof(text) - size_t(n), " cpu%u=%u/%u", i, link.hfiPerf[i], link.hfiEff[i]);
    if (auto root = IORegistryEntry::getRegistryRoot()) root->setProperty("BigSurfPowerHFI", text);
}

// mp_rendezvous_no_intrs calls this with interrupts off. Only CPU 0 programs the
// package registers, after the sleepable caller has allocated and zeroed the pages.
void enableHfiOnBootCPU(void *) {
    if (cpuNumber() != 0) return;
    Transport io;
    hfiState = bsp::hfi::enable(io, hfiPhysical, hfiRegs, hfiLayout.ack);
}
// Called with engineLock held on a thread that may sleep, including system will-sleep.
bool disableHfi() {
    Transport io;
    auto table = static_cast<const volatile uint64_t *>(hfiBuffer->getBytesNoCopy());
    return bsp::hfi::disable(io, hfiRegs, hfiFeedback, hfiLayout.ack, table,
                             [] { IOSleep(1); }, [] { IODelay(1); });
}
void enableHfi() {
    hfiFeedback.initialized = false;
    hfiFeedback.timestamp = 0;
    hfiFirstMS = 0;
    hfiEnabledAt = mach_absolute_time();
    reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(enableHfiOnBootCPU, nullptr);
    hfiActive = !strcmp(hfiState, "active");
    if (hfiActive) hfiState = "initializing";
    else if (hfiRegs.enabledByUs && !disableHfi()) hfiState = "disable_failed";
    reportHfi();
}

// On the Lilu patcher callback, read XNU's thermal slot once. The instruction in
// lapic_set_intr_func on 25G241 loads lapic_intr_func through RIP-relative addressing.
// This diagnostic can be unavailable independently of the Power and HFI contracts.
void readThermalSlot(KernelPatcher &patcher) {
    constexpr uint8_t code[] = {0x48,0x8d,0x0d,0x24,0x7b,0xf2,0x00,0x48,0x89,0x14,0xc1,0xc3};
    const auto setter = patcher.solveSymbol(KernelPatcher::KernelID, "_lapic_set_intr_func");
    patcher.clearError();
    if (!setter) return;
    auto copy = reinterpret_cast<Copy>(symbols[contract::CopyNofault]);
    uint8_t bytes[sizeof(code)];
    if (copy(setter + 37, reinterpret_cast<uintptr_t>(bytes), sizeof(bytes)) != sizeof(bytes) ||
        memcmp(bytes, code, sizeof(bytes))) return;
    constexpr uintptr_t setterKC = 0xffffff80004de850ULL;
    const auto table = setter + 37 + 7 + 0xf27b24;
    uintptr_t handler = 0;
    thermalSlotRead = copy(table + 0xc * sizeof(handler), reinterpret_cast<uintptr_t>(&handler),
                           sizeof(handler)) == sizeof(handler);
    if (thermalSlotRead && handler) thermalHandlerKC = handler - (setter - setterKC);
}
void startHfi() {
    // The late ACPI callbacks run with interrupts disabled. Only the priority sleep
    // notification can complete the hardware handshake before CPU teardown.
    if (!sleepInterest) {
        hfiState = "no_sleep_notifier";
        reportHfi();
        return;
    }
    if (!bsp::hfi::layout(cpus, hfiLayout)) {
        hfiState = "unsupported";
        reportHfi();
        return;
    }
    hfiBuffer = IOBufferMemoryDescriptor::withOptions(
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone, hfiLayout.bytes, bsp::hfi::PageBytes);
    if (!hfiBuffer) {
        hfiState = "allocation_failed";
        reportHfi();
        return;
    }
    // The package consumes a host physical address. Bypass the IOMapper in both the
    // allocation and the lookup. intel_hfi_online retains programmed pages for the boot.
    IOByteCount length = 0;
    hfiPhysical = hfiBuffer->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!hfiPhysical || (hfiPhysical & (bsp::hfi::PageBytes - 1)) || length < hfiLayout.bytes) {
        hfiBuffer->release();
        hfiBuffer = nullptr;
        hfiState = "physical_range_failed";
        reportHfi();
        return;
    }
    bzero(hfiBuffer->getBytesNoCopy(), hfiLayout.bytes);
    enableHfi();
    if (!hfiRegs.programmed) {
        hfiBuffer->release();
        hfiBuffer = nullptr;
        hfiPhysical = 0;
    }
}
void stopHfi(bool suspend, const char *reason = "stopped") {
    if (!hfiActive && !hfiRegs.enabledByUs) return;
    const bool resume = suspend && hfiActive;
    hfiActive = false;
    __atomic_store_n(&link.hfiUnusable, uint8_t(0), __ATOMIC_RELEASE);
    const bool stopped = disableHfi();
    hfiSuspended = resume && stopped;
    hfiState = stopped ? (hfiSuspended ? "suspended" : reason) : "disable_failed";
    reportHfi();
}
void engineCommit(uint64_t now) {
    static const unsigned commitPhase=PhaseCommit, staticPhase=PhaseStatic;
    auto rendezvous=reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous]);
    const char *from=bsp::engine::policyName(engine);const bool capped=engine.cap.capped;
    rendezvous(action,const_cast<unsigned*>(&commitPhase));
    if(bsp::engine::finish(engine,cpus,now)) {
        IOLog("BigSurfPower: engine commit %u mode=%s->%s capped=%u\n",engine.commits,from,bsp::engine::policyName(engine),capped);
        return;
    }
    // A second writer or a write fault stops the engine for the boot and puts
    // the validated startup request back on every CPU.
    rendezvous(action,const_cast<unsigned*>(&staticPhase));
    IOLog("BigSurfPower: engine static: foreign_cpu=%d foreign_value=%llx fault_cpu=%d\n",engine.foreignCPU,engine.foreignValue,engine.faultCPU);
}
// --- Frame boost (bsp-boost=1; Boost.hpp) ---
// Link::mark (BigSurfAccel's present path) opens the window and sends the PM IPI to the targets; the
// close thread_call and the tick close it. The IPI handler on each target recomputes its request.
bsp::boost::Window boostWindow {};
void *boostCall {};
uint64_t boostPresent {};
uint32_t boostIPIs {}, boostHandled {};
uint32_t boostMarkUsers {};
bsp::StandbyPeerCoordinator standbyPeerCoordinator {};
const OSSymbol *standbyPeerSymbol {};

static_assert(bsp::StandbyPeerOptedOut == kIOReturnUnsupported, "StandbyPeerOptedOut matches kIOReturnUnsupported");

bsp::StandbyLpssBindings<IOService> lpssBindings {};

// The registry's service plane contains ACPI and PCI VoodooI2C adapters.
// Match the Surface PCI function, then require the actual transport instance.
bool matchesLpss(IOService *service, unsigned idx, IOService *transport) {
    if (idx == bsp::SamPeer) {
        auto id = OSDynamicCast(OSNumber, service->getProperty("BigSurfStandbyUARTID"));
        return id && id->unsigned64BitValue() == transport->getRegistryEntryID();
    }
    IORegistryEntry *node = service;
    node->retain();
    while (node) {
        auto path = OSDynamicCast(OSString, node->getProperty("acpi-path"));
        bool match = idx == bsp::TouchPeer ? node == transport :
            node->metaCast("IOPCIDevice") && path && path->isEqualTo(idx == bsp::I2cPeer ?
                "IOACPIPlane:/_SB/PC00/I2C4@190000" : "IOACPIPlane:/_SB/PC00/UA00@1e0000");
        auto parent = match ? nullptr : node->copyParentEntry(gIOServicePlane);
        node->release();
        if (match) return true;
        node = parent;
    }
    return false;
}

IOService *copyLpssPeer(unsigned idx, IOService *parent) {
    auto matching = IOService::serviceMatching(bsp::StandbyPeerServices[idx]);
    auto iter = matching ? IOService::getMatchingServices(matching) : nullptr;
    OSSafeReleaseNULL(matching);
    IOService *found = nullptr;
    while (iter && (found = OSDynamicCast(IOService, iter->getNextObject()))) {
        if (!found->isInactive() && matchesLpss(found, idx, parent)) {
            found->retain();
            break;
        }
    }
    OSSafeReleaseNULL(iter);
    return found;
}

int32_t callStandbyPeer(unsigned idx, bool active) {
    if (!standbyPeerSymbol) standbyPeerSymbol = OSSymbol::withCString(bsp::StandbyPeerFunction);
    if (!standbyPeerSymbol) return kIOReturnNoMemory;
    bool bound = idx >= bsp::TouchPeer;
    auto *peer = bound ? lpssBindings.owners[idx] : firstService(bsp::StandbyPeerServices[idx]);
    if (!peer) return bsp::StandbyPeerOptedOut;
    void *arg = reinterpret_cast<void *>(uintptr_t(active ? 1u : 0u));
    const IOReturn rc = peer->callPlatformFunction(standbyPeerSymbol, true, arg,
        idx == bsp::UartPeer ? lpssBindings.owners[bsp::SamPeer] : nullptr, nullptr, nullptr);
    if (!bound) peer->release();
    return rc;
}

// Synchronous device-peer transitions under standbyGate (StandbyPeer.hpp; #1052, #1057). Entry iterates forward
// before PEPD._DSM and stops on the first failing peer; exit iterates in reverse after PEPD._DSM exit and keeps any
// failing peer queued in standbyPeerCoordinator for retry.
int32_t enterStandbyPeers() {
    lpssBindings.acquire(copyLpssPeer);
    return standbyPeerCoordinator.enter(callStandbyPeer);
}

int32_t leaveStandbyPeers() {
    auto result = standbyPeerCoordinator.leave(callStandbyPeer);
    if (!standbyPeerCoordinator.anyHeld()) lpssBindings.release();
    return result;
}

// Publishes Link::standby for BigSurfSched's cross-CPU IPI suppression while runtime standby holds tuning.
void setLinkStandby(bool active) {
    __atomic_store_n(&link.standby, active ? 1u : 0u, __ATOMIC_RELEASE);
}
bsp::boost::Inputs boostInputs(uint64_t now) {
    return bsp::boost::inputs(engine,boostWindow,__atomic_load_n(&link.interactiveCpus,__ATOMIC_ACQUIRE),boostPresent,now,
                              bsp::engine::standbyActive(standbyPower));
}
void boostSend(const bsp::boost::Inputs &in,uint64_t mask) {
    if(!bsp::boost::affects(in) || !callbacks.pmSendIPI)return;
    const unsigned n=bsp::boost::sendAll(mask,[](unsigned cpu){callbacks.pmSendIPI(int(cpu));});
    __atomic_add_fetch(&boostIPIs,n,__ATOMIC_RELAXED);
}
// pmSendIPI is lapic_send_ipi(cpu, LAPIC_PM_INTERRUPT) [X osfmk/i386/pmCPU.c:926]; the vector runs
// dispatch.pmIPIHandler on the target with interrupts off [X pmCPU.c:1012, lapic_native.c].
// Budget: at most one write, exactly one diagnostic post-read after a successful write (Boost.hpp handle).
int boostIPI(void*) {
    if(s0ixOn && !lifecycle.running())return 0;
    const unsigned n=cpuNumber();
    if(n>=bsp::MaxCPUs || !cpus[n].seen)return 0;
    Transport io;
    bsp::boost::handle(engine.cpu[n],cpus[n],io,engine,boostInputs(mach_absolute_time()),n,boostWindow);
    __atomic_add_fetch(&boostHandled,1,__ATOMIC_RELAXED);
    return 0;
}
void scheduleAt(void *call,uint64_t deadline) {
    reinterpret_cast<int(*)(void*,uint64_t)>(symbols[contract::ScheduleCall])(call,deadline);
}
// Any thread, no blocking: one exchange, and on the opening mark one CAS, the IPIs and the timer.
// Suppressed while runtime standby holds StandbyRow so dark background GPU submissions neither
// open a boost window, send PM IPIs nor arm boostCall (#1041).
void boostMarkActive(uint64_t now) {
    if(bsp::engine::standbyActive(standbyPower) || !bsp::boost::mark(boostWindow,now))return;
    if(bsp::engine::standbyActive(standbyPower)) {bsp::boost::cancel(boostWindow);return;}
    const auto in=boostInputs(now);
    __atomic_store_n(&boostWindow.openTargets,in.targets,__ATOMIC_RELEASE);
    boostSend(in,in.targets);
    scheduleAt(boostCall,now+boostWindow.holdNS);
}
void boostMark(uint32_t,uint64_t now) {
    if(!s0ixOn) {boostMarkActive(now);return;}
    const auto generation=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    __atomic_add_fetch(&boostMarkUsers,1u,__ATOMIC_ACQ_REL);
    if(lifecycle.running() && generation==__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE))boostMarkActive(now);
    __atomic_sub_fetch(&boostMarkUsers,1u,__ATOMIC_RELEASE);
}
void boostExpire(uint64_t now,bool rearm) {
    const auto x=bsp::boost::expire(boostWindow,now);
    if(x.closed)boostSend(boostInputs(now),__atomic_load_n(&boostWindow.openTargets,__ATOMIC_ACQUIRE));
    else if(rearm && x.rearmAt)scheduleAt(boostCall,x.rearmAt);
}
void boostClose(void*,void*) {if(!s0ixOn || lifecycle.running())boostExpire(mach_absolute_time(),true);}
// In the tick: a handler fault goes static as a commit fault does (true: the tick is done); then the
// tick closes a window whose timer did not.
void engineStaticRendezvous();
bool boostTick(uint64_t now) {
    if(bsp::boost::takeFault(engine,boostWindow)) {
        engineStaticRendezvous();
        IOLog("BigSurfPower: engine static: boost handler fault_cpu=%d\n",engine.faultCPU);
        return true;
    }
    boostExpire(now,false);
    return false;
}
void engineStaticRendezvous() {
    static const unsigned staticPhase=PhaseStatic;
    reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(action,const_cast<unsigned*>(&staticPhase));
}
bsp::standby::StandbyHwpMode standbyHwpMode(bsp::engine::State state,bsp::engine::Mode mode,bool standby=false) {
    using bsp::engine::Mode;
    using bsp::engine::State;
    using bsp::standby::StandbyHwpMode;
    if(state==State::Off)return StandbyHwpMode::Off;
    if(state==State::Static)return StandbyHwpMode::Static;
    if(state==State::Stopped)return StandbyHwpMode::Stopped;
    if(standby)return StandbyHwpMode::Standby;
    return mode==Mode::Performance?StandbyHwpMode::Performance:
           mode==Mode::Balanced?StandbyHwpMode::Balanced:StandbyHwpMode::Saver;
}
// Caller holds standbyGate (lock order: standbyGate -> engineLock) on a thread that may sleep.
void standbyHoldPower() {
    if(!engineOn || !engineLock)return;
    IOLockLock(engineLock);
    const uint64_t now=mach_absolute_time();
    if(boostOn && engine.state==bsp::engine::State::Dynamic && lifecycle.running())boostTick(now);
    bsp::engine::enterStandby(engine,standbyPower,lifecycle.running(),now,engineCommit,
                              [&]{return boostOn && bsp::boost::cancel(boostWindow);});
    IOLockUnlock(engineLock);
}
void standbyReleasePower(bsp::standby::StandbyHwpSummary &summary) {
    summary={};
    if(!engineOn || !engineLock) {
        summary.preMode=summary.standbyMode=summary.restoredMode=
            standbyHwpMode(engine.state,engine.mode,engine.standbyApplied);
        summary.cpu0Written=engine.cpu[0].written;
        summary.cpu4Written=engine.cpu[4].written;
        return;
    }
    IOLockLock(engineLock);
    const uint64_t now=mach_absolute_time();
    if(bsp::engine::standbyActive(standbyPower) && boostOn &&
       engine.state==bsp::engine::State::Dynamic && lifecycle.running())
        boostTick(now);
    const auto requested=bsp::engine::Mode(__atomic_load_n(&engineRequested,__ATOMIC_ACQUIRE));
    bsp::engine::StandbyLeave out;
    bsp::engine::leaveStandby(engine,standbyPower,requested,lifecycle.running(),now,out,engineCommit);
    if(out.resumeTick)schedule(engineCall,1000);
    IOLockUnlock(engineLock);
    summary.applied=out.applied;
    summary.preMode=standbyHwpMode(out.preState,out.preMode,out.preStandby);
    summary.standbyMode=standbyHwpMode(out.standbyState,out.standbyMode,out.standbyHeld);
    summary.restoredMode=standbyHwpMode(out.restoredState,out.restoredMode,out.restoredStandby);
    summary.cpu0Written=out.cpu0Written;
    summary.cpu4Written=out.cpu4Written;
}
// The engine thread holds engineLock. A status or acknowledgement fault retires
// HFI for this boot so a stale row cannot keep a scheduler hint alive.
void pollHfi(bool sampled, uint64_t packageStatus, Transport &io, uint64_t now) {
    if (!sampled) {
        ++hfiReadFaults;
        stopHfi(false, "status_failed");
        return;
    }
    const bool first = !hfiFeedback.initialized;
    const auto *table = static_cast<const volatile uint8_t *>(hfiBuffer->getBytesNoCopy());
    const auto event = bsp::hfi::poll(hfiLayout, hfiFeedback, link, table, packageStatus, io);
    if (event == bsp::hfi::Event::AckFault) {
        stopHfi(false, "ack_failed");
        return;
    }
    if (first && event == bsp::hfi::Event::Changed) {
        uint64_t ns;
        absolutetime_to_nanoseconds(now - hfiEnabledAt, &ns);
        hfiFirstMS = ns / 1000000;
        hfiState = "active";
    }
    if (event != bsp::hfi::Event::Idle) reportHfi();
}

// Once per second under engineLock. Dark standby freezes HWP and energy sampling.
// With HFI enabled its package read continues, including the queued tick that
// retires HFI after a standby HWP rollback, off the standby caller's stack.
void engineTick(void*,void*) {
    if(!engineLock)return;
    IOLockLock(engineLock);
    if(!lifecycle.running() || engine.state!=bsp::engine::State::Dynamic) {
        if(!lifecycle.running() && !lifecycle.sleeping() && engine.state==bsp::engine::State::Dynamic)
            __atomic_store_n(reinterpret_cast<uint8_t*>(&engine.state),uint8_t(bsp::engine::State::Stopped),__ATOMIC_RELEASE);
        if (!lifecycle.sleeping() && hfiActive) stopHfi(false);
        IOLockUnlock(engineLock);
        return;
    }
    const bool dark = bsp::engine::standbyActive(standbyPower);
    if ((dark && !hfiActive) || (!dark && boostOn && boostTick(mach_absolute_time()))) {
        if (!dark && hfiActive) stopHfi(false);
        IOLockUnlock(engineLock);
        return;
    }
    const uint64_t now=mach_absolute_time();
    Transport io;
    uint64_t packageStatus = 0;
    const bool sampled = io.read(bsp::smc::PackageThermMSR, packageStatus);
    if (hfiActive) pollHfi(sampled, packageStatus, io, now);
    if (dark) {
        if (hfiActive) schedule(engineCall, 1000);
        IOLockUnlock(engineLock);
        return;
    }
    const auto t = sampled ? bsp::thermal(engineTarget, packageStatus, false) : bsp::Thermal{};
    engineLast={t.celsius,t.valid,t.prochot,t.powerLimit};
    energyTick();
    const uint32_t packed=__atomic_load_n(&engineCapParams,__ATOMIC_ACQUIRE);
    engine.cap.trip=bsp::engine::capTrip(packed);engine.cap.release=bsp::engine::capRelease(packed);
    __atomic_store_n(reinterpret_cast<uint8_t*>(&engine.target),uint8_t(__atomic_load_n(&engineRequested,__ATOMIC_ACQUIRE)),__ATOMIC_RELEASE);
    if(bsp::engine::capStep(engine.cap,t.valid,t.celsius,t.prochot,now))
        IOLog("BigSurfPower: engine cap %s at %d C (trip %u, release %u, prochot %u)\n",engine.cap.capped?"on":"off",t.celsius,engine.cap.trip,engine.cap.release,t.prochot);
    if(bsp::engine::due(engine,now))engineCommit(now);
    if (hfiActive && engine.state != bsp::engine::State::Dynamic) stopHfi(false);
    ++engineTicks;
    if(engine.state==bsp::engine::State::Dynamic && lifecycle.running() && !bsp::engine::standbyActive(standbyPower))
        schedule(engineCall,1000);
    IOLockUnlock(engineLock);
}
int engineModeSysctl SYSCTL_HANDLER_ARGS {
    const char *name=bsp::engine::modeName(engine.mode);
    int error=SYSCTL_OUT(req,name,strlen(name)+1);
    if(error || !req->newptr)return error;
    char text[16] {};
    if(!req->newlen || req->newlen>=sizeof(text))return EINVAL;
    error=SYSCTL_IN(req,text,req->newlen);if(error)return error;
    bsp::engine::Mode mode;
    if(!bsp::engine::parseMode(text,unsigned(req->newlen),mode,false))return EINVAL;
    if(engine.state!=bsp::engine::State::Dynamic)return EBUSY;
    __atomic_store_n(&engineRequested,uint32_t(mode),__ATOMIC_RELEASE);
    return 0;
}
// Trip and release, deg C. Rejected (EINVAL) unless 0..125 and, both non-zero, release < trip.
int engineCapSysctl SYSCTL_HANDLER_ARGS {
    const bool trip=arg2==0;
    uint32_t packed=__atomic_load_n(&engineCapParams,__ATOMIC_ACQUIRE);
    int value=int(trip?bsp::engine::capTrip(packed):bsp::engine::capRelease(packed));
    int error=SYSCTL_OUT(req,&value,sizeof(value));
    if(error || !req->newptr)return error;
    error=SYSCTL_IN(req,&value,sizeof(value));if(error)return error;
    if(value<0)return EINVAL;
    for(;;) {
        const unsigned t=trip?unsigned(value):bsp::engine::capTrip(packed), r=trip?bsp::engine::capRelease(packed):unsigned(value);
        if(!bsp::validCap(t,r))return EINVAL;
        if(__atomic_compare_exchange_n(&engineCapParams,&packed,bsp::engine::packCap(t,r),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return 0;
    }
}
int engineStatusSysctl SYSCTL_HANDLER_ARGS {
    char text[1024];const auto &e=engine;
    int n=snprintf(text,sizeof(text),"state=%s mode=%s requested=%s capped=%u cap_trip_c=%u cap_release_c=%u temp_c=%d temp_valid=%u prochot=%u power_limit=%u trips=%u losses=%u last_trip_s=%llu last_trip_c=%d last_trip_prochot=%u last_release_s=%llu commits=%u statics=%u foreign_cpu=%d foreign_value=%llx fault_cpu=%d ticks=%llu",
        bsp::engine::stateName(e.state),bsp::engine::policyName(e),bsp::engine::modeName(bsp::engine::Mode(__atomic_load_n(&engineRequested,__ATOMIC_RELAXED))),
        e.cap.capped,bsp::engine::capTrip(engineCapParams),bsp::engine::capRelease(engineCapParams),engineLast.celsius,engineLast.valid,engineLast.prochot,engineLast.powerLimit,
        e.cap.trips,e.cap.losses,e.cap.lastTripNS/1000000000ULL,e.cap.lastTripC,e.cap.lastTripProchot,e.cap.lastReleaseNS/1000000000ULL,e.commits,e.statics,e.foreignCPU,e.foreignValue,e.faultCPU,engineTicks);
    if(boostOn && n>0 && unsigned(n)<sizeof(text)) {
        const auto &w=boostWindow;
        n+=snprintf(text+n,sizeof(text)-unsigned(n)," boost=1 hold_ms=%llu open=%u marks=%u opens=%u closes=%u ipis=%u handled=%u targets=%llx",
            w.holdNS/1000000ULL,__atomic_load_n(&w.open,__ATOMIC_RELAXED),__atomic_load_n(&w.marks,__ATOMIC_RELAXED),
            __atomic_load_n(&w.opens,__ATOMIC_RELAXED),__atomic_load_n(&w.closes,__ATOMIC_RELAXED),
            __atomic_load_n(&boostIPIs,__ATOMIC_RELAXED),__atomic_load_n(&boostHandled,__ATOMIC_RELAXED),
            __atomic_load_n(&w.openTargets,__ATOMIC_RELAXED));
    }
    for(unsigned i=0;i<bsp::MaxCPUs && n>0 && unsigned(n)<sizeof(text);++i)if(cpus[i].seen)
        n+=snprintf(text+n,sizeof(text)-unsigned(n)," cpu%u=%llx/%llx",i,e.cpu[i].written,e.cpu[i].seen);
    return SYSCTL_OUT(req,text,strlen(text)+1);
}
// Separate from status: existing consumers have a fixed 1024-byte status buffer.
int engineHWPReadbackSysctl SYSCTL_HANDLER_ARGS {
    char text[3072] {};int n=0;
    for(unsigned i=0;i<bsp::MaxCPUs && n>=0 && unsigned(n)<sizeof(text);++i)if(cpus[i].seen) {
        const auto &p=engine.cpu[i];
        n+=snprintf(text+n,sizeof(text)-unsigned(n),"%scpu%u_written=%llx cpu%u_seen_after=%llx cpu%u_seen_after_valid=%u cpu%u_seen_after_read_failed=%u cpu%u_post_reads=%u cpu%u_epp_mismatches=%u",
            n?" ":"",i,p.written,i,p.seenAfter,i,p.seenAfterValid,i,p.seenAfterReadFailed,i,p.postWriteReads,i,p.eppMismatches);
    }
    return SYSCTL_OUT(req,text,strlen(text)+1);
}
// kern.bigsurf_power.energy: the tick's last energy sample as text; any thread, no MSR access, does
// not block. pkg and psys are bsp::energyStateName; pkg_mw and psys_mw are 0 unless that state is
// `counting`. interval_ms is what the rates were divided by. age_ms is the time since the sample
// and keeps growing once the tick has stopped (engine static or stopped), so a reader can tell a
// held value from a current one. EAGAIN: every try met the tick preempted inside its store.
int energySysctl SYSCTL_HANDLER_ARGS {
    bsp::EnergyMeter m;char text[320];
    if(!bsp::readConsistent(energySeq,[&]{memcpy(static_cast<void*>(&m),&energyMeter,sizeof(m));}))return EAGAIN;
    const uint64_t now=mach_absolute_time();
    snprintf(text,sizeof(text),"unit_ok=%u unit_raw=%llx esu=%u generation=%u interval_ms=%llu age_ms=%llu pkg=%s pkg_raw=%u pkg_mw=%llu psys=%s psys_raw=%u psys_mw=%llu",
        m.unitOK,m.unit,unsigned((m.unit>>8)&0x1f),m.generation,m.intervalNS/1000000,now>=m.timeNS?(now-m.timeNS)/1000000:0,
        bsp::energyStateName(m.package.state),m.package.raw,m.package.milliwatts,
        bsp::energyStateName(m.platform.state),m.platform.raw,m.platform.milliwatts);
    return SYSCTL_OUT(req,text,strlen(text)+1);
}
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,mode,CTLTYPE_STRING|CTLFLAG_RW|CTLFLAG_LOCKED,nullptr,0,engineModeSysctl,"A","performance, balanced or saver");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,cap_trip_c,CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,nullptr,0,engineCapSysctl,"I","thermal cap trip, deg C, 0 = off");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,cap_release_c,CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,nullptr,1,engineCapSysctl,"I","thermal cap release, deg C, below trip");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,status,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,engineStatusSysctl,"A","engine state; cpuN=last successful write/last precommit MSR observation");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,energy,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,energySysctl,"A","package (pkg) and platform (psys) RAPL power over the last 1 s tick; state priming, counting, zero, stalled or fault");
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,hwp_readback,CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED,nullptr,0,engineHWPReadbackSysctl,"A","HWP write-time diagnostics; per CPU: written, seen_after, seen_after_valid, seen_after_read_failed, post_reads (attempts), epp_mismatches (supported EPP only)");
bsp::engine::Mode bootMode {bsp::engine::Mode::Performance};
// --- Link to the peer kexts (bsp-link=1; PLAN-freq.md 2.5, F3) ---
// Boot-resident: this kext never unloads (a started Lilu plugin's kern_stop fails), so the address a peer
// reads stays valid. BigSurfSched publishes interactiveCpus. Power owns the feedback and boost fields.
// Kernel callers only. A user request's buffer is a user address, below the kernel half on x86_64, so the
// address is never copied out to a process (and a forged kernel-half oldptr from a process fails in copyout).
// No new value is accepted.
int linkSysctl SYSCTL_HANDLER_ARGS {
    if(req->newptr || req->oldptr<UINT64_C(0xffff800000000000))return EPERM;
    const uint64_t address=reinterpret_cast<uintptr_t>(&link);
    return SYSCTL_OUT(req,&address,sizeof(address));
}
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,link,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_KERN|CTLFLAG_LOCKED,nullptr,0,linkSysctl,"Q","kernel-only: address of the peer link block");
// #746: kern.bigsurf_power.offcore, the address of offCoreBlock (OffCore.hpp), kernel callers only as above.
int offCoreSysctl SYSCTL_HANDLER_ARGS {
    if(req->newptr || req->oldptr<UINT64_C(0xffff800000000000))return EPERM;
    const uint64_t address=reinterpret_cast<uintptr_t>(&offCoreBlock);
    return SYSCTL_OUT(req,&address,sizeof(address));
}
SYSCTL_PROC(_kern_bigsurf_power,OID_AUTO,offcore,CTLTYPE_OPAQUE|CTLFLAG_RD|CTLFLAG_KERN|CTLFLAG_LOCKED,nullptr,0,offCoreSysctl,"Q","kernel-only: address of the off-core forward block");
void linkStart() {registerPowerNode();sysctl_register_oid(&sysctl__kern_bigsurf_power_link);sysctl_register_oid(&sysctl__kern_bigsurf_power_offcore);}
void engineStart() {
    Transport io;char text[256];
    if(!io.read(0x1a2,engineTarget))engineTarget=0;
    {bsp::EnergyMeter probe;bsp::energyStart(probe,io,mach_absolute_time(),__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE));energyStore(probe);}
    bsp::engine::start(engine,cpus,options,bootMode);
    __atomic_store_n(&engineRequested,uint32_t(bootMode),__ATOMIC_RELEASE);
    __atomic_store_n(&engineCapParams,bsp::engine::packCap(options.capTrip,options.capRelease),__ATOMIC_RELEASE);
    // Read-only capture CPU-CLOCK.md lists as never taken: POWER_CTL, TURBO_RATIO_LIMIT, PKG_CST_CONFIG_CONTROL.
    const unsigned here=cpuNumber();
    uint64_t powerCtl=0,turbo=0,cst=0;
    const bool a=io.read(0x1fc,powerCtl),b=io.read(0x1ad,turbo),c=io.read(0xe2,cst);
    snprintf(text,sizeof(text),"cpu=%u power_ctl_1fc=%llx/%u turbo_ratio_limit_1ad=%llx/%u pkg_cst_config_e2=%llx/%u boot_mode=%s cap_trip_c=%u cap_release_c=%u",
        here,powerCtl,a,turbo,b,cst,c,bsp::engine::modeName(bootMode),options.capTrip,options.capRelease);
    if(auto root=IORegistryEntry::getRegistryRoot())root->setProperty("BigSurfPowerEngine",text);
    registerPowerNode();
    sysctl_register_oid(&sysctl__kern_bigsurf_power_mode);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_cap_trip_c);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_cap_release_c);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_status);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_hwp_readback);
    sysctl_register_oid(&sysctl__kern_bigsurf_power_energy);
    if (hfiOn) {
        IOLockLock(engineLock);
        if (lifecycle.running()) startHfi();
        IOLockUnlock(engineLock);
    }
    schedule(engineCall,1000);
}

struct S0ixRuntimeCpu { bool matched {}, hwpRetained {}; uint64_t caps {}; };
void checkS0ixCpu(void *arg) {
    const unsigned id=cpuNumber();
    if(id>=S0ixCPUs)return;
    auto &result=static_cast<S0ixRuntimeCpu*>(arg)[id];
    const auto &cpu=cpus[id];
    uint32_t a,b,c,d;
    cpuid(0x1f,0,a,b,c,d);const auto apic=d;
    cpuid(1,0,a,b,c,d);const auto signature=a;
    cpuid(0x1a,0,a,b,c,d);const auto type=a>>24;
    cpuid(6,0,a,b,c,d);
    result.matched=cpu.seen && apic==cpu.apic && signature==cpu.signature && type==cpu.type &&
        a==cpu.features && c==cpu.perfFeatures && callbacks.GetLCPU(int(id))==s0ixLcpus[id];
    if(!result.matched || !hwp)return;
    const auto expected=engineOn?engine.cpu[id].written:cpu.readback;
    Transport io;
    result.hwpRetained=bsp::engine::retainedRequest(io,expected,result.caps);
}

void drainRuntimeCalls() {
    setLinkStandby(false);
    releaseResidualStandbyMsrs();
    if(boostOn) {
        __atomic_store_n(&link.mark,nullptr,__ATOMIC_RELEASE);
        // A peer that saw the old mark function finishes or observes the new generation before
        // the boost timer is drained. Its callback is bounded and never waits on the PM thread.
        while(__atomic_load_n(&boostMarkUsers,__ATOMIC_ACQUIRE))IOSleep(1);
    }
    void *calls[] {recurringCall,engineCall,boostCall};
    for(auto call : calls)
        if(call)thread_call_cancel_wait(static_cast<thread_call_t>(call));
    __atomic_store_n(&localSampling,0u,__ATOMIC_RELEASE);
}

void resumeS0ixRuntime(bool firmwareRestored,bool canceled) {
    if(!__atomic_load_n(&s0ixRuntimeManaged,__ATOMIC_ACQUIRE) || !lifecycle.sleeping())return;
    if(!canceled && !__atomic_load_n(&s0ixSawCpuBoundary,__ATOMIC_ACQUIRE))return;
    uintptr_t owner=0;
    uint32_t count=0;
    bool valid=firmwareRestored && readMemory(contract::Owner,&owner,sizeof(owner)) &&
        owner==reinterpret_cast<uintptr_t>(&dispatch) && readMemory(contract::Registered,&count,sizeof(count)) && count==S0ixCPUs;
    S0ixRuntimeCpu resumed[S0ixCPUs] {};
    if(valid) {
        reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(checkS0ixCpu,resumed);
        for(const auto &cpu : resumed)valid=valid && cpu.matched && (!hwp || cpu.hwpRetained);
    }
    if(!valid) {
        invalidateLifecycle();
        if(engine.state==bsp::engine::State::Dynamic)engine.state=bsp::engine::State::Stopped;
        __atomic_store_n(&s0ixCpuStatus,"runtime_lost",__ATOMIC_RELEASE);
        status("inactive after S0ix: CPU topology, firmware or HWP ownership changed");
        return;
    }

    // Previous counter samples belong to the pre-sleep epoch. A fresh rendezvous seeds all per-core
    // samples before scheduler-local sampling is switched back on.
    publishes=0;
    for(auto &cpu : runtime)cpu.localLast=0;
    if(boostOn) {
        __atomic_store_n(&boostWindow.lastMark,0u,__ATOMIC_RELEASE);
        if(__atomic_exchange_n(&boostWindow.open,0u,__ATOMIC_ACQ_REL))
            __atomic_add_fetch(&boostWindow.closes,1u,__ATOMIC_RELAXED);
        __atomic_store_n(&boostWindow.openTargets,0u,__ATOMIC_RELEASE);
    }
    if(engine.state==bsp::engine::State::Dynamic) {
        for(unsigned id=0;id<S0ixCPUs;++id)engine.cpu[id].caps=resumed[id].caps;
        engine.cap.hot=engine.cap.cool=engine.cap.lost=0;
        engineLast={};
        engine.lastCommitNS=0;
        // A frame boost may have been applied just before the sleep. Remove it using the same
        // single-writer policy commit, preserving the selected mode and cap preferences.
        if(boostOn && !boostTick(mach_absolute_time()))engineCommit(mach_absolute_time());
    }
    if(!lifecycle.resume())return;
    if (hfiOn) {
        IOLockLock(engineLock);
        if (hfiSuspended && lifecycle.running() && engine.state == bsp::engine::State::Dynamic) {
            hfiSuspended = false;
            enableHfi();
        }
        IOLockUnlock(engineLock);
    }
    if(s0ixPinWasReady) {
        bool same=callbacks.LCPUtoProcessor!=nullptr;
        for(unsigned id=0;id<S0ixCPUs && same;++id)same=callbacks.LCPUtoProcessor(int(id))==pinProcessors[id];
        if(same)__atomic_store_n(&pinReady,1u,__ATOMIC_RELEASE);
    }
    if(telemetry)schedule(recurringCall,options.sampleMS);
    if(engine.state==bsp::engine::State::Dynamic) {
        if(boostOn)__atomic_store_n(&link.mark,&boostMark,__ATOMIC_RELEASE);
        schedule(engineCall,1000);
    }
    if(auto root=IORegistryEntry::getRegistryRoot())
        root->setProperty(bsp::s0ix::RuntimeWake,uint64_t(__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE)),32);
    status(canceled?"active: canceled sleep, CPU policy restored":"active: S0ix CPU policy restored");
}
// All methods below are used by the same fault-injected transaction as host tests.
struct PinTransport {
    using Thread=void*;
    template<class V> static V &field(void *p,unsigned offset) {return *reinterpret_cast<V*>(reinterpret_cast<uintptr_t>(p)+offset);}
    bool root() {return kauth_cred_issuser(kauth_cred_get())!=0;}
    bool enabled() {return pinning && __atomic_load_n(&pinReady,__ATOMIC_ACQUIRE);}
    bool gateTry() {uint32_t zero=0;return __atomic_compare_exchange_n(&pinGate,&zero,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED);}
    void gateRelease() {__atomic_store_n(&pinGate,0,__ATOMIC_RELEASE);}
    Thread resolve(uint32_t port) {return reinterpret_cast<Thread(*)(uint32_t,uint32_t)>(symbols[contract::PinPortThread])(port,0);}
    void deallocate(Thread t) {reinterpret_cast<void(*)(Thread)>(symbols[contract::PinDeallocate])(t);}
    Thread current() {Thread t;asm volatile("movq %%gs:0x10,%0":"=r"(t));return t;}
    bool isSelf(Thread t) {return t==current();}
    uint64_t tid(Thread t) {return reinterpret_cast<uint64_t(*)(Thread)>(symbols[contract::PinTID])(t);}
    bool userTask(Thread t) {
        auto task=reinterpret_cast<void*(*)(Thread)>(symbols[contract::PinThreadTask])(t);
        return task && task!=*reinterpret_cast<void**>(symbols[contract::PinKernelTask]);
    }
    void mutexLock(Thread t) {reinterpret_cast<void(*)(Thread)>(symbols[contract::PinMutexLock])(t);}
    void mutexUnlock(Thread t) {reinterpret_cast<void(*)(Thread)>(symbols[contract::PinMutexUnlock])(t);}
    bool active(Thread t) {return (field<uint8_t>(t,bsp::pin::layout::Active)&1)!=0;}
    int holds(Thread t) {return field<int16_t>(t,bsp::pin::layout::Holds);}
    void hold(Thread t) {reinterpret_cast<void(*)(Thread)>(symbols[contract::PinHold])(t);}
    void release(Thread t) {reinterpret_cast<void(*)(Thread)>(symbols[contract::PinRelease])(t);}
    bool stop(Thread t) {return reinterpret_cast<int(*)(Thread,int)>(symbols[contract::PinStop])(t,1)!=0;}
    void unstop(Thread t) {reinterpret_cast<void(*)(Thread)>(symbols[contract::PinUnstop])(t);}
    bool topologyTry() {return reinterpret_cast<int(*)(void*)>(symbols[contract::PinTryMutex])(reinterpret_cast<void*>(symbols[contract::PinUpdownLock]))!=0;}
    void topologyRelease() {reinterpret_cast<void(*)(void*)>(symbols[contract::PinUnlockMutex])(reinterpret_cast<void*>(symbols[contract::PinUpdownLock]));}
    bool topologyValid() {
        uint32_t count=0;
        if(!enabled() || !lifecycle.running() ||
           !readMemory(contract::Registered,&count,sizeof(count)) || count!=8 || !callbacks.LCPUtoProcessor)return false;
        for(unsigned i=0;i<8;++i) {
            void *p=callbacks.LCPUtoProcessor(int(i));
            const uint32_t state=p?__atomic_load_n(&field<uint32_t>(p,bsp::pin::layout::ProcessorState),__ATOMIC_RELAXED):0;
            if(!p || p!=pinProcessors[i] || !cpus[i].seen || field<int32_t>(p,bsp::pin::layout::ProcessorID)!=int(i) ||
               field<uint8_t>(p,bsp::pin::layout::ProcessorShutdown) || state<4 || state>6) {
                __atomic_store_n(&pinReady,0,__ATOMIC_RELEASE);return false;
            }
        }
        return true;
    }
    bool select(int32_t requested,uint32_t klass,uint64_t tid,int32_t &selected) {
        uint32_t types[8] {};for(unsigned i=0;i<8;++i)types[i]=cpus[i].type;
        return bsp::pin::chooseCPU(types,requested,klass,tid,selected);
    }
    unsigned schedLock(Thread t) {
        const unsigned old=reinterpret_cast<int(*)(int)>(symbols[contract::PinInterrupts])(0);
        reinterpret_cast<void(*)(void*,void*)>(symbols[contract::PinSpinLock])(reinterpret_cast<uint8_t*>(t)+bsp::pin::layout::SchedLock,nullptr);
        return old;
    }
    void schedUnlock(Thread t,unsigned old) {
        reinterpret_cast<void(*)(void*)>(symbols[contract::PinSpinUnlock])(reinterpret_cast<uint8_t*>(t)+bsp::pin::layout::SchedLock);
        reinterpret_cast<int(*)(int)>(symbols[contract::PinInterrupts])(int(old));
    }
    bool realtime(Thread t) {return field<uint32_t>(t,bsp::pin::layout::Mode)==1 || field<uint32_t>(t,bsp::pin::layout::SavedMode)==1;}
    int priority(Thread t) {return field<int16_t>(t,bsp::pin::layout::Priority);}
    bool running(Thread t) {return (field<uint32_t>(t,bsp::pin::layout::State)&4)!=0;}
    bool runq(Thread t) {return reinterpret_cast<void*(*)(Thread)>(symbols[contract::PinRunq])(t)!=nullptr;}
    int32_t binding(Thread t) {
        auto bound=field<void*>(t,bsp::pin::layout::Binding);if(!bound)return bsp::pin::Unbound;
        for(int32_t i=0;i<8;++i)if(pinProcessors[i]==bound)return i;return -3;
    }
    void setBinding(Thread t,int32_t cpu) {field<void*>(t,bsp::pin::layout::Binding)=cpu<0?nullptr:pinProcessors[cpu];}
    uint32_t coreClass(int32_t cpu) {return cpu<0?0:cpus[cpu].type;}
    uint32_t apic(int32_t cpu) {return cpu<0?UINT32_MAX:cpus[cpu].apic;}
    uint32_t generation() {return __atomic_load_n(&::lifecycle.generation,__ATOMIC_ACQUIRE);}
    void blockSelf() {reinterpret_cast<int(*)(void(*)(void*,int))>(symbols[contract::PinBlock])(nullptr);}
};
static int pinSysctl SYSCTL_HANDLER_ARGS {
    PinTransport io;
    if(!io.root())return EPERM;
    if(!bsp::pin::validEnvelope(req->newptr!=0,req->newlen,req->oldptr!=0,req->oldlen,req->newidx,req->oldidx))return EINVAL;
    bsp::pin::Request request {};bsp::pin::Response response {};
    int error=SYSCTL_IN(req,&request,sizeof(request));if(error)return error;
    error=bsp::pin::transact(request,response,io);if(error)return error;
    return SYSCTL_OUT(req,&response,sizeof(response));
}
SYSCTL_PROC(_kern,OID_AUTO,bigsurf_pin,CTLTYPE_OPAQUE|CTLFLAG_RW|CTLFLAG_LOCKED,
    nullptr,0,pinSysctl,"S,bigsurf_pin_v1","Exact-kernel one-shot thread binding; fixed online topology only");
// Root domain priority will-sleep (after the apps' will-sleep, before any driver's power-down).
// The standby gate closes and drains runtime C10 while every CPU can still service the rendezvous; only then may the
// ordinary lifecycle suspend or invalidate. pmTimerStateSave/Restore and markAllCPUsOff confirm this quiesced state.
IOReturn standbyWillSleepAction(OSObject *,void *,void *,void *,void *) {
    using namespace bsp::standby;
    runtimeDeepBackend.revoke();
    const auto state=standbyController.state();
    if(state==State::Entering || state==State::Standby)
        finishRuntimeInterval(RuntimeFinish::Failure,standbyController.interval(),true,Failure::Lifecycle);
    else if(standbyController.policy().armed || runtimeDeepAdmission.current()!=bsp::RuntimeDeepAdmission::Disarmed)
        finishRuntimeInterval(RuntimeFinish::Disarm,standbyController.interval(),true);
    else quiesceRuntimeDeep(true);
    if(standbyB2.platformOwed()) {
        ProductionB2Seams seams;
        standbyB2.retryPlatformRestore(seams);
    }
    releaseResidualStandbyMsrs();
    setLinkStandby(false);
    runtimeDeepStatus="unavailable: lifecycle closed";
    // The backend is revoked for the rest of the boot, so the everyday mode cannot be armed again either.
    standbyController.disableEveryday();
    standbyEveryday.willSleep();
    return kIOReturnSuccess;
}
IOReturn systemPower(void*,void*,UInt32 message,IOService*,void*,vm_size_t) {
    if(message==kIOMessageSystemWillNotSleep)resumeS0ixRuntime(true,true);
    if(message!=kIOMessageSystemWillSleep)return kIOReturnSuccess;
    if(!standbyGate || standbyGate->runAction(standbyWillSleepAction)!=kIOReturnSuccess)
        status("inactive: runtime standby will-sleep quiesce failed");
    const bool managed=__atomic_load_n(&s0ixRuntimeManaged,__ATOMIC_ACQUIRE);
    const bool suspending = managed && lifecycle.suspend();
    if(suspending) {
        __atomic_store_n(&s0ixSawCpuBoundary,false,__ATOMIC_RELEASE);
        s0ixPinWasReady=__atomic_exchange_n(&pinReady,0u,__ATOMIC_ACQ_REL)!=0;
        if(auto root=IORegistryEntry::getRegistryRoot())root->removeProperty(bsp::s0ix::RuntimeWake);
        drainRuntimeCalls();
        status("suspended: waiting for S0ix CPU policy validation");
    } else if(!managed && bsp::quiesceForSleep(lifecycle,localSampling)) {
        __atomic_store_n(&pinReady,0,__ATOMIC_RELEASE);
        status("inactive: system sleep ended the lifecycle; RESET required; no resume support");
    }
    // A lifecycle previously invalidated by a PM callback can still own a
    // programmed writer. Every will-sleep gets the sleepable shutdown path.
    if (hfiOn) {
        IOLockLock(engineLock);
        stopHfi(suspending);
        IOLockUnlock(engineLock);
    }
    return kIOReturnSuccess;
}
void initialize(void*,void*) {
    if(engineOn && !engineLock) {
        engineLock=IOLockAlloc();
        if(!engineLock){status("inactive: engine lock allocation failed");return;}
    }
    // B0's read-only PMC map and runtime sysctls are available without the Approach A boot argument. configureS0ixCpu
    // below still returns "disabled" unless bigsurf-s0ix=1, so the system-sleep path keeps its existing opt-in.
    s0ixStart();
    if(!ownerFree()){status("inactive: XCPM or another PM owner");return;}
    auto reg=reinterpret_cast<Register>(symbols[contract::Register]);reg(102,nullptr,&callbacks);
    auto rendezvous=reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous]);rendezvous(action,nullptr);
    uint32_t registered=0;
    const bool ready=readMemory(contract::Registered,&registered,sizeof(registered)) && !overflow && bsp::topologyIdentity(cpus,registered) && (!hwp || bsp::topology(cpus,registered,options));
    // Discover scope representatives from direct CPUID topology, never ACPI ordinals.
    bool packageValid=true;uint32_t packageID=0;bool first=true;
    for(unsigned i=0;i<bsp::MaxCPUs;++i)if(cpus[i].seen) {
        auto &c=cpus[i];if(!c.topologyIDValid)packageValid=false;
        if(first){packageID=c.packageID;first=false;}else if(c.packageID!=packageID)packageValid=false;
        c.coreRepresentative=true;c.packageRepresentative=true;
        for(unsigned j=0;j<i;++j)if(cpus[j].seen) {
            if(cpus[j].packageID==c.packageID)c.packageRepresentative=false;
            if(cpus[j].packageID==c.packageID && cpus[j].coreID==c.coreID)c.coreRepresentative=false;
        }
    }
    if(!packageValid)for(auto &c:cpus)c.topologyIDValid=false;
    if(firmwareEnabled)idleFirmware.probe(inspectFirmware);
    const bool runtimeDeepEligible=ready && standbyGate && callbacks.GetMyLCPU &&
        bsp::runtimeIdleOptIn(c1,deep);
    if(!ready) {report(false);status("observe: requested capability/options/topology gate failed; no writes or idle ownership");return;}
    if(smc)smcStart(reinterpret_cast<void*(*)(void(*)(void*,void*),void*)>(symbols[contract::AllocateCall]));
    if(!hwp && !c1 && !deep && !telemetry && !pinning && !s0ixOn) {runtimeDeepStatus=bsp::RuntimeIdleAbsent;report(false);status("observe: ready; no register writes or idle ownership");return;}
    if(!ownerFree()){status("inactive: PM owner changed");return;}
    // Fully initialize the immutable dispatch table before pmKextRegister; runtime standby only changes the admission
    // token read inside this existing #402/#409 callback.
    if(c1 || deep) {
        dispatch.MachineIdle=machineIdle;dispatch.exitIdle=exitIdle;
        dispatch.setMaxIntDelay=setMaxIntDelay;dispatch.getMaxIntDelay=getMaxIntDelay;
    }
    // F4: the PM IPI handler is read once at registration [X pmCPU.c:1012], so it is set before.
    if(boostOn)dispatch.pmIPIHandler=boostIPI;
    if(telemetry)samplePeriodNS=uint64_t(options.sampleMS)*1000000ULL;
    if(telemetry || linkOn)dispatch.pmThreadGoingOffCore=offCoreEntry;
    dispatch.pmTimerStateSave=timerSave;dispatch.pmTimerStateRestore=timerRestore;dispatch.markAllCPUsOff=allOff;
    const char *s0ixState = configureS0ixCpu();
    const uint32_t bootGeneration=__atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE);
    reg(102,&dispatch,&callbacks);callbacks.initComplete();
    // #746: the table is live (pmInitDone set); a peer's client registered from here on is called on every switch.
    if(linkOn) {
        __atomic_store_n(&offCoreBlock.forwarding,uint8_t(1),__ATOMIC_RELEASE);
        if(auto root=IORegistryEntry::getRegistryRoot())root->setProperty("BigSurfPowerOffCore","forwarding to a registered client (kern.bigsurf_power.offcore)");
    }
    bool success=true;
    if(hwp) {
        phase=1;rendezvous(action,nullptr);
        for(const auto &c:cpus)if(c.seen && !c.applied)success=false;
        if(!success){phase=2;rendezvous(action,nullptr);invalidateLifecycle();}
    }
    if(success && pinning && lifecycle.running()) {
        bool mapping=callbacks.LCPUtoProcessor!=nullptr;
        for(unsigned i=0;i<8 && mapping;++i) {
            pinProcessors[i]=callbacks.LCPUtoProcessor(int(i));
            if(!pinProcessors[i] || !cpus[i].seen)mapping=false;
            for(unsigned j=0;j<i;++j)if(pinProcessors[i]==pinProcessors[j])mapping=false;
        }
        if(mapping) {
            sysctl_register_oid(&sysctl__kern_bigsurf_pin);
            __atomic_store_n(&pinReady,1,__ATOMIC_RELEASE);
            if(!lifecycle.running())__atomic_store_n(&pinReady,0,__ATOMIC_RELEASE);
        }
        else status("pinning inactive: missing CPU mapping");
    }
    if(success && lifecycle.running() && (s0ixOn || telemetry || engineOn || boostOn || c1 || deep || pinning) && !sleepInterest &&
       !(sleepInterest=registerPrioritySleepWakeInterest(systemPower,nullptr,nullptr)))
        status("active; sleep interest registration failed: the calls run until acpi_sleep_kernel");
    const auto startup=bsp::finishStartupLifecycle(
        lifecycle,bootGeneration,success,c1 || deep,
        runtimeDeepEligible && pmcMap,sleepInterest!=nullptr,
        runtimeDeepBackend,pinReady);
    if(startup.live && engineOn)engineStart();
    if(startup.live && boostOn) {
        for(unsigned i=0;i<bsp::MaxCPUs && i<64;++i)if(cpus[i].seen)boostPresent|=UINT64_C(1)<<i;
        boostWindow.holdNS=uint64_t(options.holdMS)*1000000ULL;
        // Published last: a peer that finds a non-null mark finds the engine running.
        __atomic_store_n(&link.mark,&boostMark,__ATOMIC_RELEASE);
        if(!lifecycle.running())__atomic_store_n(&link.mark,nullptr,__ATOMIC_RELEASE);
    }
    runtimeDeepStatus=!bsp::runtimeIdleOptIn(c1,deep)?bsp::RuntimeIdleAbsent:
        startup.backendPublished?"inactive: runtime C10 disarmed":"unavailable: lifecycle quiesce unavailable";
    // bsp-standby=1: the everyday mode is armed once the backend above is published and BigSurfXe has opened its
    // userspace window (BigSurfXeAccel's registerService reaching kIOServiceMatchedState via gIOMatchedNotification,
    // after stages 1..5 and the KMS bridge started; #1041), whichever comes last. BigSurfXe itself registers at
    // start() before stage 1; on a boot without AuxKC it stays there and BigSurfXeAccel is never published.
    if(startup.live && standbyGate && standbyEveryday.waitForReadyService()) {
        if(auto *match=IOService::serviceMatching(bsp::standby::StandbyReadyService)) {
            IOService::addMatchingNotification(gIOMatchedNotification,match,standbyEverydayMatched,nullptr);
            match->release();
        }
    }
    report(false);
    const bool live=startup.live && lifecycle.running() &&
        __atomic_load_n(&lifecycle.generation,__ATOMIC_ACQUIRE)==bootGeneration;
    if(!live) {
        runtimeDeepBackend.revoke();
        __atomic_store_n(&pinReady,0u,__ATOMIC_RELEASE);
        __atomic_store_n(&link.mark,nullptr,__ATOMIC_RELEASE);
    }
    status(!success?"HWP failed: restoration attempted; RESET required; inspect per-CPU status":
           !live?"inactive: PM callback invalidated lifecycle during startup; RESET required":
           "active power backend; runtime C10 requires the immutable boot idle opt-in");
    if(live && telemetry && !bsp::telemetryQuieted(standbyTelemetry))schedule(recurringCall,options.sampleMS);
    const bool cpuReady=strcmp(s0ixState,"ready")==0;
    const bool runtimeManaged=live && sleepInterest && cpuReady;
    __atomic_store_n(&s0ixRuntimeManaged,runtimeManaged,__ATOMIC_RELEASE);
    __atomic_store_n(&s0ixCpuStatus,cpuReady && !runtimeManaged?"runtime_unavailable":s0ixState,__ATOMIC_RELEASE);
}
void loaded(void*,KernelPatcher &patcher) {
    if(getKernelVersion()!=KernelVersion::Tahoe || getKernelMinorVersion()!=6){status("inactive: unsupported kernel");return;}
    for(unsigned i=0;i<contract::SymbolCount;++i) {
        symbols[i]=patcher.solveSymbol(KernelPatcher::KernelID,contract::SymbolNames[i]);patcher.clearError();
        if(symbols[i]<UINT64_C(0xffff800000000000)){status("inactive: missing symbol");return;}
    }
    for(const auto &c:contract::Checks)if(memcmp(reinterpret_cast<void*>(symbols[c.symbol]+c.offset),c.bytes,c.length)){status("inactive: instruction mismatch");return;}
    char uuid[37] {};
    if(!readMemory(contract::KernelUUIDString,uuid,sizeof(uuid)) || memcmp(uuid,contract::KernelUUID,sizeof(uuid))){status("inactive: UUID mismatch");return;}
    hwp=checkKernelArgument("-bsp-hwp");telemetry=checkKernelArgument("-bsp-telemetry");
    c1=checkKernelArgument("-bsp-c1");deep=checkKernelArgument("-bsp-deep");pinning=checkKernelArgument("-bsp-pin");
    firmwareEnabled=deep || checkKernelArgument("-bsp-firmware");
    smc=checkKernelArgument("-bsp-smc");
    uint32_t s0ixArgument=0;
    s0ixOn=lilu_get_boot_args("bigsurf-s0ix",&s0ixArgument,sizeof(s0ixArgument)) && s0ixArgument==1;
    firmwareEnabled = firmwareEnabled || s0ixOn;
    // bsp-standby=1 switches the runtime standby's everyday mode on at boot (standbyEverydayMatched). It needs
    // -bsp-c1 or -bsp-deep for the idle callback, as `arm` does. It is not bigsurf-s0ix, which opts into the
    // system-sleep path.
    uint32_t standbyArgument=0;
    standbyEveryday.configureBoot(lilu_get_boot_args("bsp-standby",&standbyArgument,sizeof(standbyArgument)) &&
                                  standbyArgument==1);
    // The engine runs unless bsp-engine=0 (#732) and implies -bsp-hwp; bsp-mode= needs it.
    // HFI polling uses the engine and exposes its peer link by default. Frame boost needs both.
    bsp::engine::Boot boot;boot.hwp=hwp;boot.telemetry=telemetry;
    char modeArg[16] {},args[256] {};
    boot.engineSet=lilu_get_boot_args("bsp-engine",&boot.engine,sizeof(boot.engine));
    boot.linkSet=lilu_get_boot_args("bsp-link",&boot.link,sizeof(boot.link));
    lilu_get_boot_args("bsp-hfi",&boot.hfi,sizeof(boot.hfi));
    boot.boostSet=lilu_get_boot_args("bsp-boost",&boot.boost,sizeof(boot.boost));
    if(lilu_get_boot_args("bsp-mode",modeArg,sizeof(modeArg))) {
        boot.truncated=!memchr(modeArg,0,sizeof(modeArg));boot.mode=modeArg;
        if(!boot.truncated)boot.modeLength=unsigned(strlen(modeArg));
    }
    optionsPresent=lilu_get_boot_args("bsp-policy",args,sizeof(args));
    if(optionsPresent) {boot.truncated=boot.truncated || !memchr(args,0,sizeof(args)) || strlen(args)>=sizeof(args)-1;boot.policy=args;}
    bsp::engine::Config config;
    if(!bsp::engine::configure(boot,config)) {status("inactive: unsupported or malformed boot options");return;}
    engineOn=config.engine;hfiOn=config.hfi;hwp=config.hwp;linkOn=config.link;boostOn=config.boost;options=config.options;bootMode=config.mode;
    if (hfiOn) readThermalSlot(patcher);
    auto allocate=reinterpret_cast<void*(*)(void(*)(void*,void*),void*)>(symbols[contract::AllocateCall]);
    const auto recurring=[&](thread_call_func_t func) -> void* {
        return s0ixOn ? thread_call_allocate_with_options(func,nullptr,THREAD_CALL_PRIORITY_HIGH,THREAD_CALL_OPTIONS_ONCE) : allocate(func,nullptr);
    };
    if(telemetry) {recurringCall=recurring(sample);if(!recurringCall){status("inactive: sample allocation failed");return;}}
    if(engineOn) {engineCall=recurring(engineTick);if(!engineCall){status("inactive: engine allocation failed");return;}}
    if(boostOn) {boostCall=recurring(boostClose);if(!boostCall){status("inactive: boost allocation failed");return;}}
    void *call=allocate(initialize,nullptr);if(!call){status("inactive: initialization allocation failed");return;}
    if(linkOn)linkStart();
    schedule(call,5000);status("waiting five seconds for CPU startup; no register writes yet");
}
void start() {if(lilu.onPatcherLoad(loaded)!=LiluAPI::Error::NoError)status("inactive: Lilu callback failed");}
const char *off[]={"-bsp-off"};
}

namespace bsp { namespace s0ix {
bool armCpuSleep() { return armS0ixCpu(); }
void finishCpuSleep() { __atomic_store_n(&s0ixArmed, false, __ATOMIC_RELEASE); }
void resumeCpuRuntime(bool firmwareRestored) { resumeS0ixRuntime(firmwareRestored,false); }

uint32_t ignoreLtrForSleep() {
    if (!pmcMap) return 0;
    PmcRegisters pmc {pmcMap->getVirtualAddress()};
    IOLockLock(ltrLock);
    holdLtr(s0ixLtr, pmc);
    IOLockUnlock(ltrLock);
    return s0ixLtr.saved;
}

void restoreLtrAfterSleep() {
    if (!pmcMap) return;
    PmcRegisters pmc {pmcMap->getVirtualAddress()};
    IOLockLock(ltrLock);
    releaseLtr(s0ixLtr, pmc);
    IOLockUnlock(ltrLock);
}

uint32_t slpS0Ticks() { return pmcMap ? pmcRead(pmcMap->getVirtualAddress(), SlpS0) : 0; }

CpuBoundary cpuBoundary() {
    S0ixBoundary boundary;
    CpuBoundary out;
    // The boot CPU published before it returned from its wait; a torn copy can only come from a caller that
    // runs while that CPU still waits, and it is reported as no boundary.
    if (!bsp::readConsistent(s0ixBoundarySeq, [&] { boundary = s0ixBoundary; })) return out;
    out.result = boundary.result;
    out.slpS0Before = boundary.before.ticks;
    out.slpS0After = boundary.after.ticks;
    out.pc10Before = boundary.before.pc10;
    out.pc10After = boundary.after.pc10;
    out.pc10Valid = boundary.before.pc10Valid && boundary.after.pc10Valid;
    absolutetime_to_nanoseconds(boundary.waitTime, &out.waitNS);
    out.parked = __atomic_load_n(&s0ixParked, __ATOMIC_RELAXED);
    out.restarted = __atomic_load_n(&s0ixRestarted, __ATOMIC_RELAXED);
    memcpy(out.vectors, boundary.vectors, sizeof(out.vectors));
    out.vectorsValid = boundary.vectorsValid;
    memcpy(out.gpeStatus, boundary.after.gpeStatus, sizeof(out.gpeStatus));
    memcpy(out.gpeEnable, boundary.after.gpeEnable, sizeof(out.gpeEnable));
    out.pm1Status = boundary.after.pm1Status;
    out.pm1Enable = boundary.after.pm1Enable;
    out.pm1Valid = s0ixRtc.pm1;
    return out;
}
} }

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal,off,1,nullptr,0,nullptr,0,
    KernelVersion::Tahoe,KernelVersion::Tahoe,start
};
