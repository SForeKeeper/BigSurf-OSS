// SPDX-License-Identifier: MIT
#include "S0ixFirmware.hpp"
#include "S0ixHandoff.hpp"
#include "S0ixPlatform.hpp"
#include "S0ixTrace.hpp"
#include "Standby.hpp"
#include "StandbyPeer.hpp"
#include "UnboundPci.hpp"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <architecture/i386/pio.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

namespace {
using namespace bsp::s0ix;

constexpr uint32_t ActionPriority = 0x7fffffc0;
constexpr uint32_t AppleDeepIdleFallback = 1U << 16;
constexpr const char *SleepParametersKey = "IOPMSystemSleepParameters";
constexpr const char *SleepActionKey = "IOPlatformSleepAction";
constexpr const char *WakeActionKey = "IOPlatformWakeAction";
constexpr char TraceKey[] = "bigsurf-s0ix-trace";

// The trace's NVRAM text (S0ixTrace.hpp), one line of key=value pairs. "step" ends in '*' while its _DSM call
// has not returned; the fields after s0's first value exist from stage woke on. Returns the length written.
size_t traceText(char *out, size_t size, const Trace &t) {
    int n = snprintf(out, size, "b=%08x c=%u s=%s step=%c%u%s att=%x erc=%x xrc=%x ltr=%x pmcsr=%x/%x s0=%u",
                     t.boot, t.cycle, name(t.stage), t.stepVendor == DsmVendor::Intel ? 'i' : 'm', t.stepFunction,
                     t.stepReturned ? "" : "*", t.attempted, t.entryRc, t.exitRc, t.ltrSaved, t.ipuPmcsr,
                     t.npuPmcsr, t.slpS0Before);
    if (n < 0) return 0;
    if (size_t(n) >= size) return size - 1;
    if (!t.cpuValid) return size_t(n);
    const auto &c = t.cpu;
    const int m = snprintf(out + n, size - size_t(n),
                           ">%u c10=%llx>%llx/%u wait_ms=%llu cpu=%s ap=%x/%x wake=%s:%x stray=%x "
                           "vec=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x gpe=%08x,%08x,%08x,%08x "
                           "gpe_en=%08x,%08x,%08x,%08x pm1=%x/%x alive=%u",
                           c.slpS0After, c.pc10Before, c.pc10After, unsigned(c.pc10Valid), c.waitNS / 1000000,
                           c.result, c.parked, c.restarted, name(t.wake.source), t.wake.detail, t.wake.stray,
                           c.vectors[0], c.vectors[1], c.vectors[2], c.vectors[3], c.vectors[4], c.vectors[5],
                           c.vectors[6], c.vectors[7], c.gpeStatus[0], c.gpeStatus[1], c.gpeStatus[2],
                           c.gpeStatus[3], c.gpeEnable[0], c.gpeEnable[1], c.gpeEnable[2], c.gpeEnable[3],
                           c.pm1Status, c.pm1Enable, t.aliveSeconds);
    if (m < 0) return size_t(n);
    return size_t(n) + size_t(m) < size ? size_t(n) + size_t(m) : size - 1;
}

// Stores the trace in NVRAM and commits it before returning, through IODTNVRAM's force-sync key as
// BigSurfResumeTrace does (the plain sync key is rate-limited). Thread context only: the variable store takes
// locks and may block. A failed store is not reported; the next stage writes the whole record again.
// The cycle before this one follows after " | p:" in short form: a wake nobody asked for ends in dark wake,
// from which macOS sleeps again by itself, and that second cycle must not erase why the first one woke.
struct PersistTrace {
    const Trace &previous;
    void operator()(const Trace &trace) {
        char line[768];
        size_t n = traceText(line, sizeof(line), trace);
        if (previous.stage != TraceStage::None && n + 1 < sizeof(line)) {
            const auto &p = previous;
            const int m = snprintf(line + n, sizeof(line) - n, " | p: c=%u s=%s s0=%u>%u wait_ms=%llu wake=%s:%x "
                                   "stray=%x alive=%u", p.cycle, name(p.stage), p.slpS0Before, p.cpu.slpS0After,
                                   p.cpu.waitNS / 1000000, name(p.wake.source), p.wake.detail, p.wake.stray,
                                   p.aliveSeconds);
            if (m > 0) n = n + size_t(m) < sizeof(line) ? n + size_t(m) : sizeof(line) - 1;
        }
        IORegistryEntry *options = IORegistryEntry::fromPath("/options", gIODTPlane);
        if (!options) return;
        if (OSData *data = OSData::withBytes(line, unsigned(n))) {
            options->setProperty(TraceKey, data);
            data->release();
        }
        if (OSString *now = OSString::withCString("IONVRAM-FORCESYNCNOW-PROPERTY")) {
            options->setProperty("IONVRAM-FORCESYNCNOW-PROPERTY", now);
            now->release();
        }
        options->release();
    }
};

const uint8_t *bytes(const OSData *data) {
    return data ? static_cast<const uint8_t *>(data->getBytesNoCopy()) : nullptr;
}

template <typename T>
void drop(T *&object) {
    if (object) object->release();
    object = nullptr;
}

struct DsmCalls {
    IOACPIPlatformDevice *pepd {};
    OSData *uuid[2] {};
    OSNumber *rev0 {}, *rev1 {}, *function[10] {};
    OSArray *empty {};
    IOReturn rc {};

