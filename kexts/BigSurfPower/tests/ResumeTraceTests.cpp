// #965 H1.3b: the resume trace (ResumeTrace.hpp) against a port double of the PCH CMOS and the root domain's
// message sequences (xnu IOPMrootDomain.cpp systemMessageFilter, _systemMessageClientMask).
#include "../ResumeTrace.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while(0)
using namespace bsp::resume;

// The standard CMOS bank behind 0x70/0x71 with an index latch. `ram` false models a bank with nothing behind
// the index (the Surface's extended bank reads 0xFF and drops writes).
struct Double {
    uint8_t cmos[128] {};
    bool ram = true;
    uint8_t index = 0xff;
    unsigned ins = 0, outs = 0, enters = 0, leaves = 0, depth = 0;
    std::vector<uint8_t> indexWrites, written;   // written: the indexes a data write reached
    std::vector<uint16_t> otherPorts;
    bool indexBit7 = false, outsideBracket = false;
    uint8_t in8(uint16_t port) {
        ++ins;
        if (!depth) outsideBracket = true;
        if (port != DataPort) {otherPorts.push_back(port); return 0xff;}
        return ram ? cmos[index] : 0xff;
    }
    void out8(uint16_t port, uint8_t value) {
        ++outs;
        if (!depth) outsideBracket = true;
        if (port == IndexPort) {
            if (value & 0x80) indexBit7 = true;
            index = uint8_t(value & 0x7f);
            indexWrites.push_back(index);
        } else if (port == DataPort) {
            written.push_back(index);
            if (ram) cmos[index] = value;
        } else {
            otherPorts.push_back(port);
        }
    }
    int enter() {++enters; ++depth; return 7;}
    void leave(int s) {CHECK(s == 7); CHECK(depth == 1); --depth; ++leaves;}
};

static Stage cap(uint32_t flags, uint32_t from, uint32_t to) {
    const Change c {flags, from, to};
    return classify(MsgCapabilityChange, &c);
}

