// #944 H1.3a step 1: the CMOS RTC alarm and PM1 RTC wake readout (RTCWake.hpp), run by its own IOService.
//
// Readings, all into static slots (kext data is wired, so a reading taken before the hibernation image is
// written is in the image and comes back with the restore):
//   at-sleep  root domain priority kIOMessageSystemWillSleep (tellChangeDown2: after the apps' will-sleep and
//             powerd's last call, so after powerd's wake request reached AppleRTC); published at once.
//   at-image  IOPlatformSleepAction, priority 0x7fffff00 so it runs last of the sleep actions: every driver is
//             asleep, IOCPUSleepKernel is about to halt the CPUs, then acpi_hibernate writes the image.
//   at-wake   IOPlatformWakeAction, the same priority, so it runs first of the wake actions after the restore,
//             before any driver wakes: what the battery-backed CMOS and the RTC-well PM1 bits kept through S4.
//   at-image and at-wake are published at kIOMessageSystemHasPoweredOn.
// The post-image halt (acpi.c: IOCPURunPlatformHaltRestartActions(kPEHaltCPU), then PE_halt_restart) runs after
// the image is written, so nothing stored there survives the restore; there is no reading in it.
//
// Serialization: AppleRTC keeps its CMOS lock private and XNU has no CMOS lock. Every reading runs where AppleRTC
// has no CMOS work (after its alarm write at sleep, with drivers asleep, before drivers wake), each pass with
// local interrupts off as Linux's rtc_lock does. -bsp-rtc-off (or -bsp-off) disables the readout.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSAtomic.h>
#include <architecture/i386/pio.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "RTCWake.hpp"

extern "C" boolean_t ml_set_interrupts_enabled(boolean_t enable);

namespace {
struct Ports {
    uint8_t in8(uint16_t port) {return inb(port);}
    uint16_t in16(uint16_t port) {return inw(port);}
    void out8(uint16_t port, uint8_t value) {outb(port, value);}
    void delayUS(unsigned us) {IODelay(us);}
    boolean_t enter() {return ml_set_interrupts_enabled(false);}
    void leave(boolean_t state) {ml_set_interrupts_enabled(state);}
};
constexpr uint32_t ActionPriority = 0x7fffff00;
bsp::rtc::Layout layout;
bsp::rtc::Reading atSleep, atImage, atWake;
uint32_t cycle;
}

class BigSurfRTCWake : public IOService {
    OSDeclareDefaultStructors(BigSurfRTCWake)
public:
    bool start(IOService *provider) override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
private:
    static IOReturn power(void *target, void *, UInt32 message, IOService *, void *, vm_size_t);
    static bool rootPublished(void *target, void *, IOService *, IONotifier *);
    static bool acpiPublished(void *target, void *, IOService *service, IONotifier *notifier);
    void configure(IOACPIPlatformDevice *device);
    void listen();
    void state(const char *text);
    void publish(const char *key, const bsp::rtc::Reading &r);
    IONotifier *interest_ {}, *rootWait_ {};
    UInt32 settled_ {};
};

OSDefineMetaClassAndStructors(BigSurfRTCWake, IOService)

namespace {
void put(OSDictionary *d, const char *key, uint64_t value, unsigned bits) {
    if (OSNumber *n = OSNumber::withNumber(value, bits)) {d->setObject(key, n); n->release();}
}
void put(OSDictionary *d, const char *key, const char *text) {
    if (OSString *s = OSString::withCString(text)) {d->setObject(key, s); s->release();}
}
void put(OSDictionary *d, const char *key, bool value) {d->setObject(key, value ? kOSBooleanTrue : kOSBooleanFalse);}

// bsp::rtc::locate's view of the platform (#960). Both sources read AppleACPIPlatformExpert's table dictionary:
// getACPITableData looks the signature up in it, and copyProperty("ACPI Tables") hands out a copy of it (the
// registry holds no such property, so ioreg shows none). The lookup's OSData is not retained for us, as in
// BigSurfPower's MADT read (BigSurfPower.cpp inspectFirmware).
struct Firmware {
    explicit Firmware(IOACPIPlatformDevice *d) : device(d) {}
    ~Firmware() {if (tables) tables->release();}
    bool published() {return device;}
    bool lookup(const uint8_t *&t, size_t &length) {return bytes(device->getACPITableData("FACP", 0), t, length);}
    bool property(const uint8_t *&t, size_t &length) {
        IOPlatformExpert *pe = IOService::getPlatform();
        if (!tables && pe) tables = pe->copyProperty("ACPI Tables");
        OSDictionary *dict = OSDynamicCast(OSDictionary, tables);
        return bytes(dict ? OSDynamicCast(OSData, dict->getObject("FACP")) : nullptr, t, length);
    }
    static bool bytes(const OSData *data, const uint8_t *&t, size_t &length) {
        if (!data) return false;
        t = static_cast<const uint8_t *>(data->getBytesNoCopy());
        length = data->getLength();
        return true;
    }
    IOACPIPlatformDevice *device;
    OSObject *tables {};
};
}

