// SPDX-License-Identifier: BSD-3-Clause
// Touch A8: corner rows (BindCorner). A diagonal one-finger swipe from a corner box
// fires its row; edge swipes and plain drags are unchanged. Production classifier.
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
static BindingRow edge(uint8_t id, uint8_t where, uint16_t from = 0, uint16_t to = 32768, uint8_t output = OutAgent) {
    return BindingRow{id, BindEdge, where, 1, 1, output, from, to, 50, 0};
}
static BindingRow corner(uint8_t id, uint8_t where, uint16_t travel = 0, uint8_t depth = 150, uint8_t output = OutAgent) {
    return BindingRow{id, BindCorner, where, 1, 1, output, 0, 0, depth, travel};
}
static unsigned rowOf(uint64_t w) { return unsigned(w & 0xff); }
static unsigned generationOf(uint64_t w) { return unsigned(w >> 8 & 0xffff); }
static unsigned kindOf(uint64_t w) { return unsigned(w >> 24 & 15); }
static unsigned whereOf(uint64_t w) { return unsigned(w >> 28 & 15); }
static unsigned fingersOf(uint64_t w) { return unsigned(w >> 32 & 15); }
static unsigned permilleOf(uint64_t w) { return unsigned(w >> 36 & 0x3ff); }
static unsigned travelOf(uint64_t w) { return unsigned(w >> 46 & 0xff); }

// Screen point (the rotated frame the classifier decides in) to the panel's.
static void panel(uint16_t rot, int32_t sx, int32_t sy, int32_t &px, int32_t &py) {
    if (rot == 90) { px = 32767 - sy; py = sx; }
    else if (rot == 270) { px = sy; py = 32767 - sx; }
    else { px = sx; py = sy; }
}
// One finger landing at screen (x, y), one move by (dx, dy), lift; the move's output.
static GestureOutput swipe(Gestures &g, uint64_t t, int32_t x, int32_t y, int32_t dx, int32_t dy) {
    const uint16_t rot = g.wanted.rotation;
    int32_t px, py; panel(rot, x, y, px, py);
    g.accept(one(px, py), t);
    panel(rot, x + dx, y + dy, px, py);
    auto o = g.accept(one(px, py), t + 20 * ms);
    g.accept(Frame{}, t + 40 * ms);
    return o;
}

static bool refused(const BindingRow *rows, unsigned n) {
    Gestures g;
    const BindingRow keep[] = {edge(1, WhereTop)};
    assert(g.setBindings(keep, 1, 7));
    const uint32_t serial = g.custom.serial;
    if (g.setBindings(rows, n, 8)) return false;
    assert(g.custom.serial == serial && g.custom.count == 1 && g.custom.generation == 7);
    return true;
}
static void everyRefusal() {
    // Valid: all four corners at both box limits, two stages on one, beside edge zones.
    const BindingRow good[] = {corner(1, CornerTopLeft, 0, 80), corner(2, CornerTopRight, 0, 250),
                               corner(3, CornerBottomLeft), corner(4, CornerBottomLeft, 300), corner(5, CornerBottomRight, 50, 150, OutSwallow),
                               edge(6, WhereBottom), edge(7, WhereLeft), corner(8, CornerTopLeft, 1000, 80)};
    { Gestures g; assert(g.setBindings(good, 8, 1) && g.custom.count == 8); }
    auto bad = [&](void (*change)(BindingRow *)) {
        BindingRow t[8]; std::memcpy(t, good, sizeof t);
        change(t); return refused(t, 8);
    };
    assert(bad([](BindingRow *t) { t[0].where = 0; }));
    assert(bad([](BindingRow *t) { t[1].where = 5; }));
    assert(bad([](BindingRow *t) { t[2].fingersHi = 2; }));
    assert(bad([](BindingRow *t) { t[2].fingersLo = 0; }));
    assert(bad([](BindingRow *t) { t[1].output = OutPointerToEdge; }));
    assert(bad([](BindingRow *t) { t[1].output = OutNotificationSwipe; }));
    assert(bad([](BindingRow *t) { t[1].output = OutForward3; }));
    assert(bad([](BindingRow *t) { t[1].output = OutLauncher; }));               // built-in outputs
    assert(bad([](BindingRow *t) { t[1].output = 0; }));
    assert(bad([](BindingRow *t) { t[1].from = 1; }));
    assert(bad([](BindingRow *t) { t[1].to = 32768; }));
    assert(bad([](BindingRow *t) { t[0].depth = 79; t[7].depth = 79; }));
    assert(bad([](BindingRow *t) { t[1].depth = 251; }));
    assert(bad([](BindingRow *t) { t[4].travel = 49; }));
    assert(bad([](BindingRow *t) { t[7].travel = 1001; }));
    assert(bad([](BindingRow *t) { t[3].travel = 0; }));                         // two stages, one travel
    assert(bad([](BindingRow *t) { t[3].depth = 160; }));                        // one corner, one box
    assert(bad([](BindingRow *t) { t[4].where = CornerBottomLeft; t[4].output = OutAgent; })); // three stages
    assert(bad([](BindingRow *t) { t[7].id = 1; }));                             // duplicate id
}

