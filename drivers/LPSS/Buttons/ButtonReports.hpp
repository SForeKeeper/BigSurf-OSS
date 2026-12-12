// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include <string.h>
namespace BigSurfButtons {
// Report 1: consumer volume up/down bits. Report 2: Generic Desktop System Power
// Down (native power key, only when selected: macOS sleeps on it).
// Report 3: keyboard modifiers + one key; a power press sends Ctrl+Cmd+Q, the
// macOS lock-screen shortcut, and the volume chord Cmd+Shift+3.
constexpr uint8_t lockModifiers = 0x01 | 0x08;       // Left Control, Left GUI (Command)
constexpr uint8_t lockKey = 0x14;                    // Keyboard Q
constexpr uint8_t screenshotModifiers = 0x02 | 0x08; // Left Shift, Left GUI (Command)
constexpr uint8_t screenshotKey = 0x20;              // Keyboard 3 and #

// PowerKeyAction: lock-screen (report 3), native-power (report 2), count-only (no report).
enum class PowerAction : uint8_t { LockScreen, NativePower, CountOnly };
// VolumeChordAction: none (both bits pass through) or screenshot (Cmd+Shift+3).
enum class ChordAction : uint8_t { None, Screenshot };

inline const char *name(PowerAction a) {
    return a == PowerAction::NativePower ? "native-power" : a == PowerAction::CountOnly ? "count-only" : "lock-screen";
}
inline const char *name(ChordAction a) { return a == ChordAction::Screenshot ? "screenshot" : "none"; }

// #436: native-power sends System Power Down only while hibernation is armed.
// `surface.py hibernate arm` sets pmset hibernatemode 25 and disablesleep 0;
// disarm puts the saved block back (everyday: hibernatemode 0, disablesleep 1).
// powerd hands both to IOPMrootDomain::setProperties, which keeps them as the
// root domain's "Hibernate Mode" (OSNumber) and "SleepDisabled" (OSBoolean)
// properties (refs/xnu iokit/Kernel/IOPMrootDomain.cpp:2114-2131,
// IOHibernatePrivate.h:766). Armed is mode 25 with sleep not disabled; no mode
// number (before powerd has run) is unreadable. Disarmed or unreadable, a
// native-power press is sent as lock-screen, what the key does on this Surface
// today; lock-screen and count-only do not depend on the reading.
enum class HibernateArm : uint8_t { Unreadable, NotArmed, Armed };
constexpr uint32_t armedHibernateMode = 25; // surface.py HIBERNATE_MODE
inline HibernateArm hibernateArm(bool modeRead, uint32_t mode, bool sleepDisabled) {
    if (!modeRead) return HibernateArm::Unreadable;
    return mode == armedHibernateMode && !sleepDisabled ? HibernateArm::Armed : HibernateArm::NotArmed;
}
inline const char *name(HibernateArm a) {
    return a == HibernateArm::Armed ? "armed" : a == HibernateArm::NotArmed ? "not-armed" : "unreadable";
}
inline PowerAction pressAction(PowerAction configured, HibernateArm arm) {
    return configured == PowerAction::NativePower && arm != HibernateArm::Armed ? PowerAction::LockScreen : configured;
}
inline bool parse(const char *s, PowerAction &out) {
    if (!s) return false;
    if (!strcmp(s, "lock-screen")) out = PowerAction::LockScreen;
    else if (!strcmp(s, "native-power")) out = PowerAction::NativePower;
    else if (!strcmp(s, "count-only")) out = PowerAction::CountOnly;
    else return false;
    return true;
}
inline bool parse(const char *s, ChordAction &out) {
    if (!s) return false;
    if (!strcmp(s, "none")) out = ChordAction::None;
    else if (!strcmp(s, "screenshot")) out = ChordAction::Screenshot;
    else return false;
    return true;
}

struct Reports {
    uint8_t volume[2], power[2], keyboard[3];
    bool operator==(const Reports &o) const { return !memcmp(this, &o, sizeof(*this)); }
    bool operator!=(const Reports &o) const { return !(*this == o); }
};
// state bit 0 power, bit 1 volume up, bit 2 volume down (the volume bits after
// the chord filter). A screenshot frame takes report 3 for its tap.
inline Reports reports(uint8_t state, PowerAction power, bool screenshot = false) {
    const bool pressed = state & 1;
    const bool lock = pressed && power == PowerAction::LockScreen;
    Reports r{{1, uint8_t((state >> 1) & 3)},
              {2, uint8_t(pressed && power == PowerAction::NativePower ? 1 : 0)},
              {3, uint8_t(screenshot ? screenshotModifiers : lock ? lockModifiers : 0),
                  uint8_t(screenshot ? screenshotKey : lock ? lockKey : 0)}};
    return r;
}
inline Reports released() { return reports(0, PowerAction::LockScreen); }

// Volume up + volume down chord on settled (debounced) volume bits: 1 up, 2 down.
// In screenshot mode the first volume press is held back for chordWindowMs. The
// other press within the window makes a chord: both bits stay held back until
// both are released and one Cmd+Shift+3 tap is sent (press and release at once,
// so key repeat never takes a second screenshot). A press still held at the end
// of the window is sent as volume, and the other button then also acts as
// volume; a press released inside the window is sent as a press and release.
struct VolumeChord {
    static constexpr uint64_t chordWindowMs = 150;
    enum class Phase : uint8_t { Idle, Pending, Pass, Chord };
    struct Frame { uint8_t volume; bool screenshot; };
    struct Step { unsigned count = 0; Frame frames[3] {}; };
    Phase phase = Phase::Idle;
    uint8_t first = 0;
    uint64_t deadline = 0;
    uint32_t chords = 0;

