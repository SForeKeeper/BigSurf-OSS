// #944 H1.3a: the RTC wake readout (RTCWake.hpp) against a port double of the PCH CMOS and PM1a event block.
#include "../RTCWake.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
using namespace bsp::rtc;

// CMOS behind 0x70/0x71 with an index latch; UIP and seconds follow a script of data reads.
struct Double {
    uint8_t cmos[128] {};
    uint16_t pm1[4] {};          // words at pm1a + 0, 2, 4, 6
    uint16_t pm1a = 0x1800;
    uint8_t index = 0xff;
    unsigned uipReads = 0;       // the first N register A reads return UIP set
    int bumpSecondsAt = -1;      // the seconds register changes after this many seconds reads
    unsigned secondsReads = 0, delays = 0, enters = 0, leaves = 0, depth = 0;
    std::vector<uint8_t> indexWrites;
    std::vector<uint16_t> otherWrites, otherReads;
    bool regCRead = false, indexBit7 = false, readOutsideBracket = false;
    uint8_t in8(uint16_t port) {
        if (port != DataPort) {otherReads.push_back(port); return 0xff;}
        if (!depth) readOutsideBracket = true;
        if (index == RegC) regCRead = true;
        if (index == RegA) {
            if (uipReads) {--uipReads; return uint8_t(cmos[RegA] | UIP);}
            return uint8_t(cmos[RegA] & ~UIP);
        }
        const uint8_t v = cmos[index];
        if (index == Seconds && int(secondsReads++) == bumpSecondsAt) cmos[Seconds] = uint8_t(v + 1);
        return v;
    }
    uint16_t in16(uint16_t port) {
        if (port >= pm1a && port < pm1a + 8 && !(port & 1)) return pm1[(port - pm1a) / 2];
        otherReads.push_back(port);
        return 0xffff;
    }
    void out8(uint16_t port, uint8_t value) {
        if (port != IndexPort) {otherWrites.push_back(port); return;}
        if (value & 0x80) indexBit7 = true;
        index = uint8_t(value & 0x7f);
        indexWrites.push_back(index);
    }
    void delayUS(unsigned us) {CHECK(us == UIPDelayUS); CHECK(!depth); ++delays;}
    int enter() {++enters; ++depth; return 7;}
    void leave(int s) {CHECK(s == 7); CHECK(depth == 1); --depth; ++leaves;}
};

// The Surface FADT's RTC fields (ACPI FACP): PM1a 0x1800, length 4, day alarm 0x0D,
// month alarm 0, century 0x32, flags 0x0020C4F5.
static std::vector<uint8_t> fadt(uint32_t pm1a32, uint64_t xpm1a, uint8_t len, uint8_t dayIdx, uint8_t monIdx,
                                 uint8_t centIdx, uint16_t boot = 0, uint32_t length = 276) {
    std::vector<uint8_t> t(length, 0);
    std::memcpy(t.data(), "FACP", 4);
    t[4] = uint8_t(length); t[5] = uint8_t(length >> 8);
    for (int i = 0; i < 4; ++i) t[56 + i] = uint8_t(pm1a32 >> (8 * i));
    t[88] = len; t[106] = dayIdx; t[107] = monIdx; t[108] = centIdx;
    t[109] = uint8_t(boot); t[110] = uint8_t(boot >> 8);
    const uint32_t flags = 0x0020C4F5;
    for (int i = 0; i < 4; ++i) t[112 + i] = uint8_t(flags >> (8 * i));
    if (length >= 160) {
        t[148] = 1; t[149] = 0x20;
        for (int i = 0; i < 8; ++i) t[152 + i] = uint8_t(xpm1a >> (8 * i));
    }
    return t;
}

static Layout surface() {
    Layout l;
    auto t = fadt(0x1800, 0x1800, 4, 0x0D, 0, 0x32);
    CHECK(parseFADT(t.data(), t.size(), l));
    return l;
}

