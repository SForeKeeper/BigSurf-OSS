// SPDX-License-Identifier: BSD-3-Clause
// #78 one-finger scroll mode, release velocity and momentum interruption,
// press-and-hold drag, one/several-finger transitions, and #474 wake-only first
// touch, run through the production recogniser (TouchGestures) and, for the
// end-to-end cases, Elan 04f3:4374 reports through TouchFrames first.
#include "TouchFrames.hpp"
#include "TouchGestures.hpp"
#include "SyntheticDigitizer.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame contacts(unsigned n, const uint32_t *ids, const int32_t (*xy)[2]) {
    Frame f{};
    for (unsigned i = 0; i < n; ++i) {
        Contact &c = f.contacts[f.count++];
        c.id = ids[i]; c.x = xy[i][0]; c.y = xy[i][1]; c.tip = true; c.hasConfidence = true;
    }
    return f;
}
static Frame one(uint32_t id, int32_t x, int32_t y) { const uint32_t ids[] = {id}; const int32_t xy[][2] = {{x, y}}; return contacts(1, ids, xy); }
static Frame two(int32_t ax, int32_t ay, int32_t bx, int32_t by) { const uint32_t ids[] = {1, 2}; const int32_t xy[][2] = {{ax, ay}, {bx, by}}; return contacts(2, ids, xy); }
static Frame three(int32_t x, int32_t y) { const uint32_t ids[] = {1, 2, 3}; const int32_t xy[][2] = {{x, y}, {x + 2000, y}, {x + 4000, y}}; return contacts(3, ids, xy); }
static Frame none() { return Frame{}; }
static bool pressed(const GestureOutput &o) {
    for (unsigned i = 0; i < o.pointerCount; ++i) if (o.pointer[i].buttons) return true;
    return false;
}
static Gestures tablet() { Gestures g; g.requested = OneFinger::Scroll; return g; }

// Drag one finger from (x, y) by (dx, dy) per 8 ms report, n reports; no button ever.
static void drag(Gestures &g, uint64_t &t, int32_t &x, int32_t &y, int32_t dx, int32_t dy, unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        t += 8 * ms; x += dx; y += dy;
        auto o = g.accept(one(1, x, y), t);
        assert(!pressed(o));
    }
}

static void panelThresholdsComeFromDescriptor() {
    Descriptor d; assert(d.parse(syntheticDigitizer, sizeof(syntheticDigitizer)));
    int64_t w, h; assert(touchExtentUm(d, w, h));
    assert(w == 274000 && h == 183000); // Physical Maximum 274/183, unit cm, exponent -1
    auto c = GestureConfig::forPanel(w, h);
    assert(c.slopX == 358 && c.slopY == 537 && c.edgeY == 895 && c.doubleTapY == 1432);
    assert(c.widthUm == w && c.heightUm == h);
    // A descriptor with no usable physical size keeps the built-in panel values.
    auto fallback = GestureConfig::forPanel(0, 0);
    assert(fallback.slopX == 358 && fallback.widthUm == 274600);
}

static void oneFingerDragScrollsWithMomentum() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    auto o = g.accept(one(1, x, y), t);
    assert(!o.trackpad && !o.pointerCount && g.state == GestureState::PendingOne);
    t += 8 * ms; y -= 600; // beyond the 3 mm slop: scroll begins
    o = g.accept(one(1, x, y), t);
    assert(g.state == GestureState::Scroll && g.counters.scrolls == 1 && g.counters.drags == 0);
    assert(o.pointerCount == 1 && o.pointer[0].buttons == 0 && o.pointer[0].x == 16000 && o.pointer[0].y == 20000);
    assert(o.trackpad && o.trackpadFrame.count == 2 && o.trackpadFrame.contacts[0].y == y);
    const int32_t spacing = o.trackpadFrame.contacts[1].x - o.trackpadFrame.contacts[0].x;
    assert(spacing > 900 && spacing < 1000); // about 8 mm
    // 600 units per 8 ms = 75000 units/s ~ 419 mm/s upward.
    for (unsigned i = 0; i < 10; ++i) {
        t += 8 * ms; y -= 600;
        o = g.accept(one(1, x, y), t);
        assert(o.trackpad && o.trackpadFrame.count == 2 && !pressed(o) && !o.pointerCount);
        assert(o.trackpadFrame.contacts[0].y == y && o.trackpadFrame.contacts[1].x - o.trackpadFrame.contacts[0].x == spacing);
    }
    t += 8 * ms;
    o = g.accept(none(), t);
    assert(o.trackpad && o.trackpadFrame.count == 0 && !o.pointerCount);
    assert(g.state == GestureState::Idle && g.counters.flicks == 1 && g.counters.taps == 0);
    assert(g.counters.releaseUmPerS > 400000 && g.counters.releaseUmPerS < 440000);
    assert(g.inertiaUntil == t + g.config.inertiaNs);
}

