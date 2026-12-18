#pragma once
// #944 H1.3a step 1: passive readout of the CMOS RTC alarm and the PM1 RTC wake bits.
//
// Reads only: CMOS through index/data ports 0x70/0x71 (never register C, whose read clears the alarm flag), and
// the PM1a event block status/enable words. Nothing here writes a data port or a PM1 register. The CMOS
// sequence is Linux's mc146818_avoid_UIP (drivers/rtc/rtc-mc146818-lib.c): read seconds, check UIP, re-check
// seconds, read the registers, check UIP and seconds again; 100 us between UIP rechecks, 10 ms in all. The
// alarm registers are the ones cmos_read_alarm_callback reads (drivers/rtc/rtc-cmos.c), with the FADT day/month
// alarm indexes. The ports are hardware-only: IO is the kernel's port I/O or a host double.
#include <stddef.h>
#include <stdint.h>

namespace bsp {
namespace rtc {

constexpr uint16_t IndexPort = 0x70, DataPort = 0x71;
enum : uint8_t {
    Seconds = 0x00, SecondsAlarm = 0x01, Minutes = 0x02, MinutesAlarm = 0x03, Hours = 0x04, HoursAlarm = 0x05,
    DayOfMonth = 0x07, Month = 0x08, Year = 0x09, RegA = 0x0A, RegB = 0x0B, RegC = 0x0C, RegD = 0x0D,
};
constexpr uint8_t UIP = 0x80;                          // register A: update in progress
constexpr uint8_t AIE = 0x20, Binary = 0x04, H24 = 0x02; // register B
constexpr uint16_t RTCEvent = 1u << 10;                // PM1 status RTC_STS / enable RTC_EN
constexpr uint32_t FixRTC = 1u << 6, RTCS4 = 1u << 7;  // FADT flags: RTC wake not in fixed space, RTC wakes S4
constexpr uint16_t NoCMOS = 1u << 5;                   // FADT IAPC_BOOT_ARCH: CMOS RTC not present
constexpr unsigned UIPDelayUS = 100, UIPLoops = 10 * 1000 / UIPDelayUS;   // Linux: 100 us, 10 ms

// What the FADT says about the RTC and the PM1a event block.
struct Layout {
    uint16_t pm1a {};        // PM1a_EVT_BLK: status at +0, enable at +length/2
    uint8_t pm1Length {};
    uint8_t dayAlarm {}, monthAlarm {}, century {};   // CMOS indexes, 0 = none (or unusable, see usable())
    uint32_t flags {};
    uint16_t bootFlags {};
    bool cmos {};            // the CMOS readout may run
    bool pm1 {};             // the PM1 readout may run
};

// An FADT CMOS index the readout reads: the date alarm sits in register D bits 5:0 on Intel (0x0D) or in the
// extended bank; register C and the time/control registers are never read through an FADT index.
inline bool usable(uint8_t index) {return index == RegD || (index > RegD && index < 0x80);}

inline uint32_t le32(const uint8_t *p) {return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;}

// FADT offsets (ACPI 6.5 table 5.9): PM1a_EVT_BLK 56, PM1_EVT_LEN 88, DAY_ALRM 106, MON_ALRM 107, CENTURY 108,
// IAPC_BOOT_ARCH 109, Flags 112, X_PM1a_EVT_BLK 148 (GAS: space id, width, offset, access size, address 152).
inline bool parseFADT(const uint8_t *t, size_t length, Layout &out) {
    out = Layout {};
    if (!t || length < 116 || t[0] != 'F' || t[1] != 'A' || t[2] != 'C' || t[3] != 'P' || le32(t + 4) < 116 ||
        le32(t + 4) > length)
        return false;
    length = le32(t + 4);
    uint64_t pm1a = le32(t + 56);
    if (!pm1a && length >= 160 && t[148] == 1)   // SystemIO
        pm1a = uint64_t(le32(t + 152)) | uint64_t(le32(t + 156)) << 32;
    out.pm1Length = t[88];
    out.flags = le32(t + 112);
    out.bootFlags = uint16_t(t[109] | t[110] << 8);
    out.pm1 = pm1a && pm1a + out.pm1Length <= 0x10000 && out.pm1Length >= 4 && !(out.pm1Length & 1);
    out.pm1a = out.pm1 ? uint16_t(pm1a) : 0;
    out.cmos = !(out.bootFlags & NoCMOS);
    out.dayAlarm = usable(t[106]) ? t[106] : 0;
    out.monthAlarm = out.dayAlarm && usable(t[107]) ? t[107] : 0;   // Linux reads the month only with a day alarm
    out.century = usable(t[108]) ? t[108] : 0;
    return true;
}

// Where the FADT comes from (#960). The service starts on IOResources' "IOKit" resource, which IOPlatformExpert::start
// publishes (publishPMRootDomain) before AppleACPIPlatformExpert::start has loaded the tables: its table dictionary
// (publishACPITables) is still empty and no IOACPIPlatformDevice exists, so both sources answer nothing then. The
// first registered ACPI device marks the point where they answer; until then the result is Pending, not Absent.
enum class Source : uint8_t {Pending, Lookup, Property, Absent};
inline const char *name(Source s) {
    return s == Source::Pending ? "pending" : s == Source::Lookup ? "table-lookup" :
           s == Source::Property ? "acpi-tables-property" : "absent";
}

// Platform: published() is true once an ACPI device is registered; lookup() is that device's
// getACPITableData("FACP", 0) and property() the platform expert's "ACPI Tables" entry, each giving the table bytes.
template <class Platform> Source locate(Platform &platform, Layout &out) {
    out = Layout {};
    if (!platform.published()) return Source::Pending;
    const uint8_t *t = nullptr;
    size_t length = 0;
    if (platform.lookup(t, length) && parseFADT(t, length, out)) return Source::Lookup;
    if (platform.property(t, length) && parseFADT(t, length, out)) return Source::Property;
    return Source::Absent;
}

struct CMOS {
    uint8_t sec {}, min {}, hour {}, mday {}, month {}, year {}, century {};
    uint8_t alarmSec {}, alarmMin {}, alarmHour {}, alarmDay {}, alarmMonth {};
    uint8_t regB {}, regD {};
    bool stable {};          // a pass completed without UIP or a seconds change
    uint16_t passes {};
};

struct Reading {
    bool taken {};
    uint32_t cycle {};       // sleep cycle (counted at each will-sleep) the reading belongs to
    uint64_t time {};        // mach_absolute_time at the reading
    bool cmosRead {}, pm1Read {};
    CMOS cmos {};
    uint16_t pm1Status {}, pm1Enable {};
};

// IO: uint8_t in8(uint16_t); uint16_t in16(uint16_t); void out8(uint16_t, uint8_t); void delayUS(unsigned);
// auto enter() / void leave(state) bracket one pass with local interrupts off, as Linux's rtc_lock does.
// The index write keeps bit 7 (NMI disable on the PCH) clear, as Linux's CMOS_READ and every RTC user do.
template <class IO> uint8_t cmosRead(IO &io, uint8_t index) {
    io.out8(IndexPort, uint8_t(index & 0x7f));
    return io.in8(DataPort);
}

template <class IO> bool readCMOS(IO &io, const Layout &l, CMOS &c) {
    c = CMOS {};
    for (unsigned i = 0; i < UIPLoops; ++i) {
        c.passes = uint16_t(i + 1);
        auto state = io.enter();
        const uint8_t seconds = cmosRead(io, Seconds);
        if (cmosRead(io, RegA) & UIP) {io.leave(state); io.delayUS(UIPDelayUS); continue;}
        if (seconds != cmosRead(io, Seconds)) {io.leave(state); continue;}
        c.min = cmosRead(io, Minutes); c.hour = cmosRead(io, Hours);
        c.mday = cmosRead(io, DayOfMonth); c.month = cmosRead(io, Month); c.year = cmosRead(io, Year);
        c.century = l.century ? cmosRead(io, l.century) : 0;
        c.alarmSec = cmosRead(io, SecondsAlarm); c.alarmMin = cmosRead(io, MinutesAlarm);
        c.alarmHour = cmosRead(io, HoursAlarm);
        c.alarmDay = l.dayAlarm ? cmosRead(io, l.dayAlarm) : 0;
        c.alarmMonth = l.monthAlarm ? cmosRead(io, l.monthAlarm) : 0;
        c.regB = cmosRead(io, RegB);
        c.regD = l.dayAlarm == RegD ? c.alarmDay : cmosRead(io, RegD);
        if (cmosRead(io, RegA) & UIP) {io.leave(state); io.delayUS(UIPDelayUS); continue;}
        if (seconds != cmosRead(io, Seconds)) {io.leave(state); continue;}
        io.leave(state);
        c.sec = seconds; c.stable = true;
        return true;
    }
    return false;
}

// One reading, into a caller-owned slot: no allocation, so it runs inside a platform sleep or wake action.
template <class IO> void take(IO &io, const Layout &l, uint32_t cycle, uint64_t now, Reading &r) {
    r = Reading {};
    r.cycle = cycle; r.time = now;
    if (l.cmos) {r.cmosRead = true; readCMOS(io, l, r.cmos);}
    if (l.pm1) {
        r.pm1Read = true;
        r.pm1Status = io.in16(l.pm1a);
        r.pm1Enable = io.in16(uint16_t(l.pm1a + l.pm1Length / 2));
    }
    r.taken = true;
}

// Decoding per register B (rtc-cmos cmos_read_alarm): -1 is "don't care" or out of range.
inline int field(uint8_t v, uint8_t regB, int limit) {
    if (!(regB & Binary)) {
        if ((v & 0x0f) > 9 || (v >> 4) > 9) return -1;
        v = uint8_t((v >> 4) * 10 + (v & 0x0f));
    }
    return v < limit ? v : -1;
}
inline int hour(uint8_t v, uint8_t regB) {
    if (regB & H24) return field(v, regB, 24);
    if ((v & 0xc0) == 0xc0) return -1;
    const int h = field(uint8_t(v & 0x7f), regB, 13);
    return h < 1 ? -1 : h % 12 + (v & 0x80 ? 12 : 0);
}
inline int day(uint8_t v, uint8_t regB, int limit) {   // date alarm: bits 5:0, 0 = don't care
    const int d = field(uint8_t(v & 0x3f), regB, limit);
    return d < 1 ? -1 : d;
}

// Which platform action a callPlatformFunction name is (IOPlatformActions.cpp IOServicePlatformAction).
enum class Action {None, Sleep, Wake};
inline Action action(const char *name) {
    auto same = [](const char *a, const char *b) {while (*a && *a == *b) {++a; ++b;} return *a == *b;};
    if (!name) return Action::None;
    if (same(name, "IOPlatformSleepAction")) return Action::Sleep;
    if (same(name, "IOPlatformWakeAction")) return Action::Wake;
    return Action::None;
}

}  // namespace rtc
}  // namespace bsp
