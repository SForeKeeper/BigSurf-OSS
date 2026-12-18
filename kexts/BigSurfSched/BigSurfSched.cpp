// BigSurfSched stage 5 (#116): H1 (choose_processor_smt), H2 (sched_dualq_thread_avoid_processor) and H3
// (sched_SMT_balance), plus the ordinary dualq dequeue, routed through Lilu, in off, shadow or enforce; the stage-0 read-only probe; the policy
// snapshot channel.
//
// At Lilu's patcher-load callback it resolves the profile's symbols and checks, once, that the running kernel
// is the profiled 25G241 build: the UUID string, one slide for every named symbol, and every byte range of
// kernel-profile.json (the hook targets and the instructions that carry the offsets in KernelABI.hpp). Only
// after that does anything read a structure by offset; otherwise every sysctl answers "profile-mismatch".
//
// Then, unless bigsurf-sched=0 or =observe, it reads the layout (B is required) and the boot guard record in
// NVRAM (Guard.hpp), and asks Lilu to route the scheduler targets to the wrappers (Hook.hpp) in one routeMultiple
// call; Lilu builds the trampolines to the originals and writes the jumps. The kext writes no kernel text
// itself. The routes stay for the boot. The wrappers start in `off` (count the call, call the original);
// `shadow` adds the policy decisions and counts them beside the stock results, and still returns the stock
// results; in `enforce` H1 hands the pset lock to the pset of the cluster the policy chose and returns what the
// original picks there subject to the soft parking mask (Hook.hpp enforcePlace), H2 tells a thread on the wrong cluster to leave its core when
// the other cluster has an idle core, and H3 sends one reschedule IPI from a core that just went idle to a core
// of the other cluster whose thread would leave for it. An invariant violation seen by enforce switches the
// state to `off` for the rest of the boot.
//
// kern.bigsurf_sched.status   mode, profile verdict, patcher-load values (0.10), route, enable, guard, policy
// kern.bigsurf_sched.enable   0 off, 1 shadow, 2 enforce (root to write; Control.hpp decideEnable)
// kern.bigsurf_sched.stats    root: bss::HookStats, the per-CPU blocks summed
// kern.bigsurf_sched.trace    root: write a bss::TraceRequest, read a bss::TraceDump of one CPU's ring
// kern.bigsurf_sched.trace_shift  root: the trace keeps 1 decision in 2^n (0..10, default 4)
// kern.bigsurf_sched.guard    the boot-guard record and verdict; root writes "reset" to store clean:0
// kern.bigsurf_sched.probe    root: 0.1 psets/processors and the layout verdict, 0.3 dispatch slots,
//                             0.4 PM dispatch, 0.5 CPUID/MSRs on every CPU, 0.9 package energy
// kern.bigsurf_sched.thread   root: write a thread port name, read its class/QoS/priorities (0.6)
// kern.bigsurf_sched.snapshot root: each processor's state, current_pri, current_perfctl_class, urgency
// kern.bigsurf_sched.energy   root: MSR 0x606, 0x611 and non-zero 0x639/0x641/0x64d on the calling CPU
// kern.bigsurf_sched.policy   root: the bss::PolicyReport of the published snapshot
// IOService BigSurfSched, user client (root, one at a time): selector 0 publishes a bss::PolicyInput and
//                             returns the bss::PolicyReport. Its close (daemon gone) republishes the
//                             built-in balanced table.
//
// bigsurf-sched=0: nothing is registered.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <stdarg.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include "Control.hpp"
#include "Hook.hpp"
#include "KernelABI.hpp"
#include "KernelContract.hpp"
#include "Probe.hpp"
#include "ProbeABI.hpp"
#include "Snapshot.hpp"
#include "../BigSurfPower/S0ixHandoff.hpp"

extern "C" {
boolean_t PE_parse_boot_arg_str(const char *, char *, int);
int cpu_number(void);
}