    bool prepare() {
        uuid[0] = OSData::withBytes(Intel.bytes, sizeof(Intel.bytes));
        uuid[1] = OSData::withBytes(Microsoft.bytes, sizeof(Microsoft.bytes));
        rev0 = OSNumber::withNumber(0ULL, 32);
        rev1 = OSNumber::withNumber(1ULL, 32);
        empty = OSArray::withCapacity(1);
        if (!uuid[0] || !uuid[1] || !rev0 || !rev1 || !empty) return false;
        for (unsigned i = 0; i < sizeof(function) / sizeof(function[0]); ++i) {
            function[i] = OSNumber::withNumber(uint64_t(i), 32);
            if (!function[i]) return false;
        }
        return true;
    }

    void clear() {
        drop(pepd);
        for (auto &object : uuid) drop(object);
        drop(rev0);
        drop(rev1);
        for (auto &object : function) drop(object);
        drop(empty);
    }

    IOReturn call(DsmVendor vendor, OSNumber *revision, unsigned fn, OSObject *&result) {
        OSObject *args[] = {uuid[unsigned(vendor)], revision, function[fn], empty};
        return pepd->evaluateObject("_DSM", &result, args, 4);
    }

    uint32_t mask(DsmVendor vendor) {
        OSObject *result = nullptr;
        const auto status = call(vendor, vendor == DsmVendor::Intel ? rev1 : rev0, 0, result);
        auto *data = status == kIOReturnSuccess ? OSDynamicCast(OSData, result) : nullptr;
        const uint32_t mask = data ? dsmMask(bytes(data), data->getLength()) : 0;
        drop(result);
        return mask;
    }

