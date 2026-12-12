// SPDX-License-Identifier: BSD-3-Clause
// Touch A6 (#822): three- to five-finger swipe, pinch and tap rows of a custom
// TouchBindings table, on the production classifier (TouchGestures.hpp).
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
// n fingers in a row 2000 units apart, the first at (x, y).
static Frame row(unsigned n, int32_t x, int32_t y) {
    int32_t xy[5][2];
    for (unsigned i = 0; i < n; ++i) { xy[i][0] = x + int32_t(i) * 2000; xy[i][1] = y; }
    return make(n, xy);
}
// n fingers around (x, y), their offsets (summing to zero) scaled by s/1000.
static Frame hand(unsigned n, int32_t x, int32_t y, int32_t s) {
    static const int32_t three[][2] = {{-2000, 1000}, {2000, 1000}, {0, -2000}};
    static const int32_t many[][2] = {{-2000, 0}, {2000, 0}, {0, -2000}, {0, 2000}, {0, 0}};
    int32_t xy[5][2];
    for (unsigned i = 0; i < n; ++i) {
        const int32_t *o = n == 3 ? three[i] : many[i];
        xy[i][0] = x + o[0] * s / 1000; xy[i][1] = y + o[1] * s / 1000;
    }
    return make(n, xy);
}
static BindingRow multi(uint8_t id, uint8_t kind, uint8_t where, uint8_t lo, uint8_t hi, uint8_t output = OutAgent) {
    return BindingRow{id, kind, where, lo, hi, output, 0, 0, 0, 0};
}
static BindingRow edge(uint8_t id, uint8_t where, uint16_t from, uint16_t to) {
    return BindingRow{id, BindEdge, where, 1, 1, OutAgent, from, to, 50, 0};
}
static unsigned rowOf(uint64_t w) { return unsigned(w & 0xff); }
static unsigned kindOf(uint64_t w) { return unsigned(w >> 24 & 15); }
static unsigned whereOf(uint64_t w) { return unsigned(w >> 28 & 15); }
static unsigned fingersOf(uint64_t w) { return unsigned(w >> 32 & 15); }
static unsigned permilleOf(uint64_t w) { return unsigned(w >> 36 & 0x3ff); }
static unsigned travelOf(uint64_t w) { return unsigned(w >> 46 & 0xff); }