namespace {
using Copy = vm_size_t (*)(vm_offset_t, vm_offset_t, vm_size_t);
using ReadMSR = int (*)(uint32_t, uint32_t *, uint32_t *);
using Rendezvous = void (*)(void (*)(void *), void *);
using PortThread = void *(*)(uint32_t, uint32_t);
using ThreadFn = void (*)(void *);
using ThreadTID = uint64_t (*)(void *);
using PerfClass = int (*)(void *);
using EffectivePolicy = int (*)(void *, int);
using ProcUniqueID = uint64_t (*)(proc_t);
using ProcTask = void *(*)(proc_t);

constexpr uint32_t Msrs[] = {0x17d0, 0x17d1, 0x17d4, 0x1b1, 0x606, 0x611};
constexpr unsigned MsrCount = sizeof(Msrs) / sizeof(Msrs[0]);
enum { HfiPtr, HfiConfig, ThreadConfig, PackageTherm, RaplUnit, PackageEnergy };

struct Capture {
    bool seen, duplicate;
    uint32_t apic, leaf6[4], leaf1a;
    uint64_t msr[MsrCount];
    uint8_t msrOK;
};

bss::Argument argument;
uint64_t symbols[contract::TargetCount];
bss::ProfileVerdict verdict;
bool profileOK;           // written once in the patcher-load callback, read by the sysctls
bool patcherSeen;
int loadCPU = -1;
int32_t loadAvail = -1;
uint32_t loadNcpus;
uint64_t loadNs;
bss::LayoutVerdict lastLayout {bss::Layout::Incomplete, "probe not run", 0, 0};
IOLock *lock;             // serializes probe/thread/snapshot work and the buffers below
Capture captures[bss::MaxCPUs];
char probeText[12288];
// Kept out of the 16 KB kernel stack (and away from a ___chkstk_darwin call the kernel does not export).
uint64_t psetPtrs[bss::MaxPsets], cpuPtrs[bss::MaxCPUs];
bss::PsetView psets[bss::MaxPsets];
bss::CpuView cpus[bss::MaxCPUs];
// Policy channel (6.2). Written under `lock`; the hook loads channel.published once per shadow call.
bss::PolicyInput input;
bss::Channel channel;
bool daemonOpen;          // a user client is open (under `lock`)
// BigSurfPower's link block (#39, #1041): looked up under `lock` until found, then kept (BigSurfPower never unloads).
// Hooks load the pointer atomically with interrupts off to read Link::standby or store "unknown" on self-off.
bsp::Link *powerLinkBlock;
// H1 (stage 2). Set before the route is requested and never changed after it.
using ChooseFn = uint64_t (*)(uint64_t, uint64_t, uint64_t);
using ThreadTask = void *(*)(void *);
using TicketLock = void (*)(void *, void *);
using TicketUnlock = void (*)(void *);
mach_vm_address_t origChoose;     // Lilu's trampolines to the originals
mach_vm_address_t origAvoid, origBalance, origDequeue;
using ChooseThreadFn = uint64_t (*)(uint64_t, int);
using DequeueFn = uint64_t (*)(uint64_t, uint32_t);
using AvoidFn = bool (*)(uint64_t, uint64_t, uint32_t);
using BalanceFn = bool (*)(uint64_t, uint64_t);
using AstCheck = void (*)(void *);
bss::HookLayout hookLayout;
bss::HookCpu *hookCpus;           // PolicyCPUs blocks, each with its ring
bss::TraceRing *rings;
uint8_t enableState;              // bss::Enable; written under `lock` and by selfOff, read by the hook
thread_call_t s0ixWakeCall;
bool s0ixSleepPending, s0ixRestoring;
uint8_t s0ixSavedEnable;
uint32_t s0ixPreviousWake, s0ixWakeAttempts;
// Enforce violations (Hook.hpp Violation): counted by the hook, never reset in a boot.
uint64_t violations;
uint8_t lastViolation;
uint8_t traceShift = 4;           // the trace keeps 1 decision in 2^traceShift
uint64_t tscAtLoad, nsAtLoad;     // the TSC rate for the stats reader
bool routed;                      // all three routes are installed (written once, under `lock`)
bool textRouted;                  // some target holds Lilu's jump: a routed boot for the guard (6.5)
bss::Install installVerdict = bss::Install::ArgObserve;
bss::RouteSet routeVerdict;
bool installDone, routeTried;
unsigned installTries;
KernelPatcher *kernelPatcher;
thread_call_t installCall, hfiCall;
bss::EnableResult lastEnable = bss::EnableResult::Unchanged;
bss::WatchdogState lastWatchdog = bss::WatchdogState::Armed;  // what the last shadow request found
// #698 per-dispatch bind. bindRequested: bigsurf-sched-bind=1 (set in start, never changed). bindArm: the last
// arming result (under `lock`). bindArmed: the off-core callout is registered with BigSurfPower (#746); H1 binds
// only while it is set. offCoreBlock: BigSurfPower's off-core block, looked up under `lock` until found.
bool bindRequested;
bss::BindArm bindArm = bss::BindArm::NotRequested;
uint8_t bindArmed;
bsp::offcore::Block *offCoreBlock;
// Boot guard (Guard.hpp). guardFound: a well-formed record was read this boot. guardManaged: the install
// decision reached the guard (route, or stock because of it), so this boot keeps the record current; in
// observe mode or on a profile or layout refusal the record is left as it is.
constexpr char GuardKey[] = "bigsurf-sched-guard";
bool guardFound, guardManaged, guardWriteFailed;
const char *installNote;          // why a Route verdict did not end in a route attempt
bss::GuardRecord guardBoot;       // as read at boot
bss::GuardRecord guardNow;        // as last written (or read)
IONotifier *powerNotifier;
// Trace reader scratch, under `lock`.
bss::TraceRing traceCopy;
bss::TraceDump traceDump;

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void status(const char *text) {
    IOLog("BigSurfSched: build=%s %s\n", BSS_BUILD_ID, text);
    if (auto root = IORegistryEntry::getRegistryRoot()) root->setProperty("BigSurfSched", text);
}

uint64_t at(unsigned target) { return contract::Targets[target].address + verdict.slide; }

bool readKernel(uint64_t address, void *out, size_t size) {
    return address && reinterpret_cast<Copy>(symbols[contract::CopyNofault])(vm_offset_t(address), vm_offset_t(out), size) == size;
}
template <class T> bool readField(uint64_t base, uint32_t offset, T &out) { return base && readKernel(base + offset, &out, sizeof(out)); }

bool readMsr(uint32_t msr, uint64_t &value) {
    uint32_t lo = 0, hi = 0;
    if (reinterpret_cast<ReadMSR>(symbols[contract::ReadMSR])(msr, &lo, &hi)) return false;
    value = (uint64_t(hi) << 32) | lo;
    return true;
}

void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    asm volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

// Runs on every CPU with interrupts off: CPUID and rdmsr_carefully only, into this CPU's slot.
void captureAction(void *) {
    const int cpu = cpu_number();
    if (cpu < 0 || unsigned(cpu) >= bss::MaxCPUs) return;
    Capture &c = captures[cpu];
    if (c.seen) { c.duplicate = true; return; }
    c.seen = true;
    uint32_t r[4];
    cpuid(0x1f, 0, r); c.apic = r[3];
    cpuid(6, 0, c.leaf6);
    cpuid(0x1a, 0, r); c.leaf1a = r[0];
    for (unsigned i = 0; i < MsrCount; ++i)
        if (readMsr(Msrs[i], c.msr[i])) c.msrOK |= uint8_t(1u << i);
}

struct Text {
    char *buffer; size_t capacity, length;
    void add(const char *format, ...) __attribute__((format(printf, 2, 3))) {
        if (length + 1 >= capacity) return;
        va_list args;
        va_start(args, format);
        int n = vsnprintf(buffer + length, capacity - length, format, args);
        va_end(args);
        if (n > 0) length = length + size_t(n) < capacity ? length + size_t(n) : capacity - 1;
    }
};

const char *mismatchText(char *out, size_t size) {
    const auto &t = contract::Targets[verdict.target];
    snprintf(out, size, "profile-mismatch: %s at target %u (%s)+%#x", bss::profileName(verdict.result), verdict.target,
             t.name ? t.name : "unnamed", verdict.offset);
    return out;
}

// pset_array is indexed by pset_id and not dense on x86 (Probe.hpp PsetView): every slot is read and the
// populated ones are kept, in slot order.
void probeTopology(Text &t) {
    uint8_t numPsets = 0;
    uint32_t ncpus = 0;
    unsigned psetCount = 0;
    bzero(psetPtrs, sizeof(psetPtrs)); bzero(cpuPtrs, sizeof(cpuPtrs));
    bzero(psets, sizeof(psets)); bzero(cpus, sizeof(cpus));
    if (!readKernel(at(contract::SchedNumPsets), &numPsets, 1) || !readKernel(at(contract::RealNcpus), &ncpus, 4) ||
        !readKernel(at(contract::PsetArray), psetPtrs, sizeof(psetPtrs))) {
        t.add("0.1 unreadable globals\n");
        return;
    }
    const unsigned cpuCount = ncpus < bss::MaxCPUs ? ncpus : bss::MaxCPUs;
    if (!readKernel(at(contract::ProcessorArray), cpuPtrs, cpuCount * 8u)) { t.add("0.1 processor_array unreadable\n"); return; }
    int32_t avail = -1;
    readKernel(at(contract::AvailCount), &avail, 4);
    t.add("0.1 sched_num_psets=%u real_ncpus=%u processor_avail_count=%d\n", numPsets, ncpus, avail);
    for (unsigned slot = 0; slot < bss::MaxPsets; ++slot) {
        if (!psetPtrs[slot]) continue;
        bss::PsetView &p = psets[psetCount++];
        p.address = psetPtrs[slot];
        p.slot = uint8_t(slot);
        namespace o = bss::abi::pset;
        const bool ok = readField(p.address, o::Id, p.id) && readField(p.address, o::Online, p.online) &&
                        readField(p.address, o::Low, p.low) && readField(p.address, o::High, p.hi) &&
                        readField(p.address, o::Count, p.count) && readField(p.address, o::CpuMask, p.cpuMask) &&
                        readField(p.address, o::RecommendedMask, p.recommended);
        t.add("pset_array[%u] addr=%#llx%s pset_id=%u online_processor_count=%d cpu_set_low=%d cpu_set_hi=%d cpu_set_count=%d "
              "cpu_bitmask=%#llx recommended_bitmask=%#llx\n", slot, p.address, ok ? "" : " (unreadable)", p.id,
              p.online, p.low, p.hi, p.count, p.cpuMask, p.recommended);
    }
    for (unsigned c = 0; c < cpuCount; ++c) {
        bss::CpuView &v = cpus[c];
        namespace o = bss::abi::processor;
        uint64_t primary = 0;
        uint8_t flags = 0;
        int32_t state = -1;
        v.present = readField(cpuPtrs[c], o::ProcessorSet, v.pset) && readField(cpuPtrs[c], o::CpuId, v.cpuId) &&
                    readField(cpuPtrs[c], o::Primary, primary) && readField(cpuPtrs[c], o::Recommended, flags) &&
                    readField(cpuPtrs[c], o::State, state);
        v.primarySelf = primary == cpuPtrs[c];
        v.recommended = flags & 1;
        v.coreType = captures[c].seen ? uint8_t(captures[c].leaf1a >> 24) : 0;
        unsigned index = 0;
        while (index < psetCount && psets[index].address != v.pset) ++index;
        t.add("cpu[%u] processor=%#llx%s processor_set=%#llx (pset_array[%d]) cpu_id=%d primary_self=%u is_recommended=%u "
              "state=%d core_type=%#x\n", c, cpuPtrs[c], v.present ? "" : " (unreadable)", v.pset,
              index < psetCount ? int(psets[index].slot) : -1, v.cpuId, v.primarySelf, v.recommended, state, v.coreType);
    }
    lastLayout = bss::classifyLayout(psets, psetCount, numPsets, cpus, cpuCount);
    t.add("layout=%s reason=\"%s\" p_cores=%#llx e_cores=%#llx\n", bss::layoutName(lastLayout.layout), lastLayout.reason,
          lastLayout.pMask, lastLayout.eMask);
}

void probeDispatch(Text &t) {
    uint64_t table[0x100 / 8] = {};
    if (!readKernel(at(contract::Dispatch), table, sizeof(table))) { t.add("0.3 sched_dualq_dispatch unreadable\n"); return; }
    t.add("0.3 sched_dualq_dispatch=%#llx", at(contract::Dispatch));
    for (unsigned i = 0; i < contract::DispatchSlotCount; ++i) {
        const auto &s = contract::DispatchSlots[i];
        const uint64_t value = table[s.offset / 8];
        t.add(" +%#x=%#llx(unslid %#llx,%s)", s.offset, value, value - verdict.slide, value == at(s.target) ? "ok" : "MISMATCH");
    }
    const uint32_t *flags = reinterpret_cast<const uint32_t *>(&table[0xe8 / 8]);
    t.add(" multiple_psets_enabled=%u avoid_processor_enabled=%u\n", flags[0], flags[1]);
}

void probePM(Text &t) {
    uint64_t dispatch = 0, choose = 0, offCore = 0;
    int32_t initDone = -1, xcpm = -1;
    const bool ok = readKernel(at(contract::PmDispatch), &dispatch, 8) && readKernel(at(contract::PmInitDone), &initDone, 4) &&
                    readKernel(at(contract::XcpmMode), &xcpm, 4);
    t.add("0.4 pmDispatch=%#llx pmInitDone=%d xcpm_mode=%d%s", dispatch, initDone, xcpm, ok ? "" : " (unreadable)");
    if (dispatch) {
        const bool tableOK = readField(dispatch, bss::abi::pm::ChooseCPU, choose) &&
                             readField(dispatch, bss::abi::pm::ThreadGoingOffCore, offCore);
        t.add(" pmChooseCPU=%#llx pmThreadGoingOffCore=%#llx%s", choose, offCore, tableOK ? "" : " (unreadable)");
    }
    t.add("\n");
}

void probeCPUs(Text &t, unsigned cpuCount) {
    for (unsigned c = 0; c < bss::MaxCPUs; ++c) {
        const Capture &k = captures[c];
        if (!k.seen) { if (c < cpuCount) t.add("0.5 cpu[%u] did not answer the rendezvous\n", c); continue; }
        t.add("0.5 cpu[%u]%s apic=%u core_type=%#x cpuid6 eax=%#x(hfi=%u itd=%u) ebx=%#x ecx=%#x edx=%#x", c,
              k.duplicate ? " (ran twice)" : "", k.apic, k.leaf1a >> 24, k.leaf6[0], (k.leaf6[0] >> 19) & 1,
              (k.leaf6[0] >> 23) & 1, k.leaf6[1], k.leaf6[2], k.leaf6[3]);
        for (unsigned i = 0; i < MsrCount; ++i) {
            if (k.msrOK & (1u << i)) t.add(" msr%#x=%#llx", Msrs[i], k.msr[i]);
            else t.add(" msr%#x=fault", Msrs[i]);
        }
        if (k.msrOK & (1u << PackageTherm)) t.add(" pkg_therm_bit26=%llu", (k.msr[PackageTherm] >> 26) & 1);
        t.add("\n");
    }
}

void probeEnergy(Text &t) {
    uint64_t unit = 0, first = 0, second = 0;
    const bool unitOK = readMsr(0x606, unit);
    const uint64_t t0 = nowNs();
    const bool firstOK = readMsr(0x611, first);
    IOSleep(200);
    const uint64_t t1 = nowNs();
    const bool secondOK = readMsr(0x611, second);
    if (!unitOK || !firstOK || !secondOK) { t.add("0.9 msr606=%s msr611=fault\n", unitOK ? "ok" : "fault"); return; }
    const uint32_t delta = uint32_t(second) - uint32_t(first);
    t.add("0.9 msr606=%#llx energy_unit_bits=%llu msr611 %#llx -> %#llx delta=%u over %llu us (%s)\n", unit, (unit >> 8) & 0x1f,
          first, second, delta, (t1 - t0) / 1000, delta ? "advancing" : "NOT advancing");
}

bool root() { return kauth_cred_issuser(kauth_cred_get()); }

int probeSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(probeText));
    IOLockLock(lock);
    Text t {probeText, sizeof(probeText), 0};
    if (!profileOK) {
        char text[160];
        t.add("%s\n", patcherSeen ? mismatchText(text, sizeof(text)) : "patcher-load callback has not run");
    } else {
        uint32_t ncpus = 0;
        readKernel(at(contract::RealNcpus), &ncpus, 4);
        bzero(captures, sizeof(captures));
        reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(captureAction, nullptr);
        t.add("build=%s profile=ok uuid=%s slide=%#llx checks=%u\n", BSS_BUILD_ID, contract::KernelUUID, verdict.slide,
              contract::CheckCount);
        probeTopology(t);
        probeDispatch(t);
        probePM(t);
        probeCPUs(t, ncpus);
        probeEnergy(t);
        t.add("0.10 patcher-load cpu=%d processor_avail_count=%d real_ncpus=%u at %llu ms\n", loadCPU, loadAvail, loadNcpus,
              loadNs / 1000000);
    }
    const int error = SYSCTL_OUT(req, probeText, t.length + 1);
    IOLockUnlock(lock);
    return error;
}

int threadSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    if (!profileOK) return ENODEV;
    uint32_t port = 0;
    if (!req->newptr || req->newlen != sizeof(port)) return EINVAL;
    int error = SYSCTL_IN(req, &port, sizeof(port));
    if (error) return error;
    void *thread = reinterpret_cast<PortThread>(symbols[contract::PortThread])(port, 0);
    if (!thread) return ESRCH;
    bss::ThreadRecord r {};
    r.version = bss::ThreadRecordVersion;
    const uint64_t base = reinterpret_cast<uint64_t>(thread);
    namespace o = bss::abi::thread;
    const bool ok = readField(base, o::BasePri, r.basePri) && readField(base, o::SchedPri, r.schedPri) &&
                    readField(base, o::SchedMode, r.schedMode);
    r.perfcontrolClass = reinterpret_cast<PerfClass>(symbols[contract::PerfClass])(thread);
    r.effectiveQoS = reinterpret_cast<EffectivePolicy>(symbols[contract::EffectivePolicy])(thread, bss::abi::TaskPolicyQoS);
    r.tid = reinterpret_cast<ThreadTID>(symbols[contract::ThreadTID])(thread);
    reinterpret_cast<ThreadFn>(symbols[contract::ThreadDeallocate])(thread);
    return ok ? SYSCTL_OUT(req, &r, sizeof(r)) : EFAULT;
}

int snapshotSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    if (!profileOK) return ENODEV;
    bss::Snapshot s {};
    s.version = bss::SnapshotVersion;
    uint32_t ncpus = 0;
    uint64_t pointers[16] = {};
    if (!readKernel(at(contract::RealNcpus), &ncpus, 4)) return EFAULT;
    const unsigned count = ncpus < 16 ? ncpus : 16;
    if (!readKernel(at(contract::ProcessorArray), pointers, count * 8u)) return EFAULT;
    s.timeNs = nowNs();
    namespace o = bss::abi::processor;
    for (unsigned c = 0; c < count; ++c) {
        bss::SnapshotEntry &e = s.cpu[c];
        if (!readField(pointers[c], o::CpuId, e.cpuId) || !readField(pointers[c], o::State, e.state) ||
            !readField(pointers[c], o::CurrentPri, e.currentPri) || !readField(pointers[c], o::CurrentClass, e.perfcontrolClass) ||
            !readField(pointers[c], o::CurrentUrgency, e.urgency))
            e.cpuId = -1;
    }
    s.count = count;
    return SYSCTL_OUT(req, &s, sizeof(s));
}

// XNU sysctl entry on the calling user thread under CTLFLAG_LOCKED (root only; EPERM otherwise). Takes no
// driver lock: symbols[contract::ReadMSR] is written once before patcherLoaded release-stores profileOK, and
// package-scope RAPL MSRs read identically from whichever CPU runs the thread. May sleep only in SYSCTL_OUT
// copyout. Calls arriving between start's sysctl registration and patcherLoaded see !profileOK and get ENODEV;
// the kext is boot-resident and never unregisters.
int energySysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    if (!__atomic_load_n(&profileOK, __ATOMIC_ACQUIRE)) return ENODEV;
    struct MsrReader { bool read(uint32_t msr, uint64_t &v) { return readMsr(msr, v); } } reader;
    const bss::EnergySample s = bss::readEnergy(reader);
    char buf[160];
    Text t {buf, sizeof(buf), 0};
    if (!s.ok) {
        t.add("time_ns=%llu fault", nowNs());
    } else {
        static const char *const keys[bss::EnergyDomainCount] = {"msr639", "msr641", "msr64d"};
        t.add("time_ns=%llu msr606=0x%llx msr611=0x%x", nowNs(), s.unit, s.pkg);
        for (unsigned i = 0; i < bss::EnergyDomainCount; ++i)
            if (s.domainMask & (1u << i)) t.add(" %s=0x%x", keys[i], s.domain[i]);
    }
    return SYSCTL_OUT(req, buf, t.length + 1);
}

// The layout verdict the snapshot is validated against; the stage-0 topology probe runs once if needed.
bool policyTopology(bss::Topology &t) {
    if (lastLayout.layout != bss::Layout::A && lastLayout.layout != bss::Layout::B) {
        uint32_t ncpus = 0;
        readKernel(at(contract::RealNcpus), &ncpus, 4);
        bzero(captures, sizeof(captures));
        reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(captureAction, nullptr);
        Text scratch {probeText, sizeof(probeText), 0};
        probeTopology(scratch);
    }
    t = {uint8_t(lastLayout.pMask), uint8_t(lastLayout.eMask)};
    return lastLayout.layout == bss::Layout::A || lastLayout.layout == bss::Layout::B;
}

// XNU proc_exec_switch_task drains proc references before replacing the proc/task pair.
// Check both identities and take the task key under the same proc_find reference.
struct ProcResolver {
    uint64_t operator()(int32_t pid, uint64_t unique, int32_t version) {
        proc_t p = proc_find(pid);
        if (!p) return 0;
        uint64_t key = 0;
        if (reinterpret_cast<ProcUniqueID>(symbols[contract::ProcUniqueID])(p) == unique &&
            reinterpret_cast<int32_t (*)(proc_t)>(symbols[contract::ProcPidVersion])(p) == version)
            key = reinterpret_cast<uint64_t>(reinterpret_cast<ProcTask>(symbols[contract::ProcTask])(p));
        proc_rele(p);
        return key;
    }
};

void emptyAction(void *) {}
// 6.2: once every CPU has taken this rendezvous with interrupts off, no hook still holds the old snapshot.
struct Sync {
    void operator()() { reinterpret_cast<Rendezvous>(symbols[contract::Rendezvous])(emptyAction, nullptr); }
};

bsp::Link *powerLinkLookup();
// Under `lock`, after every enable change and snapshot publication: resolves kern.bigsurf_power.link once
// (regardless of Lilu onPatcherLoad order between BigSurfSched and BigSurfPower) and publishes where enforce sends
// Interactive wake-ups for BigSurfPower's boost. Nothing is written while BigSurfPower has no link (no bsp-link=1).
void publishLink() {
    bsp::Link *l = __atomic_load_n(&powerLinkBlock, __ATOMIC_ACQUIRE);
    if (!l) {
        l = powerLinkLookup();
        if (l) __atomic_store_n(&powerLinkBlock, l, __ATOMIC_RELEASE);
    }
    if (!l) return;
    const bss::CpuMask m = bss::linkInteractiveCpus(bss::Enable(__atomic_load_n(&enableState, __ATOMIC_RELAXED)),
                                                    channel.published);
    __atomic_store_n(&l->interactiveCpus, m, __ATOMIC_RELAXED);
}

void timebase(uint32_t &numer, uint32_t &denom) {
    mach_timebase_info_data_t tb {};
    clock_timebase_info(&tb);
    numer = tb.numer;
    denom = tb.denom;
}