int main() {
    // A sleep from full wake and a wake that stays dark, then the promotion to full wake. Kernel priority
    // clients get every capability message, WillSleep at the dark -> sleep step, and HasPoweredOn only when full
    // wake is attained.
    {
        CHECK(cap(CapWillChange, 0xf, 0x9) == Stage::None && cap(CapDidChange, 0xf, 0x9) == Stage::None);
        CHECK(classify(MsgWillSleep, nullptr) == Stage::WillSleep);
        CHECK(cap(CapWillChange, 0x9, 0x0) == Stage::None && cap(CapDidChange, 0x9, 0x0) == Stage::None);
        CHECK(cap(CapWillChange, 0x0, 0x9) == Stage::WakeWill && cap(CapDidChange, 0x0, 0x9) == Stage::WakeDid);
        CHECK(cap(CapWillChange, 0x9, 0xf) == Stage::FullWill && cap(CapDidChange, 0x9, 0xf) == Stage::FullDid);
        CHECK(classify(MsgHasPoweredOn, nullptr) == Stage::PoweredOn);
    }
    // A wake straight to full wake is the CPU gain; the graphics stages are the dark -> full step only.
    {
        CHECK(cap(CapWillChange, 0x0, 0xf) == Stage::WakeWill && cap(CapDidChange, 0x0, 0xf) == Stage::WakeDid);
        CHECK(cap(CapWillChange, 0xd, 0xf) == Stage::FullWill);
        CHECK(cap(CapWillChange, 0xf, 0xf) == Stage::None && cap(CapDidChange, 0x9, 0x9) == Stage::None);
    }
    // No stage: a new capability client's notice (flags 0), both flags, a capability message without its
    // argument, other messages.
    {
        CHECK(cap(0, 0x0, 0xf) == Stage::None && cap(CapWillChange | CapDidChange, 0x0, 0xf) == Stage::None);
        CHECK(classify(MsgCapabilityChange, nullptr) == Stage::None);
        CHECK(classify(0xe0000270, nullptr) == Stage::None && classify(0xe0000320, nullptr) == Stage::None);
    }
    // The record: will-sleep opens a cycle; a restore that ends in dark wake and sleeps again keeps its record.
    {
        Record now, before;
        advance(now, before, Stage::None, 5, nullptr);
        CHECK(now.cycle == 0 && now.stage == Stage::None && before.stage == Stage::None);
        advance(now, before, Stage::WillSleep, 100, nullptr);
        CHECK(now.cycle == 1 && now.stage == Stage::WillSleep && now.ms == 100 && before.stage == Stage::None);
        Change will {CapWillChange, 0x0, 0x9}, did {CapDidChange, 0x0, 0x9};
        advance(now, before, Stage::WakeWill, 200, &will);
        now.hibKnown = true; now.hib = 0xb; std::strcpy(now.wake, "HID Activity");
        advance(now, before, Stage::WakeDid, 300, &did);
        CHECK(now.cycle == 1 && now.stage == Stage::WakeDid && now.ms == 300 && now.from == 0 && now.to == 0x9);
        CHECK(now.hibKnown && now.hib == 0xb);
        advance(now, before, Stage::WillSleep, 400, nullptr);
        CHECK(before.cycle == 1 && before.stage == Stage::WakeDid && before.to == 0x9 && before.hib == 0xb);
        CHECK(!std::strcmp(before.wake, "HID Activity"));
        CHECK(now.cycle == 2 && now.stage == Stage::WillSleep && !now.hibKnown && !now.wake[0] && now.to == 0);
        advance(now, before, Stage::PoweredOn, 500, nullptr);
        CHECK(now.stage == Stage::PoweredOn && now.ms == 500 && before.cycle == 1);
    }
    // Terminal shutdown is eligible only between a confirmed type-7 wake-will and wake-did.
    // Preserve both time stamps, the originating boot's watchdog flag and the wake reason.
    {
        const Change gain {CapWillChange, 0, 9}, gained {CapDidChange, 0, 9};
        for (const auto message : {MsgWillPowerOff, MsgWillRestart}) {
            const Stage halt = classify(message, nullptr);
            CHECK(halt == (message == MsgWillPowerOff ? Stage::WillPowerOff : Stage::WillRestart));
            Record wake {}, before {};
            CHECK(!advance(wake, before, halt, 9, nullptr));
            CHECK(advance(wake, before, Stage::WillSleep, 10, nullptr));
            CHECK(!advance(wake, before, halt, 11, nullptr));
            CHECK(advance(wake, before, Stage::WakeWill, 20, &gain));
            CHECK(!advance(wake, before, halt, 21, nullptr));
            wake.deepIdle = true;
            wake.swWatchdogBoot = message == MsgWillRestart ? 1 : 0;
            std::strcpy(wake.wake, "Maintenance");
            Record completed = wake, prior = before;
            CHECK(advance(completed, prior, Stage::WakeDid, 30, &gained));
            CHECK(!advance(completed, prior, halt, 31, nullptr));
            CHECK(advance(wake, before, halt, 22, nullptr));
            CHECK(before.stage == Stage::WakeWill && before.ms == 20 && wake.stage == halt && wake.ms == 22);
            CHECK(wake.cycle == before.cycle && wake.to == 9 && before.from == 0 && before.to == 9);
            CHECK(wake.swWatchdogBoot == (message == MsgWillRestart) && before.swWatchdogBoot == wake.swWatchdogBoot);
            CHECK(!std::strcmp(before.wake, "Maintenance"));
            CHECK(!advance(wake, before, Stage::WakeDid, 30, &gained));
            CHECK(!advance(wake, before, Stage::WillSleep, 40, nullptr));
            CHECK(!advance(wake, before, Stage::WillRestart, 41, nullptr));
            CHECK(wake.stage == halt && before.stage == Stage::WakeWill && before.ms == 20);
        }
    }
    // The CMOS byte: one bracket, the index written with bit 7 clear, one data write, one read back.
    {
        Double d;
        d.cmos[DefaultIndex] = 0x00;
        CHECK(mark(d, DefaultIndex, 5, Stage::Active));
        CHECK(d.cmos[DefaultIndex] == 0x93);   // 10 01 0011: cycle 5 mod 4, kernel-active
        CHECK(d.outs == 3 && d.ins == 1 && d.enters == 1 && d.leaves == 1 && !d.outsideBracket && !d.indexBit7);
        CHECK(d.written == std::vector<uint8_t> {DefaultIndex} && d.otherPorts.empty());
        CHECK(d.indexWrites == (std::vector<uint8_t> {DefaultIndex, DefaultIndex}));
        uint32_t cycle = 9; Stage s = Stage::None;
        CHECK(peek(d, DefaultIndex) == 0x93 && decode(0x93, cycle, s) && cycle == 1 && s == Stage::Active);
        CHECK(d.written.size() == 1 && !d.outsideBracket && d.enters == d.leaves);
        CHECK(mark(d, DefaultIndex, 5, Stage::WakeAction) && d.cmos[DefaultIndex] == 0x94);
        CHECK(mark(d, DefaultIndex, 6, Stage::SleepAction) && d.cmos[DefaultIndex] == 0xa2);
        for (unsigned i = 0; i < 128; ++i) CHECK(i == DefaultIndex || d.cmos[i] == 0);
    }
    // Nothing is written for a stage that is not one of the three, or through an index outside the RAM range:
    // the clock and alarm registers, the FADT century byte, AppleRTC's checksum span, Apple's firmware bytes.
    {
        Double d;
        for (Stage s : {Stage::None, Stage::WillSleep, Stage::WakeWill, Stage::WakeDid, Stage::FullWill,
                        Stage::FullDid, Stage::PoweredOn, Stage::WillPowerOff, Stage::WillRestart})
            CHECK(!mark(d, DefaultIndex, 1, s));
        for (unsigned i : {0x00u, 0x01u, 0x0bu, 0x0du, 0x32u, 0x57u, 0x58u, 0x59u, 0x5cu, 0x5fu, 0x78u, 0x7fu, 0x80u, 0xb0u, 0xecu})
            CHECK(!usableIndex(i) && !mark(d, uint8_t(i), 1, Stage::Active));
        CHECK(d.outs == 0 && d.ins == 0 && d.enters == 0);
        CHECK(usableIndex(0x60) && usableIndex(0x77) && usableIndex(DefaultIndex));
    }
    // A bank with no RAM behind the index reads 0xFF: the mark reports the miss, and 0xFF is never a trace byte.
    {
        Double dead;
        dead.ram = false;
        CHECK(!mark(dead, DefaultIndex, 1, Stage::Active) && dead.enters == dead.leaves);
        uint32_t cycle = 0; Stage s = Stage::None;
        CHECK(!decode(peek(dead, DefaultIndex), cycle, s));
        for (unsigned b : {0x00u, 0xffu, 0x12u, 0x53u, 0xc3u, 0x81u, 0x85u, 0x8fu, 0xb0u})
            CHECK(!decode(uint8_t(b), cycle, s));
        for (unsigned c = 0; c < 8; ++c) {
            for (Stage t : {Stage::SleepAction, Stage::Active, Stage::WakeAction}) {
                CHECK(decode(encode(c, t), cycle, s) && cycle == (c & 3) && s == t);
                CHECK(encode(c, t) != 0x00 && encode(c, t) != 0xff);
            }
        }
    }
    // Platform action names, exact.
    {
        CHECK(action("IOPlatformSleepAction") == Stage::SleepAction && action("IOPlatformWakeAction") == Stage::WakeAction);
        CHECK(action("IOPlatformActiveAction") == Stage::Active && action("IOPlatformQuiesceAction") == Stage::None);
        CHECK(action("IOPlatformActiveActionX") == Stage::None && action("IOPlatformActiveActio") == Stage::None);
        CHECK(action(nullptr) == Stage::None && action("") == Stage::None);
    }
    std::printf("ResumeTraceTests: %u checks passed\n", checks);
    return 0;
}