    bool operator()(DsmVendor vendor, unsigned fn) {
        OSObject *result = nullptr;
        const auto status = call(vendor, rev1, fn, result);
        drop(result);
        if (rc == kIOReturnSuccess) rc = status;
        return status == kIOReturnSuccess;
    }
};

// Separate from the type-7 sleep action: the display gate owns these references for the boot.
DsmCalls displayCalls;
DsmMasks displayMasks {};
DisplayPepd displayPepd;
IOACPIPlatformDevice *displayLpcb {};
const OSSymbol *displayPepdLps0Symbol {};

// Executes the non-GUAM actions of Surface DSDT PEPD._DSM Intel functions 5 and 6 (#1052):
//   1. If \_SB.PC00.LPCB.NTIR exists (CondRefOf), evaluates NTIR(1) on entry and NTIR(0) on exit.
//   2. Invokes StandbyPepdLps0Function on BigSurfThunderbolt under its command gate to assert/clear \_SB.PC00.DPOF.
// Omitting GUAM avoids decrementing MCHBAR PWRU (0x5938) and overwriting PPL1 (0x59a0) while XNU remains live.
bool displayIntelLps0(bool enter) {
    IOReturn status = kIOReturnSuccess;
    if (displayLpcb) {
        OSObject *arg = displayCalls.function[enter ? 1 : 0];
        OSObject *result = nullptr;
        status = displayLpcb->evaluateObject("NTIR", &result, &arg, 1);
        drop(result);
    }
    if (status == kIOReturnSuccess && displayPepdLps0Symbol) {
        auto *match = IOService::serviceMatching(bsp::StandbyPepdLps0Service);
        auto *entry = match ? IOService::copyMatchingService(match) : nullptr;
        drop(match);
        if (auto *service = OSDynamicCast(IOService, entry)) {
            void *arg = reinterpret_cast<void *>(uintptr_t(enter ? 1U : 0U));
            const IOReturn peerRc = service->callPlatformFunction(displayPepdLps0Symbol, true, arg, nullptr, nullptr, nullptr);
            if (peerRc != kIOReturnSuccess && peerRc != kIOReturnUnsupported) status = peerRc;
        }
        drop(entry);
    }
    if (status != kIOReturnSuccess && displayCalls.rc == kIOReturnSuccess) displayCalls.rc = status;
    return status == kIOReturnSuccess;
}

struct DisplayDsmInvoke {
    bool operator()(DsmVendor vendor, unsigned fn) {
        if (vendor == DsmVendor::Intel && (fn == 5 || fn == 6)) return displayIntelLps0(fn == 5);
        return displayCalls(vendor, fn);
    }
};

struct WakeRoutes {
    IOService *apic {};
    const OSSymbol *select {};
    IOReturn sci {}, button {};
    uint8_t lidBefore {}, lidAfter {};
    bool attempted {}, ready {};
};

WakeRoutes *activeRoutes {};

bool validButtonDevice(IOACPIPlatformDevice &gpio) {
    auto *controllers = OSDynamicCast(OSArray, gpio.getProperty("IOInterruptControllers"));
    auto *specifiers = OSDynamicCast(OSArray, gpio.getProperty("IOInterruptSpecifiers"));
    auto *controller = controllers ? OSDynamicCast(OSString, controllers->getObject(0)) : nullptr;
    auto *specifier = specifiers ? OSDynamicCast(OSData, specifiers->getObject(0)) : nullptr;
    auto *memory = gpio.getDeviceMemoryWithIndex(0);
    return controller && controller->isEqualTo("io-apic-0") && specifier &&
           surfaceButtonSpecifier(bytes(specifier), specifier->getLength()) && memory &&
           memory->getPhysicalAddress() == 0xe0750000 && memory->getLength() == 0x10000;
}

IOService *primaryApic() {
    auto *table = IOService::serviceMatching("AppleAPICInterruptController");
    auto *iter = table ? IOService::getMatchingServices(table) : nullptr;
    drop(table);
    if (!iter) return nullptr;
    IOService *result = nullptr;
    while (auto *object = iter->getNextObject()) {
        auto *candidate = OSDynamicCast(IOService, object);
        auto *provider = candidate ? candidate->getProvider() : nullptr;
        if (!provider) continue;
        auto *name = OSDynamicCast(OSString, provider->getProperty("InterruptControllerName"));
        auto *base = OSDynamicCast(OSNumber, candidate->getProperty("Base Vector Number"));
        auto *count = OSDynamicCast(OSNumber, candidate->getProperty("Vector Count"));
        if (name && name->isEqualTo("io-apic-0") && base && base->unsigned32BitValue() == 0x40 &&
            count && count->unsigned32BitValue() > ButtonGsi) {
            result = candidate;
            result->retain();
            break;
        }
    }
    iter->release();
    return result;
}

bool systemEcPresent() {
    // A registered AppleACPIEC may override the ACPI S state after PreSleep. The Surface's
    // ACID0001 and SAM devices use other drivers.
    auto *table = IOService::serviceMatching("AppleACPIEC");
    if (!table) return true;
    auto *ec = IOService::copyMatchingService(table);
    table->release();
    const bool present = ec != nullptr;
    drop(ec);
    return present;
}
}

void bsp::s0ix::configureDisplayPepd(IOACPIPlatformDevice &device, uint32_t &intel, uint32_t &microsoft) {
    if (!displayCalls.prepare()) {
        displayCalls.clear();
        return;
    }
    device.retain();
    displayCalls.pepd = &device;
    if (!displayPepdLps0Symbol) displayPepdLps0Symbol = OSSymbol::withCString(bsp::StandbyPepdLps0Function);
    if (!displayLpcb) {
        auto *entry = IORegistryEntry::fromPath("IOACPIPlane:/_SB/PC00/LPCB");
        auto *lpcb = OSDynamicCast(IOACPIPlatformDevice, entry);
        if (lpcb && lpcb->validateObject("NTIR") == kIOReturnSuccess) displayLpcb = lpcb;
        else drop(entry);
    }
    intel = displayCalls.mask(DsmVendor::Intel);
    microsoft = displayCalls.mask(DsmVendor::Microsoft);
    displayMasks = {intel, microsoft};
}