// Resolves kernel_task once via kernproc (pid 0) so base_pri <= 47 kernel threads pass through alongside PerfKernel.
// Under `lock`, after profileOK is set.
void ensureKernelTask() {
    if (channel.kernelTask) return;
    if (proc_t p = proc_find(0)) {
        channel.kernelTask = reinterpret_cast<uint64_t>(reinterpret_cast<ProcTask>(symbols[contract::ProcTask])(p));
        proc_rele(p);
    }
    if (channel.kernelTask && channel.published && !channel.published->kernelTask &&
        channel.published->source == bss::SnapshotSource::Builtin) {
        bss::Topology topology {};
        if (policyTopology(topology)) {
            uint32_t numer, denom;
            timebase(numer, denom);
            Sync sync;
            channel.builtin(topology, uint8_t(lastLayout.layout), numer, denom, sync);
        }
    }
}

// Under `lock`: the built-in balanced snapshot when nothing is published yet, and lazy Link resolution if
// BigSurfPower::linkStart ran after patcherLoaded.
bool ensurePublished(bss::Topology &topology) {
    if (!policyTopology(topology)) return false;
    ensureKernelTask();
    if (!channel.published) {
        uint32_t numer, denom;
        timebase(numer, denom);
        Sync sync;
        channel.builtin(topology, uint8_t(lastLayout.layout), numer, denom, sync);
        publishLink();
    } else if (!__atomic_load_n(&powerLinkBlock, __ATOMIC_RELAXED)) {
        publishLink();
    }
    return true;
}

void fillReport(bss::PolicyReport &r) {
    r = {};
    if (channel.published) bss::report(r, *channel.published);
    r.version = bss::PolicyReportVersion;
    r.lastError = channel.lastError;
    r.acting = r.enabled && __atomic_load_n(&enableState, __ATOMIC_RELAXED) == uint8_t(bss::Enable::Enforce);
    r.publications = channel.publications;
    r.rejections = channel.rejections;
}

// User client selector 0 (the daemon). Thread context.
IOReturn publishFromDaemon(const void *data, size_t length, bss::PolicyReport &r) {
    if (!profileOK) return kIOReturnNotReady;
    IOLockLock(lock);
    bss::Topology topology {};
    const bool layoutOK = ensurePublished(topology);
    bzero(&input, sizeof(input));
    memcpy(&input, data, length < sizeof(input) ? length : sizeof(input));
    if (layoutOK) {
        uint32_t numer, denom;
        timebase(numer, denom);
        ProcResolver resolve;
        Sync sync;
        channel.daemon(input, length, topology, uint8_t(lastLayout.layout), numer, denom, resolve, sync);
        publishLink();
    } else {
        channel.lastError = bss::InputError::Topology;
        ++channel.rejections;
    }
    fillReport(r);
    IOLockUnlock(lock);
    return kIOReturnSuccess;
}

void daemonClosed() {
    if (!lock) return;
    IOLockLock(lock);
    daemonOpen = false;
    bss::Topology topology {};
    if (profileOK && policyTopology(topology)) {
        uint32_t numer, denom;
        timebase(numer, denom);
        Sync sync;
        if (channel.daemonGone(topology, uint8_t(lastLayout.layout), numer, denom, sync)) {
            IOLog("BigSurfSched: daemon gone; built-in balanced table published\n");
            publishLink();
        }
    }
    IOLockUnlock(lock);
}

int policySysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    if (!profileOK) return ENODEV;
    IOLockLock(lock);
    bss::Topology topology {};
    ensurePublished(topology);
    bss::PolicyReport r;
    fillReport(r);
    IOLockUnlock(lock);
    return SYSCTL_OUT(req, &r, sizeof(r));
}

// ---- Boot guard record in NVRAM (Guard.hpp) ----
IORegistryEntry *options() { return IORegistryEntry::fromPath("/options", gIODTPlane); }

bool guardRead(bss::GuardRecord &out) {
    IORegistryEntry *e = options();
    if (!e) return false;
    OSObject *v = e->copyProperty(GuardKey);
    bool ok = false;
    if (OSData *d = OSDynamicCast(OSData, v))
        ok = bss::parseGuard(static_cast<const char *>(d->getBytesNoCopy()), d->getLength(), out);
    else if (OSString *t = OSDynamicCast(OSString, v))
        ok = bss::parseGuard(t->getCStringNoCopy(), t->getLength(), out);
    if (v) v->release();
    e->release();
    return ok;
}

// Committed at once through IODTNVRAM's force-sync key, as kexts/BigSurfXe/glue/xnu/service/ServiceNvram.cpp
// does (the plain sync key is rate-limited to one commit per 15 min).
bool guardWrite(const bss::GuardRecord &r) {
    IORegistryEntry *e = options();
    if (!e) return false;
    char text[bss::GuardRecordMax];
    const size_t n = bss::formatGuard(text, r);
    OSData *d = OSData::withBytes(text, unsigned(n));
    bool ok = d && e->setProperty(GuardKey, d);
    if (d) d->release();
    if (OSString *v = OSString::withCString("IONVRAM-FORCESYNCNOW-PROPERTY")) {
        e->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", v);
        v->release();
    }
    e->release();
    if (ok) guardNow = r;
    else guardWriteFailed = true;
    return ok;
}

void setEnableLocked(int requested);
uint32_t powerWakeGeneration() {
    auto *root = IORegistryEntry::getRegistryRoot();
    auto *value = root ? root->copyProperty(bsp::s0ix::RuntimeWake) : nullptr;
    auto *number = OSDynamicCast(OSNumber, value);
    const uint32_t generation = number ? number->unsigned32BitValue() : 0;
    if (value) value->release();
    return generation;
}

void scheduleS0ixRestore() {
    uint64_t deadline = 0;
    clock_interval_to_deadline(100, 1000000, &deadline);
    thread_call_enter_delayed(s0ixWakeCall, deadline);
}

void restoreS0ixEnable(void *, void *) {
    IOLockLock(lock);
    if (s0ixRestoring) {
        setEnableLocked(s0ixSavedEnable);
        // Priority wake interests can run in either order. The watchdog uses the same wake
        // notifications, and may still be asleep when this restore first checks its usual gate.
        if (lastEnable == bss::EnableResult::WatchdogNotArmed && ++s0ixWakeAttempts < 20)
            scheduleS0ixRestore();
        else
            s0ixRestoring = s0ixSleepPending = false;
    }
    IOLockUnlock(lock);
}

IOReturn powerChanged(void *, void *, UInt32 message, IOService *, void *, vm_size_t) {
    switch (message) {
    case kIOMessageSystemWillPowerOff:
    case kIOMessageSystemWillRestart:
        IOLockLock(lock);
        if (guardManaged) guardWrite(bss::atShutdown(textRouted, guardNow.streak));
        IOLockUnlock(lock);
        break;
    case kIOMessageSystemWillSleep:
        if (s0ixWakeCall) {
            IOLockLock(lock);
            const auto previous = __atomic_exchange_n(&enableState, uint8_t(bss::Enable::Off), __ATOMIC_SEQ_CST);
            if (!s0ixSleepPending || s0ixRestoring) {
                if (!s0ixSleepPending) s0ixSavedEnable = previous;
                s0ixSleepPending = true;
                s0ixRestoring = false;
                s0ixPreviousWake = powerWakeGeneration();
                thread_call_cancel(s0ixWakeCall);
            }
            IOLockUnlock(lock);
        } else {
            __atomic_store_n(&enableState, uint8_t(bss::Enable::Off), __ATOMIC_RELAXED);
        }
        if (bsp::Link *l = __atomic_load_n(&powerLinkBlock, __ATOMIC_RELAXED)) __atomic_store_n(&l->interactiveCpus, 0, __ATOMIC_RELAXED);
        break;
    case kIOMessageSystemWillNotSleep:
    case kIOMessageSystemHasPoweredOn:
        if (s0ixWakeCall) {
            IOLockLock(lock);
            if (s0ixSleepPending && !s0ixRestoring) {
                const auto generation = powerWakeGeneration();
                if (message == kIOMessageSystemWillNotSleep || (generation && generation != s0ixPreviousWake)) {
                    s0ixRestoring = true;
                    s0ixWakeAttempts = 0;
                    scheduleS0ixRestore();
                } else {
                    s0ixSleepPending = false;
                }
            }
            IOLockUnlock(lock);
        }
        break;
    default: break;
    }
    return kIOReturnSuccess;
}

// The root domain may not exist at patcher-load (registerPrioritySleepWakeInterest dereferences it), so
// every thread-context entry point retries. Under `lock`.
void registerPower() {
    if (!powerNotifier && (guardManaged || s0ixWakeCall) && IOService::getPMRootDomain())
        powerNotifier = registerPrioritySleepWakeInterest(powerChanged, nullptr);
}