// The platform as locate() sees it: nothing answers until the ACPI platform expert has registered a device.
struct Platform {
    bool acpi = false;                 // an IOACPIPlatformDevice is registered
    std::vector<uint8_t> table, tables;   // what the table lookup and the "ACPI Tables" property hold, once loaded
    unsigned lookups = 0, properties = 0;
    bool published() {return acpi;}
    bool give(const std::vector<uint8_t> &v, const uint8_t *&t, size_t &n) {
        if (!acpi || v.empty()) return false;
        t = v.data(); n = v.size();
        return true;
    }
    bool lookup(const uint8_t *&t, size_t &n) {++lookups; return give(table, t, n);}
    bool property(const uint8_t *&t, size_t &n) {++properties; return give(tables, t, n);}
};

static void seedBCD(Double &d) {
    d.cmos[RegA] = 0x26; d.cmos[RegB] = 0x22;            // 24 h, BCD, AIE
    d.cmos[Seconds] = 0x59; d.cmos[Minutes] = 0x29; d.cmos[Hours] = 0x23;
    d.cmos[DayOfMonth] = 0x21; d.cmos[Month] = 0x11; d.cmos[Year] = 0x26; d.cmos[0x32] = 0x20;
    d.cmos[SecondsAlarm] = 0x00; d.cmos[MinutesAlarm] = 0x31; d.cmos[HoursAlarm] = 0x23;
    d.cmos[RegD] = 0x80 | 0x21;                          // VRT + date alarm 21
    d.cmos[RegC] = 0x20;                                 // AF pending: reading it would clear it
}