static void validation() {
    Gestures g;
    const BindingRow good[] = {multi(1, BindSwipe, WhereTop, 3, 3), multi(2, BindSwipe, WhereTop, 4, 5, OutSwallow),
                               multi(3, BindSwipe, WhereLeft, 3, 5, OutForward3), multi(4, BindSwipe, WhereBottom, 3, 5, OutSpread),
                               multi(5, BindPinch, WhereIn, 3, 5), multi(6, BindPinch, WhereOut, 4, 4, OutSwallow),
                               multi(7, BindTap, 0, 3, 5),
                               // An edge zone on the top edge (Where 1, as pinch In): neither limits the other.
                               edge(8, WhereTop, 0, 32768)};
    assert(g.setBindings(good, 8, 1) && g.custom.count == 8);
    auto refused = [&](void (*change)(BindingRow *)) {
        BindingRow t[8]; for (unsigned i = 0; i < 8; ++i) t[i] = good[i];
        change(t);
        Gestures h; assert(h.setBindings(good, 8, 1));
        return !h.setBindings(t, 8, 2) && h.custom.generation == 1;
    };
    assert(refused([](BindingRow *t) { t[0].fingersLo = 2; }));            // two fingers are never held
    assert(refused([](BindingRow *t) { t[6].fingersLo = 2; }));
    assert(refused([](BindingRow *t) { t[4].fingersLo = 2; }));
    assert(refused([](BindingRow *t) { t[2].fingersHi = 6; }));
    assert(refused([](BindingRow *t) { t[5].fingersLo = 5; }));            // lo > hi
    assert(refused([](BindingRow *t) { t[0].from = 1; }));                 // no edge fields
    assert(refused([](BindingRow *t) { t[0].to = 32768; }));
    assert(refused([](BindingRow *t) { t[4].depth = 50; }));
    assert(refused([](BindingRow *t) { t[6].travel = 100; }));
    assert(refused([](BindingRow *t) { t[0].where = 0; }));
    assert(refused([](BindingRow *t) { t[0].where = 5; }));
    assert(refused([](BindingRow *t) { t[4].where = 3; }));
    assert(refused([](BindingRow *t) { t[6].where = WhereTop; }));
    assert(refused([](BindingRow *t) { t[4].output = OutForward3; }));     // finger-following: swipe rows only
    assert(refused([](BindingRow *t) { t[6].output = OutSpread; }));
    assert(refused([](BindingRow *t) { t[0].output = OutPointerToEdge; }));
    assert(refused([](BindingRow *t) { t[0].output = OutNotificationSwipe; }));
    assert(refused([](BindingRow *t) { t[0].output = OutAppSwitch; }));    // built-in outputs
    assert(refused([](BindingRow *t) { t[1].fingersLo = 3; }));            // up: 3 twice
    assert(refused([](BindingRow *t) { t[5].fingersLo = 3; t[5].where = WhereIn; })); // pinch in: 3..5 and 3..4
    assert(refused([](BindingRow *t) { t[6].kind = 5; }));
    assert(refused([](BindingRow *t) { t[6].id = 1; }));
    // The rows aced compiles for the design's example (Ace S3a GestureBindingsTests thirdsExample).
    const BindingRow aced[] = {{1, BindEdge, WhereBottom, 1, 1, OutAgent, 0, 10912, 50, 0},
                               {2, BindEdge, WhereBottom, 1, 1, OutPointerToEdge, 10912, 21856, 50, 0},
                               {3, BindEdge, WhereBottom, 1, 1, OutAgent, 21856, 32768, 50, 0},
                               {4, BindSwipe, WhereTop, 3, 3, OutAgent, 0, 0, 0, 0}};
    Gestures a; assert(a.setBindings(aced, 4, 1));
}

// A 4-finger hand landing at (x, y), committed by resting 180 ms; returns the outputs
// of `steps` frames, each moved (dx, dy) and scaled by ds/1000 from the last, then all-up.
static std::vector<GestureOutput> gesture(Gestures &g, uint64_t t, unsigned n, int32_t x, int32_t y,
                                          int32_t dx, int32_t dy, int32_t ds, unsigned steps) {
    std::vector<GestureOutput> outs;
    outs.push_back(g.accept(hand(n, x, y, 1000), t));
    outs.push_back(g.timeout(t + 180 * ms));
    int32_t s = 1000;
    for (unsigned i = 1; i <= steps; ++i) {
        x += dx; y += dy; s += ds;
        outs.push_back(g.accept(hand(n, x, y, s), t + 180 * ms + i * 8 * ms));
    }
    outs.push_back(g.accept(Frame{}, t + 180 * ms + (steps + 1) * 8 * ms));
    return outs;
}
static unsigned bridged(const std::vector<GestureOutput> &outs) {
    unsigned n = 0; for (auto &o : outs) n += o.trackpad; return n;
}
static const GestureOutput *bound(const std::vector<GestureOutput> &outs) {
    const GestureOutput *b = nullptr;
    for (auto &o : outs) if (o.binding) { assert(!b); b = &o; }
    return b;
}

// A bound swipe fires its row once, and macOS sees no contact of the sequence.
static void boundSwipeSendsNoBridgeFrame() {
    const BindingRow rows[] = {multi(1, BindSwipe, WhereTop, 4, 4), multi(2, BindSwipe, WhereRight, 3, 5, OutSwallow)};
    Gestures g; assert(g.setBindings(rows, 2, 77));
    auto outs = gesture(g, 1000 * ms, 4, 16000, 20000, 0, -600, 0, 10);
    const GestureOutput *b = bound(outs);
    assert(b && !bridged(outs) && g.state == GestureState::Idle);
    assert(rowOf(b->binding) == 1 && (b->binding >> 8 & 0xffff) == 77 && kindOf(b->binding) == BindSwipe);
    assert(whereOf(b->binding) == WhereTop && fingersOf(b->binding) == 4 && !permilleOf(b->binding));
    // Decided at the first frame past 10 mm: 2 x 600 units is 6.7 mm, 3 x 600 is 10.1 mm.
    assert(outs[4].binding && travelOf(b->binding) == 10);
    assert(g.counters.lastBindingRow == 1 && g.counters.lastGestureFingers == 4 && g.counters.bindingHoldLastUs == 24000);
    // A swallow row: nothing at all reaches the agent or macOS.
    outs = gesture(g, 3000 * ms, 5, 16000, 16000, 600, 0, 0, 10);
    assert(!bound(outs) && !bridged(outs) && g.counters.lastBindingRow == 2 && !g.counters.bindingPassThroughs);
}

