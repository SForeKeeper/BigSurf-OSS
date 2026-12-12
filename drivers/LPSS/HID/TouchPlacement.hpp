// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
#include <stddef.h>
#include "TouchOutput.hpp"

// #688 the touch pointer in global display coordinates.
//
// The kernel endpoint dispatches 0..32767 absolute pointer positions with no display
// attached; macOS scales them onto the display the cursor is on, so with the cursor on
// an external display a touch on the panel lands on that display. While the session
// helper holds the pen bridge open and more than one display is online, the kernel
// hands each touch pointer event to the helper instead (report 2 on the bridge), and
// the helper posts it at the panel's point: the built-in display's CGDisplayBounds in
// the global space, as it does for the pen. The kernel has already turned contacts into
// the rotated screen's frame (TouchRotation), and CGDisplayBounds is the rotated size,
// so the mapping is the same at every rotation. With only the panel online the kernel
// keeps dispatching, so that case is unchanged.
namespace BigSurfTouchPlacement {

struct Rect { double x = 0, y = 0, width = 0, height = 0; };
struct Point { double x = 0, y = 0; };
struct Display { uint32_t id = 0; bool builtin = false; Rect bounds{}; };

// The display a touch or pen position belongs to: the operator's --display choice when
// it is online, else the built-in display, else the main display (index 0 of the
// active list, which CoreGraphics orders main first). -1 when none is online.
inline int panelIndex(const Display *list, size_t count, uint32_t forced) {
    if (forced) {
        for (size_t i = 0; i < count; ++i) if (list[i].id == forced) return int(i);
        return -1;
    }
    for (size_t i = 0; i < count; ++i) if (list[i].builtin) return int(i);
    return count ? 0 : -1;
}

// Exact online display lookup for a virtual touch device bound to `displayID` (#814).
// Returns -1 when `displayID` is 0, absent, or has empty bounds so a virtual touch
// event is dropped rather than placed on the built-in or main display.
inline int boundDisplayIndex(const Display *list, size_t count, uint32_t displayID) {
    if (!displayID) return -1;
    for (size_t i = 0; i < count; ++i) {
        if (list[i].id == displayID && list[i].bounds.width >= 1 && list[i].bounds.height >= 1)
            return int(i);
    }
    return -1;
}

// A 0..max position to its point inside `b`; max maps to the last pixel.
inline Point toGlobal(const Rect &b, int32_t x, int32_t y, int32_t max) {
    x = x < 0 ? 0 : x > max ? max : x;
    y = y < 0 ? 0 : y > max ? max : y;
    return Point{b.x + double(x) * (b.width - 1) / max, b.y + double(y) * (b.height - 1) / max};
}

inline bool inside(const Rect &b, const Point &p) {
    return p.x >= b.x && p.x < b.x + b.width && p.y >= b.y && p.y < b.y + b.height;
}

// The helper asks for the touch pointer only when another display could take it.
inline bool helperRoute(const Display *list, size_t count) {
    bool panel = false;
    for (size_t i = 0; i < count; ++i) panel = panel || list[i].builtin;
    return panel && count > 1;
}

// Kernel side: the route is chosen when no button is down and kept until all are up,
// so a press and its release always travel the same way. The helper acknowledges each
// pointer report (report 3); until it has, later events wait in order, so a gesture's
// scroll never reaches macOS before the helper has posted that gesture's anchor move.
// On the built-in panel (`requireHelper == false`), the route falls back to the kernel
// when the helper closes the bridge or leaves a report unacknowledged for ackTimeoutNs:
// a held button is released through the kernel's own HID path, the rest of that press
// is dropped until all-up, and held scroll goes out. On BigSurfVirtualTouch
// (`requireHelper == true`), pointer events are bound to a specific display ID and
// never fall back to the cursor's display: without a ready helper or after an
// acknowledgement timeout, pointer events are dropped and counted in `dropped` while
// `fallbacks` stays 0 (#814).
struct PointerHandoff {
    static constexpr unsigned heldMax = 32;
    static constexpr uint64_t ackTimeoutNs = 100000000; // 100 ms
    bool requireHelper = false;
    bool helper = false, draining = false;
    uint32_t buttons = 0, sent = 0, acked = 0, fallbacks = 0, dropped = 0;
    uint64_t pendingSinceNs = 0;
    BigSurfTouchOutput::Event held[heldMax]{};
    unsigned heldCount = 0;
    bool outstanding() const { return sent != acked; }
    // The kernel needs a timer while the helper route can still owe it something.
    bool waiting() const { return helper && (buttons || outstanding() || heldCount); }

    // #75 observe the actual handoff and output ledger in the caller's serialization
    // domain. A failed helper's original press may still be draining until real up.
    struct State {
        uint32_t buttons, pending, queued, fallbacks, dropped;
        bool draining, outputNeutral, helper;
        bool operator==(const State &other) const {
            return buttons == other.buttons && pending == other.pending && queued == other.queued &&
                fallbacks == other.fallbacks && dropped == other.dropped && draining == other.draining &&
                outputNeutral == other.outputNeutral && helper == other.helper;
        }
    };
    State state(const BigSurfTouchOutput::Ledger &output) const {
        return State{buttons, uint32_t(sent - acked), heldCount, fallbacks, dropped, draining, output.neutral(), helper};
    }

    // Adopts an explicit report-3 helper enablement on a helper-only endpoint while
    // idle so TouchPointerRoute reflects the live channel before the first touch (#814).
    void routeChanged(bool helperReady) {
        if (requireHelper && helperReady && !buttons && !draining && !outstanding()) helper = true;
    }

