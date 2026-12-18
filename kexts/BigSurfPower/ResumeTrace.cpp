// #965 H1.3b: the resume trace (ResumeTrace.hpp), run by its own IOService.
//
// Where each stage runs, and what it may touch:
//   sleep-action, kernel-active, wake-action   platform actions, priority 0x7fffff80: last of the sleep actions,
//       first of the active and wake actions. kernel-active runs with interrupts off on the one running CPU,
//       before hibernate_machine_init (IOPlatformActions.cpp IOCPURunPlatformActiveActions), so it does three
//       port writes and one port read on kext data, which is wired and restored by the booter; nothing else.
//   will-sleep and the wake stages from wake-will on   the root domain's priority messages on its work loop.
//       They update the record and start a thread call that writes the NVRAM text, so the power change never
//       waits for the variable store. During an opted-in type-7 wake, a terminal shutdown/restart
//       notification flushes its record synchronously, before XNU halts the platform.
// Read at the next boot: `nvram bigsurf-resume-trace` (kept until the next will-sleep) and this service's
// BigSurfResumeTrace dictionary (`ioreg -rc BigSurfResumeTrace -l`), whose cmos-at-start is the byte the last
// cycle left. start() runs before the first ACPI device registers (RTCWake.cpp, #960), so AppleRTC has not
// attached when the byte is read. -bsp-trace-off (or -bsp-off) disables the trace; bsp-trace-cmos=<index>
// moves the byte inside 0x60-0x77, and bsp-trace-cmos=0 leaves the CMOS alone (NVRAM stages only).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <architecture/i386/pio.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "ResumeTrace.hpp"
#include "S0ixFirmware.hpp"

extern "C" boolean_t ml_set_interrupts_enabled(boolean_t enable);

namespace {
using namespace bsp::resume;
struct Ports {
    uint8_t in8(uint16_t port) {return inb(port);}
    void out8(uint16_t port, uint8_t value) {outb(port, value);}
    boolean_t enter() {return ml_set_interrupts_enabled(false);}
    void leave(boolean_t state) {ml_set_interrupts_enabled(state);}
};
constexpr uint32_t ActionPriority = 0x7fffff80;
constexpr char TraceKey[] = "bigsurf-resume-trace";
constexpr size_t TextMax = 320;

// Static, so the platform actions need no object: the cycle and index are set from thread context before the
// actions can run; marks/misses are counted by the actions and published from thread context.
uint8_t cmosIndex;
uint32_t cycle;
uint32_t marks, misses;
IOLock *lock;            // current, previous
Record current, previous;
thread_call_t writer;

uint32_t uptimeMS() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return uint32_t(ns / 1000000);
}

size_t text(char *out, size_t size, const Record &r) {
    char hib[12];
    if (r.hibKnown) snprintf(hib, sizeof(hib), "%x", r.hib);
    else snprintf(hib, sizeof(hib), "-");
    const char *wdog = !r.deepIdle ? "" : r.swWatchdogBoot < 0 ? " swd=-" :
                       r.swWatchdogBoot ? " swd=1" : " swd=0";
    const int n = snprintf(out, size, "c=%u s=%s t=%u cap=%x>%x hib=%s wake=%s%s", r.cycle, name(r.stage), r.ms,
                           r.from, r.to, hib, r.wake[0] ? r.wake : "-", wdog);
    return n < 0 ? 0 : (size_t(n) < size ? size_t(n) : size - 1);
}

void put(OSDictionary *d, const char *key, uint64_t value, unsigned bits) {
    if (OSNumber *n = OSNumber::withNumber(value, bits)) {d->setObject(key, n); n->release();}
}
void put(OSDictionary *d, const char *key, const char *value) {
    if (OSString *s = OSString::withCString(value)) {d->setObject(key, s); s->release();}
}
}

class BigSurfResumeTrace : public IOService {
    OSDeclareDefaultStructors(BigSurfResumeTrace)
public:
    bool start(IOService *provider) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
private:
    static IOReturn power(void *target, void *, UInt32 message, IOService *, void *argument, vm_size_t argSize);
    static bool rootPublished(void *target, void *, IOService *, IONotifier *);
    static void write(thread_call_param_t target, thread_call_param_t);
    void listen();
    void state(const char *value) {setProperty("BigSurfResumeTraceState", value);}
    OSDictionary *atStart_ {};
    bool s0ix_ {};
    OSObject *paramsAtWillSleep_ {}; // retained under lock, until the next wake or sleep
    IONotifier *interest_ {}, *rootWait_ {};
};

OSDefineMetaClassAndStructors(BigSurfResumeTrace, IOService)

static_assert(MsgWillSleep == kIOMessageSystemWillSleep && MsgHasPoweredOn == kIOMessageSystemHasPoweredOn &&
                  MsgCapabilityChange == kIOMessageSystemCapabilityChange, "root domain messages");
