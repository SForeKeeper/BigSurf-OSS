// SPDX-License-Identifier: BSD-3-Clause
// Touch A12: pointer-to-edge with a target edge or corner (outputs 11-18) from any
// trigger. A second reveal of the same target with no other pointer output between
// sends the pointer back to the finger, which it then follows until the lift.
// Relative mode skips the targets. Production classifier.
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
#include <vector>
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
// Three contacts whose centre is (x, y).
static Frame hand(int32_t x, int32_t y) { const int32_t xy[][2] = {{x - 2000, y + 1000}, {x + 2000, y + 1000}, {x, y - 2000}}; return make(3, xy); }
static BindingRow edge(uint8_t id, uint8_t where, uint8_t output, uint16_t from = 0, uint16_t to = 32768) {
    return BindingRow{id, BindEdge, where, 1, 1, output, from, to, 50, 0};
}
static BindingRow corner(uint8_t id, uint8_t where, uint8_t output) { return BindingRow{id, BindCorner, where, 1, 1, output, 0, 0, 150, 0}; }
static BindingRow multi(uint8_t id, uint8_t kind, uint8_t where, uint8_t output) { return BindingRow{id, kind, where, 3, 3, output, 0, 0, 0, 0}; }

// One finger from (x, y) moved by (dx, dy), lift; the move's output.
static GestureOutput swipe(Gestures &g, uint64_t t, int32_t x, int32_t y, int32_t dx, int32_t dy) {
    g.accept(one(x, y), t);
    auto o = g.accept(one(x + dx, y + dy), t + 20 * ms);
    g.accept(Frame{}, t + 40 * ms);
    return o;
}
static bool at(const GestureOutput &o, int32_t x, int32_t y) {
    return o.pointerCount == 1 && o.pointer[0].x == x && o.pointer[0].y == y && !o.pointer[0].buttons && o.reveal && !o.binding;
}

static void limits() {
    for (uint8_t o = OutPointerTop; o <= OutPointerBottomRight; ++o) {
        const BindingRow t[] = {edge(1, WhereBottom, o), corner(2, CornerTopLeft, o), multi(3, BindSwipe, WhereTop, o),
                                multi(4, BindPinch, WhereIn, o), multi(5, BindTap, 0, o),
                                BindingRow{6, BindEdge, WhereBottom, 1, 1, o, 0, 32768, 50, 100, 30}};  // a hold stage
        Gestures g; assert(g.setBindings(t, 6, 1));
    }
    const BindingRow past[] = {edge(1, WhereBottom, 19)}, forward[] = {multi(1, BindSwipe, WhereTop, OutForward3)};
    Gestures g; assert(!g.setBindings(past, 1, 1) && g.setBindings(forward, 1, 1));
    const BindingRow cornerOld[] = {corner(1, CornerTopLeft, OutPointerToEdge)};  // still refused on a corner
    assert(!g.setBindings(cornerOld, 1, 1));
}

// From the bottom edge to each target: edges at their middle, the row's own edge
// where the touch started along it, corners at the corner.
static void targetPoints() {
    const int32_t want[][2] = {{16384, 0}, {10000, 32767}, {0, 16384}, {32767, 16384}, {0, 0}, {32767, 0}, {0, 32767}, {32767, 32767}};
    for (uint8_t o = OutPointerTop; o <= OutPointerBottomRight; ++o) {
        const BindingRow t[] = {edge(1, WhereBottom, o)};
        Gestures g; assert(g.setBindings(t, 1, 1));
        auto out = swipe(g, 0, 10000, 32700, 0, -800);
        assert(at(out, want[o - OutPointerTop][0], want[o - OutPointerTop][1]));
        assert(g.counters.reveals == 1 && !g.counters.revealReturns && g.counters.lastBindingRow == 1 && g.state == GestureState::Idle);
        assert(g.counters.lastRevealX == want[o - OutPointerTop][0] && g.counters.lastRevealY == want[o - OutPointerTop][1]);
    }
    // A left-edge row aiming at the left edge keeps where it started; from a corner, the middle.
    const BindingRow t[] = {edge(1, WhereLeft, OutPointerLeft, 0, 16384), corner(2, CornerBottomRight, OutPointerLeft)};
    Gestures g; assert(g.setBindings(t, 2, 1));
    assert(at(swipe(g, 0, 100, 9000, 600, 0), 0, 9000));
    g.accept(one(20000, 20000), 500 * ms); g.accept(Frame{}, 520 * ms);  // a tap between: a fresh reveal
    assert(at(swipe(g, 1000 * ms, 32267, 32267, -716, -1074), 0, 16384));
}

// The second reveal of a target: back to the finger, then the pointer follows it until
// the lift. The third is a reveal again.
static void secondFireReturns() {
    const BindingRow t[] = {edge(1, WhereBottom, OutPointerLeft)};
    Gestures g; assert(g.setBindings(t, 1, 1));
    assert(at(swipe(g, 0, 10000, 32700, 0, -800), 0, 16384));
    g.accept(one(12000, 32700), 1000 * ms);
    auto o = g.accept(one(12100, 31900), 1020 * ms);
    assert(at(o, 12100, 31900) && g.counters.revealReturns == 1 && g.state == GestureState::BottomEdge);
    assert(g.counters.lastRevealX == 12100 && g.counters.lastRevealY == 31900);
    o = g.accept(one(12200, 28000), 1040 * ms);
    assert(o.pointerCount == 1 && o.pointer[0].x == 12200 && o.pointer[0].y == 28000 && !o.pointer[0].buttons);
    o = g.accept(one(12200, 28000), 1060 * ms);  // no move, no event
    assert(!o.pointerCount);
    o = g.accept(Frame{}, 1080 * ms);
    assert(!o.pointerCount && g.state == GestureState::Idle);
    assert(at(swipe(g, 2000 * ms, 10000, 32700, 0, -800), 0, 16384));
    assert(g.counters.reveals == 2 && g.counters.revealReturns == 1 && g.counters.bindingFires == 3);
}

