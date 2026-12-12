// SPDX-License-Identifier: BSD-3-Clause
// Touch A11: swipe-and-hold stages. A zone (or corner) with a short agent stage, a
// hold stage and a long stage fires the furthest stage reached: the short one at the
// lift, the hold one after resting past its travel, the long one at its travel.
// Production classifier.
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame one(int32_t x, int32_t y) {
    Frame f{};
    Contact &c = f.contacts[f.count++];
    c.id = 1; c.x = x; c.y = y; c.tip = true; c.hasConfidence = true;
    return f;
}
static BindingRow edge(uint8_t id, uint16_t travel = 0, uint8_t hold = 0, uint8_t output = OutAgent, uint8_t where = WhereBottom) {
    return BindingRow{id, BindEdge, where, 1, 1, output, 0, 32768, 50, travel, hold};
}
static BindingRow corner(uint8_t id, uint16_t travel = 0, uint8_t hold = 0) {
    return BindingRow{id, BindCorner, CornerBottomLeft, 1, 1, OutAgent, 0, 0, 150, travel, hold};
}
static unsigned rowOf(uint64_t w) { return unsigned(w & 0xff); }
static unsigned travelOf(uint64_t w) { return unsigned(w >> 46 & 0xff); }

static const int32_t x0 = 16000, y0 = 32700;
// The panel y `mm` millimetres up from y0 (default panel, 183.1 mm high).
static int32_t up(const Gestures &g, int64_t um) { return y0 - int32_t((um * 32768 + g.config.heightUm - 1) / g.config.heightUm); }

// Short agent stage, hold stage at 10 mm for 300 ms, long stage at 30 mm.
static const BindingRow three[] = {edge(1), edge(2, 100, 30), edge(3, 300)};
static Gestures zone() { Gestures g; assert(g.setBindings(three, 3, 5)); return g; }

static bool refused(const BindingRow *rows, unsigned n) { Gestures g; return !g.setBindings(rows, n, 1); }
static void limits() {
    assert(!refused(three, 3));
    const BindingRow shortHold[] = {edge(1), edge(2, 0, 20)};           // the hold rests at the slop
    assert(!refused(shortHold, 2));
    const BindingRow longHold[] = {edge(1, 200), edge(2, 100, 100)};     // no short stage
    assert(!refused(longHold, 2));
    const BindingRow pointerHold[] = {edge(1, 0, 0, OutPointerToEdge), edge(2, 0, 50, OutSwallow)};
    assert(!refused(pointerHold, 2));
    const BindingRow cornerHold[] = {corner(1), corner(2, 100, 20), corner(3, 300)};
    assert(!refused(cornerHold, 3));
    const BindingRow h19[] = {edge(1), edge(2, 100, 19)}, h101[] = {edge(1), edge(2, 100, 101)};
    assert(refused(h19, 2) && refused(h101, 2));
    const BindingRow twoHolds[] = {edge(1), edge(2, 100, 30), edge(3, 200, 30)};
    assert(refused(twoHolds, 3));
    const BindingRow atLong[] = {edge(1), edge(2, 300, 30), edge(3, 300)};       // the hold's travel is below the long's
    assert(refused(atLong, 3));
    const BindingRow beyondLong[] = {edge(1), edge(3, 300), edge(2, 400, 30)};
    assert(refused(beyondLong, 3));
    const BindingRow alone[] = {edge(2, 100, 30)};                              // a hold needs a travel stage
    assert(refused(alone, 1));
    const BindingRow fourStages[] = {edge(1), edge(2, 100, 30), edge(3, 300), edge(4, 400)};
    assert(refused(fourStages, 4));
    const BindingRow otherBand[] = {edge(1), BindingRow{2, BindEdge, WhereBottom, 1, 1, OutAgent, 0, 32768, 60, 100, 30}};
    assert(refused(otherBand, 2));
    const BindingRow swipe[] = {edge(1, 0, 30, OutNotificationSwipe, WhereRight)};
    assert(refused(swipe, 1));
    const BindingRow multi[] = {edge(1), BindingRow{2, BindSwipe, WhereTop, 3, 3, OutAgent, 0, 0, 0, 0, 30}};
    assert(refused(multi, 2));
    const BindingRow cornerOdd[] = {corner(1), corner(2, 100, 101)};
    assert(refused(cornerOdd, 2));
}

