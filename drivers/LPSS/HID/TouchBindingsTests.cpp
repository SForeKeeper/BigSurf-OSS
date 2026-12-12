// SPDX-License-Identifier: BSD-3-Clause
// Touch A4: the classifier's edge and shell decisions read from the built-in
// binding tables (TouchBindings.hpp), on the production classifier.
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame make(unsigned n, const int32_t (*xy)[2]) {
    Frame f{};
    for (unsigned i = 0; i < n; ++i) {
        Contact &c = f.contacts[f.count++];
        c.id = i + 1; c.x = xy[i][0]; c.y = xy[i][1]; c.tip = true; c.hasConfidence = true;
    }
    return f;
}
static Frame one(int32_t x, int32_t y) { const int32_t xy[][2] = {{x, y}}; return make(1, xy); }
static Frame row(unsigned n, int32_t x, int32_t y) {
    int32_t xy[5][2];
    for (unsigned i = 0; i < n; ++i) { xy[i][0] = x + int32_t(i) * 2000; xy[i][1] = y; }
    return make(n, xy);
}
static Gestures with(Shell shell, TouchMode mode = TouchMode::Gestures) {
    Gestures g; g.wanted.shell = shell; g.wanted.mode = mode; return g;
}

// The right fifth starts at 26214 on the top edge (both tables) and the windows bottom edge.
static void rightFifthBoundary() {
    Gestures g = with(Shell::Windows);
    g.accept(one(26213, 100), 0);
    auto o = g.accept(one(26213, 3700), 20 * ms);
    assert(o.shell == ShellAction::MissionControl && g.counters.lastBindingRow == 3);
    g.accept(Frame{}, 40 * ms);
    g.accept(one(26214, 100), 1000 * ms);
    o = g.accept(one(26214, 3700), 1020 * ms);
    assert(o.shell == ShellAction::ControlCenter && g.counters.lastBindingRow == 4);
    g.accept(Frame{}, 1040 * ms);
    // Bottom, left of the boundary: the Dock reveal at the landing x, then the launcher at 40 mm.
    g.accept(one(26213, 32700), 2000 * ms);
    o = g.accept(one(26213, 29100), 2020 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].x == 26213 && o.pointer[0].y == 32767 && !o.pointer[0].buttons);
    assert(g.state == GestureState::BottomEdge && g.counters.lastBindingRow == 5 && o.shell == ShellAction::None);
    o = g.accept(one(26213, 32700 - 7100), 2040 * ms);  // 38.8 mm
    assert(o.shell == ShellAction::None && g.state == GestureState::BottomEdge);
    o = g.accept(one(26213, 32700 - 7200), 2060 * ms);  // 40.2 mm
    assert(o.shell == ShellAction::Launcher && g.counters.lastBindingRow == 6 && g.state == GestureState::Blocked);
    g.accept(Frame{}, 2080 * ms);
    g.accept(one(26214, 32700), 3000 * ms);
    o = g.accept(one(26214, 29100), 3020 * ms);
    assert(o.shell == ShellAction::ControlCenter && !o.pointerCount && g.counters.lastBindingRow == 7);
    g.accept(Frame{}, 3040 * ms);
    assert(g.counters.bindingFires == 5 && g.counters.edgeSwipes == 4);
    // The trackpad table's bottom edge is one zone: the right fifth reveals the Dock too.
    Gestures t = with(Shell::Trackpad);
    t.accept(one(30000, 32700), 0);
    o = t.accept(one(30000, 29100), 20 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].y == 32767 && t.counters.lastBindingRow == 5 && t.state == GestureState::Blocked);
}