static void restBeforeLiftHasNoMomentum() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    g.accept(one(1, x, y), t);
    drag(g, t, x, y, 0, -600, 8);
    assert(g.state == GestureState::Scroll);
    drag(g, t, x, y, 0, 0, 10); // held still 80 ms, still reporting
    t += 8 * ms;
    g.accept(none(), t);
    assert(g.counters.flicks == 0 && g.counters.releaseUmPerS == 0 && !g.inertiaUntil);
    // The next touch is an ordinary tap.
    g.accept(one(1, 5000, 5000), t + 100 * ms);
    auto o = g.accept(none(), t + 150 * ms);
    assert(pressed(o) && g.counters.taps == 1);
}

static void freshTouchStopsMomentumWithoutClick() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    g.accept(one(1, x, y), t);
    drag(g, t, x, y, 0, -600, 10);
    t += 8 * ms; g.accept(none(), t);
    assert(g.counters.flicks == 1);
    // 300 ms later, a tap on a link: stops the momentum, nothing is clicked.
    auto o = g.accept(one(7, 9000, 9000), t + 300 * ms);
    assert(g.state == GestureState::Interrupt && g.counters.interrupts == 1);
    assert(o.trackpad && o.trackpadFrame.count == 2 && !o.pointerCount && !o.deadline);
    o = g.accept(one(7, 9010, 9010), t + 330 * ms);
    assert(!o.trackpad && !o.pointerCount);
    o = g.accept(none(), t + 360 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && !o.pointerCount);
    assert(g.state == GestureState::Idle && g.counters.taps == 0 && g.counters.flicks == 1);
    // After that, taps click again.
    g.accept(one(8, 9000, 9000), t + 500 * ms);
    o = g.accept(none(), t + 550 * ms);
    assert(pressed(o) && g.counters.taps == 1);
}

static void touchAfterMomentumWindowIsATap() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    g.accept(one(1, x, y), t);
    drag(g, t, x, y, 0, -600, 10);
    t += 8 * ms; g.accept(none(), t);
    g.accept(one(2, 9000, 9000), t + g.config.inertiaNs + 1);
    auto o = g.accept(none(), t + g.config.inertiaNs + 40 * ms);
    assert(pressed(o) && g.counters.interrupts == 0);
}

static void interruptingTouchCanScrollOn() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    g.accept(one(1, x, y), t);
    drag(g, t, x, y, 0, -600, 10);
    t += 8 * ms; g.accept(none(), t);
    t += 200 * ms; x = 10000; y = 10000;
    g.accept(one(3, x, y), t);
    t += 8 * ms; y += 700;
    auto o = g.accept(one(3, x, y), t);
    assert(g.state == GestureState::Scroll && g.counters.scrolls == 2);
    assert(o.pointerCount == 1 && o.pointer[0].buttons == 0 && o.pointer[0].x == 10000 && o.pointer[0].y == 10000);
    assert(o.trackpad && o.trackpadFrame.contacts[0].y == y);
}

static void holdThenDragIsPrimaryDrag() {
    Gestures g = tablet();
    auto o = g.accept(one(1, 8000, 8000), 0);
    assert(o.deadline == g.config.holdNs);
    o = g.timeout(g.config.holdNs);
    assert(g.state == GestureState::Held && !o.pointerCount && !o.trackpad && !o.deadline);
    o = g.accept(one(1, 8100, 8100), g.config.holdNs + 8 * ms);
    assert(!o.pointerCount); // inside the slop
    o = g.accept(one(1, 9000, 8000), g.config.holdNs + 16 * ms);
    assert(g.state == GestureState::Pointer && g.counters.drags == 1 && g.counters.scrolls == 0);
    assert(o.pointerCount == 2 && o.pointer[0].x == 8000 && o.pointer[0].buttons == 1 && o.pointer[1].x == 9000);
    o = g.accept(none(), g.config.holdNs + 30 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].buttons == 0 && !o.trackpad && g.state == GestureState::Idle);
    assert(g.counters.holds == 0 && g.counters.taps == 0);
}

