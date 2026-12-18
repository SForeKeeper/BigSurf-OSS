// BigSurfWatchdog: restart the Surface when the system stops making progress (#113).
//
// A root LaunchDaemon (userspace/BigSurfWatchdog/bigsurf-heartbeat.c) proves the
// disk, the network stack, launchd and process creation work and writes
// kern.bigsurf_watchdog.beat after each complete round. A kernel thread at
// MAXPRI_KERNEL checks the age of the last complete beat once a second; past the
// timeout it NMIs the other CPUs so each prints its backtrace into the panic log
// (XNU's own interrupt-watchdog sequence) and panics with the daemon's last
// phase. Panics reboot the Surface; the report lands in DiagnosticReports.
//
// The reason goes into the panic log before the NMIs: the NMI'd CPUs append
// their blocks to debug_buf, panic() appends "panic(cpu ...): <string>" after
// them (xnu debugger_collect_diagnostics), and the saved log keeps only its
// head (the #113 test report stopped at 8,779 characters inside the seventh
// CPU's registers), so the panic string alone never reached the report.
//
// Only KPIs except four exact-kernel (25G241) symbols resolved through Lilu:
// NMIPI_panic, paniclog_append_noflush and get_system_inshutdown (all optional)
// and kernel_uuid_string (the gate for them). Without them it still panics,
// without the other CPUs.
//
// Behind the same gate it resolves the pmap PV tables for kern.bigsurf_watchdog.pv_probe
// (#676, PvProbe.hpp): pv_head_table, pmap_phys_attributes, last_managed_page, kernel_pmap,
// and for the locked chain walk pv_lock_table, _disable_preemption, _enable_preemption and
// ml_nofault_copy. A root read of pv_probe is the only time they are used. For
// kern.bigsurf_watchdog.vm_owner (#676, VmOwner.hpp) it also resolves pmap_memory_regions,
// pmap_memory_region_count, vm_pages and vm_pages_count, read only through ml_nofault_copy. For
// kern.bigsurf_watchdog.efi_map (#676, EfiMap.hpp) it resolves PE_state and ml_static_ptovirt
// and reads boot_args and the EFI memory map it names through ml_nofault_copy.
//
// A thread_call reads the Ethernet-family interfaces' packet counters once a
// second (ifnet_list_get, ifnet_stat: KPIs) and keeps the physical enN NICs
// (bsw::selectNet); the panic line and
// kern.bigsurf_watchdog.net say how long each NIC's receive and transmit
// counts had been still, and when that sampler last finished. It runs off the
// watchdog thread, so a stuck interface list never delays the restart.
//
// A second thread_call reads each IOBlockStorageDriver's live "Statistics"
// counters and, for a USB disk, its port's published state (#646); the panic
// line and kern.bigsurf_watchdog.disk say how long each disk had completed no
// operation and when its retries, errors or port connects last changed. A
// registry lock held by a stuck thread shows as that sampler's age.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <net/if.h>
#include <net/if_types.h>
#include <net/kpi_interface.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "EfiMap.hpp"
#include "PvProbe.hpp"
#include "VmOwner.hpp"
#include "Watchdog.hpp"

static_assert(bsw::IftEther == IFT_ETHER && bsw::IffUp == IFF_UP && bsw::IffLoopback == IFF_LOOPBACK, "if constants");

extern "C" {
kern_return_t thread_policy_set(thread_t, thread_policy_flavor_t, thread_policy_t, mach_msg_type_number_t);
boolean_t PE_parse_boot_arg_str(const char *, char *, int);
int cpu_number(void);
}