// TouchRotation 90: the zones are along the rotated screen's edges. Screen (x, y) is
// (panel y, 32767 - panel x), so the screen's bottom edge is the panel's x = 0.
static void rotation90() {
    Gestures g = with(Shell::Windows); g.wanted.rotation = 90;
    g.accept(one(100, 30000), 0);                   // screen (30000, 32667)
    auto o = g.accept(one(3700, 30000), 20 * ms);   // up the screen
    assert(o.shell == ShellAction::ControlCenter && g.counters.lastBindingRow == 7 && g.counters.edgeBottom == 1);
    g.accept(Frame{}, 40 * ms);
    g.accept(one(100, 10000), 1000 * ms);           // screen (10000, 32667)
    o = g.accept(one(3700, 10000), 1020 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].x == 10000 && o.pointer[0].y == 32767 && g.counters.lastBindingRow == 5);
    g.accept(Frame{}, 1040 * ms);
    // The panel's bottom edge is the screen's right one: Notification Center.
    g.accept(one(16000, 32700), 2000 * ms);         // screen (32700, 16767)
    o = g.accept(one(16000, 29000), 2020 * ms);     // screen x falls: inward from the right
    assert(o.trackpad && o.trackpadFrame.count == 2 && g.counters.lastBindingRow == 1 && g.state == GestureState::EdgeSwipe);
}

// Relative (trackpad) mode skips the Dock reveal: the trackpad table's bottom edge is
// then no edge, and the windows bottom zone waits for its launcher stage without a pointer.
static void relativeSkipsPointerToEdge() {
    Gestures g = with(Shell::Trackpad, TouchMode::Trackpad);
    g.accept(one(10000, 32700), 0);
    auto o = g.accept(one(10000, 29100), 20 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount && g.counters.edgeSwipes == 0);
    assert(g.counters.bindingFires == 0 && g.state == GestureState::Relative);
    g.accept(Frame{}, 40 * ms);
    Gestures w = with(Shell::Windows, TouchMode::Trackpad);
    w.accept(one(10000, 32700), 0);
    o = w.accept(one(10000, 29100), 20 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && w.state == GestureState::BottomEdge);
    assert(w.counters.edgeBottom == 1 && w.counters.bindingFires == 0);
    o = w.accept(one(10000, 32700 - 7200), 40 * ms);
    assert(o.shell == ShellAction::Launcher && w.counters.lastBindingRow == 6 && w.counters.bindingFires == 1);
}

// The windows table's swipe rows: three sideways is row 8/9; four sideways has no row
// and is forwarded as three contacts; the trackpad table holds no swipe row.
static void swipeRows() {
    Gestures g = with(Shell::Windows); uint64_t t = 1000 * ms;
    g.accept(row(3, 10000, 16000), t); t += 200 * ms; g.timeout(t);
    auto o = g.accept(row(3, 8000, 16000), t + 8 * ms);
    assert(o.shell == ShellAction::AppSwitch && g.counters.lastBindingRow == 8);
    g.accept(Frame{}, t + 16 * ms);
    t += 1000 * ms;
    g.accept(row(4, 10000, 16000), t); t += 200 * ms; g.timeout(t);
    o = g.accept(row(4, 12000, 16000), t + 8 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 3 && g.counters.lastBindingRow == 8 && g.state == GestureState::ShellForward);
    g.accept(Frame{}, t + 16 * ms);
    t += 1000 * ms;
    g.accept(row(3, 10000, 10000), t); t += 200 * ms; g.timeout(t);
    o = g.accept(row(3, 10000, 12000), t + 8 * ms);
    assert(o.trackpadFrame.count == 4 && g.counters.lastBindingRow == 10 && g.state == GestureState::ShellSpread);
    Gestures p = with(Shell::Trackpad); t = 1000 * ms;
    p.accept(row(3, 10000, 16000), t); t += 200 * ms;
    o = p.timeout(t);
    assert(o.trackpad && o.trackpadFrame.count == 3 && p.state == GestureState::Trackpad && !p.counters.bindingFires);
}

// ---- A5 custom edge zones (TouchBindings) ----

static BindingRow edge(uint8_t id, uint8_t where, uint16_t from, uint16_t to, uint8_t output = OutAgent, uint16_t travel = 0, uint8_t depth = 50) {
    return BindingRow{id, BindEdge, where, 1, 1, output, from, to, depth, travel};
}
// Fields of the 0x586 word.
static unsigned rowOf(uint64_t w) { return unsigned(w & 0xff); }
static unsigned generationOf(uint64_t w) { return unsigned(w >> 8 & 0xffff); }
static unsigned permilleOf(uint64_t w) { return unsigned(w >> 36 & 0x3ff); }
static unsigned travelOf(uint64_t w) { return unsigned(w >> 46 & 0xff); }