int main() {
    // FADT: the Surface's fields; X_PM1a when the 32-bit block is zero; refusals.
    {
        Layout l = surface();
        CHECK(l.pm1 && l.pm1a == 0x1800 && l.pm1Length == 4 && l.dayAlarm == 0x0D && l.monthAlarm == 0 &&
              l.century == 0x32 && l.flags == 0x0020C4F5 && (l.flags & FixRTC) && (l.flags & RTCS4) && l.cmos);
        auto x = fadt(0, 0x1800, 4, 0x0D, 0, 0x32);
        CHECK(parseFADT(x.data(), x.size(), l) && l.pm1 && l.pm1a == 0x1800);
        auto none = fadt(0, 0, 4, 0, 0, 0);
        CHECK(parseFADT(none.data(), none.size(), l) && !l.pm1 && l.cmos && !l.dayAlarm && !l.century);
        auto shortLen = fadt(0x1800, 0, 2, 0x0D, 0, 0);
        CHECK(parseFADT(shortLen.data(), shortLen.size(), l) && !l.pm1);
        auto noCmos = fadt(0x1800, 0, 4, 0x0D, 0, 0x32, NoCMOS);
        CHECK(parseFADT(noCmos.data(), noCmos.size(), l) && !l.cmos && l.pm1);
        auto regC = fadt(0x1800, 0, 4, RegC, 0x0E, 0x0C);   // FADT naming register C is ignored, month with it
        CHECK(parseFADT(regC.data(), regC.size(), l) && !l.dayAlarm && !l.monthAlarm && !l.century);
        auto mon = fadt(0x1800, 0, 4, 0x0D, 0x7F, 0x32);
        CHECK(parseFADT(mon.data(), mon.size(), l) && l.monthAlarm == 0x7F);
        auto bad = fadt(0x1800, 0, 4, 0x0D, 0, 0x32); bad[0] = 'X';
        CHECK(!parseFADT(bad.data(), bad.size(), l));
        auto old = fadt(0x1800, 0, 4, 0x0D, 0, 0x32, 0, 116);   // ACPI 1.0 length: no X_ block
        CHECK(parseFADT(old.data(), old.size(), l) && l.pm1a == 0x1800);
        CHECK(!parseFADT(old.data(), 115, l));
        auto lies = fadt(0x1800, 0, 4, 0x0D, 0, 0x32); lies[4] = 0xff; lies[5] = 0x01;   // header longer than data
        CHECK(!parseFADT(lies.data(), lies.size(), l));
    }
    // #960: the service starts before the ACPI platform expert has loaded its tables. Neither source is asked
    // then and the result stays pending; the same platform answers once its first ACPI device is registered.
    {
        Platform p; p.table = p.tables = fadt(0x1800, 0x1800, 4, 0x0D, 0, 0x32);
        Layout l;
        CHECK(locate(p, l) == Source::Pending && !p.lookups && !p.properties && !l.pm1 && !l.dayAlarm);
        p.acpi = true;
        CHECK(locate(p, l) == Source::Lookup && p.lookups == 1 && !p.properties);
        CHECK(l.pm1 && l.pm1a == 0x1800 && l.pm1Length == 4 && l.dayAlarm == 0x0D && l.century == 0x32 && l.cmos);
        Platform prop; prop.acpi = true; prop.tables = fadt(0x1800, 0x1800, 4, 0x0D, 0, 0x32);
        CHECK(locate(prop, l) == Source::Property && prop.lookups == 1 && prop.properties == 1 && l.pm1a == 0x1800);
        Platform bad; bad.acpi = true; bad.table = fadt(0x1800, 0x1800, 4, 0x0D, 0, 0x32); bad.table[0] = 'X';
        bad.tables = fadt(0, 0x1800, 4, 0x0D, 0, 0x32);
        CHECK(locate(bad, l) == Source::Property && l.pm1a == 0x1800);
        Platform none; none.acpi = true;
        CHECK(locate(none, l) == Source::Absent && none.lookups == 1 && none.properties == 1 && !l.pm1 && !l.dayAlarm);
    }
    // A clean pass: every register once, in one interrupts-off bracket, index bit 7 clear, register C never
    // read, nothing written but the index, no PM1 write. Budget: 16 index/data pairs, no delay.
    {
        Double d; seedBCD(d); d.pm1[0] = RTCEvent | 1; d.pm1[1] = RTCEvent | 0x120;
        Reading r; take(d, surface(), 3, 42, r);
        CHECK(r.taken && r.cycle == 3 && r.time == 42 && r.cmosRead && r.pm1Read);
        CHECK(r.cmos.stable && r.cmos.passes == 1 && d.delays == 0 && d.enters == 1 && d.leaves == 1);
        CHECK(d.indexWrites.size() == 16);
        CHECK(!d.regCRead && !d.indexBit7 && d.otherWrites.empty() && d.otherReads.empty() && !d.readOutsideBracket);
        CHECK(r.cmos.sec == 0x59 && r.cmos.alarmMin == 0x31 && r.cmos.alarmHour == 0x23 && r.cmos.alarmDay == 0xA1 &&
              r.cmos.regB == 0x22 && r.cmos.regD == 0xA1 && r.cmos.century == 0x20 && r.cmos.alarmMonth == 0);
        CHECK(r.pm1Status == (RTCEvent | 1) && r.pm1Enable == (RTCEvent | 0x120));
        CHECK(hour(r.cmos.alarmHour, r.cmos.regB) == 23 && field(r.cmos.alarmMin, r.cmos.regB, 60) == 31 &&
              field(r.cmos.alarmSec, r.cmos.regB, 60) == 0 && day(r.cmos.alarmDay, r.cmos.regB, 32) == 21);
        for (auto i : d.indexWrites) CHECK(i != RegC && i < 0x80);
    }
    // UIP set on the first reads: retried after a 100 us delay outside the bracket, values from the clean pass.
    {
        Double d; seedBCD(d); d.uipReads = 3;
        Reading r; take(d, surface(), 1, 0, r);
        CHECK(r.cmos.stable && r.cmos.passes == 4 && d.delays == 3 && d.enters == 4 && d.leaves == 4);
        CHECK(r.cmos.alarmMin == 0x31 && !d.regCRead);
    }
    // UIP raised during the register reads (second check): the pass is dropped and retried.
    {
        Double d; seedBCD(d);
        struct Late : Double {
            unsigned aReads = 0;
            uint8_t in8(uint16_t port) {
                if (port == DataPort && index == RegA && ++aReads == 2) return uint8_t(cmos[RegA] | UIP);
                return Double::in8(port);
            }
        } late;
        std::memcpy(late.cmos, d.cmos, sizeof(d.cmos));
        CMOS c; CHECK(readCMOS(late, surface(), c));
        CHECK(c.passes == 2 && late.delays == 1 && late.enters == 2 && late.leaves == 2);
    }
    // The seconds register rolls between the first two reads: retried without a delay, seconds from the new pass.
    {
        Double d; seedBCD(d); d.cmos[Seconds] = 0x10; d.bumpSecondsAt = 0;
        CMOS c; CHECK(readCMOS(d, surface(), c));
        CHECK(c.passes == 2 && d.delays == 0 && c.sec == 0x11);
    }
    // ... or between the register reads and the last check.
    {
        Double d; seedBCD(d); d.cmos[Seconds] = 0x10; d.bumpSecondsAt = 1;
        CMOS c; CHECK(readCMOS(d, surface(), c));
        CHECK(c.passes == 2 && c.sec == 0x11);
    }
    // UIP that never clears: 100 passes over 10 ms, then the reading says unstable; PM1 is still read.
    {
        Double d; seedBCD(d); d.uipReads = 1000; d.pm1[1] = RTCEvent;
        Reading r; take(d, surface(), 1, 0, r);
        CHECK(!r.cmos.stable && r.cmos.passes == UIPLoops && d.delays == UIPLoops && d.enters == d.leaves);
        CHECK(r.pm1Read && r.pm1Enable == RTCEvent && r.taken);
    }
    // Layout gates: no CMOS RTC -> no CMOS port touched; no PM1 block -> no PM1 read; no day alarm -> register D
    // read for its own sake, the day alarm slot stays 0.
    {
        Layout l = surface(); l.cmos = false;
        Double d; seedBCD(d);
        Reading r; take(d, l, 1, 0, r);
        CHECK(!r.cmosRead && d.indexWrites.empty() && r.pm1Read);
        l = surface(); l.pm1 = false;
        Double e; seedBCD(e); e.pm1a = 0;
        take(e, l, 1, 0, r);
        CHECK(r.cmosRead && !r.pm1Read && e.otherReads.empty());
        l = surface(); l.dayAlarm = 0; l.century = 0;
        Double f; seedBCD(f);
        take(f, l, 1, 0, r);
        CHECK(r.cmos.alarmDay == 0 && r.cmos.regD == 0xA1 && f.indexWrites.size() == 15 && !f.regCRead);
    }
    // Decoding per register B.
    {
        CHECK(field(0x59, 0x02, 60) == 59 && field(0x60, 0x02, 60) == -1 && field(0x5A, 0x02, 60) == -1);
        CHECK(field(0xC0, 0x02, 60) == -1 && field(0xFF, 0x02, 60) == -1);   // don't care
        CHECK(field(59, Binary, 60) == 59 && field(60, Binary, 60) == -1 && field(0xC0, Binary, 60) == -1);
        CHECK(hour(0x23, H24) == 23 && hour(0x24, H24) == -1 && hour(23, H24 | Binary) == 23);
        CHECK(hour(0x12, 0) == 0 && hour(0x92, 0) == 12 && hour(0x81, 0) == 13 && hour(0x11, 0) == 11);
        CHECK(hour(0xC5, 0) == -1 && hour(0x00, 0) == -1 && hour(0x13, 0) == -1);
        CHECK(hour(12, Binary) == 0 && hour(0x80 | 12, Binary) == 12 && hour(0x80 | 1, Binary) == 13);
        CHECK(day(0x80 | 0x21, 0, 32) == 21 && day(0x80, 0, 32) == -1 && day(0x31, 0, 32) == 31 && day(0x32, 0, 32) == -1);
        CHECK(day(0x80 | 31, Binary, 32) == 31 && day(0x40 | 0, Binary, 32) == -1);
    }
    // Platform action names (IOServicePlatformAction passes the action key as the function name).
    {
        CHECK(action("IOPlatformSleepAction") == Action::Sleep && action("IOPlatformWakeAction") == Action::Wake);
        CHECK(action("IOPlatformHaltRestartAction") == Action::None && action("IOPlatformSleepActio") == Action::None);
        CHECK(action("IOPlatformSleepActionX") == Action::None && action(nullptr) == Action::None);
    }
    // The pre-image snapshot fills only its slot; a later sleep cycle overwrites it whole.
    {
        Reading sleep, image, wake;
        Double d; seedBCD(d);
        take(d, surface(), 5, 100, sleep);
        d.cmos[RegB] = 0x02;                               // AIE cleared between the two readings
        take(d, surface(), 5, 200, image);
        CHECK(sleep.cmos.regB == 0x22 && image.cmos.regB == 0x02 && !wake.taken);
        image.pm1Status = 0xdead;
        take(d, surface(), 6, 300, image);
        CHECK(image.cycle == 6 && image.time == 300 && image.pm1Status == 0);
    }
    printf("RTCWakeTests: %u checks passed\n", checks);
    return 0;
}