static_assert(MsgWillPowerOff == kIOMessageSystemWillPowerOff && MsgWillRestart == kIOMessageSystemWillRestart,
              "root domain shutdown messages");
static_assert(CapWillChange == kIOPMSystemCapabilityWillChange && CapDidChange == kIOPMSystemCapabilityDidChange &&
                  CapCPU == kIOPMSystemCapabilityCPU && CapGraphics == kIOPMSystemCapabilityGraphics,
              "capability change ABI");

IOReturn BigSurfResumeTrace::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3,
                                                  void *p4) {
    const Stage s = action(name ? name->getCStringNoCopy() : nullptr);
    if (s == Stage::None) return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
    if (cmosIndex) {
        Ports io;
        if (mark(io, cmosIndex, cycle, s)) ++marks;
        else ++misses;
    }
    return kIOReturnSuccess;
}

IOReturn BigSurfResumeTrace::power(void *target, void *, UInt32 message, IOService *, void *argument,
                                   vm_size_t argSize) {
    auto *self = static_cast<BigSurfResumeTrace *>(target);
    Change change {};
    const Change *cap = nullptr;
    if (message == kIOMessageSystemCapabilityChange && argument &&
        argSize >= sizeof(IOPMSystemCapabilityChangeParameters)) {
        const auto *p = static_cast<const IOPMSystemCapabilityChangeParameters *>(argument);
        change = {p->changeFlags, p->fromCapabilities, p->toCapabilities};
        cap = &change;
    }
    const Stage s = classify(message, cap);
    if (s == Stage::None || (terminal(s) && !self->s0ix_)) return kIOReturnSuccess;
    // What the root domain decided dark or full wake from (IOPMrootDomain.cpp powerChangeDone), read once.
    bool hibKnown = false;
    uint32_t hib = 0;
    char wake[sizeof(current.wake)] {};
    IOService *root = getPMRootDomain();
    OSObject *params = nullptr;
    uint32_t sleepType = 0;
    int8_t watchdogBoot = -1;
    if (self->s0ix_ && root && (s == Stage::WillSleep || s == Stage::WakeWill))
        params = root->copyProperty("IOPMSystemSleepParameters");
    if (s == Stage::WakeWill && root) {
        if (self->s0ix_) {
            OSObject *type = root->copyProperty("IOPMSystemSleepType");
            if (auto *number = OSDynamicCast(OSNumber, type)) sleepType = number->unsigned32BitValue();
            if (type) type->release();
            // kIOPMSleepWakeWdogRebootKey (XNU IOPMPrivate.h) is synthesized by copyProperty(const char *).
            OSObject *flag = root->copyProperty("SWWdogTriggeredRestart");
            if (flag == kOSBooleanTrue || flag == kOSBooleanFalse) watchdogBoot = (flag == kOSBooleanTrue);
            if (flag) flag->release();
        }
        OSObject *o = root->copyProperty("IOHibernateOptions");   // kIOHibernateOptionsKey
        if (OSNumber *n = OSDynamicCast(OSNumber, o)) {hibKnown = true; hib = n->unsigned32BitValue();}
        if (o) o->release();
        o = root->copyProperty(kIOPMRootDomainWakeTypeKey);
        if (OSString *t = OSDynamicCast(OSString, o)) strlcpy(wake, t->getCStringNoCopy(), sizeof(wake));
        if (o) o->release();
    }
    IOLockLock(lock);
    if (!advance(current, previous, s, uptimeMS(), cap)) {
        IOLockUnlock(lock);
        if (params) params->release();
        return kIOReturnSuccess;
    }
    cycle = current.cycle;
    if (s == Stage::WillSleep) {
        if (self->paramsAtWillSleep_) self->paramsAtWillSleep_->release();
        self->paramsAtWillSleep_ = params;
        params = nullptr;
    }
    if (s == Stage::WakeWill) {
        auto *data = OSDynamicCast(OSData, params);
        current.deepIdle = data && bsp::s0ix::finalDeepIdle(
            static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength(), sleepType,
            params != self->paramsAtWillSleep_);
        current.swWatchdogBoot = watchdogBoot;
        if (self->paramsAtWillSleep_) { self->paramsAtWillSleep_->release(); self->paramsAtWillSleep_ = nullptr; }
        current.hibKnown = hibKnown;
        current.hib = hib;
        strlcpy(current.wake, wake, sizeof(current.wake));
    }
    if (!terminal(s)) thread_call_enter(writer);
    IOLockUnlock(lock);
    if (params) params->release();
    if (terminal(s)) {
        // Halt/restart notifies priority clients synchronously in thread context. The terminal record
        // prevents any later enqueue. ONCE cancel-wait drains both queued and in-flight writes.
        thread_call_cancel_wait(writer);
        write(self, nullptr);
    }
    return kIOReturnSuccess;
}

