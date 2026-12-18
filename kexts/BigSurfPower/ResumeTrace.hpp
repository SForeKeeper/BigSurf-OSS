#pragma once
// #965 H1.3b: how far a sleep or hibernation round trip got, kept where a failed restore leaves it readable.
//
// A restore that stops leaves nothing in the unified log, and boot.efi's own wake log (RTC bytes 0xB0-0xB3,
// OpenCore "OCRTC: Wake log") is in the extended CMOS bank, which reads 0xFF on the Surface. Two stores:
//   CMOS   one general-purpose RAM byte of the standard bank (ports 0x70/0x71), written at the three stages that
//          run with every driver asleep: the last sleep platform action, the first active platform action (the
//          restored kernel runs, interrupts still off, before hibernate_machine_init reads the rest of the
//          image) and the first wake platform action (image read, CPUs started). Linux's pm_trace keeps its
//          resume breadcrumb in the RTC for the same reason (drivers/base/power/trace.c).
//   NVRAM  a text record written from thread context at will-sleep and at each later wake stage, with the
//          capabilities, IOHibernateOptions and the wake type the root domain decided dark or full wake from.
// The CMOS byte is written only at those three stages because XNU has no CMOS lock: AppleRTC is idle there (as
// for RTCWake.hpp's readings); from the capability messages on it may be reading the clock on another CPU.
#include <stddef.h>
#include <stdint.h>