// Kernel-facing scheduler hook accessors and entry points.
struct Kern {
    unsigned cpu() {
        uint32_t c;
        asm volatile("movl %%gs:%c1, %0" : "=r"(c) : "i"(bss::abi::CpuNumberGs));
        return c;
    }
    bss::HookCpu *block(unsigned c) { return &hookCpus[c]; }
    bss::Enable enable() { return bss::Enable(__atomic_load_n(&enableState, __ATOMIC_RELAXED)); }
    const bss::PolicySnapshot *snapshot() { return __atomic_load_n(&channel.published, __ATOMIC_ACQUIRE); }
    const bss::HookLayout &layout() { return hookLayout; }
    uint64_t orig(uint64_t pset, uint64_t hint, uint64_t thread) { return reinterpret_cast<ChooseFn>(origChoose)(pset, hint, thread); }
    uint64_t origChooseThread(uint64_t processor, int pri) {
        return reinterpret_cast<ChooseThreadFn>(origDequeue)(processor, pri);
    }
    bool urgent(int16_t pri) {
        const uint64_t *map = reinterpret_cast<const uint64_t *>(symbols[contract::PreemptPri]);
        return (map[unsigned(pri) / 64] >> (unsigned(pri) % 64)) & 1;
    }
    uint64_t dequeueBound(uint64_t processor) {
        // sched_dualq_choose_thread calls run_queue_dequeue(rq, SCHED_HEADQ) with the pset locked.
        return reinterpret_cast<DequeueFn>(symbols[contract::RunQueueDequeue])(processor + bss::abi::processor::BoundRunq, 2);
    }
    void mustIdle(uint64_t processor) {
        *reinterpret_cast<volatile uint8_t *>(processor + bss::abi::processor::MustIdle) = 1;
    }
    bool origAvoid(uint64_t processor, uint64_t thread, uint32_t reason) {
        return reinterpret_cast<AvoidFn>(::origAvoid)(processor, thread, reason);
    }
    bool origBalance(uint64_t processor, uint64_t pset) { return reinterpret_cast<BalanceFn>(::origBalance)(processor, pset); }
    void ast(uint64_t processor) { reinterpret_cast<AstCheck>(symbols[contract::CauseAstCheck])(reinterpret_cast<void *>(processor)); }
    template <class T> T load(uint64_t address) { return *reinterpret_cast<const volatile T *>(address); }
    uint8_t perfClass(uint64_t thread) {
        return uint8_t(reinterpret_cast<PerfClass>(symbols[contract::PerfClass])(reinterpret_cast<void *>(thread)));
    }
    uint64_t task(uint64_t thread) {
        return reinterpret_cast<uint64_t>(reinterpret_cast<ThreadTask>(symbols[contract::GetThreadTask])(reinterpret_cast<void *>(thread)));
    }
    uint64_t now() { return mach_absolute_time(); }
    uint64_t ticks() {
        uint32_t lo, hi;
        asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
        return uint64_t(hi) << 32 | lo;
    }
    uint32_t traceMask() { return (1u << __atomic_load_n(&traceShift, __ATOMIC_RELAXED)) - 1; }
    // pset_lock/pset_unlock (osfmk/kern/processor.h:658-659): the ticket lock at pset+0x100; the group argument
    // of lck_ticket_lock is unused (lock_ticket.c:709; the KC body overwrites %rsi at ffffff8000374315).
    void lock(uint64_t pset) {
        reinterpret_cast<TicketLock>(symbols[contract::LckTicketLock])(reinterpret_cast<void *>(pset + bss::abi::pset::SchedLock), nullptr);
    }
    void unlock(uint64_t pset) {
        reinterpret_cast<TicketUnlock>(symbols[contract::LckTicketUnlock])(reinterpret_cast<void *>(pset + bss::abi::pset::SchedLock));
    }
    // The count first, then the state: an enable request that stores enforce reads the count after its own
    // store (enableSysctl), so one of the two sees the other.
    // #698. The bind switch and the bound_processor store (Hook.hpp bindChosen, hookOffCore). XNU stores the field
    // with a plain move under the thread lock (thread_bind_internal, sched_prim.c:1938); one aligned 8-byte store.
    bool bindOn() { return __atomic_load_n(&bindArmed, __ATOMIC_RELAXED) != 0; }
    void storeBound(uint64_t thread, uint64_t processor) {
        __atomic_store_n(reinterpret_cast<uint64_t *>(thread + bss::abi::thread::BoundProcessor), processor, __ATOMIC_RELAXED);
    }
    // Dark-standby peer flag published by BigSurfPower; one pointer load + one byte load with interrupts off (#1041).
    const bsp::Link *powerLink() { return __atomic_load_n(&powerLinkBlock, __ATOMIC_ACQUIRE); }
    bool standby() { return bsp::linkStandby(__atomic_load_n(&powerLinkBlock, __ATOMIC_ACQUIRE)); }
    void selfOff(bss::Violation v) {
        __atomic_store_n(&lastViolation, uint8_t(v), __ATOMIC_RELAXED);
        __atomic_fetch_add(&violations, 1, __ATOMIC_SEQ_CST);
        __atomic_store_n(&enableState, uint8_t(bss::Enable::Off), __ATOMIC_SEQ_CST);
        // Stock places Interactive wake-ups from here on: the link says "unknown" (one byte store, no lock).
        if (bsp::Link *l = __atomic_load_n(&powerLinkBlock, __ATOMIC_RELAXED)) __atomic_store_n(&l->interactiveCpus, 0, __ATOMIC_RELAXED);
    }
};

// processor_t choose_processor_smt(processor_set_t pset, processor_t hint, thread_t thread), called by
// thread_setrun with the thread and pset locked and interrupts off (2.1).
uint64_t chooseProcessorWrapper(uint64_t pset, uint64_t hint, uint64_t thread) {
    Kern k;
    return bss::hookChoose(k, pset, hint, thread);
}

// void pmThreadGoingOffCore(thread_t old_thread, boolean_t thread_terminating, uint64_t last_dispatch,
// boolean_t thread_runnable) (pmCPU.h:81), called by thread_dispatch with the thread locked, interrupts off (#698),
// through BigSurfPower's entry, which forwards it here (#746).
void offCoreClient(uint64_t thread, int terminating, uint64_t, int) {
    Kern k;
    bss::hookOffCore(k, thread, terminating != 0);
}

bsp::offcore::Block *powerOffCoreLookup();
// #698/#746: register the off-core callout with BigSurfPower, under `lock`, at a transition to enforce. BigSurfPower
// alone writes pmThreadGoingOffCore; the registration is one compare-exchange in its block, refused unless its
// entry is already in the registered table (OffCore.hpp registerClient). bindArmed is set after it: H1 binds only
// once the callout is reached.
void armBind() {
    if (__atomic_load_n(&bindArmed, __ATOMIC_RELAXED)) return;
    if (bindRequested && !offCoreBlock) offCoreBlock = powerOffCoreLookup();
    bindArm = bss::armBindClient(bindRequested, offCoreBlock, &offCoreClient);
    if (bindArm != bss::BindArm::Armed) return;
    __atomic_store_n(&bindArmed, uint8_t(1), __ATOMIC_RELEASE);
    IOLog("BigSurfSched: bind on, off-core callout registered with BigSurfPower\n");
}

// bool sched_dualq_thread_avoid_processor(processor_t, thread_t, ast_t): pset locked, interrupts off (2.4).
bool avoidProcessorWrapper(uint64_t processor, uint64_t thread, uint32_t reason) {
    Kern k;
    return bss::hookAvoid(k, processor, thread, reason);
}

// bool sched_SMT_balance(processor_t, processor_set_t): cpset locked on entry, unlocked on return (2.4).
bool smtBalanceWrapper(uint64_t processor, uint64_t pset) {
    Kern k;
    return bss::hookBalance(k, processor, pset);
}

// In 25G241 the dualq selector reads only processor and priority. thread_select
// owns the current CPU and its pset lock across this nonblocking call.
uint64_t chooseThreadWrapper(uint64_t processor, int priority) {
    Kern k;
    return bss::hookChooseThread(k, processor, priority);
}

// The pinned MacKernelSDK's sysctl.h predates OID_MUTABLE_ANCHOR; xnu-12377 defines it as INT_MIN.
static_assert(bss::SysctlMutableAnchor == INT_MIN && bss::SysctlTypeMask == CTLTYPE &&
              bss::SysctlTypeNode == CTLTYPE_NODE && bss::SysctlTypeString == CTLTYPE_STRING, "sysctl constants");

// sysctl__kern_children is a BSDKernel KPI symbol; see watchdogState in Control.hpp.
bss::WatchdogState watchdogCheck() {
    return bss::watchdogState<sysctl_oid_list, sysctl_req>(&sysctl__kern_children);
}
static_assert(bss::SysctlTypeOpaque == CTLTYPE_OPAQUE, "sysctl constants");
bsp::Link *powerLinkLookup() { return bss::powerLink<sysctl_oid_list, sysctl_req>(&sysctl__kern_children); }
bsp::offcore::Block *powerOffCoreLookup() { return bss::powerOffCore<sysctl_oid_list, sysctl_req>(&sysctl__kern_children); }

bool allocateBlocks() {
    hookCpus = static_cast<bss::HookCpu *>(IOMallocAligned(sizeof(bss::HookCpu) * bss::PolicyCPUs, 64));
    rings = static_cast<bss::TraceRing *>(IOMalloc(sizeof(bss::TraceRing) * bss::PolicyCPUs));
    if (!hookCpus || !rings) {
        if (hookCpus) IOFreeAligned(hookCpus, sizeof(bss::HookCpu) * bss::PolicyCPUs);
        if (rings) IOFree(rings, sizeof(bss::TraceRing) * bss::PolicyCPUs);
        hookCpus = nullptr;
        rings = nullptr;
        return false;
    }
    bzero(hookCpus, sizeof(bss::HookCpu) * bss::PolicyCPUs);
    bzero(rings, sizeof(bss::TraceRing) * bss::PolicyCPUs);
    for (unsigned c = 0; c < bss::PolicyCPUs; ++c) hookCpus[c].ring = &rings[c];
    return true;
}