// A short swipe and lift: the short stage, at the lift and not at the slop.
static void liftFiresShort() {
    Gestures g = zone();
    g.accept(one(x0, y0), 0);
    auto o = g.accept(one(x0, up(g, 5000)), 20 * ms);
    assert(!o.binding && g.state == GestureState::BottomEdge && !g.counters.bindingFires && g.counters.edgeBottom == 1);
    o = g.accept(one(x0, up(g, 6000)), 40 * ms);
    assert(!o.binding);
    o = g.accept(Frame{}, 60 * ms);
    assert(rowOf(o.binding) == 1 && travelOf(o.binding) == 6 && g.counters.lastBindingRow == 1 && g.counters.bindingFires == 1);
    assert(g.state == GestureState::Idle);
}

// Past 10 mm and resting within the slop: the hold stage at 300 ms, by the timer or
// by a frame at that time; then nothing more, not the long stage, not the lift.
static void holdFiresAtItsTime() {
    Gestures g = zone();
    g.accept(one(x0, y0), 0);
    auto o = g.accept(one(x0, up(g, 12000)), 20 * ms);           // past the slop and the hold's travel at once
    assert(!o.binding && o.deadline == 320 * ms && g.state == GestureState::BottomEdge);
    o = g.accept(one(x0 + 200, up(g, 12000) - 300), 120 * ms);   // within the 3 mm slop
    assert(!o.binding && o.deadline == 320 * ms);
    o = g.timeout(319 * ms);
    assert(!o.binding && o.deadline == 320 * ms);
    o = g.timeout(320 * ms);
    assert(rowOf(o.binding) == 2 && travelOf(o.binding) == 12 && g.state == GestureState::Blocked);
    o = g.accept(one(x0, up(g, 40000)), 340 * ms);
    assert(!o.binding);
    o = g.accept(Frame{}, 360 * ms);
    assert(!o.binding && g.counters.bindingFires == 1 && g.counters.lastBindingRow == 2);
    // A frame at the time fires it too.
    g.accept(one(x0, y0), 1000 * ms);
    g.accept(one(x0, up(g, 5000)), 1020 * ms);
    o = g.accept(one(x0, up(g, 11000)), 1040 * ms);              // past 10 mm: the rest starts here
    assert(!o.binding && o.deadline == 1340 * ms);
    o = g.accept(one(x0, up(g, 11000)), 1339 * ms);
    assert(!o.binding);
    o = g.accept(one(x0, up(g, 11000)), 1340 * ms);
    assert(rowOf(o.binding) == 2 && !o.deadline && g.state == GestureState::Blocked && g.counters.bindingFires == 2);
}

// A finger that keeps moving never rests: no hold; the lift then fires the short stage.
// Moving back below the hold's travel ends the rest as well.
static void holdNotWhileMoving() {
    Gestures g = zone();
    g.accept(one(x0, y0), 0);
    g.accept(one(x0, up(g, 12000)), 20 * ms);
    uint64_t t = 20 * ms;
    const int64_t path[] = {16000, 20000, 24000, 28000, 24000, 20000, 16000, 12000};  // 4 mm steps, under 30 mm
    for (int64_t um : path) {
        t += 100 * ms;
        auto o = g.accept(one(x0, up(g, um)), t);
        assert(!o.binding && o.deadline == t + 300 * ms);
        o = g.timeout(t + 299 * ms);
        assert(!o.binding);
    }
    // Back under 10 mm: no rest, no deadline; past it again the rest starts anew.
    auto o = g.accept(one(x0, up(g, 8000)), t + 100 * ms);
    assert(!o.binding && !o.deadline && g.state == GestureState::BottomEdge);
    o = g.timeout(t + 1000 * ms);
    assert(!o.binding);
    o = g.accept(one(x0, up(g, 10500)), t + 1100 * ms);
    assert(!o.binding && o.deadline == t + 1400 * ms);
    o = g.accept(Frame{}, t + 1200 * ms);
    assert(rowOf(o.binding) == 1 && g.counters.bindingFires == 1);
}

