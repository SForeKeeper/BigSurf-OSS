// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace BigSurfTouchOutput {
// Only operations supported by the verified native endpoint belong here. This
// does NOT encode guessed private AppKit magnify/rotation/touch events.
enum class Kind : uint8_t { Pointer, Scroll, Momentum };
enum class Phase : uint8_t { None, Began, Changed, Ended, Cancelled };
constexpr int32_t coordinateMax = 32767;
constexpr int32_t maximumScrollDelta = 128 * 65536; // signed 16.16, bounded per dispatch
constexpr uint32_t allowedButtons = 7; // primary, secondary, middle
struct Event {
    Kind kind = Kind::Pointer;
    Phase phase = Phase::None;
    int32_t x = 0, y = 0;
    uint32_t buttons = 0;
    int32_t scrollX = 0, scrollY = 0;
};
struct Batch {
    Event events[2]{};
    unsigned count = 0;
};
inline bool valid(const Event &e) {
    if (e.kind == Kind::Pointer)
        return e.phase == Phase::None && e.x >= 0 && e.x <= coordinateMax && e.y >= 0 && e.y <= coordinateMax &&
            !(e.buttons & ~allowedButtons) && !e.scrollX && !e.scrollY;
    if (e.kind != Kind::Scroll && e.kind != Kind::Momentum) return false;
    if (e.phase != Phase::Began && e.phase != Phase::Changed && e.phase != Phase::Ended && e.phase != Phase::Cancelled) return false;
    if (e.x || e.y || e.buttons || e.scrollX < -maximumScrollDelta || e.scrollX > maximumScrollDelta ||
        e.scrollY < -maximumScrollDelta || e.scrollY > maximumScrollDelta) return false;
    // Termination is neutral. Final movement must precede it as a Changed event.
    return (e.phase != Phase::Ended && e.phase != Phase::Cancelled) || (!e.scrollX && !e.scrollY);
}

// Verified IOHID dispatch options, also compile-checked against the target kernel
// header in NativeTouch.cpp. Keeping this conversion here lets host tests exercise
// the exact axis/phase mapping used by the native sink.
constexpr uint32_t noAcceleration = 1, momentumContinue = 2, momentumStart = 4, momentumEnd = 8;
constexpr uint32_t phaseBegan = 16, phaseChanged = 32, phaseEnded = 64, phaseCancelled = 128;
struct ScrollDispatch { int32_t axis1 = 0, axis2 = 0; uint32_t options = 0; };
inline bool scrollDispatch(const Event &event, ScrollDispatch &out) {
    if (!valid(event) || event.kind == Kind::Pointer) return false;
    ScrollDispatch value;
    value.axis1 = event.scrollY; value.axis2 = event.scrollX;
    value.options = noAcceleration;
    if (event.kind == Kind::Scroll) {
        switch (event.phase) {
            case Phase::Began: value.options |= phaseBegan; break;
            case Phase::Changed: value.options |= phaseChanged; break;
            case Phase::Ended: value.options |= phaseEnded; break;
            case Phase::Cancelled: value.options |= phaseCancelled; break;
            default: return false;
        }
    } else {
        switch (event.phase) {
            case Phase::Began: value.options |= momentumStart; break;
            case Phase::Changed: value.options |= momentumContinue; break;
            // Native momentum has End, not a distinct Cancel phase.
            case Phase::Ended: case Phase::Cancelled: value.options |= momentumEnd; break;
            default: return false;
        }
    }
    out = value;
    return true;
}

// A ledger of submitted output, not a recognizer or an ownership/authentication
// check. Caller holds the native endpoint lock across accept/cancel AND dispatch.
// If a sink can fail, it must not commit this state before accepting the batch.
// The native IOHID dispatch methods are void; this records submission, not proof
// that an application consumed the events.
class Ledger {
public:
    bool neutral() const { return !buttons_ && !scroll_ && !momentum_; }
    uint32_t buttons() const { return buttons_; }
    bool scrolling() const { return scroll_; }
    bool momentum() const { return momentum_; }
    bool accept(const Event &event, Batch &out) {
        if (!valid(event)) return false;
        if (event.kind == Kind::Pointer) {
            if (scroll_ || momentum_) return false;
            x_ = event.x; y_ = event.y; buttons_ = event.buttons;
        } else {
            // Never allow pointer dragging and scrolling to emit together, or
            // touch-phase and momentum streams to overlap independently.
            if (buttons_ || (event.kind == Kind::Scroll ? momentum_ : scroll_)) return false;
            bool &active = event.kind == Kind::Scroll ? scroll_ : momentum_;
            if (event.phase == Phase::Began) {
                if (active) return false;
                active = true;
            } else {
                if (!active) return false;
                if (event.phase == Phase::Ended || event.phase == Phase::Cancelled) active = false;
            }
        }
        Batch batch;
        batch.events[0] = event; batch.count = 1;
        out = batch;
        return true;
    }
    Batch cancel() {
        Batch out;
        if (buttons_) {
            Event &e = out.events[out.count++];
            e.kind = Kind::Pointer; e.x = x_; e.y = y_; // exact last submitted coordinates
            buttons_ = 0;
        }
        if (scroll_ || momentum_) {
            Event &e = out.events[out.count++];
            e.kind = scroll_ ? Kind::Scroll : Kind::Momentum;
            e.phase = Phase::Cancelled;
            scroll_ = momentum_ = false;
        }
        return out;
    }
private:
    int32_t x_ = 0, y_ = 0;
    uint32_t buttons_ = 0;
    bool scroll_ = false, momentum_ = false;
};
} // namespace BigSurfTouchOutput