namespace {
// xnu-12377 osfmk/i386/mp.h NMI_reason_t, checked against the 25G241 KDK DWARF.
// CROSSCALL_TIMEOUT makes each NMI'd CPU print "NMIPI for unresponsive
// processor: cross-call timeout", its registers and its backtrace.
constexpr uint32_t NmiReasonCrosscallTimeout = 3;
constexpr char KernelUUID[] = "1291D44A-C0CD-3AC7-A9E4-CA2749B33959";  // 25G241 RELEASE x86_64

bsw::Watchdog watchdog;
IOSimpleLock *lock;
using NmipiPanic = void (*)(uint64_t, uint32_t);
using InShutdown = int (*)(void);
using PanicLogAppend = int (*)(const char *, ...);
NmipiPanic nmipiPanic;
InShutdown inShutdown;
PanicLogAppend panicLogAppend;
thread_call_t probeCall, netCall, diskCall;
uint64_t probeNs, lastTickNs, maxLateNs;
bool probePending, netPending, diskPending, powerRegistered;
bsp::Link *powerLinkBlock;
bsw::NetProbe net;  // under lock
bsw::DiskProbe disks;  // under lock
char statusText[96] = "not started";
char panicText[2048];

uint64_t nowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

uint64_t ageS(uint64_t now, uint64_t then) { return then && now >= then ? (now - then) / bsw::NsPerS : 0; }

void status(const char *text) {
    strlcpy(statusText, text, sizeof(statusText));
    IOLog("BigSurfWatchdog: build=%s %s\n", BSW_BUILD_ID, text);
    if (auto root = IORegistryEntry::getRegistryRoot()) root->setProperty("BigSurfWatchdog", text);
}

bsw::NetProbe netSnapshot() {
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    bsw::NetProbe copy = net;
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    return copy;
}

// "en0 rx still 3s tx still 40s (rx 1234 tx 567), ...; sampled 1s ago (N samples)"
void formatNet(char *text, size_t size, const bsw::NetProbe &n, uint64_t now) {
    size_t used = 0;
    auto add = [&](int written) { if (written > 0) used = used + size_t(written) < size ? used + size_t(written) : size - 1; };
    text[0] = 0;
    bool any = false;
    for (const auto &c : n.slot) {
        if (!c.used) continue;
        add(snprintf(text + used, size - used, "%sen%u rx still %llus tx still %llus (rx %llu tx %llu)", any ? ", " : "",
                     c.unit, ageS(now, c.inNs), ageS(now, c.outNs), c.in, c.out));
        any = true;
    }
    add(snprintf(text + used, size - used, "%ssampled %llus ago (%llu samples", any ? "; " : "no interfaces; ",
                 ageS(now, n.sampledNs), n.samples));
    if (n.leftOut) add(snprintf(text + used, size - used, ", %u more en interfaces left out", n.leftOut));
    add(snprintf(text + used, size - used, ")"));
}

bsw::DiskProbe diskSnapshot() {
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    bsw::DiskProbe copy = disks;
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    return copy;
}

// "disk1 ops still 110s (r 124800 w 42522 retries 0 errors 0) port 14100000 status 0x1305 connects 1
// enum-fail 0 fault never, disk0 ...; sampled 1s ago (N samples)"
void formatDisks(char *text, size_t size, const bsw::DiskProbe &d, uint64_t now) {
    size_t used = 0;
    auto add = [&](int written) { if (written > 0) used = used + size_t(written) < size ? used + size_t(written) : size - 1; };
    text[0] = 0;
    bool any = false;
    for (const auto &c : d.slot) {
        if (!c.used) continue;
        add(snprintf(text + used, size - used, "%s%s ops still %llus (r %llu w %llu retries %llu errors %llu)",
                     any ? ", " : "", c.r.bsd[0] ? c.r.bsd : "nomedia", ageS(now, c.opsNs), c.r.reads, c.r.writes,
                     c.r.retries, c.r.errors));
        if (c.r.usb)
            add(snprintf(text + used, size - used, " port %llx status 0x%llx connects %llu enum-fail %llu",
                         c.r.portLocation, c.r.portStatus, c.r.connects, c.r.enumFailures));
        else
            add(snprintf(text + used, size - used, " walk %u %s %c", c.r.walkDepth,
                         c.r.walkEnd[0] ? c.r.walkEnd : "-", c.r.walkWhy ? c.r.walkWhy : '-'));
        if (c.faultNs) add(snprintf(text + used, size - used, " fault %llus ago", ageS(now, c.faultNs)));
        any = true;
    }
    add(snprintf(text + used, size - used, "%ssampled %llus ago (%llu samples", any ? "; " : "no disks; ",
                 ageS(now, d.sampledNs), d.samples));
    if (d.leftOut) add(snprintf(text + used, size - used, ", %u more disks left out", d.leftOut));
    add(snprintf(text + used, size - used, ")"));
}

bsw::Watchdog snapshot() {
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    bsw::Watchdog copy = watchdog;
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    return copy;
}

[[noreturn]] void restart(const bsw::Watchdog &w, uint64_t now) {
    const uint64_t probe = __atomic_load_n(&probeNs, __ATOMIC_ACQUIRE);
    NmipiPanic nmi = __atomic_load_n(&nmipiPanic, __ATOMIC_ACQUIRE);
    PanicLogAppend append = __atomic_load_n(&panicLogAppend, __ATOMIC_ACQUIRE);
    snprintf(panicText, sizeof(panicText),
             "BigSurfWatchdog: no heartbeat for %llu s (timeout %u s)%s; %llu beats; "
             "daemon phase %s, entered %llu s ago; last failure %s errno %u %llu s ago (%llu failures); "
             "%llu sleeps, %llu wakes, last wake %llu s ago; "
             "thread_call probe ran %llu s ago; watchdog tick late by up to %llu ms; "
             "other CPUs' backtraces %s; net: ",
             ageS(now, w.lastBeatNs), w.config.timeoutS,
             w.testIgnoringBeats ? " (test hook: beats ignored)" : "", w.beats,
             bsw::phaseName(w.phase), ageS(now, w.phaseNs),
             w.failNs ? bsw::phaseName(w.failPhase) : "none", w.failErrno, ageS(now, w.failNs), w.failures,
             w.sleeps, w.wakes, ageS(now, w.resumedNs), ageS(now, probe), maxLateNs / 1000000ULL,
             nmi ? "in the NMIPI cross-call timeout blocks" : "unavailable (kernel UUID gate)");
    size_t head = strlen(panicText);
    formatNet(panicText + head, sizeof(panicText) - head, netSnapshot(), now);
    head = strlen(panicText);
    if (head + 9 < sizeof(panicText)) {
        strlcpy(panicText + head, "; disks: ", sizeof(panicText) - head);
        head += 9;
        formatDisks(panicText + head, sizeof(panicText) - head, diskSnapshot(), now);
    }
    if (nmi) {
        // Stay on this CPU for the whole sequence, as XNU's interrupt watchdog does.
        ml_set_interrupts_enabled(FALSE);
        // First in the panic log, ahead of the seven NMI blocks that fill it.
        if (append) append("%s\n", panicText);
        nmi(~(1ULL << cpu_number()), NmiReasonCrosscallTimeout);
    }
    panic("%s", panicText);
}

void probe(thread_call_param_t, thread_call_param_t) {
    __atomic_store_n(&probeNs, nowNs(), __ATOMIC_RELEASE);
    __atomic_store_n(&probePending, false, __ATOMIC_RELEASE);
}

// Ethernet family covers the USB adapter and BigSurfWiFi, and also awdl, llw, ap,
// anpi, bridge and hidden enN interfaces; bsw::selectNet picks the NICs. The list
// holds a reference on each ifnet until ifnet_list_free, so the name, type, flags
// and address reads are safe. ifnet_stat reads atomics; ifnet_list_get takes the
// interface list lock shared and allocates; ifnet_lladdr_copy_bytes takes the
// link address's spin lock. None of it runs under our lock or on the watchdog
// thread; only the result is stored under the lock.
void netSample(thread_call_param_t, thread_call_param_t) {
    ifnet_t *list = nullptr;
    uint32_t count = 0, n = 0, unread = 0;
    bsw::NetCandidate cand[bsw::NetCandidates];
    if (ifnet_list_get(IFNET_FAMILY_ETHERNET, &list, &count) == 0 && list) {
        for (uint32_t i = 0; i < count; ++i) {
            struct ifnet_stats_param st {};
            if (ifnet_stat(list[i], &st)) continue;
            if (n == bsw::NetCandidates) { ++unread; continue; }
            bsw::NetCandidate &c = cand[n++];
            const char *name = ifnet_name(list[i]);
            uint32_t k = 0;
            for (; name && name[k] && k + 1 < sizeof(c.name); ++k) c.name[k] = name[k];
            c.name[k] = 0;
            c.unit = ifnet_unit(list[i]);
            c.type = ifnet_type(list[i]);
            c.flags = ifnet_flags(list[i]);
            uint8_t mac[6] = {};
            c.hwaddr = ifnet_lladdr_copy_bytes(list[i], mac, sizeof(mac)) == 0 &&
                       (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]);
            c.in = st.packets_in;
            c.out = st.packets_out;
        }
        ifnet_list_free(list);
    }
    uint32_t chosen[bsw::NetSlots], left = 0;
    const uint32_t taken = bsw::selectNet(cand, n, chosen, bsw::NetSlots, &left);
    const uint64_t now = nowNs();
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    net.update(now, cand, chosen, taken, left + unread);
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    __atomic_store_n(&netPending, false, __ATOMIC_RELEASE);
}

uint64_t numberIn(OSDictionary *d, const char *key) {
    OSNumber *n = d ? OSDynamicCast(OSNumber, d->getObject(key)) : nullptr;
    return n ? n->unsigned64BitValue() : 0;
}

// A property read the way ioreg reads it: its XML serialization (#648). The port's
// "port-status" and "port-statistics" are objects of AppleUSBHostPort's own, not an
// OSNumber and an OSDictionary (see bsw::xmlInteger). Several keys share one text.
struct Serialized {
    OSSerialize *s = nullptr;
    explicit Serialized(OSObject *o) {
        if (!o) return;
        s = OSSerialize::withCapacity(1024);
        if (s && !o->serialize(s)) { s->release(); s = nullptr; }
    }
    ~Serialized() { if (s) s->release(); }
    bool number(const char *key, uint64_t *out) const { return s && bsw::xmlInteger(s->text(), key, out); }
};

bool anyNumber(OSObject *o, uint64_t *out) {
    if (OSNumber *n = OSDynamicCast(OSNumber, o)) { *out = n->unsigned64BitValue(); return true; }
    return Serialized(o).number(nullptr, out);
}

// The nearest AppleUSBHostPort above the disk (the root port, or a hub port for a
// disk behind a hub) is the first ancestor publishing "port-status"; the walk
// stops at the controller's PCI device, a few levels up.
void readUsbPort(IORegistryEntry *driver, bsw::DiskReading &d) {
    IORegistryEntry *e = driver->copyParentEntry(gIOServicePlane);
    d.walkWhy = e ? 'd' : 'r';
    for (int depth = 0; e && depth < 16; ++depth) {
        d.walkDepth = uint32_t(depth + 1);
        strlcpy(d.walkEnd, e->getMetaClass()->getClassName(), sizeof(d.walkEnd));
        if (OSObject *o = e->copyProperty("port-status")) {
            uint64_t status = 0;
            const bool ok = anyNumber(o, &status);
            if (!ok) strlcpy(d.walkEnd, o->getMetaClass()->getClassName(), sizeof(d.walkEnd));
            o->release();
            if (!ok) { d.walkWhy = 't'; break; }
            d.usb = true;
            d.portStatus = status;
            if (OSObject *lo = e->copyProperty("locationID")) { anyNumber(lo, &d.portLocation); lo->release(); }
            OSObject *so = e->copyProperty("port-statistics");
            const Serialized st(so);
            if (so) so->release();
            st.number("kPortStatConnectCount", &d.connects);
            st.number("kPortStatEnumerationFailureCount", &d.enumFailures);
            break;
        }
        if (e->metaCast("IOPCIDevice")) { d.walkWhy = 'c'; break; }
        IORegistryEntry *up = e->copyParentEntry(gIOServicePlane);
        e->release();
        e = up;
        if (!e) d.walkWhy = 'r';
    }
    if (e) e->release();
}