// The NVRAM text and the registry copy of it. Committed at once through IODTNVRAM's force-sync key, as
// BigSurfSched's guard record is (the plain sync key is rate-limited).
void BigSurfResumeTrace::write(thread_call_param_t target, thread_call_param_t) {
    auto *self = static_cast<BigSurfResumeTrace *>(target);
    IOLockLock(lock);
    const Record now = current, before = previous;
    IOLockUnlock(lock);
    char line[TextMax];
    size_t n = text(line, sizeof(line), now);
    if (before.stage != Stage::None && n + 4 < sizeof(line)) {
        n += size_t(snprintf(line + n, sizeof(line) - n, " | "));
        n += text(line + n, sizeof(line) - n, before);
    }
    bool stored = false;
    if (IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane)) {
        if (OSData *d = OSData::withBytes(line, unsigned(n))) {
            stored = options->setProperty(TraceKey, d);
            d->release();
        }
        if (OSString *v = OSString::withCString("IONVRAM-FORCESYNCNOW-PROPERTY")) {
            options->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", v);
            v->release();
        }
        options->release();
    }
    if (!self) return;
    OSDictionary *d = self->atStart_ ? OSDictionary::withDictionary(self->atStart_, 8) : OSDictionary::withCapacity(8);
    if (!d) return;
    put(d, "this-boot", line);
    d->setObject("nvram-stored", stored ? kOSBooleanTrue : kOSBooleanFalse);
    put(d, "cmos-marks", marks, 32);
    put(d, "cmos-misses", misses, 32);
    self->setProperty("BigSurfResumeTrace", d);
    d->release();
}

void BigSurfResumeTrace::listen() {
    if (!interest_ && getPMRootDomain())
        interest_ = registerPrioritySleepWakeInterest(&BigSurfResumeTrace::power, this, nullptr);
    state(interest_ ? "ready" : "inactive: sleep interest registration failed");
}

bool BigSurfResumeTrace::rootPublished(void *target, void *, IOService *, IONotifier *) {
    static_cast<BigSurfResumeTrace *>(target)->listen();
    return true;
}

bool BigSurfResumeTrace::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    char flag[4] {};
    if (PE_parse_boot_argn("-bsp-trace-off", flag, sizeof(flag)) || PE_parse_boot_argn("-bsp-off", flag, sizeof(flag))) {
        state("off: -bsp-trace-off or -bsp-off");
        return true;
    }
    int on = 0;
    s0ix_ = PE_parse_boot_argn("bigsurf-s0ix", &on, sizeof(on)) && on == 1;
    lock = IOLockAlloc();
    writer = s0ix_ ? thread_call_allocate_with_options(&BigSurfResumeTrace::write, this,
                                                      THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE)
                   : thread_call_allocate(&BigSurfResumeTrace::write, this);
    if (!lock || !writer) {
        state("inactive: no lock or thread call");
        return true;
    }
    uint32_t index = DefaultIndex;
    const bool chosen = PE_parse_boot_argn("bsp-trace-cmos", &index, sizeof(index));
    cmosIndex = usableIndex(index) ? uint8_t(index) : 0;
    atStart_ = OSDictionary::withCapacity(8);
    if (atStart_) {
        put(atStart_, "cmos-index", cmosIndex, 8);
        if (chosen && !cmosIndex) put(atStart_, "cmos", index ? "off: bsp-trace-cmos is outside 0x60-0x77" : "off: bsp-trace-cmos=0");
        if (cmosIndex) {
            // What the last cycle of the boot before this one left: its stage when the byte is the trace's.
            Ports io;
            const uint8_t byte = peek(io, cmosIndex);
            uint32_t lastCycle = 0;
            Stage last = Stage::None;
            put(atStart_, "cmos-at-start", byte, 8);
            put(atStart_, "cmos-at-start-stage", decode(byte, lastCycle, last) ? name(last) : "none");
            if (last != Stage::None) put(atStart_, "cmos-at-start-cycle-mod-4", lastCycle, 8);
        }
        setProperty("BigSurfResumeTrace", atStart_);
    }
    setProperty("IOPlatformSleepAction", uint64_t(ActionPriority), 32);
    setProperty("IOPlatformActiveAction", uint64_t(ActionPriority), 32);
    setProperty("IOPlatformWakeAction", uint64_t(ActionPriority), 32);
    if (getPMRootDomain()) {
        listen();
    } else {
        state("waiting for IOPMrootDomain");
        OSDictionary *root = serviceMatching("IOPMrootDomain");
        if (root) {
            rootWait_ = addMatchingNotification(gIOFirstPublishNotification, root, &BigSurfResumeTrace::rootPublished,
                                                this, nullptr);
            root->release();
        }
    }
    registerService();   // installs the platform actions (IOService.cpp registerService)
    return true;
}
