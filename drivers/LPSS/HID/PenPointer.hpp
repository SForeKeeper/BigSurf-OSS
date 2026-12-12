// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "TouchDescriptor.hpp"

namespace BigSurfTouch {

// Kernel-native pen delivery through IOHIDEventService's digitizer API. On the
// target IOHIDFamily that API emits proximity/tablet stubs and a normal absolute
// pointer: hover moves the cursor, the tip is the primary button and barrel+tip
// the secondary button. Pressure/tilt are passed through but not delivered by
// this macOS path (the Quartz tablet helper remains the pressure path).
struct PenDispatch {
    bool inRange = false, invert = false;
    uint32_t buttons = 0;
    int32_t x = 0, y = 0;            // 16.16, 0..1.0
    int32_t pressure = 0;            // 16.16, 0..1.0
    int32_t tiltX = 0, tiltY = 0;    // 16.16 degrees, from the descriptor
};

struct PenPointer {
    bool inRange = false;
    // Returns false when nothing needs dispatching (still out of range).
    bool accept(const Pen &pen, PenDispatch &out) {
        if (!pen.range && !inRange) return false;
        PenDispatch d;
        d.inRange = pen.range;
        if (pen.range) {
            d.x = unit(pen.x); d.y = unit(pen.y);
            d.invert = pen.eraser || pen.invert;
            if (pen.tip) {
                d.buttons = pen.barrel && !d.invert ? 2u : 1u;
                d.pressure = pen.hasPressure ? unit(pen.pressure) : 0x10000;
            }
            d.tiltX = pen.hasTiltX ? pen.tiltX : 0;
            d.tiltY = pen.hasTiltY ? pen.tiltY : 0;
        }
        inRange = pen.range;
        out = d;
        return true;
    }
    // Leave proximity (transport loss, teardown); nothing if already out.
    bool release(PenDispatch &out) { Pen none{}; return accept(none, out); }
private:
    static int32_t unit(int32_t v) {
        if (v <= 0) return 0;
        if (v >= 65535) return 0x10000;
        return int32_t((int64_t(v) * 0x10000) / 65535);
    }
};

// #391 hand-off between the kernel pen pointer and the session helper
// (bigsurf-pen-session, which posts Quartz tablet events with pressure and tilt).
// While the helper holds the pen bridge open the kernel pointer is out of range,
// so pen motion is never delivered twice; when the helper takes over mid-hover the
// kernel pointer first leaves proximity. After the helper closes (exit or death,
// IOHIDLibUserClient closes its device either way) the kernel pointer resumes at the
// first report with the tip up, so a stroke the helper began is not continued as a
// kernel drag.
enum class PenRoute : uint8_t { Kernel, Release, Helper };
struct PenHandoff {
    bool helper = false, waitTipUp = false, kernelInRange = false;
    uint32_t handoffs = 0;
    PenRoute route(bool helperOpen, const Pen &pen) {
        if (helperOpen != helper) { helper = helperOpen; ++handoffs; waitTipUp = !helperOpen; }
        if (helper || (waitTipUp && pen.range && pen.tip)) {
            if (kernelInRange) { kernelInRange = false; return PenRoute::Release; }
            return PenRoute::Helper;
        }
        waitTipUp = false; kernelInRange = pen.range;
        return PenRoute::Kernel;
    }
};

} // namespace BigSurfTouch