namespace bsp {
namespace resume {

enum class Stage : uint8_t {
    None = 0,
    WillSleep = 1,    // priority kIOMessageSystemWillSleep: the dark wake -> sleep step starts
    SleepAction = 2,  // IOPlatformSleepAction: drivers asleep; the CPUs halt next, then the image is written
    Active = 3,       // IOPlatformActiveAction: the woken or restored kernel is running
    WakeAction = 4,   // IOPlatformWakeAction: image read, CPUs started, no driver awake yet
    WakeWill = 5,     // capability WillChange, CPU gained: the power tree starts to wake
    WakeDid = 6,      // capability DidChange, CPU gained: drivers powered, dark or full wake reached
    FullWill = 7,     // capability WillChange, graphics gained from dark wake
    FullDid = 8,      // capability DidChange, graphics gained from dark wake
    PoweredOn = 9,    // priority kIOMessageSystemHasPoweredOn: full wake attained
    WillPowerOff = 10,
    WillRestart = 11,
};

inline const char *name(Stage s) {
    switch (s) {
    case Stage::None: return "none";
    case Stage::WillSleep: return "will-sleep";
    case Stage::SleepAction: return "sleep-action";
    case Stage::Active: return "kernel-active";
    case Stage::WakeAction: return "wake-action";
    case Stage::WakeWill: return "wake-will";
    case Stage::WakeDid: return "wake-did";
    case Stage::FullWill: return "full-will";
    case Stage::FullDid: return "full-did";
    case Stage::PoweredOn: return "powered-on";
    case Stage::WillPowerOff: return "will-power-off";
    case Stage::WillRestart: return "will-restart";
    }
    return "none";
}

// ---- Root domain messages (IOMessage.h, IOPM.h; the kext glue static_asserts them) ----
constexpr uint32_t MsgWillSleep = 0xe0000280, MsgHasPoweredOn = 0xe0000300, MsgCapabilityChange = 0xe0000340;
constexpr uint32_t MsgWillPowerOff = 0xe0000250, MsgWillRestart = 0xe0000310;
constexpr uint32_t CapWillChange = 0x1, CapDidChange = 0x2;   // kIOPMSystemCapabilityWillChange/DidChange
constexpr uint32_t CapCPU = 0x1, CapGraphics = 0x2;           // kIOPMSystemCapabilityCPU/Graphics

struct Change {
    uint32_t flags, from, to;   // IOPMSystemCapabilityChangeParameters changeFlags, from/toCapabilities
};

// The stage a priority sleep/wake message stands for; None for the ones the trace ignores (capability losses on
// the way into sleep, and the notice a new capability client gets, whose flags are 0).
inline Stage classify(uint32_t message, const Change *cap) {
    if (message == MsgWillPowerOff) return Stage::WillPowerOff;
    if (message == MsgWillRestart) return Stage::WillRestart;
    if (message == MsgWillSleep) return Stage::WillSleep;
    if (message == MsgHasPoweredOn) return Stage::PoweredOn;
    if (message != MsgCapabilityChange || !cap) return Stage::None;
    const bool will = cap->flags & CapWillChange, did = cap->flags & CapDidChange;
    if (will == did) return Stage::None;
    if (!(cap->from & CapCPU) && (cap->to & CapCPU)) return will ? Stage::WakeWill : Stage::WakeDid;
    if ((cap->from & CapCPU) && !(cap->from & CapGraphics) && (cap->to & CapGraphics))
        return will ? Stage::FullWill : Stage::FullDid;
    return Stage::None;
}

// The platform action a callPlatformFunction name stands for.
inline Stage action(const char *name) {
    auto same = [](const char *a, const char *b) {while (*a && *a == *b) {++a; ++b;} return *a == *b;};
    if (!name) return Stage::None;
    if (same(name, "IOPlatformSleepAction")) return Stage::SleepAction;
    if (same(name, "IOPlatformActiveAction")) return Stage::Active;
    if (same(name, "IOPlatformWakeAction")) return Stage::WakeAction;
    return Stage::None;
}

// ---- The record the NVRAM text is made from ----
struct Record {
    uint32_t cycle {};        // sleep cycle of this boot, counted at each will-sleep
    Stage stage {};           // last stage reached
    uint32_t ms {};           // uptime at that stage (mach absolute time, which does not count the time asleep)
    uint32_t from {}, to {};  // capabilities of the last capability message
    bool hibKnown {};         // the root domain had IOHibernateOptions at wake-will (a restore from an image)
    bool deepIdle {};         // confirmed type 7 on an opted-in wake
    int8_t swWatchdogBoot {-1}; // SWWdogTriggeredRestart at wake-will: -1 if absent
    uint32_t hib {};          // its value: bit 3 (kIOHibernateOptionDarkWake) keeps an unnamed wake dark
    char wake[24] {};         // root domain "Wake Type" at wake-will
};

// One step of the record. A will-sleep starts a new cycle and hands the finished one to `previous`, so a restore
// that ends in dark wake and sleeps again keeps the record of the restore.
inline bool terminal(Stage stage) {
    return stage == Stage::WillPowerOff || stage == Stage::WillRestart;
}

inline bool advance(Record &current, Record &previous, Stage s, uint32_t ms, const Change *cap) {
    if (s == Stage::None || terminal(current.stage)) return false;
    if (terminal(s)) {
        if (!current.deepIdle || current.stage != Stage::WakeWill) return false;
        previous = current;
    }
    if (s == Stage::WillSleep) {
        if (current.stage != Stage::None) previous = current;
        const uint32_t cycle = current.cycle + 1;
        current = Record {};
        current.cycle = cycle;
    }
    current.stage = s;
    current.ms = ms;
    if (cap) {current.from = cap->from; current.to = cap->to;}
    return true;
}

// ---- The CMOS byte ----
constexpr uint16_t IndexPort = 0x70, DataPort = 0x71;
constexpr uint8_t DefaultIndex = 0x6c;
constexpr uint8_t Magic = 0x80, MagicMask = 0xc0;   // 10ccssss: cycle mod 4, stage; never 0x00 or 0xff

// Indexes the trace may use: general-purpose RAM of the standard bank that neither AppleRTC's checksum (0x0E-0x57
// summed into 0x58/0x59) nor Apple's firmware bytes (0x5C boot progress, 0x78-0x7F reserved; OpenCore
// Include/Apple/IndustryStandard/AppleRtc.h) nor the FADT (day alarm 0x0D, century 0x32) name.
inline bool usableIndex(uint32_t index) {return index >= 0x60 && index <= 0x77;}

inline uint8_t encode(uint32_t cycle, Stage s) {return uint8_t(Magic | ((cycle & 3) << 4) | (uint8_t(s) & 0x0f));}

// A byte the trace wrote: the stages mark() writes, with the cycle's two low bits.
inline bool decode(uint8_t byte, uint32_t &cycle, Stage &s) {
    const uint8_t stage = byte & 0x0f;
    if ((byte & MagicMask) != Magic || stage < uint8_t(Stage::SleepAction) || stage > uint8_t(Stage::WakeAction))
        return false;
    cycle = (byte >> 4) & 3;
    s = Stage(stage);
    return true;
}

// IO: uint8_t in8(uint16_t); void out8(uint16_t, uint8_t); auto enter() / void leave(state) bracket the access
// with local interrupts off. The index write keeps bit 7 (NMI disable on the PCH) clear. A RAM byte needs no
// update-in-progress wait; that guards the clock registers only.
template <class IO> uint8_t peek(IO &io, uint8_t index) {
    auto state = io.enter();
    io.out8(IndexPort, uint8_t(index & 0x7f));
    const uint8_t value = io.in8(DataPort);
    io.leave(state);
    return value;
}

// Writes the stage and reads it back; false when the byte did not take the value (no RAM behind the index).
// Only SleepAction, Active and WakeAction are written, and nothing when the index is not a usable one.
template <class IO> bool mark(IO &io, uint8_t index, uint32_t cycle, Stage s) {
    if (!usableIndex(index) || s < Stage::SleepAction || s > Stage::WakeAction) return false;
    const uint8_t value = encode(cycle, s);
    auto state = io.enter();
    io.out8(IndexPort, index);
    io.out8(DataPort, value);
    io.out8(IndexPort, index);
    const uint8_t back = io.in8(DataPort);
    io.leave(state);
    return back == value;
}

}  // namespace resume
}  // namespace bsp