// IOBlockStorageDriver keeps its statistics as OSNumbers in the published
// dictionary and adds to them at each completion, so the property is current.
// copyProperty, the child walk and the matching take the registry lock shared and
// allocate; none of it runs under our lock or on the watchdog thread.
void diskSample(thread_call_param_t, thread_call_param_t) {
    bsw::DiskReading r[bsw::DiskSlots * 4];
    uint32_t n = 0, unread = 0;
    OSDictionary *match = IOService::serviceMatching("IOBlockStorageDriver");
    OSIterator *it = match ? IOService::getMatchingServices(match) : nullptr;
    if (match) match->release();
    while (OSObject *o = it ? it->getNextObject() : nullptr) {
        IOService *svc = OSDynamicCast(IOService, o);
        if (!svc) continue;
        if (n == sizeof(r) / sizeof(r[0])) { ++unread; continue; }
        bsw::DiskReading &d = r[n++];
        d = bsw::DiskReading {};
        d.id = svc->getRegistryEntryID();
        OSObject *so = svc->copyProperty("Statistics");
        OSDictionary *st = OSDynamicCast(OSDictionary, so);
        d.reads = numberIn(st, "Operations (Read)");
        d.writes = numberIn(st, "Operations (Write)");
        d.retries = numberIn(st, "Retries (Read)") + numberIn(st, "Retries (Write)");
        d.errors = numberIn(st, "Errors (Read)") + numberIn(st, "Errors (Write)");
        if (so) so->release();
        if (IORegistryEntry *media = svc->copyChildEntry(gIOServicePlane)) {
            OSObject *bo = media->copyProperty("BSD Name");
            if (OSString *b = OSDynamicCast(OSString, bo)) strlcpy(d.bsd, b->getCStringNoCopy(), sizeof(d.bsd));
            if (bo) bo->release();
            media->release();
        }
        readUsbPort(svc, d);
    }
    if (it) it->release();
    uint32_t chosen[bsw::DiskSlots], left = 0;
    const uint32_t taken = bsw::selectDisks(r, n, chosen, &left);
    const uint64_t now = nowNs();
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    disks.update(now, r, chosen, taken, left + unread);
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    __atomic_store_n(&diskPending, false, __ATOMIC_RELEASE);
}

static_assert(bsw::MsgWillPowerOff == kIOMessageSystemWillPowerOff && bsw::MsgWillSleep == kIOMessageSystemWillSleep &&
                  bsw::MsgHasPoweredOn == kIOMessageSystemHasPoweredOn &&
                  bsw::MsgWillRestart == kIOMessageSystemWillRestart &&
                  bsw::MsgCapabilityChange == kIOMessageSystemCapabilityChange,
              "root domain messages");
static_assert(bsw::CapWillChange == kIOPMSystemCapabilityWillChange && bsw::CapDidChange == kIOPMSystemCapabilityDidChange &&
                  bsw::CapGraphics == kIOPMSystemCapabilityGraphics,
              "capability flags");

// Priority sleep/wake interest on the root domain, on the PM thread. bsw::powerEvent says which messages
// are a sleep or a wake. A capability change is acknowledged by leaving maxWaitForReply at 0.
IOReturn powerChanged(void *, void *, UInt32 message, IOService *, void *argument, vm_size_t argSize) {
    bsw::CapabilityChange change {};
    const bsw::CapabilityChange *cap = nullptr;
    if (message == kIOMessageSystemCapabilityChange && argument &&
        argSize >= sizeof(IOPMSystemCapabilityChangeParameters)) {
        const auto *p = static_cast<const IOPMSystemCapabilityChangeParameters *>(argument);
        change = {p->changeFlags, p->fromCapabilities, p->toCapabilities};
        cap = &change;
    }
    bsw::Power event;
    if (!bsw::powerEvent(message, cap, &event)) return kIOReturnSuccess;
    const uint64_t now = nowNs();
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    watchdog.power(event, now);
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    return kIOReturnSuccess;
}