int32_t bsp::s0ix::enterDisplayPepd(uint32_t &attempted) {
    displayCalls.rc = kIOReturnSuccess;
    DisplayDsmInvoke invoke;
    const bool ok = displayPepd.enter(displayMasks, invoke);
    attempted = displayPepd.pending;
    if (!ok && displayCalls.rc == kIOReturnSuccess) return kIOReturnUnsupported;
    return displayCalls.rc;
}

int32_t bsp::s0ix::leaveDisplayPepd(uint32_t &pending) {
    displayCalls.rc = kIOReturnSuccess;
    DisplayDsmInvoke invoke;
    displayPepd.leave(invoke);
    pending = displayPepd.pending;
    return displayCalls.rc;
}

static uint16_t readPmcsr(const char *primaryId) {
    auto *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return 0xffff;
    auto *id = OSString::withCString(primaryId);
    auto *entry = id && match->setObject(kIOPCIPrimaryMatchKey, id) ? IOService::copyMatchingService(match) : nullptr;
    drop(id);
    drop(match);
    uint16_t value = 0xffff;
    if (auto *device = OSDynamicCast(IOPCIDevice, entry)) value = bsp::s0ix::readConfigPmcsr(*device);
    drop(entry);
    return value;
}

bsp::s0ix::PciPmcsr bsp::s0ix::readPciPmcsr() {
    return {readPmcsr("0x645d8086"), readPmcsr("0x643e8086")};
}

// Single-pass Bus-0 PMCSR readout for Standby.hpp StandbyPciBdf (#1052). Configuration reads only; changes no power
// state and classifies each slot as Absent, Unreadable (D3cold / all-ones Vendor ID), NoPmCap, or Valid PMCSR.
bool bsp::s0ix::readBus0PciPmcsr(uint16_t (&pmcsr)[22], uint8_t (&kind)[22]) {
    static_assert(sizeof(pmcsr) / sizeof(pmcsr[0]) == bsp::standby::StandbyPciFunctions, "Bus-0 PMCSR table size");
    for (unsigned i = 0; i < bsp::standby::StandbyPciFunctions; ++i) {
        pmcsr[i] = 0xffffU;
        kind[i] = uint8_t(PciPmcsrKind::Absent);
    }
    auto *match = IOService::serviceMatching("IOPCIDevice");
    auto *iter = match ? IOService::getMatchingServices(match) : nullptr;
    drop(match);
    if (!iter) return false;
    while (auto *object = iter->getNextObject()) {
        auto *device = OSDynamicCast(IOPCIDevice, object);
        if (!device) continue;
        const int slot = bsp::standby::standbyPciSlot(
            device->getBusNumber(), device->getDeviceNumber(), device->getFunctionNumber());
        if (slot >= 0) kind[slot] = uint8_t(bsp::s0ix::classifyDevicePmcsr(*device, pmcsr[slot]));
    }
    iter->release();
    return true;
}

bool bsp::s0ix::afterAppleS0Setup() {
    WakeRoutes *routes = __atomic_load_n(&activeRoutes, __ATOMIC_ACQUIRE);
    if (!routes) return false;
    routes->attempted = true;
    // This is the same direct, non-waiting AppleAPIC selector Apple's S0
    // callback uses for SCI. Mode 2 leaves all other redirections untouched.
    auto *deepIdle = reinterpret_cast<void *>(uintptr_t(2));
    routes->sci = routes->apic->callPlatformFunction(routes->select, false, deepIdle,
                                                    reinterpret_cast<void *>(uintptr_t(SciGsi)), nullptr, nullptr);
    routes->button = routes->apic->callPlatformFunction(routes->select, false, deepIdle,
                                                       reinterpret_cast<void *>(uintptr_t(ButtonGsi)), nullptr, nullptr);
    if (routes->sci != kIOReturnSuccess || routes->button != kIOReturnSuccess) return false;
    routes->lidBefore = inb(LidGpeEnable);
    if (!(routes->lidBefore & LidGpeMask)) outb(LidGpeEnable, routes->lidBefore | LidGpeMask);
    routes->lidAfter = inb(LidGpeEnable);
    routes->ready = (routes->lidAfter & LidGpeMask) != 0;
    return routes->ready;
}