void BigSurfRTCWake::state(const char *text) {setProperty("BigSurfRTCWakeState", text);}

void BigSurfRTCWake::publish(const char *key, const bsp::rtc::Reading &r) {
    using namespace bsp::rtc;
    OSDictionary *d = OSDictionary::withCapacity(24);
    if (!d) return;
    put(d, "taken", r.taken);
    if (r.taken) {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(r.time, &ns);
        put(d, "cycle", r.cycle, 32);
        put(d, "uptime-ms", ns / 1000000, 64);
    }
    if (r.cmosRead) {
        const CMOS &c = r.cmos;
        put(d, "cmos-stable", c.stable);
        put(d, "cmos-passes", c.passes, 16);
        put(d, "reg-b", c.regB, 8);
        put(d, "reg-d", c.regD, 8);
        put(d, "aie", bool(c.regB & AIE));
        put(d, "binary", bool(c.regB & Binary));
        put(d, "24h", bool(c.regB & H24));
        const uint8_t raw[] = {c.alarmSec, c.alarmMin, c.alarmHour, c.alarmDay, c.alarmMonth};
        if (OSData *data = OSData::withBytes(raw, sizeof(raw))) {d->setObject("alarm-raw", data); data->release();}
        char text[48], part[5][4];
        const int alarm[5] = {hour(c.alarmHour, c.regB), field(c.alarmMin, c.regB, 60), field(c.alarmSec, c.regB, 60),
                              layout.dayAlarm ? day(c.alarmDay, c.regB, 32) : -1,
                              layout.monthAlarm ? day(c.alarmMonth, c.regB, 13) : -1};
        for (unsigned i = 0; i < 5; ++i) {
            if (alarm[i] < 0) snprintf(part[i], sizeof(part[i]), "*");
            else snprintf(part[i], sizeof(part[i]), "%02d", alarm[i]);
        }
        snprintf(text, sizeof(text), "%s:%s:%s day %s month %s", part[0], part[1], part[2], part[3], part[4]);
        put(d, "alarm", text);   // decoded per register B; * = don't care (or no FADT index)
        int cent = layout.century ? field(c.century, c.regB, 100) : 20;
        if (cent < 0) cent = 20;
        snprintf(text, sizeof(text), "%04d-%02d-%02d %02d:%02d:%02d", cent * 100 + field(c.year, c.regB, 100),
                 field(c.month, c.regB, 13), field(c.mday, c.regB, 32), hour(c.hour, c.regB),
                 field(c.min, c.regB, 60), field(c.sec, c.regB, 60));
        put(d, "rtc-time", text);
    }
    if (r.pm1Read) {
        put(d, "pm1-sts", r.pm1Status, 16);
        put(d, "pm1-en", r.pm1Enable, 16);
        put(d, "rtc-sts", bool(r.pm1Status & RTCEvent));
        put(d, "rtc-en", bool(r.pm1Enable & RTCEvent));
    }
    OSDictionary *all = nullptr;
    if (OSDictionary *old = OSDynamicCast(OSDictionary, getProperty("BigSurfRTCWake")))
        all = OSDictionary::withDictionary(old, 4);
    else
        all = OSDictionary::withCapacity(4);
    if (all) {all->setObject(key, d); setProperty("BigSurfRTCWake", all); all->release();}
    d->release();
}

IOReturn BigSurfRTCWake::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    switch (bsp::rtc::action(name ? name->getCStringNoCopy() : nullptr)) {
    case bsp::rtc::Action::Sleep: {Ports io; bsp::rtc::take(io, layout, cycle, mach_absolute_time(), atImage); return kIOReturnSuccess;}
    case bsp::rtc::Action::Wake: {Ports io; bsp::rtc::take(io, layout, cycle, mach_absolute_time(), atWake); return kIOReturnSuccess;}
    case bsp::rtc::Action::None: break;
    }
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