// A held count moving in a direction with no row: macOS gets all N contacts from
// where they landed, then live.
static void unboundDirectionReplaysAllContacts() {
    const BindingRow rows[] = {multi(1, BindSwipe, WhereTop, 4, 5)};
    for (unsigned n = 4; n <= 5; ++n) {
        Gestures g; assert(g.setBindings(rows, 1, 3));
        auto outs = gesture(g, 1000 * ms, n, 16000, 16000, -600, 0, 0, 6);
        assert(!bound(outs) && g.counters.bindingPassThroughs == 1 && !g.counters.bindingFires);
        unsigned first = 0;
        while (!outs[first].trackpad) ++first;
        const Frame landed = hand(n, 16000, 16000, 1000);
        assert(outs[first].trackpadFrame.count == n);
        for (unsigned i = 0; i < n; ++i) {
            assert(outs[first].trackpadFrame.contacts[i].x == landed.contacts[i].x);
            assert(outs[first].trackpadFrame.contacts[i].y == landed.contacts[i].y);
        }
        const Frame live = hand(n, 16000 - 600 * int32_t(first - 1), 16000, 1000);
        assert(outs[first + 1].trackpadFrame.count == n && outs[first + 1].trackpadFrame.contacts[0].x == live.contacts[0].x - 600);
        assert(outs.back().trackpad && !outs.back().trackpadFrame.count && g.state == GestureState::Idle);
    }
}

// Every field of two outputs.
static bool same(const GestureOutput &a, const GestureOutput &b) {
    if (a.pointerCount != b.pointerCount || a.trackpad != b.trackpad || a.shell != b.shell || a.binding != b.binding ||
        a.deadline != b.deadline || a.trackpadFrame.count != b.trackpadFrame.count) return false;
    for (unsigned i = 0; i < a.pointerCount; ++i)
        if (a.pointer[i].x != b.pointer[i].x || a.pointer[i].y != b.pointer[i].y || a.pointer[i].buttons != b.pointer[i].buttons) return false;
    for (unsigned i = 0; i < a.trackpadFrame.count; ++i) {
        const Contact &p = a.trackpadFrame.contacts[i], &q = b.trackpadFrame.contacts[i];
        if (p.id != q.id || p.x != q.x || p.y != q.y || p.tip != q.tip) return false;
    }
    return true;
}
struct Step { uint64_t t; bool timeout; Frame f; };
static void addMove(std::vector<Step> &s, uint64_t t, unsigned n, int32_t x, int32_t y, int32_t dx, int32_t dy, unsigned steps) {
    for (unsigned i = 0; i <= steps; ++i) s.push_back({t + i * 8 * ms, false, row(n, x + dx * int32_t(i), y + dy * int32_t(i))});
    s.push_back({t + (steps + 1) * 8 * ms, false, Frame{}});
}
static void addRest(std::vector<Step> &s, uint64_t t, unsigned n, uint64_t liftMs) {
    s.push_back({t, false, row(n, 8000, 12000)});
    for (uint64_t d = 180; d < liftMs; d += 170) s.push_back({t + d * ms, true, Frame{}});
    s.push_back({t + liftMs * ms, false, Frame{}});
}