class BigSurfS0ixPlatform final : public IOService {
    OSDeclareDefaultStructors(BigSurfS0ixPlatform)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;

private:
    void sleep();
    void wake();
    static void alive(thread_call_param_t self, thread_call_param_t);
    void cleanup();
    void report(const char *state);
    const char *configure();

    OSObject *previousParameters_ {};
    uint32_t cycle_ {}, attempts_ {}, earlyType_ {};
    bool cpuArmed_ {};
    IOReturn entryRc_ {}, exitRc_ {};
    DsmCalls dsm_ {};
    DsmMasks masks_ {};
    WakeRoutes routes_ {};
    PciPmcsr sleepPmcsr_ {};
    UnboundPci unboundPci_ {};
    // The sleep trace. The sleep and wake actions write it; alive() writes it between a wake and the next
    // sleep, and only while aliveRun_ is set, which sleep() clears before it waits the timer out.
    Trace trace_ {}, previousTrace_ {};
    thread_call_t alive_ {};
    bool aliveRun_ {};   // atomic
};

OSDefineMetaClassAndStructors(BigSurfS0ixPlatform, IOService)

bool bsp::s0ix::systemSleepPlatformEnabled() {
    int on = 0;
    uint32_t acpi = 0;
    PE_parse_boot_argn("acpi", &acpi, sizeof(acpi));
    return PE_parse_boot_argn("bigsurf-s0ix", &on, sizeof(on)) && on == 1 && !(acpi & AppleDeepIdleFallback);
}

bool BigSurfS0ixPlatform::start(IOService *provider) {
    if (!systemSleepPlatformEnabled() || !IOService::start(provider)) return false;
    if (!setProperty(SleepActionKey, uint64_t(ActionPriority), 32) ||
        !setProperty(WakeActionKey, uint64_t(ActionPriority), 32)) {
        removeProperty(SleepActionKey);
        removeProperty(WakeActionKey);
        return false;
    }
    if (auto *root = getPMRootDomain()) previousParameters_ = root->copyProperty(SleepParametersKey);
    // Low word of the uptime in mach time units at this point of the boot: enough to tell two boots' records
    // apart, which is all the nonce is for.
    trace_.boot = uint32_t(mach_absolute_time());
    alive_ = thread_call_allocate_with_options(&BigSurfS0ixPlatform::alive, this, THREAD_CALL_PRIORITY_HIGH,
                                               THREAD_CALL_OPTIONS_ONCE);
    unboundPci_.start();
    report("registered");
    registerService();
    return true;
}

void BigSurfS0ixPlatform::stop(IOService *provider) {
    __atomic_store_n(&aliveRun_, false, __ATOMIC_RELEASE);
    if (alive_) thread_call_cancel_wait(alive_);
    unboundPci_.stop();
    IOService::stop(provider);
}

void BigSurfS0ixPlatform::free() {
    drop(previousParameters_);
    cleanup();
    if (alive_) thread_call_free(alive_);
    IOService::free();
}

const char *BigSurfS0ixPlatform::configure() {
    if (systemEcPresent()) return "apple-ec";
    auto *entry = IORegistryEntry::fromPath("IOACPIPlane:/_SB/PEPD");
    dsm_.pepd = OSDynamicCast(IOACPIPlatformDevice, entry);
    if (!dsm_.pepd) {
        drop(entry);
        return "pepd-unavailable";
    }
    auto *fadt = dsm_.pepd->getACPITableData("FACP", 0);
    auto *lpit = dsm_.pepd->getACPITableData("LPIT", 0);
    if (!fadt || !surfaceWakeFadt(bytes(fadt), fadt->getLength()) ||
        !lpit || !pwrmBase(bytes(lpit), lpit->getLength())) return "surface-tables-unqualified";

    auto *button = IORegistryEntry::fromPath("IOACPIPlane:/_SB/GPI5");
    auto *gpio = OSDynamicCast(IOACPIPlatformDevice, button);
    const bool valid = gpio && validButtonDevice(*gpio);
    drop(button);
    if (!valid) return "button-route-unqualified";
    routes_.apic = primaryApic();
    routes_.select = OSSymbol::withCString("HandleSleepWake");
    if (!routes_.apic || !routes_.select) return "apic-unavailable";
    if (!dsm_.prepare()) return "dsm-arguments-unavailable";
    masks_.microsoft = dsm_.mask(DsmVendor::Microsoft);
    masks_.intel = dsm_.mask(DsmVendor::Intel);
    return canEnterPepd(masks_) ? nullptr : "dsm-unbalanced";
}