void enter(thread_call_t call, bool *pending) {
    if (__atomic_load_n(pending, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(pending, true, __ATOMIC_RELEASE);
    thread_call_enter(call);
}

// The samplers are entered only while the watchdog is awake (bsw::Watchdog::sampling): from the sleep
// notification to the wake, and from shutdown on, the tick enters nothing and reads no IOKit state. During
// BigSurfPower runtime dark standby (Link::standby != 0, #1041), IOPMrootDomain keeps CapGraphics set so the
// stall deadline check and the lock-free thread_call timestamp probe stay active, while the ifnet and IORegistry
// samplers pause until standby clears.
void tick() {
    const uint64_t now = nowNs();
    if (lastTickNs && now > lastTickNs + bsw::NsPerS && now - lastTickNs - bsw::NsPerS > maxLateNs)
        maxLateNs = now - lastTickNs - bsw::NsPerS;
    lastTickNs = now;
    InShutdown down = __atomic_load_n(&inShutdown, __ATOMIC_ACQUIRE);
    const bool shuttingDown = down && down();
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    const bsw::TickVerdict v = watchdog.tick(now, shuttingDown);
    bsw::Watchdog copy = watchdog;
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    if (v.fire) restart(copy, now);
    if (v.sample) {
        enter(probeCall, &probePending);
        bsp::Link *link = __atomic_load_n(&powerLinkBlock, __ATOMIC_ACQUIRE);
        if (!link) {
            link = bsw::powerLink<sysctl_oid_list, sysctl_req>(&sysctl__kern_children);
            if (link) __atomic_store_n(&powerLinkBlock, link, __ATOMIC_RELEASE);
        }
        if (bsw::samplePeerIo(v.sample, bsp::linkStandby(link))) {
            enter(netCall, &netPending);
            enter(diskCall, &diskPending);
        }
    }
    // The root domain exists once userspace beats; register on the first armed tick.
    if (v.armed && !powerRegistered) {
        powerRegistered = registerPrioritySleepWakeInterest(powerChanged, nullptr) != nullptr;
        if (!powerRegistered) status("armed; sleep/shutdown notification registration failed");
    }
}

[[noreturn]] void watchdogThread(void *, wait_result_t) {
    for (;;) {
        IOSleep(1000);
        tick();
    }
}

bool root() { return kauth_cred_issuser(kauth_cred_get()); }

template <class F> int writeInt(struct sysctl_req *req, F apply) {
    int value = 0;
    if (!root()) return EPERM;
    if (req->newlen != sizeof(value)) return EINVAL;
    int error = SYSCTL_IN(req, &value, sizeof(value));
    if (error) return error;
    const uint64_t now = nowNs();
    IOInterruptState s = IOSimpleLockLockDisableInterrupt(lock);
    error = apply(uint32_t(value), now);
    IOSimpleLockUnlockEnableInterrupt(lock, s);
    return error;
}

int beatSysctl SYSCTL_HANDLER_ARGS {
    int beats = int(snapshot().beats);
    int error = SYSCTL_OUT(req, &beats, sizeof(beats));
    if (error || !req->newptr) return error;
    return writeInt(req, [](uint32_t v, uint64_t now) { return watchdog.beat(now, v); });
}

int stopSysctl SYSCTL_HANDLER_ARGS {
    int zero = 0;
    int error = SYSCTL_OUT(req, &zero, sizeof(zero));
    if (error || !req->newptr) return error;
    return writeInt(req, [](uint32_t v, uint64_t) {
        if (v != 1) return EINVAL;
        watchdog.daemonStop();
        return 0;
    });
}

int testSysctl SYSCTL_HANDLER_ARGS {
    int zero = 0;
    int error = SYSCTL_OUT(req, &zero, sizeof(zero));
    if (error || !req->newptr) return error;
    return writeInt(req, [](uint32_t v, uint64_t now) { return v == 1 ? watchdog.simulateMissedBeats(now) : EINVAL; });
}

int netSysctl SYSCTL_HANDLER_ARGS {
    char text[1024];  // 8 slots of up to ~90 characters and the tail
    formatNet(text, sizeof(text), netSnapshot(), nowNs());
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

int diskSysctl SYSCTL_HANDLER_ARGS {
    char text[1024];  // 4 slots of up to ~150 characters and the tail
    formatDisks(text, sizeof(text), diskSnapshot(), nowNs());
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

int statusSysctl SYSCTL_HANDLER_ARGS {
    const bsw::Watchdog w = snapshot();
    const uint64_t now = nowNs();
    char text[448];
    snprintf(text, sizeof(text),
             "mode=%s timeout=%us%s beats=%llu age=%llus phase=%s(%llus) failures=%llu last-failure=%s/%u(%llus) "
             "sleeps=%llu wakes=%llu woke=%llus "
             "test=%d probe=%llus late-max=%llums nmi=%s reason-first=%s shutdown-check=%s power-notify=%s status=\"%s\"",
             bsw::modeName(w.mode), w.config.timeoutS, w.config.invalid ? "(invalid boot-arg)" : "", w.beats,
             ageS(now, w.lastBeatNs), bsw::phaseName(w.phase), ageS(now, w.phaseNs), w.failures,
             w.failNs ? bsw::phaseName(w.failPhase) : "none", w.failErrno, ageS(now, w.failNs),
             w.sleeps, w.wakes, ageS(now, w.resumedNs), w.testIgnoringBeats, ageS(now, __atomic_load_n(&probeNs, __ATOMIC_ACQUIRE)), maxLateNs / 1000000ULL,
             __atomic_load_n(&nmipiPanic, __ATOMIC_ACQUIRE) ? "yes" : "no",
             __atomic_load_n(&panicLogAppend, __ATOMIC_ACQUIRE) ? "yes" : "no",
             __atomic_load_n(&inShutdown, __ATOMIC_ACQUIRE) ? "yes" : "no", powerRegistered ? "yes" : "no", statusText);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

// PV head table probe (#676, PvProbe.hpp). Every pointer is a 25G241 symbol resolved at patcher
// load behind the kernel UUID gate; pvReady publishes them. Nothing runs until a root read.
struct PvSymbols {
    const uintptr_t *pvHead = nullptr;      // &pv_head_table
    const uintptr_t *attrs = nullptr;       // &pmap_phys_attributes
    const uint32_t *lastManaged = nullptr;  // &last_managed_page
    const uintptr_t *kernelPmap = nullptr;  // &kernel_pmap
    const uintptr_t *lockTable = nullptr;   // &pv_lock_table (optional with the next three: the chain walk)
    void (*disablePreemption)() = nullptr;
    void (*enablePreemption)() = nullptr;
    vm_size_t (*nofaultCopy)(vm_offset_t, vm_offset_t, vm_size_t) = nullptr;  // also ref_count
};
PvSymbols pvSymbols;
bool pvReady;

namespace ppv = bsw::pv::panicpv;
struct PanicPvSymbols {
    ppv::Symbols tables{};
    vm_size_t (*copy)(vm_offset_t, vm_offset_t, vm_size_t) = nullptr;
    PanicLogAppend append = nullptr;
    boolean_t (*halted)() = nullptr;
    uintptr_t gate = 0;
};
PanicPvSymbols panicPvSymbols;  // immutable after panicPublished release
bool panicPublished, panicRegistered;
unsigned panicUUIDState, panicOnce;  // 0 pending / 1 mismatch / 2 exact
ppv::Capture panicCapture;  // static scratch, owned by the successful Begin one-shot
char panicPvText[ppv::TextSize];
static_assert(ppv::Begin == kPEPanicBegin, "platform panic action ABI");

struct PanicPvMem {
    const PanicPvSymbols &s;
    bool copy(uintptr_t src, void *dst, size_t n) {
        return s.copy && s.copy(vm_offset_t(src), vm_offset_t(dst), n) == n;
    }
};
unsigned panicSymbolMask(const PanicPvSymbols &s) {
    return unsigned(bool(s.tables.head)) | unsigned(bool(s.tables.attrs)) << 1 |
           unsigned(bool(s.tables.last)) << 2 | unsigned(bool(s.tables.kernel)) << 3 |
           unsigned(bool(s.tables.locks)) << 4 | unsigned(bool(s.copy)) << 5 |
           unsigned(bool(s.append)) << 6 | unsigned(bool(s.halted)) << 7 | unsigned(bool(s.gate)) << 8;
}
constexpr unsigned PanicRequired = 0x1ff;
// No target writes: even the Begin policy gate is only observed via nofault.
int panicGate(const PanicPvSymbols &s) {
    static_assert(sizeof(boolean_t) == sizeof(uint32_t), "25G241 cross-panic gate ABI");
    PanicPvMem mem{s};
    return ppv::gate(s.gate, mem);
}
const char *panicState(ppv::State state) {
    switch (state) {
        case ppv::State::Unreadable: return "unread";
        case ppv::State::Outside: return "outside";
        case ppv::State::Held: return "inflight";
        case ppv::State::UnknownLock: return "lock?";
        case ppv::State::Unmanaged: return "unmanaged";
        case ppv::State::End: return "end";
        case ppv::State::NeverUsed: return "unused";
        case ppv::State::PageCap: return "pagecap";
        case ppv::State::GlobalCap: return "globalcap";
        case ppv::State::Cycle: return "cycle";
        case ppv::State::Malformed: return "bad";
        case ppv::State::Changed: return "changed";
        case ppv::State::ReadCap: return "readcap";
    }
    return "unknown";
}
void panicPvBegin(unsigned action) {
    if (action != ppv::Begin || !__atomic_load_n(&panicPublished, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&panicRegistered, __ATOMIC_ACQUIRE)) return;
    const PanicPvSymbols &s = panicPvSymbols;
    if (panicSymbolMask(s) != PanicRequired || !ppv::claim(action, true, panicOnce)) return;
    // Admission precedes the first nofault operation: recursive/duplicate Begin
    // cannot re-enter even the gate read. A rejected gate consumes this boot's guard.
    if (panicGate(s) != 1) return;
    PanicPvMem mem{s};
    ppv::capture(s.tables, s.halted(), mem, panicCapture);
    if (!panicCapture.frozen) {
        s.append("%s", "bigsurf-pv skip: CPUs not halted\n");
        return;
    }
    size_t used = 0;
    auto add = [&](int n, size_t bound) {
        if (n > 0) used += size_t(n) < bound ? size_t(n) : bound - 1;
    };
    add(snprintf(panicPvText, 128, "bigsurf-pv observe globals=%u reads=%u/128 nodes=%u/16\n",
                 panicCapture.globalsOK, panicCapture.reads + 1, panicCapture.nodes), 128);  // includes the gate read
    // Each root is emitted before any chain record. Symbols failing validation
    // leave all sixteen explicitly unreadable rather than silently losing pages.
    for (unsigned i = 0; i < ppv::Pages; ++i) {
        const auto &p = panicCapture.pages[i];
        const char kind = !p.rootOK ? '?' : !p.root.pmap ? '0' : p.root.pmap == panicCapture.kernel ? 'k' : 'o';
        add(snprintf(panicPvText + used, ppv::RootText,
                     "p=%x a=%02x/%c r=%c m=%016llx v=%016llx f=%03llx l=%c s=%s n=%u\n",
                     bsw::pv::DefaultBase + i, p.attr, !p.attrOK ? '?' : p.attr & bsw::pv::PhysManaged ? 'm' : 'u',
                     kind, p.root.pmap, p.root.vaFlags & ~bsw::pv::PageMask, p.root.vaFlags & bsw::pv::PageMask,
                     !p.lockOK ? '?' : p.lock ? 'h' : 'f', panicState(p.state), p.count), ppv::RootText);
    }
    for (unsigned i = 0; i < ppv::Pages; ++i) {
        const auto &p = panicCapture.pages[i];
        for (unsigned j = 0; j < p.count; ++j) {
            const auto &n = p.nodes[j];
            add(snprintf(panicPvText + used, ppv::NodeText,
                         "p=%x +%u m=%016llx v=%016llx f=%03llx\n", bsw::pv::DefaultBase + i, j,
                         n.pmap, n.vaFlags & ~bsw::pv::PageMask, n.vaFlags & bsw::pv::PageMask), ppv::NodeText);
        }
    }
    // 128 header + 16*128 roots + 16*80 nodes < 4096 (including NUL).
    static_assert(128 + ppv::Pages * ppv::RootText + ppv::Nodes * ppv::NodeText < ppv::TextSize, "panic text budget");
    s.append("%s", panicPvText);  // one append, no flush, no IOLog
}
int pvPanicStatusSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;
    const unsigned uuid = __atomic_load_n(&panicUUIDState, __ATOMIC_ACQUIRE);
    const bool published = __atomic_load_n(&panicPublished, __ATOMIC_ACQUIRE);
    const bool registered = __atomic_load_n(&panicRegistered, __ATOMIC_ACQUIRE);
    const unsigned mask = published ? panicSymbolMask(panicPvSymbols) : 0;
    const int gate = published ? panicGate(panicPvSymbols) : -1;
    const char *reason = uuid != 2 ? "UUID" : !registered ? "registration" : mask != PanicRequired ? "symbols" :
                         gate < 0 ? "gate-unreadable" : !gate ? "gate-disabled" : "available";
    char text[384];
    snprintf(text, sizeof(text), "uuid=%s registration=%s symbols=0x%x/0x1ff gate=%s availability=%s "
             "pages=16 nodes/page=2 nodes=16 reads=128 max-read=48 root-text=128 node-text=80 text=4096 observe-only",
             uuid == 2 ? KernelUUID : uuid == 1 ? "mismatch" : "pending", registered ? "registered" : "no",
             mask, gate < 0 ? "unreadable" : gate ? "enabled" : "disabled", reason);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}
uint64_t pvRange = bsw::pv::packRange(bsw::pv::DefaultBase, bsw::pv::DefaultCount);

struct KernelPvMem {
    uintptr_t lockTable;
    const PvSymbols &s;
    uint8_t load8(uintptr_t a) { return *reinterpret_cast<const volatile uint8_t *>(a); }
    uint64_t load64(uintptr_t a) { return *reinterpret_cast<const volatile uint64_t *>(a); }
    // ml_nofault_copy translates both ends through the kernel pmap (no lock for kernel_pmap) and
    // copies through the physical map, so a stale or bogus pointer reads short instead of faulting.
    bool copy(uintptr_t src, void *dst, size_t n) {
        return s.nofaultCopy && s.nofaultCopy(vm_offset_t(src), vm_offset_t(dst), n) == n;
    }
    // LOCK_PVH: mp_disable_preemption then bit_lock(pai, pv_lock_table), as in
    // pmap_page_protect_options at ffffff800036d86c (incl %gs:0x58; btl/lock btsl %r15d,(%rax)).
    bool lock(uint32_t pai) {
        if (!lockTable || !s.disablePreemption || !s.enablePreemption || !s.nofaultCopy) return false;
        s.disablePreemption();
        __asm__ volatile("jmp 1f\n0: btl %0, %1\njb 0b\n1: lock\nbtsl %0, %1\njb 0b"
                         : : "r"(int(pai)), "m"(*reinterpret_cast<volatile int *>(lockTable)) : "memory");
        return true;
    }
    void unlock(uint32_t pai) {
        __asm__ volatile("lock\nbtrl %0, %1" : : "r"(int(pai)), "m"(*reinterpret_cast<volatile int *>(lockTable)) : "memory");
        s.enablePreemption();
    }
};

constexpr size_t PvTextSize = 16384;  // header plus 64 lines of at most ~200 characters

int pvProbeSysctl SYSCTL_HANDLER_ARGS {
    if (!root()) return EPERM;  // the readout carries kernel pointers
    if (!__atomic_load_n(&pvReady, __ATOMIC_ACQUIRE)) return ENOTSUP;
    const PvSymbols &s = pvSymbols;
    bsw::pv::Tables t;
    t.pvHead = *reinterpret_cast<const volatile uintptr_t *>(s.pvHead);
    t.attrs = *reinterpret_cast<const volatile uintptr_t *>(s.attrs);
    t.lastManaged = *reinterpret_cast<const volatile uint32_t *>(s.lastManaged);
    t.kernelPmap = *reinterpret_cast<const volatile uintptr_t *>(s.kernelPmap);
    if (!t.pvHead || !t.attrs) return ENOTSUP;
    const uint64_t range = __atomic_load_n(&pvRange, __ATOMIC_RELAXED);
    const uint32_t base = bsw::pv::rangeBase(range), count = bsw::pv::rangeCount(range);
    char *text = static_cast<char *>(IOMalloc(PvTextSize));
    if (!text) return ENOMEM;
    KernelPvMem mem{s.lockTable ? *reinterpret_cast<const volatile uintptr_t *>(s.lockTable) : 0, s};
    size_t used = 0;
    auto add = [&](int written) { if (written > 0) used = used + size_t(written) < PvTextSize ? used + size_t(written) : PvTextSize - 1; };
    add(snprintf(text, PvTextSize, "pv_probe base=0x%x count=%u last_managed_page=0x%x kernel_pmap=0x%lx chain=%s\n", base,
                 count, t.lastManaged, t.kernelPmap, mem.lockTable && s.nofaultCopy ? "locked" : "no"));
    for (uint32_t i = 0; i < count; ++i) {
        const bsw::pv::Page p = bsw::pv::readPage(t, base + i, mem);
        if (p.root == bsw::pv::Root::OutsideTable) {
            add(snprintf(text + used, PvTextSize - used, "0x%x beyond last_managed_page\n", p.pn));
            continue;
        }
        const char *root = p.root == bsw::pv::Root::Null ? "null" : p.root == bsw::pv::Root::Kernel ? "kernel" : "other";
        add(snprintf(text + used, PvTextSize - used, "0x%x managed=%d attr=0x%02x root=%s", p.pn, p.managed, p.attr, root));
        if (p.root != bsw::pv::Root::Null)
            add(snprintf(text + used, PvTextSize - used, " pmap=0x%llx va=0x%llx flags=0x%llx", p.pmap, p.va, p.flags));
        if (p.root == bsw::pv::Root::Other) {
            if (p.refRead) add(snprintf(text + used, PvTextSize - used, " ref=%d", p.refCount));
            else add(snprintf(text + used, PvTextSize - used, " ref=unreadable"));
        }
        if (p.extra < 0) add(snprintf(text + used, PvTextSize - used, " extra=?"));
        else add(snprintf(text + used, PvTextSize - used, " extra=%d%s%s", p.extra, p.chainCapped ? "+" : "",
                          p.chainBroken ? " broken" : ""));
        if (p.extra > 0)
            add(snprintf(text + used, PvTextSize - used, " first=0x%llx/0x%llx", p.firstPmap, p.firstVa));
        add(snprintf(text + used, PvTextSize - used, "\n"));
    }
    const int error = SYSCTL_OUT(req, text, used + 1);
    IOFree(text, PvTextSize);
    return error;
}

// vm_owner (#676, VmOwner.hpp): the boot memory regions XNU built from the EFI map and the
// vm_pages[] entries naming each page of the pv_base/pv_count window. One root read scans the
// whole vm_pages[] array through ml_nofault_copy (about 8.7M entries on the Surface).
struct VmOwnerSymbols {
    const uint8_t *regions = nullptr;        // pmap_memory_regions[128]
    const uint32_t *regionCount = nullptr;   // &pmap_memory_region_count
    const uintptr_t *vmPages = nullptr;      // &vm_pages
    const uint32_t *vmPagesCount = nullptr;  // &vm_pages_count
};
VmOwnerSymbols vmOwnerSymbols;
bool vmOwnerReady;

struct NofaultMem {
    vm_size_t (*nofaultCopy)(vm_offset_t, vm_offset_t, vm_size_t);
    bool copy(uintptr_t src, void *dst, size_t n) { return nofaultCopy(vm_offset_t(src), vm_offset_t(dst), n) == n; }
};

constexpr size_t VmOwnerTextSize = 32768;  // 128 regions and 64 pages at under 100 characters
constexpr size_t VmOwnerChunk = bsw::vmown::PageStride * 1024;

int vmOwnerSysctl SYSCTL_HANDLER_ARGS {
    namespace vo = bsw::vmown;
    if (!root()) return EPERM;  // the readout carries kernel pointers
    if (!__atomic_load_n(&vmOwnerReady, __ATOMIC_ACQUIRE)) return ENOTSUP;
    const VmOwnerSymbols &s = vmOwnerSymbols;
    NofaultMem mem{pvSymbols.nofaultCopy};
    uintptr_t vmPages = 0;
    uint32_t vmPagesCount = 0, regionCount = 0;
    if (!mem.copy(uintptr_t(s.vmPages), &vmPages, sizeof(vmPages)) ||
        !mem.copy(uintptr_t(s.vmPagesCount), &vmPagesCount, sizeof(vmPagesCount)) ||
        !mem.copy(uintptr_t(s.regionCount), &regionCount, sizeof(regionCount)))
        return EFAULT;
    const uint64_t range = __atomic_load_n(&pvRange, __ATOMIC_RELAXED);
    const uint32_t base = bsw::pv::rangeBase(range), count = bsw::pv::rangeCount(range);
    auto *regions = static_cast<vo::Region *>(IOMalloc(sizeof(vo::Region) * vo::MaxRegions));
    auto *window = static_cast<vo::WindowPage *>(IOMalloc(sizeof(vo::WindowPage) * vo::MaxWindow));
    auto *chunk = static_cast<uint8_t *>(IOMalloc(VmOwnerChunk));
    char *text = static_cast<char *>(IOMalloc(VmOwnerTextSize));
    int error = ENOMEM;
    if (regions && window && chunk && text) {
        size_t used = 0;
        auto add = [&](int written) {
            if (written > 0) used = used + size_t(written) < VmOwnerTextSize ? used + size_t(written) : VmOwnerTextSize - 1;
        };
        const int n = vo::readRegions(mem, uintptr_t(s.regions), regionCount, regions, vo::MaxRegions);
        add(snprintf(text, VmOwnerTextSize, "vm_owner base=0x%x count=%u regions=%u vm_pages=0x%lx vm_pages_count=%u\n", base,
                     count, regionCount, vmPages, vmPagesCount));
        if (n < 0) add(snprintf(text + used, VmOwnerTextSize - used, "regions unreadable\n"));
        for (int i = 0; i < n; ++i) {
            const vo::Region &r = regions[i];
            add(snprintf(text + used, VmOwnerTextSize - used,
                         "r%d 0x%x-0x%x up=0x%x down=0x%x frag=0x%x-0x%x type=%u attr=0x%llx%s\n", i, r.base, r.end,
                         r.allocUp, r.allocDown, r.fragUp, r.fragDown, r.type, r.attribute,
                         r.base <= base + count - 1 && base <= r.end ? " window" : ""));
        }
        if (n > 0) {
            add(snprintf(text + used, VmOwnerTextSize - used, "window pages in two regions: %u\n",
                         vo::sharedPages(regions, n, base, count)));
            bsw::Overlap pairs[bsw::efimap::MaxListed];
            const uint32_t found = vo::regionOverlaps(regions, n, pairs, bsw::efimap::MaxListed);
            add(snprintf(text + used, VmOwnerTextSize - used, "region overlaps: %u\n", found));
            for (uint32_t k = 0; k < found && k < bsw::efimap::MaxListed; ++k)
                add(snprintf(text + used, VmOwnerTextSize - used, "  r%u r%u 0x%llx-0x%llx\n", pairs[k].i, pairs[k].j,
                             pairs[k].first, pairs[k].last));
        }
        const vo::Scan sc = vo::scanPages(mem, vmPages, vmPagesCount, base, count, window, chunk, VmOwnerChunk);
        add(snprintf(text + used, VmOwnerTextSize - used, "scan %s scanned=%u descents=%u", sc.complete ? "complete" : "short",
                     sc.scanned, sc.descents));
        if (sc.descents)
            add(snprintf(text + used, VmOwnerTextSize - used, " first=%u 0x%x->0x%x", sc.firstDescent, sc.descPrev, sc.descCur));
        add(snprintf(text + used, VmOwnerTextSize - used, "\n"));
        for (uint32_t i = 0; i < count && i < vo::MaxWindow; ++i) {
            const vo::WindowPage &w = window[i];
            add(snprintf(text + used, VmOwnerTextSize - used, "0x%x entries=%u", base + i, w.hits));
            for (unsigned k = 0; k < w.hits && k < vo::HitsKept; ++k) {
                const vo::Hit &h = w.kept[k];
                add(snprintf(text + used, VmOwnerTextSize - used, " [i=%u obj=0x%x off=0x%llx wire=%u q=%u]", h.index, h.object,
                             h.offset, h.wire, h.qstate));
            }
            add(snprintf(text + used, VmOwnerTextSize - used, "\n"));
        }
        error = SYSCTL_OUT(req, text, used + 1);
    }
    if (text) IOFree(text, VmOwnerTextSize);
    if (chunk) IOFree(chunk, VmOwnerChunk);
    if (window) IOFree(window, sizeof(vo::WindowPage) * vo::MaxWindow);
    if (regions) IOFree(regions, sizeof(vo::Region) * vo::MaxRegions);
    return error;
}

// efi_map (#676, EfiMap.hpp): boot_args and the raw EFI memory map boot.efi/OpenCore passed in,
// read as i386_vm_init reads it, with every pair of descriptors that share pages.
struct EfiMapSymbols {
    const uint8_t *peState = nullptr;               // &PE_state
    vm_offset_t (*ptovirt)(vm_offset_t) = nullptr;  // ml_static_ptovirt
};
EfiMapSymbols efiMapSymbols;
bool efiMapReady;

constexpr size_t EfiMapTextSize = 98304;  // 512 descriptors at under 130 characters, 64 pairs, 64 descents

int efiMapSysctl SYSCTL_HANDLER_ARGS {
    namespace em = bsw::efimap;
    if (!root()) return EPERM;  // the readout carries kernel pointers
    if (!__atomic_load_n(&efiMapReady, __ATOMIC_ACQUIRE)) return ENOTSUP;
    NofaultMem mem{pvSymbols.nofaultCopy};
    uintptr_t bootArgs = 0;
    if (!mem.copy(uintptr_t(efiMapSymbols.peState) + em::PEStateBootArgs, &bootArgs, sizeof(bootArgs)) || !bootArgs)
        return EFAULT;
    auto *raw = static_cast<uint8_t *>(IOMalloc(em::BootArgsBytes));
    auto *desc = static_cast<em::Descriptor *>(IOMalloc(sizeof(em::Descriptor) * em::MaxDescriptors));
    auto *pairs = static_cast<bsw::Overlap *>(IOMalloc(sizeof(bsw::Overlap) * em::MaxListed));
    char *text = static_cast<char *>(IOMalloc(EfiMapTextSize));
    int error = ENOMEM;
    if (raw && desc && pairs && text) {
        error = EFAULT;
        if (mem.copy(bootArgs, raw, em::BootArgsBytes)) {
            const em::BootArgs b = em::decodeBootArgs(raw);
            size_t used = 0;
            auto add = [&](int written) {
                if (written > 0) used = used + size_t(written) < EfiMapTextSize ? used + size_t(written) : EfiMapTextSize - 1;
            };
            add(snprintf(text, EfiMapTextSize,
                         "efi_map boot_args=0x%lx rev=0x%x ver=0x%x efiMode=0x%x debugMode=0x%x flags=0x%x map=0x%x size=0x%x "
                         "dsize=0x%x dver=0x%x dt=0x%x dtlen=0x%x kaddr=0x%x ksize=0x%x rt=0x%x rtcount=0x%x rtvirt=0x%llx "
                         "systab=0x%x kslide=0x%x perf=0x%x/0x%x keystore=0x%x/0x%x bootmem=0x%llx/0x%llx physmem=0x%llx "
                         "apfs=0x%x/0x%x\n",
                         bootArgs, b.revision, b.version, b.efiMode, b.debugMode, b.flags, b.memoryMap, b.memoryMapSize,
                         b.descriptorSize, b.descriptorVersion, b.deviceTreeP, b.deviceTreeLength, b.kaddr, b.ksize,
                         b.rtPageStart, b.rtPageCount, b.rtVirtualPageStart, b.efiSystemTable, b.kslide, b.perfStart,
                         b.perfSize, b.keyStoreStart, b.keyStoreSize, b.bootMemStart, b.bootMemSize, b.physicalMemorySize,
                         b.apfsStart, b.apfsSize));
            const uintptr_t map = b.memoryMap ? uintptr_t(efiMapSymbols.ptovirt(b.memoryMap)) : 0;
            const em::Map m = em::readMap(mem, map, b.memoryMapSize, b.descriptorSize, desc, em::MaxDescriptors);
            static const char *const status[] = {"no map", "bad descriptor size", "complete", "short"};
            const int si = m.status == em::Status::NoMap ? 0 : m.status == em::Status::BadStride ? 1 : m.status == em::Status::Ok ? 2 : 3;
            add(snprintf(text + used, EfiMapTextSize - used, "map virt=0x%lx descriptors=%u read=%u %s\n", map, m.total, m.read,
                         status[si]));
            for (uint32_t i = 0; i < m.read; ++i) {
                const em::Descriptor &d = desc[i];
                add(snprintf(text + used, EfiMapTextSize - used,
                             "d%u type=%u %s phys=0x%llx pages=0x%llx pn=0x%llx-0x%llx attr=0x%llx virt=0x%llx\n", i, d.type,
                             em::typeName(d.type), d.physicalStart, d.pages, d.firstPage(), d.pages ? d.lastPage() : d.firstPage(),
                             d.attribute, d.virtualStart));
            }
            const uint32_t found = em::overlaps(desc, m.read, pairs, em::MaxListed);
            add(snprintf(text + used, EfiMapTextSize - used, "descriptor overlaps: %u\n", found));
            for (uint32_t k = 0; k < found && k < em::MaxListed; ++k)
                add(snprintf(text + used, EfiMapTextSize - used, "  d%u d%u 0x%llx-0x%llx\n", pairs[k].i, pairs[k].j,
                             pairs[k].first, pairs[k].last));
            uint32_t at[em::MaxListed];
            const uint32_t descents = em::unsorted(desc, m.read, at, em::MaxListed);
            add(snprintf(text + used, EfiMapTextSize - used, "unsorted at: %u", descents));
            for (uint32_t k = 0; k < descents && k < em::MaxListed; ++k) add(snprintf(text + used, EfiMapTextSize - used, " d%u", at[k]));
            add(snprintf(text + used, EfiMapTextSize - used, "\n"));
            error = SYSCTL_OUT(req, text, used + 1);
        }
    }
    if (text) IOFree(text, EfiMapTextSize);
    if (pairs) IOFree(pairs, sizeof(bsw::Overlap) * em::MaxListed);
    if (desc) IOFree(desc, sizeof(em::Descriptor) * em::MaxDescriptors);
    if (raw) IOFree(raw, em::BootArgsBytes);
    return error;
}

// kern.bigsurf_watchdog.pv_base / pv_count: the page range pv_probe reads (count 1..64).
int pvRangeSysctl(struct sysctl_req *req, bool isBase) {
    const uint64_t range = __atomic_load_n(&pvRange, __ATOMIC_RELAXED);
    uint64_t value = isBase ? bsw::pv::rangeBase(range) : bsw::pv::rangeCount(range);
    int error = 0;
    if (isBase) error = SYSCTL_OUT(req, &value, sizeof(value));
    else { int count = int(value); error = SYSCTL_OUT(req, &count, sizeof(count)); }
    if (error || !req->newptr) return error;
    if (!root()) return EPERM;
    if (isBase) {
        if (req->newlen != sizeof(value)) return EINVAL;
        error = SYSCTL_IN(req, &value, sizeof(value));
    } else {
        int count = 0;
        if (req->newlen != sizeof(count)) return EINVAL;
        error = SYSCTL_IN(req, &count, sizeof(count));
        value = count < 0 ? 0 : uint64_t(count);
    }
    if (error) return error;
    uint64_t old = __atomic_load_n(&pvRange, __ATOMIC_RELAXED), next;
    do {
        const uint64_t base = isBase ? value : bsw::pv::rangeBase(old);
        const uint64_t count = isBase ? bsw::pv::rangeCount(old) : value;
        if (!bsw::pv::validRange(base, count)) return EINVAL;
        next = bsw::pv::packRange(uint32_t(base), uint32_t(count));
    } while (!__atomic_compare_exchange_n(&pvRange, &old, next, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    return 0;
}
int pvBaseSysctl SYSCTL_HANDLER_ARGS { return pvRangeSysctl(req, true); }
int pvCountSysctl SYSCTL_HANDLER_ARGS { return pvRangeSysctl(req, false); }
}  // namespace

SYSCTL_NODE(_kern, OID_AUTO, bigsurf_watchdog, CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, "BigSurf restart-on-stall watchdog (#113)");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, beat, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, beatSysctl, "I",
            "root: write 1..4 entering a phase, 0 after a complete round, 0x10000|phase<<12|errno on failure");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, stop, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, stopSysctl, "I",
            "root: write 1 to disarm until the next beat (daemon SIGTERM)");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, testSysctl, "I",
            "root: write 1 to ignore beats from now on; panics one timeout after the last beat");
// CTLFLAG_KERN: kernel callers (BigSurfSched's shadow gate) may read it; sysctl_root refuses them otherwise.
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED, nullptr, 0,
            statusSysctl, "A", "watchdog state");
// Separate from status, whose length BigSurfSched's shadow gate reads into a fixed buffer.
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, net, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            netSysctl, "A", "seconds each Ethernet-family interface's packet counts have been still");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, disk, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            diskSysctl, "A", "seconds each block storage driver has completed no operation; USB port state");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, pv_panic_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            pvPanicStatusSysctl, "A", "passive panic PV readiness and budgets (#676; root)");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, pv_probe, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            pvProbeSysctl, "A", "pmap PV head table entries of pages pv_base..pv_base+pv_count-1 (root; #676)");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, pv_base, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            pvBaseSysctl, "Q", "first physical page number pv_probe reads");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, pv_count, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            pvCountSysctl, "I", "number of pages pv_probe reads (1..64)");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, vm_owner, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            vmOwnerSysctl, "A", "boot memory regions and vm_pages[] entries of the pv_base window (root; #676)");
SYSCTL_PROC(_kern_bigsurf_watchdog, OID_AUTO, efi_map, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            efiMapSysctl, "A", "boot_args and the EFI memory map descriptors, overlaps and descents (root; #676)");