// Counts with no row (3 and 5 here, rows only for 4; two fingers never have one)
// produce the trackpad preset's output frame by frame: swipes, rests, taps.
static void countWithoutRowsMatchesBuiltIn() {
    const BindingRow rows[] = {multi(1, BindSwipe, WhereTop, 4, 4), multi(2, BindPinch, WhereIn, 4, 4), multi(3, BindTap, 0, 4, 4)};
    std::vector<Step> steps;
    uint64_t t = 1000 * ms;
    const unsigned counts[] = {2, 3, 5};
    for (unsigned n : counts) {
        addMove(steps, t, n, 8000, 20000, 0, -600, 10); t += 1000 * ms;   // up
        addMove(steps, t, n, 8000, 16000, 700, 0, 10); t += 1000 * ms;    // right
        addMove(steps, t, n, 8000, 10000, 0, 900, 10); t += 1000 * ms;    // down
        addRest(steps, t, n, 100); t += 1000 * ms;                         // tap
        addRest(steps, t, n, 300); t += 1000 * ms;                         // a tap row's bound, here a rest
        addRest(steps, t, n, 700); t += 1000 * ms;                         // rest
    }
    Gestures custom; assert(custom.setBindings(rows, 3, 9));
    Gestures preset;
    unsigned frames = 0;
    for (const Step &s : steps) {
        const GestureOutput a = s.timeout ? custom.timeout(s.t) : custom.accept(s.f, s.t);
        const GestureOutput b = s.timeout ? preset.timeout(s.t) : preset.accept(s.f, s.t);
        assert(same(a, b) && custom.state == preset.state);
        frames += a.trackpad;
    }
    assert(frames > 100 && !custom.counters.bindingFires && !custom.counters.bindingPassThroughs);
    assert(custom.counters.gestures == preset.counters.gestures && custom.counters.chordTaps == preset.counters.chordTaps);
}

// A tap row: three fingers lifted within 350 ms fire it; a longer rest commits, and
// only the count with the row waits past 180 ms.
static void tapRowFiresWithin350() {
    const BindingRow rows[] = {multi(3, BindTap, 0, 3, 3)};
    Gestures g; assert(g.setBindings(rows, 1, 4));
    uint64_t t = 1000 * ms;
    auto o = g.accept(row(3, 8000, 12000), t);
    assert(o.deadline == t + 350 * ms);
    o = g.timeout(t + 180 * ms);
    assert(!o.trackpad && o.deadline == t + 350 * ms && g.state == GestureState::PendingChord);
    o = g.accept(row(3, 8000, 12000), t + 200 * ms);
    o = g.accept(Frame{}, t + 349 * ms);
    assert(rowOf(o.binding) == 3 && kindOf(o.binding) == BindTap && fingersOf(o.binding) == 3 && !o.pointerCount && !o.trackpad);
    assert(g.state == GestureState::Idle && g.counters.lastGestureFingers == 3);
    // Two lifting first, then the third, still within the bound: one tap.
    t += 1000 * ms;
    g.accept(row(3, 8000, 12000), t);
    g.accept(row(1, 8000, 12000), t + 120 * ms);
    o = g.accept(Frame{}, t + 200 * ms);
    assert(rowOf(o.binding) == 3 && g.counters.bindingFires == 2);
    // A longer rest commits at 350 ms and goes to macOS (3 has no swipe or pinch row).
    t += 1000 * ms;
    g.accept(row(3, 8000, 12000), t);
    o = g.timeout(t + 350 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 3 && g.state == GestureState::Trackpad);
    o = g.accept(Frame{}, t + 400 * ms);
    assert(!o.binding && g.counters.bindingFires == 2);
    // A moved tap is a gesture at once.
    t += 1000 * ms;
    g.accept(row(3, 8000, 12000), t);
    o = g.accept(row(3, 8600, 12000), t + 40 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 3);
    g.accept(Frame{}, t + 80 * ms);
    // Four fingers have no tap row: 180 ms as before.
    t += 1000 * ms;
    o = g.accept(row(4, 8000, 12000), t);
    assert(o.deadline == t + 180 * ms);
    o = g.timeout(t + 180 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 4);
}