void BigSurfS0ixPlatform::cleanup() {
    drop(routes_.select);
    drop(routes_.apic);
    dsm_.clear();
}

void BigSurfS0ixPlatform::report(const char *state) {
    auto *data = OSDictionary::withCapacity(13);
    if (!data) return;
    if (auto *value = OSString::withCString(state)) {
        data->setObject("state", value);
        drop(value);
    }
    const auto put = [&](const char *key, uint32_t value) {
        if (auto *number = OSNumber::withNumber(uint64_t(value), 32)) {
            data->setObject(key, number);
            drop(number);
        }
    };
    put("cycle", cycle_);
    put("early-type", earlyType_);
    put("dsm-intel-mask", masks_.intel);
    put("dsm-microsoft-mask", masks_.microsoft);
    put("dsm-attempted", attempts_);
    put("dsm-entry-rc", uint32_t(entryRc_));
    put("dsm-exit-rc", uint32_t(exitRc_));
    put("late-attempted", routes_.attempted);
    put("ipu-pmcsr-at-sleep-action", sleepPmcsr_.ipu);
    put("npu-pmcsr-at-sleep-action", sleepPmcsr_.npu);
    put("late-sci-rc", uint32_t(routes_.sci));
    put("late-button-rc", uint32_t(routes_.button));
    put("lid-gpe-enable-before", routes_.lidBefore);
    put("lid-gpe-enable-after", routes_.lidAfter);
    put("boot-nonce", trace_.boot);
    setProperty("BigSurfS0ixPlatform", data);
    drop(data);
}

// The sleep platform action: every driver is powered down, all CPUs still run, thread context. Steps:
//   1. qualify the sleep as type 7 and the firmware as the Surface's; arm the CPU handoff
//   2. ignore all LTRs in the PMC, as Linux pmc_core_suspend does at the late suspend stage
//   3. the PEPD entry _DSM calls, as Linux acpi_s2idle_prepare_late_lps0 does after its noirq stage; the trace is
//      stored before each call
//   4. sample the unbound PCI functions and the SLP_S0 counter, publish the wake routes for the boot CPU, and
//      store the trace as prepared
// A failure in 1 leaves the sleep to Apple's path and the stored trace as it was; a failure in 3 reverses 3
// and 2 and stores entry-aborted.
void BigSurfS0ixPlatform::sleep() {
    if (cpuArmed_) return;
    // A stopped timer cannot write the record while this action does: an invocation in flight returns before
    // cancel-wait does, and one that re-armed itself meanwhile finds aliveRun_ clear.
    __atomic_store_n(&aliveRun_, false, __ATOMIC_RELEASE);
    if (alive_) thread_call_cancel_wait(alive_);
    ++cycle_;
    attempts_ = earlyType_ = 0;
    entryRc_ = exitRc_ = kIOReturnSuccess;
    masks_ = {};
    routes_ = {};
    sleepPmcsr_ = {};
    auto *root = getPMRootDomain();
    auto *params = root ? root->copyProperty(SleepParametersKey) : nullptr;
    auto *type = root ? root->copyProperty("IOPMSystemSleepType") : nullptr;
    if (auto *number = OSDynamicCast(OSNumber, type)) earlyType_ = number->unsigned32BitValue();
    drop(type);
    auto *data = OSDynamicCast(OSData, params);
    const bool fresh = params != previousParameters_;
    const bool deepIdle = data && finalDeepIdle(bytes(data), data->getLength(), earlyType_, fresh);
    // XNU removes this property at phase 1, then publishes a new OSData at phase 2.
    // Retaining the last observed object also excludes stale data if a policy never reached phase 2.
    if (params) {
        drop(previousParameters_);
        previousParameters_ = params;
    }
    if (!deepIdle || root->getProperty("IOPMDeepIdleSupported") != kOSBooleanTrue) {
        report("sleep-unqualified");
        return;
    }
    if (const char *error = configure()) {
        report(error);
        cleanup();
        return;
    }
    if (!armCpuSleep()) {
        report("cpu-unavailable");
        cleanup();
        return;
    }
    cpuArmed_ = true;
    if (trace_.stage != TraceStage::None) previousTrace_ = trace_;
    begin(trace_, cycle_);
    PersistTrace persist {previousTrace_};
    trace_.ltrSaved = ignoreLtrForSleep();
    dsm_.rc = kIOReturnSuccess;
    TracedDsm<DsmCalls, PersistTrace> entering {trace_, TraceStage::Entering, dsm_, persist};
    const bool entered = enterPepd(masks_, attempts_, entering);
    trace_.attempted = attempts_;
    if (!entered) {
        entryRc_ = dsm_.rc;
        dsm_.rc = kIOReturnSuccess;
        leavePepd(masks_, attempts_, false, dsm_);
        exitRc_ = dsm_.rc;
        restoreLtrAfterSleep();
        finishCpuSleep();
        cpuArmed_ = false;
        trace_.stage = TraceStage::EntryAborted;
        trace_.entryRc = uint32_t(entryRc_);
        trace_.exitRc = uint32_t(exitRc_);
        persist(trace_);
        report("entry-aborted");
        cleanup();
        return;
    }
    sleepPmcsr_ = readPciPmcsr();
    trace_.ipuPmcsr = sleepPmcsr_.ipu;
    trace_.npuPmcsr = sleepPmcsr_.npu;
    trace_.slpS0Before = slpS0Ticks();
    trace_.stage = TraceStage::Prepared;
    __atomic_store_n(&activeRoutes, &routes_, __ATOMIC_RELEASE);
    // The last write before the CPUs park. The next one is wake()'s first statement.
    persist(trace_);
    report("prepared");
}