// Layout B as the probe left it in psets[]/cpuPtrs[] (classifyLayout said B).
void fillLayout() {
    for (unsigned i = 0; i < bss::MaxPsets; ++i) {
        if (!psets[i].address) continue;
        if (psets[i].cpuMask == lastLayout.pMask) hookLayout.psetP = psets[i].address;
        if (psets[i].cpuMask == lastLayout.eMask) hookLayout.psetE = psets[i].address;
    }
    for (unsigned c = 0; c < bss::PolicyCPUs; ++c) hookLayout.processor[c] = cpuPtrs[c];
}

// Lilu's routeMultiple with the addresses the profile check verified: a request without a symbol name keeps its
// `from` (kern_patcher.cpp routeMultipleInternal), so nothing is solved again on a retry after the patcher-load
// callback. One call for the scheduler targets in Control.hpp order.
bss::RouteSet route() {
    KernelPatcher::RouteRequest requests[bss::RouteTargets] = {
        {nullptr, chooseProcessorWrapper, origChoose},
        {nullptr, avoidProcessorWrapper, origAvoid},
        {nullptr, smtBalanceWrapper, origBalance},
        {nullptr, chooseThreadWrapper, origDequeue},
    };
    const unsigned target[bss::RouteTargets] = {contract::ChooseProcessor, contract::AvoidProcessor, contract::SMTBalance, contract::ChooseThread};
    for (unsigned i = 0; i < bss::RouteTargets; ++i) requests[i].from = symbols[target[i]];
    const bool ok = kernelPatcher->routeMultiple(KernelPatcher::KernelID, requests, bss::RouteTargets);
    kernelPatcher->clearError();
    const uint64_t trampoline[bss::RouteTargets] = {origChoose, origAvoid, origBalance, origDequeue};
    uint8_t head[bss::RouteTargets][2] = {};
    for (unsigned i = 0; i < bss::RouteTargets; ++i) readKernel(symbols[target[i]], head[i], sizeof(head[i]));
    return bss::routeSet(ok, trampoline, head);
}

void installRetry(thread_call_param_t, thread_call_param_t);

// Once per boot, under `lock`: the decision of Control.hpp, then the guard write, then the route.
void tryInstall() {
    bss::Topology topology {};
    const bool layoutOK = ensurePublished(topology);
    bss::GuardRecord record {};
    const bool found = guardRead(record);
    const bss::InstallPlan plan =
        bss::planInstall({argument.mode, profileOK, layoutOK && lastLayout.layout == bss::Layout::B, found, record});
    // The record lives in NVRAM, which IODTNVRAM fills when its controller registers; that may follow the
    // patcher-load callback. Ten tries, one second apart.
    if (plan.verdict == bss::Install::GuardAbsent && installTries < 10 && installCall) {
        ++installTries;
        uint64_t deadline = 0;
        clock_interval_to_deadline(1, kSecondScale, &deadline);
        thread_call_enter_delayed(installCall, deadline);
        return;
    }
    installDone = true;
    installVerdict = plan.verdict;
    guardFound = found;
    guardManaged = plan.verdict == bss::Install::Route || plan.verdict == bss::Install::GuardStock ||
                   plan.verdict == bss::Install::GuardHeld;
    guardBoot = guardNow = record;
    if (plan.write && !guardWrite(plan.record) && plan.verdict == bss::Install::Route) {
        installNote = "guard record could not be written";
        registerPower();
        return;   // never route without the routed record
    }
    if (plan.verdict == bss::Install::Route) {
        if (!allocateBlocks()) {
            installNote = "per-CPU block allocation failed";
            guardWrite(bss::afterFailedRoute(plan.record.streak));
        } else {
            fillLayout();
            routeTried = true;
            routeVerdict = route();
            textRouted = routeVerdict.textChanged;
            if (routeVerdict.installed) __atomic_store_n(&routed, true, __ATOMIC_RELEASE);
            // A partial route keeps the routed record: some kernel text now jumps to this kext.
            else if (!textRouted) guardWrite(bss::afterFailedRoute(plan.record.streak));
        }
    }
    registerPower();
}

void installRetry(thread_call_param_t, thread_call_param_t) {
    IOLockLock(lock);
    if (!installDone) tryInstall();
    IOLockUnlock(lock);
}

const char *installText(char *out, size_t size) {
    if (!profileOK) {
        snprintf(out, size, "route=not-installed (%s)", bss::installName(bss::Install::Profile));
    } else if (!installDone) {
        snprintf(out, size, "route=pending (guard record not readable yet, try %u/10)", installTries);
    } else if (installVerdict != bss::Install::Route) {
        snprintf(out, size, "route=not-installed (%s)", bss::installName(installVerdict));
    } else if (!routeTried) {
        snprintf(out, size, "route=not-installed (%s)", installNote ? installNote : "?");
    } else if (routeVerdict.installed) {
        snprintf(out, size, "route=installed (H1 H2 H3)");
    } else {
        const unsigned f = bss::firstFailed(routeVerdict);
        snprintf(out, size, "route=not-installed: %s: %s%s", bss::routeTargetName(f),
                 f < bss::RouteTargets ? bss::routeName(routeVerdict.each[f]) : "Lilu refused the set",
                 routeVerdict.textChanged ? " (other targets routed, passing through)" : "");
    }
    return out;
}

// Runs on a thread that may sleep, under the policy lock. BigSurfPower owns
// the hardware and samples it once a second. Sampling its retained property
// every 500 ms leaves margin for the two-second placement deadline.
void refreshHfiLocked() {
    if (!__atomic_load_n(&powerLinkBlock, __ATOMIC_ACQUIRE)) publishLink();
    auto *root = IORegistryEntry::getRegistryRoot();
    OSObject *value = root ? root->copyProperty("BigSurfPowerHFI") : nullptr;
    OSString *property = OSDynamicCast(OSString, value);
    channel.feedback(bss::hfiFromRegistry(property ? property->getCStringNoCopy() : nullptr));
    if (value) value->release();
    uint64_t deadline;
    clock_interval_to_deadline(500, 1000000, &deadline);
    thread_call_enter_delayed(hfiCall, deadline);
}

// Only active H1 hooks need refreshed scores. A queued call can outlive a
// self-off or a sleep transition, which also clear enableState.
void hfiTick(void *, void *) {
    IOLockLock(lock);
    if (__atomic_load_n(&enableState, __ATOMIC_RELAXED) != uint8_t(bss::Enable::Off)) refreshHfiLocked();
    IOLockUnlock(lock);
}

void setEnableLocked(int requested) {
    ensureKernelTask();
    struct {
        bss::WatchdogState state;
        bool operator()() { state = watchdogCheck(); return state == bss::WatchdogState::Armed; }
    } armed {bss::WatchdogState::Armed};
    bss::Enable next = bss::Enable::Off;
    const bss::Enable current = bss::Enable(__atomic_load_n(&enableState, __ATOMIC_RELAXED));
    const bool installed = __atomic_load_n(&routed, __ATOMIC_ACQUIRE) && channel.published;
    bss::EnforceGate gate {0, 0, __atomic_load_n(&violations, __ATOMIC_SEQ_CST)};
    if (installed)
        for (unsigned c = 0; c < bss::PolicyCPUs; ++c) {
            gate.shadowDecisions += hookCpus[c].decisions[bss::InShadow];
            gate.shadowErrors += hookCpus[c].shadowErrors;
        }
    lastEnable = bss::decideEnable(current, requested, installed, gate, armed, next);
    lastWatchdog = armed.state;
    if (lastEnable == bss::EnableResult::Ok) {
        if (hfiCall && current == bss::Enable::Off && next != bss::Enable::Off) refreshHfiLocked();
        __atomic_store_n(&enableState, uint8_t(next), __ATOMIC_SEQ_CST);
        // A hook that counted a violation meanwhile stored off before or after this store; if before, undo ours.
        if (next == bss::Enable::Enforce && __atomic_load_n(&violations, __ATOMIC_SEQ_CST)) {
            __atomic_store_n(&enableState, uint8_t(bss::Enable::Off), __ATOMIC_SEQ_CST);
            lastEnable = bss::EnableResult::SelfOff;
        } else {
            IOLog("BigSurfSched: enable %s -> %s\n", bss::enableName(current), bss::enableName(next));
            if (next == bss::Enable::Enforce && bindRequested) armBind();
        }
        publishLink();
    } else if (!__atomic_load_n(&powerLinkBlock, __ATOMIC_RELAXED)) {
        publishLink();
    }
}

int enableSysctl SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(&enableState, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof(value));
    if (error || !req->newptr) return error;
    if (!root()) return EPERM;
    int requested = 0;
    error = SYSCTL_IN(req, &requested, sizeof(requested));
    if (error) return error;
    IOLockLock(lock);
    if (s0ixSleepPending) {
        IOLockUnlock(lock);
        return EBUSY;
    }
    setEnableLocked(requested);
    registerPower();
    const bss::EnableResult r = lastEnable;
    IOLockUnlock(lock);
    switch (r) {
    case bss::EnableResult::Ok:
    case bss::EnableResult::Unchanged: return 0;
    case bss::EnableResult::Invalid: return EINVAL;
    case bss::EnableResult::NotInstalled: return ENODEV;
    case bss::EnableResult::WatchdogNotArmed: return EBUSY;
    case bss::EnableResult::NoShadow:
    case bss::EnableResult::ShadowErrors:
    case bss::EnableResult::SelfOff: return EPERM;
    }
    return EINVAL;
}

int statsSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    static bss::HookStats s;   // kept off the kernel stack; under `lock`
    IOLockLock(lock);
    bzero(&s, sizeof(s));
    s.version = bss::HookStatsVersion;
    s.installed = __atomic_load_n(&routed, __ATOMIC_ACQUIRE);
    s.enable = __atomic_load_n(&enableState, __ATOMIC_RELAXED);
    s.violations = __atomic_load_n(&violations, __ATOMIC_SEQ_CST);
    s.lastViolation = __atomic_load_n(&lastViolation, __ATOMIC_RELAXED);
    s.traceShift = __atomic_load_n(&traceShift, __ATOMIC_RELAXED);
    Kern k;
    s.tscTicks = k.ticks() - tscAtLoad;
    s.tscNs = nowNs() - nsAtLoad;
    if (s.installed) bss::sumStats(s, hookCpus, bss::PolicyCPUs);
    const int error = SYSCTL_OUT(req, &s, sizeof(s));
    IOLockUnlock(lock);
    return error;
}

int traceSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    if (!__atomic_load_n(&routed, __ATOMIC_ACQUIRE)) return ENODEV;
    bss::TraceRequest q {};
    if (!req->newptr || req->newlen != sizeof(q)) return EINVAL;
    int error = SYSCTL_IN(req, &q, sizeof(q));
    if (error) return error;
    if (q.cpu >= bss::PolicyCPUs) return EINVAL;
    IOLockLock(lock);
    traceDump.version = bss::TraceDumpVersion;
    traceDump.cpu = q.cpu;
    bss::dumpRing(*hookCpus[q.cpu].ring, q.since, traceCopy, traceDump);
    const size_t size = offsetof(bss::TraceDump, record) + size_t(traceDump.end - traceDump.first) * sizeof(bss::TraceRecord);
    error = SYSCTL_OUT(req, &traceDump, size);
    IOLockUnlock(lock);
    return error;
}

int traceShiftSysctl SYSCTL_HANDLER_ARGS {
    int value = __atomic_load_n(&traceShift, __ATOMIC_RELAXED);
    int error = SYSCTL_OUT(req, &value, sizeof(value));
    if (error || !req->newptr) return error;
    if (!root()) return EPERM;
    error = SYSCTL_IN(req, &value, sizeof(value));
    if (error) return error;
    if (value < 0 || value > 10) return EINVAL;
    __atomic_store_n(&traceShift, uint8_t(value), __ATOMIC_RELAXED);
    return 0;
}

const char *guardText(char *out, size_t size) {
    char boot[bss::GuardRecordMax], now[bss::GuardRecordMax];
    bss::formatGuard(boot, guardBoot);
    bss::formatGuard(now, guardNow);
    if (!installDone) snprintf(out, size, "guard=pending");
    else if (!guardFound) snprintf(out, size, "guard=absent (bigsurf-sched guard reset writes clean:0)");
    else if (!guardManaged) snprintf(out, size, "guard=untouched (%s) record=%s", bss::installName(installVerdict), boot);
    else
        snprintf(out, size, "guard=%s at-boot=%s now=%s%s shutdown-notification=%s", bss::guardName(bss::guardAtBoot(guardBoot).verdict),
                 boot, now, guardWriteFailed ? " (a write failed)" : "", powerNotifier ? "registered" : "not registered");
    return out;
}

int guardSysctl SYSCTL_HANDLER_ARGS {
    char text[200];
    IOLockLock(lock);
    registerPower();
    guardText(text, sizeof(text));
    IOLockUnlock(lock);
    int error = SYSCTL_OUT(req, text, strlen(text) + 1);
    if (error || !req->newptr) return error;
    if (!root()) return EPERM;
    char word[8] = {};
    if (req->newlen == 0 || req->newlen >= sizeof(word)) return EINVAL;
    error = SYSCTL_IN(req, word, req->newlen);
    if (error) return error;
    if (strcmp(word, "reset")) return EINVAL;
    IOLockLock(lock);
    // Takes effect at the next boot; this boot's route state does not change.
    const bool ok = guardWrite({false, 0});
    if (ok) IOLog("BigSurfSched: guard reset to clean:0 by the owner\n");
    IOLockUnlock(lock);
    return ok ? 0 : EIO;
}

int statusSysctl SYSCTL_HANDLER_ARGS {
    char text[1536], mismatch[160], policy[160], install[160], guard[200], selfoff[96], f3[400] = {}, bind[320] = {};
    IOLockLock(lock);
    registerPower();
    const bss::PolicySnapshot *p = channel.published;
    if (p)
        snprintf(policy, sizeof(policy), "policy=%s gen=%u mode=%s overrides=%u publications=%u rejections=%u daemon=%s acting=%s",
                 p->source == bss::SnapshotSource::Daemon ? "daemon" : "builtin", p->generation, bss::modeName(p->mode),
                 p->overrides, channel.publications, channel.rejections, daemonOpen ? "connected" : "none",
                 p->enabled && __atomic_load_n(&enableState, __ATOMIC_RELAXED) == uint8_t(bss::Enable::Enforce) ? "yes" : "no");
    else
        snprintf(policy, sizeof(policy), "policy=none daemon=%s", daemonOpen ? "connected" : "none");
    installText(install, sizeof(install));
    guardText(guard, sizeof(guard));
    const char *dequeue = routeVerdict.installed ? " dequeue=installed" : "";
    const bss::EnableResult last = lastEnable;
    const bss::WatchdogState watchdogSeen = lastWatchdog;
    // #39 F3, printed only when one of its switches is in use.
    if (!__atomic_load_n(&powerLinkBlock, __ATOMIC_RELAXED)) publishLink();
    bsp::Link *const peerLink = __atomic_load_n(&powerLinkBlock, __ATOMIC_ACQUIRE);
    if (channel.prevCore || channel.aboveUI || peerLink) {
        char link[16] = "none";
        if (peerLink) snprintf(link, sizeof(link), "0x%02x", unsigned(__atomic_load_n(&peerLink->interactiveCpus, __ATOMIC_RELAXED)));
        bss::CpuMask hfi = 0;
        const bss::Knobs knobs = p ? bss::placementKnobs(*p, peerLink, &hfi) : bss::Knobs {};
        Text detail {f3, sizeof(f3), 0};
        detail.add(" prev=%s aboveui=%s link=%s hfi_unusable=%#x parked=%#x hfi_excluded=%#x hfi_column=%s",
                 channel.prevCore ? "on" : "off", channel.aboveUI ? "on" : "off", link,
                 hfi, knobs.parked, knobs.excluded, !knobs.order ? "none" : p->mode == bss::PolicyMode::Saver ? "eff" : "perf");
        if (knobs.order) {
            uint64_t ranked = 0, excludedPicks = 0;
            for (unsigned c = 0; c < bss::PolicyCPUs; ++c) {
                if (hookCpus) {
                    ranked += __atomic_load_n(&hookCpus[c].hfiRanked, __ATOMIC_RELAXED);
                    excludedPicks += __atomic_load_n(&hookCpus[c].hfiExcludedPicks, __ATOMIC_RELAXED);
                }
                detail.add(" cpu%u=%u/%u", c, channel.hfi.perf[c], channel.hfi.eff[c]);
            }
            detail.add(" hfi_ranked=%llu hfi_excluded_picks=%llu", ranked, excludedPicks);
        }
    }
    // #698, printed only with bigsurf-sched-bind=1. outlived must stay 0; binds = clears + dropped + outlived +
    // pending at any reading.
    if (bindRequested) {
        bss::BindStats b {};
        if (hookCpus) bss::sumBind(b, hookCpus, bss::PolicyCPUs);
        const unsigned long long cleared = b.clears[bss::ClearEnforce] + b.clears[bss::ClearSteppedDown] + b.clears[bss::ClearTerminate];
        snprintf(bind, sizeof(bind),
                 " bind=%s binds=%llu clears=%llu (enforce=%llu stepped-down=%llu terminate=%llu) dropped=%llu outlived=%llu "
                 "pending=%u skip-busy=%llu skip-full=%llu",
                 bss::bindArmName(bindArm),
                 (unsigned long long)b.binds, cleared, (unsigned long long)b.clears[bss::ClearEnforce],
                 (unsigned long long)b.clears[bss::ClearSteppedDown], (unsigned long long)b.clears[bss::ClearTerminate],
                 (unsigned long long)b.dropped, (unsigned long long)b.outlived, b.pending,
                 (unsigned long long)b.skip[bss::BindSkipBusy], (unsigned long long)b.skip[bss::BindSkipFull]);
    }
    IOLockUnlock(lock);
    const char *profile = !patcherSeen ? "patcher-load callback has not run"
                          : profileOK  ? "profile=ok"
                                       : mismatchText(mismatch, sizeof(mismatch));
    const char *mode = argument.mode == bss::Mode::Hook ? "hook" : "observe";
    const uint64_t v = __atomic_load_n(&violations, __ATOMIC_SEQ_CST);
    snprintf(selfoff, sizeof(selfoff), "self-off=%llu%s%s%s", (unsigned long long)v, v ? " (" : "",
             v ? bss::violationName(bss::Violation(__atomic_load_n(&lastViolation, __ATOMIC_RELAXED))) : "", v ? ")" : "");
    snprintf(text, sizeof(text),
             "build=%s mode=%s%s stage=5 %s patcher-load: cpu=%d processor_avail_count=%d real_ncpus=%u at %llu ms "
             "layout=%s %s enable=%s (last request: %s%s) %s %s %s%s%s%s",
             BSS_BUILD_ID, mode, argument.invalid ? "(invalid boot-arg)" : "", profile, loadCPU, loadAvail, loadNcpus,
             loadNs / 1000000, bss::layoutName(lastLayout.layout), install,
             bss::enableName(bss::Enable(__atomic_load_n(&enableState, __ATOMIC_RELAXED))), bss::enableResultName(last),
             last == bss::EnableResult::WatchdogNotArmed ? bss::watchdogStateText(watchdogSeen) : "", selfoff, guard, policy, dequeue, f3, bind);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
}  // namespace