IOReturn BigSurfRTCWake::power(void *target, void *, UInt32 message, IOService *, void *, vm_size_t) {
    auto self = static_cast<BigSurfRTCWake *>(target);
    if (message == kIOMessageSystemWillSleep) {
        ++cycle;
        Ports io;
        bsp::rtc::take(io, layout, cycle, mach_absolute_time(), atSleep);
        self->publish("at-sleep", atSleep);
    } else if (message == kIOMessageSystemHasPoweredOn) {
        self->publish("at-image", atImage);
        self->publish("at-wake", atWake);
    }
    return kIOReturnSuccess;
}

void BigSurfRTCWake::listen() {
    if (!interest_ && getPMRootDomain()) interest_ = registerPrioritySleepWakeInterest(&BigSurfRTCWake::power, this, nullptr);
    state(interest_ ? "ready" : "inactive: sleep interest registration failed");
}

bool BigSurfRTCWake::rootPublished(void *target, void *, IOService *, IONotifier *) {
    static_cast<BigSurfRTCWake *>(target)->listen();
    return true;
}

bool BigSurfRTCWake::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    char flag[4] {};
    if (PE_parse_boot_argn("-bsp-rtc-off", flag, sizeof(flag)) || PE_parse_boot_argn("-bsp-off", flag, sizeof(flag))) {
        state("off: -bsp-rtc-off or -bsp-off");
        return true;
    }
    // #960: nothing answers for the FADT this early (RTCWake.hpp Source), so the layout is read when the first
    // ACPI device registers. For a device registered already the handler runs inside addMatchingNotification.
    configure(nullptr);
    OSDictionary *matching = serviceMatching("IOACPIPlatformDevice");
    IONotifier *wait = matching ? addMatchingNotification(gIOFirstPublishNotification, matching,
                                                          &BigSurfRTCWake::acpiPublished, this, nullptr) : nullptr;
    if (matching) matching->release();
    if (!wait) state("inactive: no notification for the first ACPI device");
    return true;
}

bool BigSurfRTCWake::acpiPublished(void *target, void *, IOService *service, IONotifier *notifier) {
    auto *self = static_cast<BigSurfRTCWake *>(target);
    auto *device = OSDynamicCast(IOACPIPlatformDevice, service);
    // ACPI devices register on several matching threads; one of them reads the layout, once.
    if (!device || !OSCompareAndSwap(0, 1, &self->settled_)) return true;
    notifier->remove();
    self->configure(device);
    return true;
}

void BigSurfRTCWake::configure(IOACPIPlatformDevice *device) {
    using bsp::rtc::Source;
    Firmware firmware(device);
    const Source source = bsp::rtc::locate(firmware, layout);
    setProperty("BigSurfRTCWakeFADTSource", bsp::rtc::name(source));
    if (source == Source::Pending) {
        state("waiting for the first ACPI device");
        return;
    }
    if (source == Source::Absent || (!layout.cmos && !layout.pm1)) {
        state(source == Source::Absent ? "inactive: no FACP from the ACPI table lookup or ACPI Tables" :
                                         "inactive: the FADT names no CMOS RTC and no PM1a event block");
        return;
    }
    if (OSDictionary *l = OSDictionary::withCapacity(10)) {
        put(l, "pm1a-evt", layout.pm1a, 16);
        put(l, "pm1-evt-len", layout.pm1Length, 8);
        put(l, "day-alarm-index", layout.dayAlarm, 8);
        put(l, "month-alarm-index", layout.monthAlarm, 8);
        put(l, "century-index", layout.century, 8);
        put(l, "fadt-flags", layout.flags, 32);
        put(l, "fix-rtc", bool(layout.flags & bsp::rtc::FixRTC));
        put(l, "rtc-s4", bool(layout.flags & bsp::rtc::RTCS4));
        put(l, "cmos", layout.cmos);
        setProperty("BigSurfRTCWakeLayout", l);
        l->release();
    }
    setProperty("IOPlatformSleepAction", uint64_t(ActionPriority), 32);
    setProperty("IOPlatformWakeAction", uint64_t(ActionPriority), 32);
    if (getPMRootDomain()) {
        listen();
    } else {
        state("waiting for IOPMrootDomain");
        rootWait_ = addMatchingNotification(gIOFirstPublishNotification, serviceMatching("IOPMrootDomain"),
                                            &BigSurfRTCWake::rootPublished, this, nullptr);
    }
    registerService();   // installs the sleep and wake platform actions (IOService.cpp registerService)
}