// Reaching 30 mm fires the long stage alone, whether or not the finger rested short of the hold time.
static void longWins() {
    Gestures g = zone();
    g.accept(one(x0, y0), 0);
    g.accept(one(x0, up(g, 12000)), 20 * ms);
    auto o = g.accept(one(x0, up(g, 12000)), 200 * ms);
    assert(!o.binding);
    o = g.accept(one(x0, up(g, 30000)), 220 * ms);
    assert(rowOf(o.binding) == 3 && travelOf(o.binding) == 30 && !o.deadline && g.state == GestureState::Blocked);
    o = g.timeout(320 * ms);
    assert(!o.binding);
    o = g.accept(Frame{}, 400 * ms);
    assert(!o.binding && g.counters.bindingFires == 1 && g.counters.lastBindingRow == 3);
}

// Cancelled at any point: nothing fires, not at the hold time and not at the lift.
static void cancelFiresNothing() {
    Gestures g = zone();
    g.accept(one(x0, y0), 0);
    g.accept(one(x0, up(g, 12000)), 20 * ms);
    auto o = g.cancel();
    assert(!o.binding && g.state == GestureState::Blocked);
    o = g.timeout(320 * ms);
    assert(!o.binding);
    o = g.accept(one(x0, up(g, 12000)), 400 * ms);
    assert(!o.binding);
    o = g.accept(Frame{}, 420 * ms);
    assert(!o.binding && !g.counters.bindingFires && g.counters.cancels == 1);
    // A second finger in place of the first is no clean lift: nothing.
    g.accept(one(x0, y0), 1000 * ms);
    g.accept(one(x0, up(g, 5000)), 1020 * ms);
    Frame other = one(10000, 10000); other.contacts[0].id = 2;
    o = g.accept(other, 1040 * ms);
    assert(!o.binding && g.state == GestureState::Blocked && !g.counters.bindingFires);
}

// A pointer stage at the slop still fires there (it follows the finger), and the
// zone's hold stage fires later.
static void pointerShortThenHold() {
    const BindingRow t[] = {edge(1, 0, 0, OutPointerToEdge), edge(2, 100, 25)};
    Gestures g; assert(g.setBindings(t, 2, 1));
    g.accept(one(x0, y0), 0);
    auto o = g.accept(one(x0, up(g, 4000)), 20 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].x == x0 && o.pointer[0].y == 32767 && g.counters.lastBindingRow == 1);
    o = g.accept(one(x0, up(g, 10000)), 40 * ms);
    assert(!o.binding && o.deadline == 290 * ms);
    o = g.timeout(290 * ms);
    assert(rowOf(o.binding) == 2 && g.counters.bindingFires == 2);
}

// A corner's hold stage rests on the displacement's length.
static void cornerHold() {
    const BindingRow t[] = {corner(1), corner(2, 100, 20), corner(3, 300)};
    Gestures g; assert(g.setBindings(t, 3, 1));
    g.accept(one(500, 32267), 0);
    auto o = g.accept(one(500 + 716, 32267 - 1074), 20 * ms);     // 6 mm right, 6 mm up: the corner
    assert(!o.binding && g.state == GestureState::BottomEdge && g.counters.cornerSwipes == 1);
    o = g.accept(one(500 + 1000, 32267 - 1500), 40 * ms);          // 8.4 mm by 8.4 mm: 11.8 mm
    assert(!o.binding && o.deadline == 240 * ms);
    o = g.timeout(240 * ms);
    assert(rowOf(o.binding) == 2 && g.state == GestureState::Blocked);
    g.accept(Frame{}, 260 * ms);
    // A diagonal and lift: the short corner stage at the lift.
    g.accept(one(500, 32267), 1000 * ms);
    g.accept(one(500 + 716, 32267 - 1074), 1020 * ms);
    o = g.accept(Frame{}, 1040 * ms);
    assert(rowOf(o.binding) == 1 && g.counters.bindingFires == 2 && !std::strcmp(g.counters.lastEdgeZone, "corner-bottom-left"));
}

int main() {
    limits();
    liftFiresShort();
    holdFiresAtItsTime();
    holdNotWhileMoving();
    longWins();
    cancelFiresNothing();
    pointerShortThenHold();
    cornerHold();
    std::puts("hold stage tests passed");
}