static void holdThenLiftIsSecondaryClick() {
    Gestures g = tablet();
    g.accept(one(1, 8000, 8000), 0);
    auto o = g.timeout(g.config.holdNs);
    assert(!o.pointerCount);
    o = g.accept(none(), g.config.holdNs + 200 * ms);
    assert(o.pointerCount == 3 && o.pointer[1].buttons == 2 && o.pointer[1].x == 8000);
    assert(g.counters.holds == 1 && g.state == GestureState::Idle);
}

static void secondFingerNeverLeavesAButtonOrTap() {
    // Scroll, then a second finger, then the scrolling finger lifts: the bridge is
    // emptied and nothing more happens until all-up.
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    g.accept(one(1, x, y), t);
    drag(g, t, x, y, 0, 600, 4);
    t += 8 * ms; auto o = g.accept(two(x, y, 22000, 20000), t);
    assert(g.state == GestureState::Scroll && o.trackpad && o.trackpadFrame.contacts[0].id == 0x7ffffff2);
    t += 8 * ms; o = g.accept(one(2, 22000, 20000), t);
    assert(o.trackpad && o.trackpadFrame.count == 0 && g.state == GestureState::Blocked);
    t += 8 * ms; o = g.accept(one(2, 25000, 20000), t);
    assert(!o.trackpad && !o.pointerCount);
    t += 8 * ms; o = g.accept(none(), t);
    assert(!o.pointerCount && g.state == GestureState::Idle && g.counters.taps == 0);
    // The pair lifting at speed hands macOS a flick, as a two-finger lift would.
    assert(g.counters.flicks == 1);
    g.inertiaUntil = 0;
    // Held, then a second finger: no secondary click, no drag.
    g.accept(one(1, 8000, 8000), t + 100 * ms);
    g.timeout(t + 100 * ms + g.config.holdNs);
    o = g.accept(two(8000, 8000, 12000, 8000), t + 100 * ms + g.config.holdNs + 8 * ms);
    assert(!o.pointerCount && g.state == GestureState::Blocked);
    o = g.accept(none(), t + 100 * ms + g.config.holdNs + 16 * ms);
    assert(!o.pointerCount && g.counters.holds == 0);
    // Interrupting touch joined by a second finger: bridge emptied, no click.
    g.inertiaUntil = t + 2000 * ms;
    o = g.accept(one(5, 9000, 9000), t + 1000 * ms);
    assert(g.state == GestureState::Interrupt);
    o = g.accept(two(9000, 9000, 12000, 9000), t + 1008 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && g.state == GestureState::Blocked && !o.pointerCount);
}

static void twoFingerFlickArmsInterruptThreeFingerSwipeDoesNot() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t y = 20000;
    g.accept(two(10000, y, 14000, y), t);
    for (unsigned i = 0; i < 10; ++i) { t += 8 * ms; y -= 600; g.accept(two(10000, y, 14000, y), t); }
    assert(g.state == GestureState::Trackpad);
    t += 8 * ms; g.accept(none(), t);
    assert(g.counters.flicks == 1 && g.inertiaUntil);
    g.inertiaUntil = 0;
    t += 3000 * ms; y = 20000;
    g.accept(three(5000, y), t);
    for (unsigned i = 0; i < 10; ++i) { t += 8 * ms; y -= 600; g.accept(three(5000, y), t); }
    t += 8 * ms; g.accept(none(), t);
    assert(g.counters.flicks == 1 && !g.inertiaUntil);
    // Pointer mode never arms it: a tap right after a two-finger flick clicks.
    Gestures p; t = 0; y = 20000;
    p.accept(two(10000, y, 14000, y), t);
    for (unsigned i = 0; i < 10; ++i) { t += 8 * ms; y -= 600; p.accept(two(10000, y, 14000, y), t); }
    t += 8 * ms; p.accept(none(), t);
    p.accept(one(3, 5000, 5000), t + 100 * ms);
    auto o = p.accept(none(), t + 150 * ms);
    assert(pressed(o) && p.counters.flicks == 0);
}