    // Sink: helperPointer(event, sequence), kernelPointer(event), kernelOther(event),
    // kernelRelease(buttons).
    template <class Sink> void submit(const BigSurfTouchOutput::Event &e, bool helperReady, uint64_t nowNs, Sink &sink) {
        if (helper && !helperReady && (buttons || outstanding() || heldCount)) fallback(sink);
        if (heldCount) { hold(e, sink); return; }
        route(e, helperReady, nowNs, sink);
    }
    template <class Sink> void ack(uint32_t sequence, uint64_t nowNs, Sink &sink) {
        if (!helper || !outstanding() || uint32_t(sequence - acked) > uint32_t(sent - acked)) return;
        acked = sequence; pendingSinceNs = nowNs;
        if (!outstanding()) flush(true, nowNs, sink);
    }
    template <class Sink> void poll(bool helperReady, uint64_t nowNs, Sink &sink) {
        if (!helper) return;
        if ((!helperReady && (buttons || outstanding() || heldCount)) ||
            (outstanding() && nowNs - pendingSinceNs > ackTimeoutNs)) fallback(sink);
        else if (!helperReady && !buttons) helper = false;
    }

private:
    template <class Sink> void route(const BigSurfTouchOutput::Event &e, bool helperReady, uint64_t nowNs, Sink &sink) {
        if (e.kind != BigSurfTouchOutput::Kind::Pointer) {
            if (helper && outstanding()) { hold(e, sink); return; }
            sink.kernelOther(e); return;
        }
        if (draining) {
            if (!e.buttons) draining = false;
            if (requireHelper) ++dropped;
            return; // the kernel never had this press
        }
        if (!buttons) helper = helperReady;
        if (!helper) {
            if (requireHelper) { ++dropped; return; }
            buttons = e.buttons;
            sink.kernelPointer(e); return;
        }
        buttons = e.buttons;
        if (!outstanding()) pendingSinceNs = nowNs;
        sink.helperPointer(e, ++sent);
    }
    template <class Sink> void hold(const BigSurfTouchOutput::Event &e, Sink &sink) {
        if (heldCount == heldMax) { fallback(sink); route(e, false, 0, sink); return; }
        held[heldCount++] = e;
    }
    // Sends held events in order, stopping at a non-pointer event while a report is owed.
    template <class Sink> void flush(bool helperReady, uint64_t nowNs, Sink &sink) {
        unsigned i = 0;
        for (; i < heldCount; ++i) {
            if (held[i].kind != BigSurfTouchOutput::Kind::Pointer && helper && outstanding()) break;
            route(held[i], helperReady, nowNs, sink);
        }
        for (unsigned j = i; j < heldCount; ++j) held[j - i] = held[j];
        heldCount -= i;
    }
    template <class Sink> void fallback(Sink &sink) {
        if (requireHelper) {
            dropped += uint32_t(sent - acked);
            if (buttons) draining = true;
            helper = false; buttons = 0; sent = acked = 0;
            flush(false, 0, sink);
            return;
        }
        ++fallbacks;
        if (buttons) { sink.kernelRelease(buttons); draining = true; }
        helper = false; buttons = 0; sent = acked = 0;
        flush(false, 0, sink);
    }
};

// Helper side: one kernel pointer event (position plus button mask, 1 primary, 2
// secondary) becomes Quartz mouse events. Button changes come first as down/up, a
// position with no change is a move, or a drag while a button is held.
enum class Mouse : uint8_t { Moved, LeftDown, LeftUp, LeftDragged, RightDown, RightUp, RightDragged };
struct Step { Mouse kind = Mouse::Moved; uint32_t clicks = 0; };

// Quartz does not count clicks for posted events; the kernel already snaps a second
// tap onto the first point, so a press at the same point within the system's double
// click interval continues the count, as WindowServer does for a mouse.
struct ClickCounter {
    uint64_t lastNs = 0; double lastX = 0, lastY = 0; uint32_t button = 0, count = 0;
    uint32_t press(uint32_t which, const Point &p, uint64_t nowNs, uint64_t intervalNs, double slop = 4) {
        const double dx = p.x - lastX, dy = p.y - lastY;
        if (count && which == button && nowNs - lastNs <= intervalNs && dx * dx + dy * dy <= slop * slop) ++count;
        else count = 1;
        button = which; lastNs = nowNs; lastX = p.x; lastY = p.y;
        return count;
    }
};

struct PointerPoster {
    uint32_t buttons = 0;
    ClickCounter clicks{};
    // Writes up to 5 steps; returns how many.
    unsigned accept(uint32_t next, const Point &p, uint64_t nowNs, uint64_t intervalNs, Step out[5]) {
        unsigned n = 0;
        next &= 3;
        const uint32_t changed = buttons ^ next;
        if (changed & 1) {
            if (next & 1) out[n++] = Step{Mouse::LeftDown, clicks.press(1, p, nowNs, intervalNs)};
            else out[n++] = Step{Mouse::LeftUp, clicks.button == 1 ? clicks.count : 1};
        }
        if (changed & 2) {
            if (next & 2) out[n++] = Step{Mouse::RightDown, clicks.press(2, p, nowNs, intervalNs)};
            else out[n++] = Step{Mouse::RightUp, clicks.button == 2 ? clicks.count : 1};
        }
        if (!changed) out[n++] = Step{next & 1 ? Mouse::LeftDragged : next & 2 ? Mouse::RightDragged : Mouse::Moved, 0};
        buttons = next;
        return n;
    }
    // Buttons still down when the bridge goes away or the stream breaks.
    unsigned release(Step out[2]) {
        unsigned n = 0;
        if (buttons & 1) out[n++] = Step{Mouse::LeftUp, clicks.button == 1 ? clicks.count : 1};
        if (buttons & 2) out[n++] = Step{Mouse::RightUp, clicks.button == 2 ? clicks.count : 1};
        buttons = 0;
        return n;
    }
};

}