static bool refused(const BindingRow *rows, unsigned n) {
    Gestures g;
    const BindingRow keep[] = {edge(1, WhereTop, 0, 32768)};
    assert(g.setBindings(keep, 1, 7));
    const uint32_t serial = g.custom.serial;
    const bool ok = g.setBindings(rows, n, 8);
    if (ok) return false;
    assert(g.custom.serial == serial && g.custom.count == 1 && g.custom.generation == 7);
    return true;
}
static void everyRefusal() {
    // A valid table: three bottom zones, two stages on the left one, the side edges.
    const BindingRow good[] = {edge(1, WhereBottom, 0, 10923), edge(2, WhereBottom, 0, 10923, OutAgent, 300),
                               edge(3, WhereBottom, 10923, 21845, OutPointerToEdge), edge(4, WhereBottom, 21845, 32768, OutSwallow),
                               edge(5, WhereRight, 0, 32768, OutNotificationSwipe), edge(6, WhereLeft, 0, 16384),
                               edge(7, WhereLeft, 16384, 32768, OutAgent, 50, 200), edge(8, WhereTop, 0, 1790, OutAgent, 1000, 20)};
    { Gestures g; assert(g.setBindings(good, 8, 1) && g.custom.count == 8); }
    auto bad = [&](void (*change)(BindingRow *)) {
        BindingRow t[8]; for (unsigned i = 0; i < 8; ++i) t[i] = good[i];
        change(t); return refused(t, 8);
    };
    assert(bad([](BindingRow *t) { t[0].id = 0; }));
    assert(bad([](BindingRow *t) { t[1].id = 1; }));                                   // duplicate id
    assert(bad([](BindingRow *t) { t[5].kind = BindSwipe; }));                          // a swipe row has no edge fields
    assert(bad([](BindingRow *t) { t[5].where = 0; }));
    assert(bad([](BindingRow *t) { t[5].where = 5; }));
    assert(bad([](BindingRow *t) { t[5].fingersHi = 2; }));
    assert(bad([](BindingRow *t) { t[5].output = OutForward3; }));
    assert(bad([](BindingRow *t) { t[5].output = OutSpread; }));
    assert(bad([](BindingRow *t) { t[5].output = OutMissionControl; }));                // built-in outputs
    assert(bad([](BindingRow *t) { t[5].output = 0; }));
    assert(bad([](BindingRow *t) { t[7].output = OutNotificationSwipe; }));             // not on the top edge
    assert(bad([](BindingRow *t) { t[4].travel = 50; }));                               // it follows the finger
    assert(bad([](BindingRow *t) { t[5].from = 16384; }));                              // empty stretch
    assert(bad([](BindingRow *t) { t[6].to = 32769; }));
    assert(bad([](BindingRow *t) { t[7].to = 1789; }));                                 // 9.99 mm on the 183.1 mm side
    assert(bad([](BindingRow *t) { t[7].depth = 19; }));
    assert(bad([](BindingRow *t) { t[6].depth = 201; }));
    assert(bad([](BindingRow *t) { t[6].travel = 49; }));
    assert(bad([](BindingRow *t) { t[7].travel = 1001; }));
    assert(bad([](BindingRow *t) { t[3].from = 21844; }));                              // overlaps the middle zone
    assert(bad([](BindingRow *t) { t[1].travel = 0; }));                                // two stages, one travel
    assert(bad([](BindingRow *t) { t[1].depth = 60; }));                                // one zone, one band
    assert(bad([](BindingRow *t) { t[5].where = WhereRight; t[5].to = 32768; }));       // a second stage with the swipe
    // Three travel stages in one zone. (The zones an edge holds and the table's 255 rows: EdgeZonesTests.cpp.)
    BindingRow three[3] = {edge(1, WhereTop, 0, 32768), edge(2, WhereTop, 0, 32768, OutAgent, 100), edge(3, WhereTop, 0, 32768, OutAgent, 200)};
    assert(refused(three, 3));
}