// Default panel 274.6 x 183.1 mm; a 15 mm box is 1789 x 2684 units at rotation 0.
// Bottom-left start inside the box and both 5 mm edge bands.
static const int32_t sx = 500, sy = 32267;

static void diagonalFires() {
    const BindingRow t[] = {corner(3, CornerBottomLeft), edge(1, WhereBottom), edge(2, WhereLeft)};
    Gestures g; assert(g.setBindings(t, 3, 42));
    auto o = swipe(g, 0, sx, sy, 2 * 358, -2 * 537);  // 6 mm right, 6 mm up: 45 degrees
    assert(rowOf(o.binding) == 3 && generationOf(o.binding) == 42 && kindOf(o.binding) == BindCorner);
    assert(whereOf(o.binding) == CornerBottomLeft && fingersOf(o.binding) == 1 && permilleOf(o.binding) == 0 && travelOf(o.binding) == 8);
    assert(!o.pointerCount && !o.trackpad && o.shell == ShellAction::None);
    assert(g.counters.cornerSwipes == 1 && !g.counters.edgeSwipes && g.counters.lastBindingRow == 3 && g.counters.bindingFires == 1);
    assert(g.counters.lastEdgeStartX == sx && g.counters.lastEdgeStartY == sy && !std::strcmp(g.counters.lastEdgeZone, "corner-bottom-left"));
    // Each corner names itself.
    const BindingRow all[] = {corner(1, CornerTopLeft), corner(2, CornerTopRight), corner(3, CornerBottomLeft), corner(4, CornerBottomRight)};
    const char *names[] = {"corner-top-left", "corner-top-right", "corner-bottom-left", "corner-bottom-right"};
    Gestures h; assert(h.setBindings(all, 4, 1));
    for (unsigned i = 0; i < 4; ++i) {
        const bool left = i == 0 || i == 2, top = i < 2;
        o = swipe(h, (i + 1) * 1000 * ms, left ? 500 : 32267, top ? 500 : 32267, left ? 716 : -716, top ? 1074 : -1074);
        assert(rowOf(o.binding) == i + 1 && whereOf(o.binding) == i + 1 && !std::strcmp(h.counters.lastEdgeZone, names[i]));
    }
    assert(h.counters.cornerSwipes == 4 && !h.counters.edgeSwipes);
    // Just outside the box (x 1790), or moving outward, is not the corner.
    o = swipe(h, 9000 * ms, 1790, sy, 716, -1074);
    assert(!o.binding && h.counters.drags == 1);
    o = swipe(h, 10000 * ms, 1789, sy, 716, -1074);
    assert(rowOf(o.binding) == 3);
}