// Pinch and swipe rows on one count: the hand closing or opening 8 mm is a pinch, the
// centre moving 10 mm a swipe; an unbound pinch is replayed whole.
static void pinchToldFromSwipe() {
    const BindingRow rows[] = {multi(1, BindSwipe, WhereTop, 4, 4), multi(2, BindPinch, WhereIn, 4, 4),
                               multi(3, BindPinch, WhereOut, 4, 4), multi(4, BindSwipe, WhereBottom, 5, 5)};
    Gestures g; assert(g.setBindings(rows, 4, 6));
    auto outs = gesture(g, 1000 * ms, 4, 16000, 16000, 0, 0, -80, 8);
    const GestureOutput *b = bound(outs);
    assert(b && !bridged(outs) && rowOf(b->binding) == 2 && kindOf(b->binding) == BindPinch && whereOf(b->binding) == WhereIn);
    assert(travelOf(b->binding) == 8 || travelOf(b->binding) == 9);
    outs = gesture(g, 2000 * ms, 4, 16000, 16000, 0, 0, 80, 8);
    b = bound(outs);
    assert(b && !bridged(outs) && rowOf(b->binding) == 3 && whereOf(b->binding) == WhereOut);
    // Moving up while closing a little: the swipe.
    outs = gesture(g, 3000 * ms, 4, 16000, 20000, 0, -600, -20, 6);
    b = bound(outs);
    assert(b && rowOf(b->binding) == 1 && kindOf(b->binding) == BindSwipe);
    // Five fingers have only a swipe row: their pinch is replayed with five contacts.
    outs = gesture(g, 4000 * ms, 5, 16000, 16000, 0, 0, -80, 10);  // mean radius 11.2 mm: 8 mm at step 9
    assert(!bound(outs) && g.counters.bindingPassThroughs == 1);
    unsigned first = 0;
    while (!outs[first].trackpad) ++first;
    assert(outs[first].trackpadFrame.count == 5 && outs[first].trackpadFrame.contacts[0].x == 16000 - 2000);
}

// Two fingers are never held, whatever the table binds.
static void twoFingersNeverHeld() {
    const BindingRow rows[] = {multi(1, BindSwipe, WhereTop, 3, 5), multi(2, BindPinch, WhereIn, 3, 5), multi(3, BindTap, 0, 3, 5)};
    Gestures g; assert(g.setBindings(rows, 3, 1));
    auto o = g.accept(row(2, 8000, 20000), 1000 * ms);
    assert(o.deadline == 1180 * ms);
    o = g.accept(row(2, 8000, 19400), 1008 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && g.state == GestureState::Trackpad);
    // Three fingers that lose one before the direction is read decide with two; no
    // row matches two, so they are replayed.
    g.accept(Frame{}, 1016 * ms);
    g.accept(row(3, 8000, 20000), 2000 * ms);
    g.timeout(2350 * ms);  // 3 has a tap row: the rest commits at 350 ms
    assert(g.state == GestureState::ShellPending);
    g.accept(row(2, 8000, 20000), 2358 * ms);
    o = g.accept(row(2, 8000, 18000), 2366 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && !o.binding && g.state == GestureState::ShellForward);
}

// TouchTrackpadGestures without `multi` blocks bound counts too: no row fires, no
// tap waits, nothing reaches macOS.
static void multiOffStillBlocks() {
    const BindingRow rows[] = {multi(1, BindSwipe, WhereTop, 3, 3), multi(2, BindTap, 0, 3, 3)};
    Gestures g; assert(g.setBindings(rows, 2, 1));
    assert(applySetting(g.wanted, g.requested, "TouchTrackpadGestures", "zoom,rotate"));
    auto outs = gesture(g, 1000 * ms, 3, 16000, 20000, 0, -600, 0, 10);
    assert(!bound(outs) && !bridged(outs) && !g.counters.bindingFires);
    auto o = g.accept(row(3, 8000, 12000), 3000 * ms);
    assert(o.deadline == 3180 * ms);
    o = g.accept(Frame{}, 3100 * ms);
    assert(!o.binding && !o.trackpad && !g.counters.bindingFires);
}

int main() {
    validation();
    boundSwipeSendsNoBridgeFrame();
    unboundDirectionReplaysAllContacts();
    countWithoutRowsMatchesBuiltIn();
    tapRowFiresWithin350();
    pinchToldFromSwipe();
    twoFingersNeverHeld();
    multiOffStillBlocks();
    std::puts("multi-finger binding tests passed");
}