// One finger from `panel` (x, y) moved by (dx, dy); returns the output of the move.
static GestureOutput swipeFrom(Gestures &g, uint64_t t, int32_t x, int32_t y, int32_t dx, int32_t dy) {
    g.accept(one(x, y), t);
    auto o = g.accept(one(x + dx, y + dy), t + 20 * ms);
    g.accept(Frame{}, t + 40 * ms);
    return o;
}
// The bottom edge in thirds (the design's example): agent, Dock reveal, agent.
static void threeBottomZonesAtEveryRotation() {
    const BindingRow thirds[] = {edge(1, WhereBottom, 0, 10923), edge(2, WhereBottom, 10923, 21845, OutPointerToEdge),
                                 edge(3, WhereBottom, 21845, 32768)};
    const uint16_t rotations[] = {0, 90, 270};
    const int32_t along[] = {0, 10922, 10923, 21844, 21845, 32767};
    const unsigned want[] = {1, 1, 2, 2, 3, 3};
    for (uint16_t rot : rotations) {
        Gestures g; g.wanted.rotation = rot;
        assert(g.setBindings(thirds, 3, 42));
        for (unsigned i = 0; i < 6; ++i) {
            // Screen (along[i], 32667) moving up 3600, as panel coordinates.
            int32_t x = along[i], y = 32667, dx = 0, dy = -3600;
            if (rot == 90) { x = 100; y = along[i]; dx = 3600; dy = 0; }
            if (rot == 270) { x = 32667; y = 32767 - along[i]; dx = -3600; dy = 0; }
            auto o = swipeFrom(g, (i + 1) * 1000 * ms, x, y, dx, dy);
            assert(g.counters.lastBindingRow == want[i] && g.counters.lastEdgeStartX == along[i]);
            if (want[i] == 2) {
                assert(!o.binding && o.pointerCount == 1 && o.pointer[0].x == along[i] && o.pointer[0].y == 32767);
            } else {
                assert(rowOf(o.binding) == want[i] && generationOf(o.binding) == 42 && !o.pointerCount && !o.trackpad);
                assert(permilleOf(o.binding) == unsigned(int64_t(along[i]) * 1000 / 32768) && (o.binding >> 24 & 15) == BindEdge);
                assert((o.binding >> 28 & 15) == WhereBottom && (o.binding >> 32 & 15) == 1 && !(o.binding >> 54));
                assert(travelOf(o.binding) == unsigned(int64_t(3600) * g.config.heightUm / 32768 / 1000));
            }
        }
        assert(g.counters.edgeBottom == 6 && g.counters.bindingFires == 6);
    }
}

// A touch in an edge band with no zone at its place is an ordinary drag.
static void unboundZoneIsAPlainDrag() {
    const BindingRow bottomOnly[] = {edge(1, WhereBottom, 0, 16384)};
    Gestures g; assert(g.setBindings(bottomOnly, 1, 1));
    Gestures plain; plain.wanted.edgeSwipes = false;
    const int32_t path[][2] = {{16384, 100}, {16384, 3700}, {16500, 6000}, {16600, 9000}};
    const int32_t bottomRight[][2] = {{20000, 32700}, {20000, 29100}, {20100, 27000}, {20200, 25000}};
    const int32_t (*paths[])[2] = {path, bottomRight};
    for (auto p : paths) {
        uint64_t t = 5000 * ms;
        for (unsigned i = 0; i < 5; ++i, t += 20 * ms) {
            const Frame f = i < 4 ? one(p[i][0], p[i][1]) : Frame{};
            const auto a = g.accept(f, t), b = plain.accept(f, t);
            assert(a.pointerCount == b.pointerCount && !a.binding && a.trackpad == b.trackpad && a.shell == b.shell);
            for (unsigned k = 0; k < a.pointerCount; ++k)
                assert(a.pointer[k].x == b.pointer[k].x && a.pointer[k].y == b.pointer[k].y && a.pointer[k].buttons == b.pointer[k].buttons);
        }
    }
    assert(g.counters.drags == 2 && !g.counters.edgeSwipes && !g.counters.bindingFires);
}

