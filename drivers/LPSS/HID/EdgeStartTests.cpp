// SPDX-License-Identifier: BSD-3-Clause
// #807 where the last edge swipe started (TouchLastEdgeStartX/Y) and the zone it
// was counted in, from the production classifier.
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame one(uint32_t id, int32_t x, int32_t y) {
    Frame f{}; f.count = 1;
    f.contacts[0].id = id; f.contacts[0].x = x; f.contacts[0].y = y; f.contacts[0].tip = true; f.contacts[0].hasConfidence = true;
    return f;
}
// One finger landing at (x, y) and moving (dx, dy), then lifting.
static GestureOutput swipe(Gestures &g, uint64_t t, uint32_t id, int32_t x, int32_t y, int32_t dx, int32_t dy) {
    g.accept(one(id, x, y), t);
    auto o = g.accept(one(id, x + dx, y + dy), t + 20 * ms);
    g.accept(Frame{}, t + 40 * ms);
    return o;
}

static void midTopSwipeReadsItsStart() {
    Gestures g;
    assert(g.counters.lastEdgeStartX < 0 && !std::strcmp(g.counters.lastEdgeZone, "none"));
    auto o = swipe(g, 0, 1, 16384, 100, 0, 3600);
    assert(o.shell == ShellAction::MissionControl);
    assert(g.counters.lastEdgeStartX == 16384 && g.counters.lastEdgeStartY == 100);
    assert(!std::strcmp(g.counters.lastEdgeZone, "top") && g.counters.edgeTop == 1 && g.counters.edgeTopRight == 0);
    // The right fifth starts at 32767 - 32767 / 5 = 26214: one unit left of it is still Mission Control.
    o = swipe(g, 1000 * ms, 2, 26213, 100, 0, 3600);
    assert(o.shell == ShellAction::MissionControl && g.counters.edgeTopRight == 0 && g.counters.lastEdgeStartX == 26213);
    o = swipe(g, 2000 * ms, 3, 26214, 100, 0, 3600);
    assert(o.shell == ShellAction::ControlCenter && g.counters.edgeTopRight == 1);
    assert(g.counters.lastEdgeStartX == 26214 && !std::strcmp(g.counters.lastEdgeZone, "top-right"));
    // A drag that is no edge swipe leaves the readout on the last swipe.
    swipe(g, 3000 * ms, 4, 10000, 10000, 3000, 3000);
    assert(g.counters.lastEdgeStartX == 26214 && g.counters.edgeSwipes == 3);
}

static void everyEdgeNamesItsZone() {
    Gestures g; g.wanted.shell = Shell::Windows;
    swipe(g, 0, 1, 32700, 12000, -3000, 0);
    assert(!std::strcmp(g.counters.lastEdgeZone, "right") && g.counters.lastEdgeStartX == 32700 && g.counters.lastEdgeStartY == 12000);
    swipe(g, 1000 * ms, 2, 50, 12000, 3000, 0);
    assert(!std::strcmp(g.counters.lastEdgeZone, "left") && g.counters.lastEdgeStartX == 50);
    swipe(g, 2000 * ms, 3, 30000, 32700, 0, -3600);
    assert(!std::strcmp(g.counters.lastEdgeZone, "bottom-right") && g.counters.lastEdgeStartY == 32700);
    swipe(g, 3000 * ms, 4, 10000, 32700, 0, -3600);
    assert(!std::strcmp(g.counters.lastEdgeZone, "bottom") && g.counters.lastEdgeStartX == 10000);
    assert(g.counters.edgeSwipes == 4);
}

// TouchRotation 90: the start is read in the rotated screen's frame, the one the
// zone is decided in. Panel (32667, 16384) is the screen's (16384, 100).
static void rotatedStartIsTheScreens() {
    Gestures g; g.wanted.rotation = 90;
    auto o = swipe(g, 0, 1, 32667, 16384, -3600, 0);
    assert(o.shell == ShellAction::MissionControl && !std::strcmp(g.counters.lastEdgeZone, "top"));
    assert(g.counters.lastEdgeStartX == 16384 && g.counters.lastEdgeStartY == 100);
}

int main() {
    midTopSwipeReadsItsStart();
    everyEdgeNamesItsZone();
    rotatedStartIsTheScreens();
    std::puts("edge start tests passed");
}