    bool pending() const { return phase == Phase::Pending; }
    void clear() { phase = Phase::Idle; first = 0; deadline = 0; }
    Step update(uint8_t v, uint64_t now, ChordAction action) {
        Step s;
        v &= 3;
        auto emit = [&s](uint8_t volume, bool shot) { s.frames[s.count++] = Frame{volume, shot}; };
        if (action == ChordAction::None) {
            // Pass-through; a held-back press appears now, a chord's bits appear
            // while still held and release with the buttons.
            phase = v ? Phase::Pass : Phase::Idle;
            emit(v, false);
            return s;
        }
        switch (phase) {
        case Phase::Idle: idle(v, now, s); break;
        case Phase::Pending:
            if (v == 3) { chord(s); break; }
            if (!(v & first)) {
                emit(first, false); emit(0, false); // short tap of the held-back button
                phase = Phase::Idle;
                if (v) idle(v, now, s); // the other button landed in the same sample
                break;
            }
            if (now >= deadline) { phase = Phase::Pass; emit(v, false); break; }
            emit(0, false);
            break;
        case Phase::Pass:
            if (!v) phase = Phase::Idle;
            emit(v, false);
            break;
        case Phase::Chord:
            if (!v) phase = Phase::Idle;
            emit(0, false);
            break;
        }
        return s;
    }
private:
    void idle(uint8_t v, uint64_t now, Step &s) {
        if (v == 3) { chord(s); return; }
        if (v) { phase = Phase::Pending; first = v; deadline = now + chordWindowMs; }
        s.frames[s.count++] = Frame{0, false};
    }
    void chord(Step &s) {
        phase = Phase::Chord; ++chords;
        s.frames[s.count++] = Frame{0, true};
        s.frames[s.count++] = Frame{0, false};
    }
};

// The reports one settled button state produces under the current settings.
// A power press keeps the action it started with until it is released, so a
// change while the key is held never sends a native power press or leaves
// Ctrl+Cmd+Q held. Reports equal to the last ones sent are not sent again.
// A native-power press reads the hibernation state once, when it starts
// (readArm; none reads as unreadable), and is gated by pressAction.
struct ButtonPolicy {
    PowerAction power = PowerAction::LockScreen, active = PowerAction::LockScreen;
    ChordAction chordAction = ChordAction::None;
    VolumeChord chord;
    Reports sent = released();
    bool powerHeld = false;
    HibernateArm (*readArm)(void *) = nullptr;
    void *armContext = nullptr;
    HibernateArm pressArm = HibernateArm::Unreadable; // the last native-power press's reading

    void setPower(PowerAction a) { power = a; if (!powerHeld) active = a; }
    void setChord(ChordAction a) { chordAction = a; }
    bool pending() const { return chord.pending(); }
    // Back to all released (disconnect); the caller has sent released().
    void clear() { chord.clear(); sent = released(); powerHeld = false; active = power; }
    // sink(const Reports &) -> bool: false stops and returns false.
    template <class Sink> bool update(uint8_t settled, uint64_t now, Sink &&sink) {
        const bool held = settled & 1;
        if (held && !powerHeld) {
            if (power == PowerAction::NativePower) pressArm = readArm ? readArm(armContext) : HibernateArm::Unreadable;
            active = pressAction(power, power == PowerAction::NativePower ? pressArm : HibernateArm::Unreadable);
        }
        powerHeld = held;
        const VolumeChord::Step step = chord.update(uint8_t((settled >> 1) & 3), now, chordAction);
        bool ok = true;
        for (unsigned i = 0; ok && i < step.count; ++i) {
            const Reports r = reports(uint8_t((held ? 1 : 0) | step.frames[i].volume << 1), active, step.frames[i].screenshot);
            if (r == sent) continue;
            ok = sink(r);
            if (ok) sent = r;
        }
        if (!held) active = power;
        return ok;
    }
};

// One setProperties setting: PowerKeyAction or VolumeChordAction with a value
// parse() accepts. Anything else changes nothing and returns false.
inline bool apply(ButtonPolicy &policy, const char *key, const char *value) {
    if (!key) return false;
    if (!strcmp(key, "PowerKeyAction")) {
        PowerAction a; if (!parse(value, a)) return false;
        policy.setPower(a); return true;
    }
    if (!strcmp(key, "VolumeChordAction")) {
        ChordAction a; if (!parse(value, a)) return false;
        policy.setChord(a); return true;
    }
    return false;
}
}