static void modeChangesAtTheNextSequence() {
    Gestures g;
    g.accept(one(1, 16000, 16000), 0);
    g.requested = OneFinger::Scroll; // set mid-sequence
    auto o = g.accept(one(1, 16000, 17000), 8 * ms);
    assert(g.state == GestureState::Pointer && pressed(o));
    o = g.accept(none(), 16 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].buttons == 0);
    g.accept(one(1, 16000, 16000), 100 * ms);
    o = g.accept(one(1, 16000, 17000), 108 * ms);
    assert(g.state == GestureState::Scroll && !pressed(o));
}

static void edgeSwipesStillWinInScrollMode() {
    Gestures g = tablet();
    g.accept(one(1, 32500, 16000), 0);
    auto o = g.accept(one(1, 31000, 16050), 20 * ms);
    assert(g.state == GestureState::EdgeSwipe && o.trackpad && g.counters.scrolls == 0);
}

static void staleLiftDuringScrollEmptiesBridge() {
    Gestures g = tablet();
    uint64_t t = 0; int32_t x = 16000, y = 20000;
    g.accept(one(1, x, y), t);
    drag(g, t, x, y, 0, -600, 5);
    auto o = g.expire();
    assert(o.trackpad && o.trackpadFrame.count == 0 && !o.pointerCount && g.state == GestureState::Idle);
    assert(g.counters.cancels == 1 && g.counters.flicks == 0);
}

struct FakeProps {
    int asleep = -1; long long state = -1;
    void flag(const char *k, bool v) { assert(!std::strcmp(k, "TouchDisplayAsleep")); asleep = v; }
    void number(const char *k, uint32_t v) { assert(!std::strcmp(k, "TouchWranglerState")); state = v; }
};

static void wranglerCallbacksPublishTheirState() {
    DisplayPower d; FakeProps p;
    assert(d.state == 0xffffffffu);
    // wranglerPublished: the state read at registration, no touch report yet.
    d.set(4); d.publish(p);
    assert(p.state == 4 && p.asleep == 0 && !d.isAsleep());
    // wranglerMessage with state 2: asleep; a repeat is not a change.
    assert(d.set(2)); d.publish(p);
    assert(p.state == 2 && p.asleep == 1 && d.isAsleep());
    assert(!d.set(2));
    // Dim is awake; back on.
    assert(d.set(3)); d.publish(p); assert(p.state == 3 && p.asleep == 0);
    assert(d.set(4)); d.publish(p); assert(p.state == 4 && p.asleep == 0);
}

static void firstTouchWhileDisplayAsleepOnlyWakes() {
    for (int mode = 0; mode < 2; ++mode) {
        Gestures g; g.requested = mode ? OneFinger::Scroll : OneFinger::Pointer;
        g.displayAsleep = true;
        auto o = g.accept(one(1, 12000, 12000), 0);
        assert(o.pointerCount == 1 && o.pointer[0].buttons == 0 && o.pointer[0].x == 12000 && !o.trackpad && !o.deadline);
        assert(g.counters.wakeTouches == 1 && g.state == GestureState::Blocked);
        o = g.accept(one(1, 15000, 12000), 8 * ms);   // moving on: still nothing
        assert(!o.pointerCount && !o.trackpad);
        assert(!g.timeout(g.config.holdNs).pointerCount); // no hold click either
        o = g.accept(none(), 700 * ms);
        assert(!o.pointerCount && g.counters.taps == 0 && g.counters.holds == 0);
        // Two fingers on a dark display: wake only, no secondary click or gesture.
        o = g.accept(two(10000, 10000, 14000, 10000), 800 * ms);
        assert(o.pointerCount == 1 && o.pointer[0].buttons == 0 && o.pointer[0].x == 12000 && !o.trackpad);
        o = g.accept(none(), 900 * ms);
        assert(!o.pointerCount && !o.trackpad && g.counters.wakeTouches == 2 && g.counters.chordTaps == 0);
        // The display came on: the next tap clicks.
        g.displayAsleep = false;
        g.accept(one(1, 12000, 12000), 1000 * ms);
        o = g.accept(none(), 1050 * ms);
        assert(pressed(o) && g.counters.taps == 1 && g.counters.lastTapNs == 1050 * ms);
    }
    // A display that sleeps while a finger is down does not cut the sequence.
    Gestures g;
    g.accept(one(1, 12000, 12000), 0);
    g.displayAsleep = true;
    auto o = g.accept(none(), 40 * ms);
    assert(pressed(o) && g.counters.wakeTouches == 0);
}