// The sector edges: exactly 2:1 in millimetres is the corner's; one unit more is the edge's.
static void sectorBoundaries() {
    const BindingRow t[] = {corner(3, CornerBottomLeft), edge(1, WhereBottom), edge(2, WhereLeft)};
    Gestures g; assert(g.setBindings(t, 3, 1));
    // 26.6 degrees from the left edge's normal: 12 mm right, 6 mm up.
    auto o = swipe(g, 0, sx, sy, 4 * 358, -2 * 537);
    assert(rowOf(o.binding) == 3 && g.counters.cornerSwipes == 1);
    o = swipe(g, 1000 * ms, sx, sy, 4 * 358 + 1, -2 * 537);
    assert(rowOf(o.binding) == 2 && g.counters.edgeLeft == 1 && !std::strcmp(g.counters.lastEdgeZone, "left"));
    // 63.4 degrees: 6 mm right, 12 mm up; one unit steeper is the bottom edge.
    o = swipe(g, 2000 * ms, sx, sy, 2 * 358, -4 * 537);
    assert(rowOf(o.binding) == 3 && g.counters.cornerSwipes == 2);
    o = swipe(g, 3000 * ms, sx, sy, 2 * 358, -4 * 537 - 1);
    assert(rowOf(o.binding) == 1 && g.counters.edgeBottom == 1 && !std::strcmp(g.counters.lastEdgeZone, "bottom"));
    assert(g.counters.edgeSwipes == 2 && g.counters.bindingFires == 4);
}

static void sameOutput(const GestureOutput &a, const GestureOutput &b) {
    assert(a.pointerCount == b.pointerCount && a.binding == b.binding && a.trackpad == b.trackpad && a.shell == b.shell && a.deadline == b.deadline);
    for (unsigned k = 0; k < a.pointerCount; ++k)
        assert(a.pointer[k].x == b.pointer[k].x && a.pointer[k].y == b.pointer[k].y && a.pointer[k].buttons == b.pointer[k].buttons);
    assert(a.trackpadFrame.count == b.trackpadFrame.count);
    for (unsigned k = 0; k < a.trackpadFrame.count; ++k)
        assert(a.trackpadFrame.contacts[k].x == b.trackpadFrame.contacts[k].x && a.trackpadFrame.contacts[k].y == b.trackpadFrame.contacts[k].y);
}
static void runBoth(Gestures &a, Gestures &b, const int32_t (*path)[2], unsigned n, uint64_t t) {
    for (unsigned i = 0; i <= n; ++i, t += 20 * ms) {
        const Frame f = i < n ? one(path[i][0], path[i][1]) : Frame{};
        sameOutput(a.accept(f, t), b.accept(f, t));
        assert(a.state == b.state && a.counters.lastBindingRow == b.counters.lastBindingRow);
    }
}
// A perpendicular swipe from inside the box is the edge zone's, frame by frame.
static void perpendicularIsTheEdge() {
    const BindingRow with[] = {edge(1, WhereBottom), edge(2, WhereLeft, 0, 32768, OutPointerToEdge), corner(3, CornerBottomLeft)};
    const BindingRow without[] = {edge(1, WhereBottom), edge(2, WhereLeft, 0, 32768, OutPointerToEdge)};
    Gestures a, b; assert(a.setBindings(with, 3, 5) && b.setBindings(without, 2, 5));
    const int32_t up[][2] = {{sx, sy}, {sx, sy - 300}, {sx + 50, sy - 1200}, {sx + 80, sy - 4000}, {sx + 100, sy - 9000}};
    const int32_t right[][2] = {{sx, sy}, {sx + 200, sy}, {sx + 900, sy - 60}, {sx + 3000, sy - 200}, {sx + 8000, sy - 400}};
    // In the box but outside both bands: a plain drag either way, also diagonal-free.
    const int32_t inner[][2] = {{1500, 31000}, {1500, 30000}, {1520, 28000}, {1540, 25000}};
    runBoth(a, b, up, 5, 0);
    runBoth(a, b, right, 5, 1000 * ms);
    runBoth(a, b, inner, 4, 2000 * ms);
    assert(a.counters.edgeBottom == 1 && a.counters.edgeLeft == 1 && a.counters.drags == 1 && !a.counters.cornerSwipes);
    assert(a.counters.edgeSwipes == b.counters.edgeSwipes && a.counters.bindingFires == b.counters.bindingFires);
}