namespace {
bool watchdogRunning;  // set before the patcher callback is registered; status() is the watchdog's

void patcherLoaded(void *, KernelPatcher &patcher) {
    auto solve = [&](const char *name) {
        auto address = patcher.solveSymbol(KernelPatcher::KernelID, name);
        patcher.clearError();
        return address;
    };
    const auto uuid = solve("_kernel_uuid_string");
    if (!uuid || memcmp(reinterpret_cast<const void *>(uuid), KernelUUID, sizeof(KernelUUID))) {
        __atomic_store_n(&panicUUIDState, 1U, __ATOMIC_RELEASE);
        if (watchdogRunning) status("running; not kernel 25G241: no NMI backtraces, no shutdown check");
        return;
    }
    PvSymbols pv;
    pv.pvHead = reinterpret_cast<const uintptr_t *>(solve("_pv_head_table"));
    pv.attrs = reinterpret_cast<const uintptr_t *>(solve("_pmap_phys_attributes"));
    pv.lastManaged = reinterpret_cast<const uint32_t *>(solve("_last_managed_page"));
    pv.kernelPmap = reinterpret_cast<const uintptr_t *>(solve("_kernel_pmap"));
    pv.lockTable = reinterpret_cast<const uintptr_t *>(solve("_pv_lock_table"));
    pv.disablePreemption = reinterpret_cast<void (*)()>(solve("__disable_preemption"));
    pv.enablePreemption = reinterpret_cast<void (*)()>(solve("__enable_preemption"));
    pv.nofaultCopy = reinterpret_cast<vm_size_t (*)(vm_offset_t, vm_offset_t, vm_size_t)>(solve("_ml_nofault_copy"));
    pvSymbols = pv;
    __atomic_store_n(&pvReady, pv.pvHead && pv.attrs && pv.lastManaged && pv.kernelPmap, __ATOMIC_RELEASE);
    VmOwnerSymbols vo;
    vo.regions = reinterpret_cast<const uint8_t *>(solve("_pmap_memory_regions"));
    vo.regionCount = reinterpret_cast<const uint32_t *>(solve("_pmap_memory_region_count"));
    vo.vmPages = reinterpret_cast<const uintptr_t *>(solve("_vm_pages"));
    vo.vmPagesCount = reinterpret_cast<const uint32_t *>(solve("_vm_pages_count"));
    vmOwnerSymbols = vo;
    __atomic_store_n(&vmOwnerReady, vo.regions && vo.regionCount && vo.vmPages && vo.vmPagesCount && pv.nofaultCopy,
                     __ATOMIC_RELEASE);
    EfiMapSymbols em;
    em.peState = reinterpret_cast<const uint8_t *>(solve("_PE_state"));
    em.ptovirt = reinterpret_cast<vm_offset_t (*)(vm_offset_t)>(solve("_ml_static_ptovirt"));
    efiMapSymbols = em;
    __atomic_store_n(&efiMapReady, em.peState && em.ptovirt && pv.nofaultCopy, __ATOMIC_RELEASE);
    __atomic_store_n(&inShutdown, reinterpret_cast<InShutdown>(solve("_get_system_inshutdown")), __ATOMIC_RELEASE);
    __atomic_store_n(&panicLogAppend, reinterpret_cast<PanicLogAppend>(solve("_paniclog_append_noflush")), __ATOMIC_RELEASE);
    __atomic_store_n(&nmipiPanic, reinterpret_cast<NmipiPanic>(solve("_NMIPI_panic")), __ATOMIC_RELEASE);
    panicPvSymbols.tables = {uintptr_t(pv.pvHead), uintptr_t(pv.attrs), uintptr_t(pv.lastManaged),
                             uintptr_t(pv.kernelPmap), uintptr_t(pv.lockTable)};
    panicPvSymbols.copy = pv.nofaultCopy;
    panicPvSymbols.append = __atomic_load_n(&panicLogAppend, __ATOMIC_ACQUIRE);
    panicPvSymbols.halted = reinterpret_cast<boolean_t (*)()>(solve("_mp_kdp_all_cpus_halted"));
    panicPvSymbols.gate = solve("_coprocessor_cross_panic_enabled");
    __atomic_store_n(&panicUUIDState, 2U, __ATOMIC_RELEASE);
    __atomic_store_n(&panicPublished, true, __ATOMIC_RELEASE);
    if (!watchdogRunning) return;
    status(!nmipiPanic       ? "running; NMIPI_panic not found"
           : panicLogAppend ? "running; NMI backtraces available, reason first in the panic log"
                            : "running; NMI backtraces available; paniclog_append_noflush not found");
}

void start() {
    char argument[16] = {};
    const bool present = PE_parse_boot_arg_str("bigsurf-watchdog", argument, sizeof(argument));
    watchdog.configure(bsw::parseArgument(present ? argument : nullptr));
    // Passive diagnostics do not depend on heartbeat enablement or its allocations.
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_pv_panic_status);
    const bool callbackOK = lilu.onPatcherLoad(patcherLoaded) == LiluAPI::Error::NoError;
    lock = IOSimpleLockAlloc();
    probeCall = thread_call_allocate(probe, nullptr);
    netCall = thread_call_allocate(netSample, nullptr);
    diskCall = thread_call_allocate(diskSample, nullptr);
    if (!lock || !probeCall || !netCall || !diskCall) { status("inactive: allocation failed"); return; }
    probeNs = nowNs();
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_beat);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_stop);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_test);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_status);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_net);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_disk);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_pv_probe);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_pv_base);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_pv_count);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_vm_owner);
    sysctl_register_oid(&sysctl__kern_bigsurf_watchdog_efi_map);
    thread_t thread = nullptr;
    if (!watchdog.config.enabled) {
        status("disabled by bigsurf-watchdog=0");
    } else if (kernel_thread_start(watchdogThread, nullptr, &thread) != KERN_SUCCESS) {
        status("inactive: thread start failed");
    } else {
        thread_precedence_policy_data_t precedence = {14};  // BASEPRI_KERNEL 81 + 14 = MAXPRI_KERNEL 95
        const bool raised = thread_policy_set(thread, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&precedence),
                                              THREAD_PRECEDENCE_POLICY_COUNT) == KERN_SUCCESS;
        thread_deallocate(thread);
        status(raised ? "running; waiting for the first beat" : "running at default priority; waiting for the first beat");
        watchdogRunning = true;
    }
    if (!callbackOK && watchdogRunning) status("running; Lilu callback failed: no NMI backtraces");
}
}  // namespace