// Any other pointer output ends the latch: a tap, a drag, the old Dock reveal
// (OutPointerToEdge); a reveal of another target replaces it.
static void otherPointerClearsLatch() {
    const BindingRow t[] = {edge(1, WhereBottom, OutPointerLeft, 0, 16384), edge(2, WhereBottom, OutPointerToEdge, 16384, 32768),
                            corner(3, CornerTopRight, OutPointerTopRight)};
    Gestures g; assert(g.setBindings(t, 3, 1));
    uint64_t s = 0;
    auto next = [&]() { s += 1000 * ms; return s; };
    assert(at(swipe(g, next(), 8000, 32700, 0, -800), 0, 16384));
    uint64_t u = next(); g.accept(one(16000, 16000), u); g.accept(Frame{}, u + 30 * ms);              // tap
    assert(at(swipe(g, next(), 8000, 32700, 0, -800), 0, 16384) && !g.counters.revealReturns);
    swipe(g, next(), 16000, 16000, 3000, 3000);                                                           // drag
    assert(at(swipe(g, next(), 8000, 32700, 0, -800), 0, 16384) && !g.counters.revealReturns);
    auto o = swipe(g, next(), 24000, 32700, 0, -800);                                                     // the old reveal
    assert(o.pointerCount == 1 && o.pointer[0].x == 24000 && o.pointer[0].y == 32767 && !o.reveal);
    assert(at(swipe(g, next(), 8000, 32700, 0, -800), 0, 16384) && !g.counters.revealReturns);
    assert(at(swipe(g, next(), 32267, 500, -716, 1074), 32767, 0));                                    // another target
    assert(at(swipe(g, next(), 8000, 32700, 0, -800), 0, 16384) && !g.counters.revealReturns && g.counters.reveals == 6);
    assert(at(swipe(g, next(), 8000, 32700, 0, -800), 8000, 31900) && g.counters.revealReturns == 1);
}

// Three fingers up: the target, then back to the contacts' centre. The commit's own
// anchor in the second swipe does not end the latch of the first.
static std::vector<GestureOutput> threeUp(Gestures &g, uint64_t t) {
    std::vector<GestureOutput> outs;
    int32_t y = 20000;
    outs.push_back(g.accept(hand(16000, y), t));
    outs.push_back(g.timeout(t + 180 * ms));
    for (unsigned i = 1; i <= 6; ++i) { y -= 600; outs.push_back(g.accept(hand(16000, y), t + 180 * ms + i * 8 * ms)); }
    outs.push_back(g.accept(Frame{}, t + 240 * ms));
    return outs;
}
static const GestureOutput *revealOf(const std::vector<GestureOutput> &outs) {
    const GestureOutput *r = nullptr;
    for (auto &o : outs) if (o.reveal) { assert(!r); r = &o; }
    return r;
}
static void multiFingerRow() {
    const BindingRow t[] = {multi(1, BindSwipe, WhereTop, OutPointerBottom)};
    Gestures g; assert(g.setBindings(t, 1, 1));
    auto outs = threeUp(g, 1000 * ms);
    const GestureOutput *r = revealOf(outs);
    assert(r && at(*r, 16384, 32767) && !outs[1].reveal && outs[1].pointerCount == 1);   // the commit's anchor, then the target
    outs = threeUp(g, 3000 * ms);
    r = revealOf(outs);
    assert(r && at(*r, 16000, 20000 - 1800) && g.counters.revealReturns == 1);         // decided at 10 mm (3 x 600)
    outs = threeUp(g, 5000 * ms);
    r = revealOf(outs);
    assert(r && at(*r, 16384, 32767) && g.counters.reveals == 2);
}

// Relative mode: an edge zone of a target is no edge (the frames go on to macOS), and
// a held count's target row is as if absent (replayed to macOS).
static void relativeSkips() {
    const BindingRow t[] = {edge(1, WhereBottom, OutPointerLeft), multi(2, BindSwipe, WhereTop, OutPointerLeft)};
    Gestures g; g.wanted.mode = TouchMode::Trackpad; assert(g.setBindings(t, 2, 1));
    g.accept(one(10000, 32700), 0);
    auto o = g.accept(one(10000, 31900), 20 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount && g.state == GestureState::Relative && !g.counters.edgeSwipes);
    g.accept(Frame{}, 40 * ms);
    auto outs = threeUp(g, 1000 * ms);
    for (auto &x : outs) assert(!x.pointerCount && !x.reveal);
    assert(!g.counters.reveals && !g.counters.bindingFires && !g.counters.bindingPassThroughs);
    // The same in gesture mode is held and fires.
    Gestures h; assert(h.setBindings(t, 2, 1));
    assert(revealOf(threeUp(h, 1000 * ms)) && h.counters.reveals == 1);
}

int main() {
    limits();
    targetPoints();
    secondFireReturns();
    otherPointerClearsLatch();
    multiFingerRow();
    relativeSkips();
    std::puts("pointer target tests passed");
}