// Corners without a row: every corner's diagonal is the drag it is with edges off.
static void unboundCornerIsAPlainDrag() {
    const BindingRow topLeft[] = {corner(1, CornerTopLeft)};
    Gestures a; assert(a.setBindings(topLeft, 1, 1));
    Gestures plain; plain.wanted.edgeSwipes = false;
    const int32_t tr[][2] = {{32267, 500}, {32000, 900}, {31500, 1600}, {30000, 3000}};
    const int32_t bl[][2] = {{500, 32267}, {800, 31900}, {1400, 31000}, {3000, 29000}};
    const int32_t br[][2] = {{32267, 32267}, {31900, 31900}, {31000, 31000}, {29000, 29000}};
    const int32_t tlDown[][2] = {{500, 500}, {500, 1200}, {520, 3000}, {540, 6000}};  // the owned corner, straight down
    const int32_t (*paths[])[2] = {tr, bl, br, tlDown};
    uint64_t t = 0;
    for (auto p : paths) { runBoth(a, plain, p, 4, t); t += 1000 * ms; }
    assert(a.counters.drags == 4 && !a.counters.cornerSwipes && !a.counters.bindingFires && !a.counters.edgeSwipes);
}

// One table at every rotation: the corners are the rotated screen's.
static void rotations() {
    const uint16_t rots[] = {90, 270};
    const BindingRow t[] = {corner(1, CornerBottomLeft), corner(2, CornerTopRight), edge(3, WhereBottom)};
    for (uint16_t rot : rots) {
        Gestures g; g.wanted.rotation = rot;
        assert(g.setBindings(t, 3, 2));
        // Screen axes swapped: a 15 mm box is 2684 x 1789, the slop 537 x 358.
        auto o = swipe(g, 0, 2600, 32767 - 1700, 2 * 537, -2 * 358);
        assert(rowOf(o.binding) == 1 && !std::strcmp(g.counters.lastEdgeZone, "corner-bottom-left"));
        assert(g.counters.lastEdgeStartX == 2600 && g.counters.lastEdgeStartY == 32767 - 1700);
        o = swipe(g, 1000 * ms, 2685, 32767 - 1700, 2 * 537, -2 * 358);   // outside the rotated box
        assert(!o.binding && g.counters.drags == 1);
        o = swipe(g, 2000 * ms, 32767 - 600, 600, -2 * 537, 2 * 358);
        assert(rowOf(o.binding) == 2 && !std::strcmp(g.counters.lastEdgeZone, "corner-top-right"));
        o = swipe(g, 3000 * ms, 600, 32667, 0, -2000);                    // straight up: the bottom edge
        assert(rowOf(o.binding) == 3 && g.counters.edgeBottom == 1);
        assert(g.counters.cornerSwipes == 2);
    }
}

// A corner's second stage fires on the displacement's length.
static void secondStage() {
    const BindingRow t[] = {corner(4, CornerBottomRight), corner(5, CornerBottomRight, 200)};
    Gestures g; assert(g.setBindings(t, 2, 3));
    g.accept(one(32267, 32267), 0);
    auto o = g.accept(one(32267 - 716, 32267 - 1074), 20 * ms);
    assert(rowOf(o.binding) == 4 && g.state == GestureState::BottomEdge);
    // 20 mm along x alone (any direction counts once reserved): 2386.6 units.
    o = g.accept(one(32267 - 2380, 32267), 40 * ms);
    assert(!o.binding && g.state == GestureState::BottomEdge);
    o = g.accept(one(32267 - 2390, 32267), 60 * ms);
    assert(rowOf(o.binding) == 5 && travelOf(o.binding) == 20 && g.state == GestureState::Blocked);
    o = g.accept(one(20000, 20000), 80 * ms);
    assert(!o.binding && g.counters.bindingFires == 2 && g.counters.cornerSwipes == 1);
    g.accept(Frame{}, 100 * ms);
    // A corner whose only stage has travel waits, and a lift before it sends nothing.
    const BindingRow far[] = {corner(1, CornerTopLeft, 300)};
    Gestures h; assert(h.setBindings(far, 1, 1));
    h.accept(one(500, 500), 0);
    o = h.accept(one(1216, 1574), 20 * ms);
    assert(!o.binding && !o.pointerCount && h.state == GestureState::BottomEdge && h.counters.cornerSwipes == 1);
    o = h.accept(Frame{}, 40 * ms);
    assert(!o.binding && h.state == GestureState::Idle && !h.counters.bindingFires);
}

int main() {
    everyRefusal();
    diagonalFires();
    sectorBoundaries();
    perpendicularIsTheEdge();
    unboundCornerIsAPlainDrag();
    rotations();
    secondStage();
    std::puts("corner binding tests passed");
}