// LILU_CUSTOM_IOKIT_INIT retains Lilu's module bootstrap and non-unload policy,
// replacing only its default IOService (the same pattern as BigSurfSched).
class EXPORT BigSurfWatchdog : public IOService {
    OSDeclareDefaultStructors(BigSurfWatchdog)
public:
    bool start(IOService *provider) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                 void *param1, void *param2, void *param3, void *param4) override;
};
OSDefineMetaClassAndStructors(BigSurfWatchdog, IOService)
bool BigSurfWatchdog::start(IOService *provider) {
    if (!ADDPR(startSuccess) || !IOService::start(provider)) return false;
    OSNumber *priority = OSNumber::withNumber(0ULL, 32);
    if (!priority) return false;
    const bool propertySet = setProperty(gIOPlatformPanicActionKey, priority);
    priority->release();
    if (!propertySet) return false;
    registerService();  // publishes the priority-zero platform panic action
    __atomic_store_n(&panicRegistered, true, __ATOMIC_RELEASE);
    return true;
}
IOReturn BigSurfWatchdog::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                             void *param1, void *param2, void *param3, void *param4) {
    if (functionName == gIOPlatformPanicActionKey) {
        // param1 priority, param2 action, param3 details; never forward panic
        // messages (including ones we intentionally ignore) to the superclass.
        if (uintptr_t(param2) == kPEPanicBegin) panicPvBegin(kPEPanicBegin);
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME), parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal, nullptr, 0, nullptr, 0, nullptr, 0,
    KernelVersion::Tahoe, KernelVersion::Tahoe, start
};