void BigSurfS0ixPlatform::wake() {
    if (!cpuArmed_) {
        resumeCpuRuntime(exitRc_ == kIOReturnSuccess);
        return;
    }
    __atomic_store_n(&activeRoutes, nullptr, __ATOMIC_RELEASE);
    // Stored before anything else runs in this action, so a machine that stops later in the wake still left
    // the boot CPU's readings: the wake source, the SLP_S0 and package C10 counters and the time it waited.
    PersistTrace persist {previousTrace_};
    markWoke(trace_, cpuBoundary());
    persist(trace_);
    finishCpuSleep();
    cpuArmed_ = false;
    dsm_.rc = kIOReturnSuccess;
    TracedDsm<DsmCalls, PersistTrace> leaving {trace_, TraceStage::Leaving, dsm_, persist};
    const bool restored = leavePepd(masks_, attempts_, routes_.ready, leaving);
    exitRc_ = dsm_.rc;
    // Linux restores LTR_IGN in pmc_core_resume, at the early resume stage, after
    // acpi_s2idle_restore_early_lps0 has made the exit calls above.
    restoreLtrAfterSleep();
    report(!restored ? "restore-failed" : routes_.ready ? "resumed" : "late-aborted");
    cleanup();
    resumeCpuRuntime(restored);
    trace_.exitRc = uint32_t(exitRc_);
    trace_.stage = TraceStage::Resumed;
    persist(trace_);
    if (alive_) {
        __atomic_store_n(&aliveRun_, true, __ATOMIC_RELEASE);
        AbsoluteTime deadline;
        clock_interval_to_deadline(1, kSecondScale, &deadline);
        thread_call_enter_delayed(alive_, deadline);
    }
}

// Thread call, once a second after a wake until AliveSeconds: stores how long the kernel kept running after the
// wake action, so a machine that stops during the power tree's wake leaves the second it stopped in.
void BigSurfS0ixPlatform::alive(thread_call_param_t self, thread_call_param_t) {
    auto *me = static_cast<BigSurfS0ixPlatform *>(self);
    if (!__atomic_load_n(&me->aliveRun_, __ATOMIC_ACQUIRE)) return;
    ++me->trace_.aliveSeconds;
    PersistTrace persist {me->previousTrace_};
    persist(me->trace_);
    if (me->trace_.aliveSeconds >= AliveSeconds || !__atomic_load_n(&me->aliveRun_, __ATOMIC_ACQUIRE)) return;
    AbsoluteTime deadline;
    clock_interval_to_deadline(1, kSecondScale, &deadline);
    thread_call_enter_delayed(me->alive_, deadline);
}

IOReturn BigSurfS0ixPlatform::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2,
                                                 void *p3, void *p4) {
    if (name && name->isEqualTo(SleepActionKey)) {
        sleep();
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo(WakeActionKey)) {
        wake();
        return kIOReturnSuccess;
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}