// Elan reports through the production assembly: a scroll with a palm resting on
// the panel edge (Confidence 0), then the palm alone.
struct Slot { uint32_t id; bool tip; int32_t x, y; bool confident; };
template<size_t N> static void bits(uint8_t (&bytes)[N], unsigned bit, unsigned size, uint32_t value) {
    for (unsigned i = 0; i < size; ++i) {
        uint8_t mask = uint8_t(1u << ((bit + i) % 8));
        bytes[(bit + i) / 8] = uint8_t((bytes[(bit + i) / 8] & ~mask) | (((value >> i) & 1) ? mask : 0));
    }
}
static Packet decode(const Descriptor &d, const Slot *slots, unsigned n, uint32_t scan) {
    uint8_t bytes[61]{}; bytes[0] = 1;
    for (unsigned i = 0; i < n; ++i) {
        const unsigned base = 8 + i * 88;
        bits(bytes, base, 1, slots[i].tip); bits(bytes, base + 2, 5, slots[i].id);
        bits(bytes, base + 7, 1, slots[i].confident);
        bits(bytes, base + 24, 16, uint32_t(slots[i].x)); bits(bytes, base + 56, 16, uint32_t(slots[i].y));
    }
    bits(bytes, 448, 32, scan); bits(bytes, 480, 8, n);
    Packet p; assert(d.decode(bytes, sizeof(bytes), p)); return p;
}

static void panelLayoutScrollWithPalm() {
    Descriptor d; assert(d.parse(syntheticDigitizer, sizeof(syntheticDigitizer)));
    int64_t w, h; assert(touchExtentUm(d, w, h));
    Frames frames; Gestures g; g.config = GestureConfig::forPanel(w, h); g.requested = OneFinger::Scroll;
    // Panel logical 4020 x 2700. Finger at (2000, 1500) moving up 30 units (~2 mm) per 8 ms.
    uint64_t t = 0; int32_t y = 1500; unsigned scrolledFrames = 0;
    for (unsigned i = 0; i < 12; ++i, t += 8 * ms, y -= 30) {
        Slot s[2] = {{1, true, 2000, y, true}, {4, true, 3990, 2000, false}};
        Frame f; assert(frames.accept(decode(d, s, 2, i * 80), f) == Result::Ready);
        assert(f.count == 1 && f.hasSuppressedContact);
        auto o = g.accept(f, t);
        assert(!pressed(o));
        if (o.trackpad && o.trackpadFrame.count == 2) ++scrolledFrames;
    }
    assert(g.state == GestureState::Scroll && scrolledFrames >= 10);
    // Finger lifts, palm stays: a confidence-filtered empty frame is not a lift.
    Slot s[2] = {{1, false, 2000, y, true}, {4, true, 3990, 2000, false}};
    Frame f; assert(frames.accept(decode(d, s, 2, 960), f) == Result::Ready);
    auto o = g.accept(f, t);
    assert(f.count == 0 && o.trackpad && o.trackpadFrame.count == 0 && !pressed(o));
    assert(g.state == GestureState::Blocked && g.counters.flicks == 0 && g.counters.cancels == 1);
}

int main() {
    panelThresholdsComeFromDescriptor();
    oneFingerDragScrollsWithMomentum();
    restBeforeLiftHasNoMomentum();
    freshTouchStopsMomentumWithoutClick();
    touchAfterMomentumWindowIsATap();
    interruptingTouchCanScrollOn();
    holdThenDragIsPrimaryDrag();
    holdThenLiftIsSecondaryClick();
    secondFingerNeverLeavesAButtonOrTap();
    twoFingerFlickArmsInterruptThreeFingerSwipeDoesNot();
    modeChangesAtTheNextSequence();
    edgeSwipesStillWinInScrollMode();
    staleLiftDuringScrollEmptiesBridge();
    wranglerCallbacksPublishTheirState();
    firstTouchWhileDisplayAsleepOnlyWakes();
    panelLayoutScrollWithPalm();
    std::puts("PASS tablet gestures: one-finger scroll with release velocity, momentum interruption, hold-drag, finger-count transitions, wake-only first touch");
}