// A zone's two travel stages fire once each, in order; a stage at 30 mm reports ~30 mm.
static void twoTravelStages() {
    const BindingRow staged[] = {edge(4, WhereTop, 0, 32768, OutAgent, 300), edge(3, WhereTop, 0, 32768, OutSwallow)};
    Gestures g; assert(g.setBindings(staged, 2, 9));
    g.accept(one(16000, 100), 0);
    auto o = g.accept(one(16000, 1000), 20 * ms);                    // past the slop: the swallow stage
    assert(!o.binding && !o.pointerCount && g.counters.lastBindingRow == 3 && g.state == GestureState::BottomEdge);
    const int32_t y30 = 100 + int32_t((30000ll * 32768 + g.config.heightUm - 1) / g.config.heightUm);
    o = g.accept(one(16000, y30 - 2), 40 * ms);
    assert(!o.binding);
    o = g.accept(one(16000, y30), 60 * ms);
    assert(rowOf(o.binding) == 4 && travelOf(o.binding) == 30 && g.state == GestureState::Blocked);
    o = g.accept(one(16000, y30 + 5000), 80 * ms);
    assert(!o.binding && g.counters.bindingFires == 2);
}

// A new table is taken at the next sequence; the running one keeps its own.
static void tableSwapAtNextIdle() {
    const BindingRow a[] = {edge(1, WhereTop, 0, 32768, OutAgent, 200)}, b[] = {edge(2, WhereTop, 0, 32768)};
    Gestures g; assert(g.setBindings(a, 1, 1));
    g.accept(one(16000, 100), 0);
    g.accept(one(16000, 1000), 20 * ms);
    assert(g.setBindings(b, 1, 2));
    const int32_t y20 = 100 + int32_t((20000ll * 32768 + g.config.heightUm - 1) / g.config.heightUm);
    auto o = g.accept(one(16000, y20), 40 * ms);
    assert(rowOf(o.binding) == 1 && generationOf(o.binding) == 1);
    g.accept(Frame{}, 60 * ms);
    o = swipeFrom(g, 1000 * ms, 16000, 100, 0, 900);
    assert(rowOf(o.binding) == 2 && generationOf(o.binding) == 2);
    // No rows: the preset's table again (top: Mission Control).
    assert(g.setBindings(nullptr, 0, 3));
    o = swipeFrom(g, 2000 * ms, 16000, 100, 0, 900);
    assert(!o.binding && o.shell == ShellAction::MissionControl && g.counters.lastBindingRow == 3);
}

// A sequence that ends before its stage's travel, or is cancelled, sends nothing.
static void cancelSendsNothing() {
    const BindingRow far[] = {edge(1, WhereBottom, 0, 32768, OutAgent, 200)};
    Gestures g; assert(g.setBindings(far, 1, 1));
    g.accept(one(16000, 32700), 0);
    auto o = g.accept(one(16000, 31000), 20 * ms);
    assert(!o.binding && g.state == GestureState::BottomEdge && g.counters.edgeBottom == 1);
    o = g.cancel();
    assert(!o.binding && !o.pointerCount);
    o = g.accept(one(16000, 25000), 40 * ms);
    assert(!o.binding);
    g.accept(Frame{}, 60 * ms);
    g.accept(one(16000, 32700), 1000 * ms);
    g.accept(one(16000, 31000), 1020 * ms);
    o = g.accept(Frame{}, 1040 * ms);
    assert(!o.binding && !o.pointerCount && g.state == GestureState::Idle && !g.counters.bindingFires);
}

int main() {
    rightFifthBoundary();
    rotation90();
    relativeSkipsPointerToEdge();
    swipeRows();
    everyRefusal();
    threeBottomZonesAtEveryRotation();
    unboundZoneIsAPlainDrag();
    twoTravelStages();
    tableSwapAtNextIdle();
    cancelSendsNothing();
    std::puts("touch bindings tests passed");
}