SYSCTL_NODE(_kern, OID_AUTO, bigsurf_sched, CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, "BigSurf P/E thread placement (#116), stage 5");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, statusSysctl, "A",
            "mode, profile verdict, patcher-load values, route, enable, guard, policy");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, enable, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            enableSysctl, "I", "0 off, 1 shadow, 2 enforce; root to write");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, stats, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, statsSysctl, "S",
            "root: bss::HookStats");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, trace_shift, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            traceShiftSysctl, "I", "the trace keeps 1 decision in 2^n (0..10); root to write");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, trace, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, traceSysctl, "S",
            "root: write bss::TraceRequest, read bss::TraceDump");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, guard, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            guardSysctl, "A", "boot guard record and verdict; root writes \"reset\" to store clean:0");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, probe, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, probeSysctl, "A",
            "root: stage-0 values 0.1-0.5, 0.9, 0.10");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, thread, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            threadSysctl, "S", "root: write a thread port name, read bss::ThreadRecord");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, snapshot, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, snapshotSysctl, "S",
            "root: bss::Snapshot");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, energy, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, energySysctl, "A",
            "root: package and domain RAPL energy MSRs");
SYSCTL_PROC(_kern_bigsurf_sched, OID_AUTO, policy, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, policySysctl, "S",
            "root: bss::PolicyReport of the published snapshot");

namespace {
struct KernelMemory {
    bool equal(uint64_t address, const uint8_t *expected, size_t length) {
        return memcmp(reinterpret_cast<const void *>(address), expected, length) == 0;
    }
};

void patcherLoaded(void *, KernelPatcher &patcher) {
    loadCPU = cpu_number();
    loadNs = nowNs();
    nsAtLoad = loadNs;
    tscAtLoad = Kern().ticks();
    for (unsigned i = 0; i < contract::TargetCount; ++i) {
        if (!contract::Targets[i].name) continue;
        symbols[i] = patcher.solveSymbol(KernelPatcher::KernelID, contract::Targets[i].name);
        patcher.clearError();
    }
    // Text and the UUID string sit at resolved symbol addresses of the running kernel, so they are mapped;
    // the unnamed targets are compared only after the UUID and the slide hold.
    KernelMemory memory;
    verdict = bss::verifyProfile(contract::KernelUUID, contract::KernelUUIDString, contract::Targets, contract::TargetCount,
                                 symbols, contract::Checks, contract::CheckCount, contract::CheckBytes, memory);
    for (unsigned i = 0; i < contract::TargetCount; ++i)
        if (!contract::Targets[i].name && verdict.result == bss::ProfileResult::Ok) symbols[i] = at(i);
    patcherSeen = true;
    if (verdict.result != bss::ProfileResult::Ok) {
        char text[160];
        status(mismatchText(text, sizeof(text)));
        return;
    }
    readKernel(at(contract::AvailCount), &loadAvail, 4);
    readKernel(at(contract::RealNcpus), &loadNcpus, 4);
    __atomic_store_n(&profileOK, true, __ATOMIC_RELEASE);
    kernelPatcher = &patcher;
    char text[320], install[160];
    IOLockLock(lock);
    tryInstall();
    installText(install, sizeof(install));
    IOLockUnlock(lock);
    snprintf(text, sizeof(text), "%s: profile ok; patcher-load cpu=%d processor_avail_count=%d real_ncpus=%u at %llu ms; %s",
             argument.mode == bss::Mode::Hook ? "hook" : "observe", loadCPU, loadAvail, loadNcpus, loadNs / 1000000, install);
    status(text);
}

void start() {
    char value[16] = {};
    const bool present = PE_parse_boot_arg_str("bigsurf-sched", value, sizeof(value));
    argument = bss::parseArgument(present ? value : nullptr);
    if (argument.mode == bss::Mode::Off) { status("disabled by bigsurf-sched=0"); return; }
    char s0ix[4] = {};
    const bool s0ixOn = PE_parse_boot_arg_str("bigsurf-s0ix", s0ix, sizeof(s0ix)) && s0ix[0] == '1' && !s0ix[1];
    // bigsurf-sched-prev=1: the previous-core preference for Interactive wake-ups (#39 F3, Policy.hpp
    // prevCandidate); any other value or none leaves it off.
    char prev[4] = {};
    if (PE_parse_boot_arg_str("bigsurf-sched-prev", prev, sizeof(prev)) && prev[0] == '1' && !prev[1]) channel.prevCore = 1;
    // bigsurf-sched-aboveui=1: fixed-priority ABOVEUI user threads (WindowServer's main thread) are INTERACTIVE
    // instead of PASS (Policy.hpp classify).
    char above[4] = {};
    if (PE_parse_boot_arg_str("bigsurf-sched-aboveui", above, sizeof(above)) && above[0] == '1' && !above[1]) channel.aboveUI = 1;
    // bigsurf-sched-bind=1 (#698): enforce binds a placed Interactive thread to its P core for one dispatch; any
    // other value or none leaves it off. Armed at the first transition to enforce (armBind).
    char bindArg[4] = {};
    if (PE_parse_boot_arg_str("bigsurf-sched-bind", bindArg, sizeof(bindArg)) && bindArg[0] == '1' && !bindArg[1]) {
        bindRequested = true;
        bindArm = bss::BindArm::Pending;
    }
    lock = IOLockAlloc();
    if (!lock) { status("inactive: allocation failed"); return; }
    if (s0ixOn) s0ixWakeCall = thread_call_allocate_with_options(restoreS0ixEnable, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
    installCall = thread_call_allocate(installRetry, nullptr);
    uint32_t hfi = 0;
    if (lilu_get_boot_args("bsp-hfi", &hfi, sizeof(hfi)) && hfi == 1)
        hfiCall = thread_call_allocate(hfiTick, nullptr);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_status);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_enable);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_stats);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_trace);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_trace_shift);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_guard);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_probe);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_thread);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_snapshot);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_energy);
    sysctl_register_oid(&sysctl__kern_bigsurf_sched_policy);
    if (lilu.onPatcherLoad(patcherLoaded) != LiluAPI::Error::NoError) { status("inactive: Lilu callback failed"); return; }
    status(argument.invalid ? "observe (invalid boot-arg); waiting for the patcher-load callback"
                            : "waiting for the patcher-load callback");
}
}  // namespace

// ---- IOService and user client (LILU_CUSTOM_IOKIT_INIT: this replaces Lilu's default plugin service) ----
class BigSurfSchedClient : public IOUserClient {
    OSDeclareDefaultStructors(BigSurfSchedClient)
    bool closed;
public:
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *dispatch,
                            OSObject *target, void *reference) override;
};

class EXPORT BigSurfSched : public IOService {
    OSDeclareDefaultStructors(BigSurfSched)
public:
    bool start(IOService *provider) override;
    using IOService::newUserClient;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};

OSDefineMetaClassAndStructors(BigSurfSchedClient, IOUserClient)
OSDefineMetaClassAndStructors(BigSurfSched, IOService)

bool BigSurfSched::start(IOService *provider) {
    if (argument.mode == bss::Mode::Off || !lock || !ADDPR(startSuccess) || !IOService::start(provider)) return false;
    setProperty("VersionInfo", kextVersion);
    registerService();
    return true;
}

// Root only, one client at a time: the daemon.
IOReturn BigSurfSched::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                                     IOUserClient **handler) {
    if (IOUserClient::clientHasPrivilege(securityID, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    IOLockLock(lock);
    const bool busy = daemonOpen;
    daemonOpen = true;
    registerPower();
    IOLockUnlock(lock);
    if (busy) return kIOReturnExclusiveAccess;
    BigSurfSchedClient *client = OSTypeAlloc(BigSurfSchedClient);
    if (client && client->initWithTask(owningTask, securityID, type, properties) && client->attach(this)) {
        if (client->start(this)) {
            *handler = client;
            return kIOReturnSuccess;
        }
        client->detach(this);
    }
    if (client) client->release();
    IOLockLock(lock);
    daemonOpen = false;
    IOLockUnlock(lock);
    return kIOReturnNoMemory;
}

// clientDied (the daemon exited or was killed) ends here too.
IOReturn BigSurfSchedClient::clientClose() {
    if (!closed) {
        closed = true;
        daemonClosed();
    }
    if (!isInactive()) terminate();
    return kIOReturnSuccess;
}

IOReturn BigSurfSchedClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *,
                                            OSObject *, void *) {
    if (selector != 0) return kIOReturnUnsupported;
    if (!a->structureInput || a->structureOutputSize < sizeof(bss::PolicyReport)) return kIOReturnBadArgument;
    bss::PolicyReport r;
    const IOReturn result = publishFromDaemon(a->structureInput, a->structureInputSize, r);
    if (result != kIOReturnSuccess) return result;
    memcpy(a->structureOutput, &r, sizeof(r));
    a->structureOutputSize = sizeof(r);
    return kIOReturnSuccess;
}

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME), parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal, nullptr, 0, nullptr, 0, nullptr, 0,
    KernelVersion::Tahoe, KernelVersion::Tahoe, start
};
