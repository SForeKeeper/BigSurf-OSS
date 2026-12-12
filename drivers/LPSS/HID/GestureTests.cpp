// SPDX-License-Identifier: BSD-3-Clause
#include "TouchGestures.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouch;
static const uint64_t ms = 1000000ull;

static Frame frame(unsigned n, const uint32_t *ids, const int32_t (*xy)[2]) {
    Frame f{};
    for (unsigned i = 0; i < n; ++i) {
        Contact &c = f.contacts[f.count++];
        c.id = ids[i]; c.x = xy[i][0]; c.y = xy[i][1]; c.tip = true; c.hasConfidence = true;
    }
    return f;
}
static Frame one(uint32_t id, int32_t x, int32_t y) { const uint32_t ids[] = {id}; const int32_t xy[][2] = {{x, y}}; return frame(1, ids, xy); }
static Frame two(int32_t ax, int32_t ay, int32_t bx, int32_t by) { const uint32_t ids[] = {1, 2}; const int32_t xy[][2] = {{ax, ay}, {bx, by}}; return frame(2, ids, xy); }
static Frame none() { return Frame{}; }
static bool pressed(const GestureOutput &o) {
    for (unsigned i = 0; i < o.pointerCount; ++i) if (o.pointer[i].buttons) return true;
    return false;
}
static void expectPointer(const GestureOutput &o, unsigned i, int32_t x, int32_t y, uint32_t b) {
    assert(i < o.pointerCount);
    assert(o.pointer[i].kind == BigSurfTouchOutput::Kind::Pointer);
    assert(BigSurfTouchOutput::valid(o.pointer[i]));
    assert(o.pointer[i].x == x && o.pointer[i].y == y && o.pointer[i].buttons == b);
}

static void tapClicksOnRelease() {
    Gestures g;
    auto o = g.accept(one(1, 1000, 2000), 1 * ms);
    assert(o.pointerCount == 0 && !o.trackpad && o.deadline == 1 * ms + g.config.holdNs);
    o = g.accept(one(1, 1100, 2100), 20 * ms); // within slop
    assert(o.pointerCount == 0);
    o = g.accept(none(), 60 * ms);
    assert(o.pointerCount == 3);
    expectPointer(o, 0, 1000, 2000, 0); expectPointer(o, 1, 1000, 2000, 1); expectPointer(o, 2, 1000, 2000, 0);
    assert(g.state == GestureState::Idle && g.counters.taps == 1);
}

static void doubleTapSnapsToFirst() {
    Gestures g;
    g.accept(one(1, 5000, 5000), 0); g.accept(none(), 50 * ms);
    g.accept(one(2, 5300, 5400), 200 * ms);
    auto o = g.accept(none(), 250 * ms);
    expectPointer(o, 1, 5000, 5000, 1);
    // A late third tap lands where it was touched.
    g.accept(one(3, 5300, 5400), 900 * ms);
    o = g.accept(none(), 950 * ms);
    expectPointer(o, 1, 5300, 5400, 1);
    // A distant quick tap is not snapped.
    g.accept(one(4, 15000, 15000), 1000 * ms);
    o = g.accept(none(), 1050 * ms);
    expectPointer(o, 1, 15000, 15000, 1);
}

static void dragPressesAtLandingPoint() {
    Gestures g;
    g.accept(one(1, 1000, 1000), 0);
    auto o = g.accept(one(1, 2000, 1000), 30 * ms);
    assert(g.state == GestureState::Pointer && o.pointerCount == 2);
    expectPointer(o, 0, 1000, 1000, 1); expectPointer(o, 1, 2000, 1000, 1);
    // Extra fingers during a committed drag are ignored.
    const uint32_t ids[] = {1, 9}; const int32_t xy[][2] = {{2500, 1000}, {9000, 9000}};
    o = g.accept(frame(2, ids, xy), 40 * ms);
    assert(!o.trackpad && o.pointerCount == 1); expectPointer(o, 0, 2500, 1000, 1);
    // #612 each extra finger that lands is counted once, not every frame it stays.
    assert(g.counters.dragExtraContacts == 1);
    o = g.accept(frame(2, ids, xy), 45 * ms);
    assert(o.pointerCount == 0 && g.counters.dragExtraContacts == 1);
    o = g.accept(one(1, 2500, 1000), 50 * ms); // the extra finger lifts
    assert(o.pointerCount == 0 && g.counters.dragExtraContacts == 1);
    o = g.accept(frame(2, ids, xy), 55 * ms); // and lands again
    assert(o.pointerCount == 0 && g.counters.dragExtraContacts == 2);
    o = g.accept(none(), 60 * ms);
    expectPointer(o, 0, 2500, 1000, 0);
    assert(g.state == GestureState::Idle && g.counters.drags == 1);
    // A new drag starts from one contact; a two-finger gesture is not a drag extra.
    g.accept(one(3, 1000, 1000), 100 * ms); g.accept(one(3, 2000, 1000), 130 * ms);
    g.accept(none(), 140 * ms);
    g.accept(two(1000, 1000, 3000, 1000), 200 * ms); g.accept(two(2000, 1000, 4000, 1000), 230 * ms);
    g.accept(none(), 260 * ms);
    assert(g.counters.drags == 2 && g.counters.dragExtraContacts == 2);
}

static void primaryLossReleasesAndBlocks() {
    Gestures g;
    g.accept(one(1, 1000, 1000), 0); g.accept(one(1, 3000, 1000), 10 * ms);
    auto o = g.accept(one(2, 3000, 3000), 20 * ms);
    expectPointer(o, 0, 3000, 1000, 0);
    assert(g.state == GestureState::Blocked);
    o = g.accept(one(2, 6000, 6000), 30 * ms);
    assert(o.pointerCount == 0);
    g.accept(none(), 40 * ms); assert(g.state == GestureState::Idle);
}

static void holdIsSecondaryClick() {
    Gestures g;
    auto o = g.accept(one(1, 7000, 8000), 0);
    o = g.timeout(o.deadline - 1); assert(o.pointerCount == 0 && o.deadline == g.config.holdNs);
    o = g.timeout(g.config.holdNs);
    assert(o.pointerCount == 3);
    expectPointer(o, 0, 7000, 8000, 0); expectPointer(o, 1, 7000, 8000, 2); expectPointer(o, 2, 7000, 8000, 0);
    // The later lift is not an extra click.
    o = g.accept(none(), 700 * ms);
    assert(o.pointerCount == 0 && g.state == GestureState::Idle && g.counters.holds == 1);
}

static void twoFingerTapIsSecondaryClickAtCentre() {
    Gestures g;
    g.accept(one(1, 1000, 1000), 0);
    auto o = g.accept(two(1000, 1000, 3000, 1000), 30 * ms);
    assert(g.state == GestureState::PendingChord && o.pointerCount == 0 && !o.trackpad);
    o = g.accept(one(2, 3000, 1000), 90 * ms); // fingers lift one at a time
    assert(o.pointerCount == 0);
    o = g.accept(none(), 110 * ms);
    assert(o.pointerCount == 3 && !o.trackpad);
    expectPointer(o, 1, 2000, 1000, 2);
    assert(g.counters.chordTaps == 1);
}

static void twoFingerMotionIsTrackpadGesture() {
    Gestures g;
    g.accept(two(10000, 10000, 14000, 10000), 0);
    auto o = g.accept(two(10000, 10100, 14000, 10100), 10 * ms);
    assert(!o.trackpad); // within slop
    o = g.accept(two(10000, 11000, 14000, 11000), 20 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && g.state == GestureState::Trackpad);
    assert(o.pointerCount == 1); expectPointer(o, 0, 12000, 11000, 0); // anchor, no button
    o = g.accept(two(10000, 12000, 14000, 12000), 30 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && o.pointerCount == 0);
    // Three fingers keep flowing (system swipes).
    const uint32_t ids[] = {1, 2, 3}; const int32_t xy[][2] = {{10000, 12000}, {14000, 12000}, {12000, 15000}};
    o = g.accept(frame(3, ids, xy), 40 * ms); assert(o.trackpad && o.trackpadFrame.count == 3);
    // Dropping to one finger ends the gesture; the lone finger never reaches it.
    o = g.accept(one(1, 10000, 13000), 50 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && g.state == GestureState::Blocked && o.pointerCount == 0);
    o = g.accept(one(1, 9000, 13000), 60 * ms); assert(!o.trackpad && o.pointerCount == 0);
    g.accept(none(), 70 * ms); assert(g.state == GestureState::Idle && g.counters.gestures == 1);
}

static void expectPair(const GestureOutput &o, int32_t ax, int32_t ay, int32_t bx, int32_t by) {
    assert(o.trackpad && o.trackpadFrame.count == 2);
    const Contact &a = o.trackpadFrame.contacts[0], &b = o.trackpadFrame.contacts[1];
    assert(a.x == ax && a.y == ay && b.x == bx && b.y == by);
}

// #608 a mostly horizontal pan locks to x; 10 mm off the rail it breaks out and
// moves freely from where it was held; after the lift a new pan has no offset.
static void horizontalPanRailsAndBreaksOut() {
    Gestures g; // 274.6 x 183.1 mm: 1 mm is ~119 x and ~179 y units
    g.accept(two(10000, 10000, 14000, 10000), 0);
    auto o = g.accept(two(11000, 10100, 15000, 10100), 10 * ms);
    assert(g.state == GestureState::Trackpad && g.counters.railLocks == 1);
    expectPair(o, 11000, 10100, 15000, 10100);
    o = g.accept(two(13000, 10900, 17000, 10900), 20 * ms);  // 4.5 mm off: held on the rail
    expectPair(o, 13000, 10100, 17000, 10100);
    o = g.accept(two(14000, 11900, 18000, 11900), 30 * ms);  // 10.06 mm off: breaks out
    assert(g.counters.railBreakouts == 1);
    expectPair(o, 14000, 11100, 18000, 11100);
    o = g.accept(two(14000, 12900, 18000, 12900), 40 * ms);  // free, no jump
    expectPair(o, 14000, 12100, 18000, 12100);
    o = g.accept(two(14000, 13900, 18000, 13900), 50 * ms);  // stays free
    expectPair(o, 14000, 13100, 18000, 13100);
    o = g.accept(none(), 60 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && o.pointerCount == 0 && g.state == GestureState::Idle);
    // A diagonal pan does not lock and carries nothing over from the last one.
    g.accept(two(10000, 20000, 14000, 20000), 100 * ms);
    o = g.accept(two(11000, 21000, 15000, 21000), 110 * ms);
    expectPair(o, 11000, 21000, 15000, 21000);
    o = g.accept(two(12000, 22500, 16000, 22500), 120 * ms);
    expectPair(o, 12000, 22500, 16000, 22500);
    assert(g.counters.railLocks == 1 && g.counters.railBreakouts == 1);
}

// A vertical pan locks to y; dropping to one finger empties the bridge, and the
// lone finger and the lift reach nothing.
static void verticalPanRailsUntilRelease() {
    Gestures g;
    g.accept(two(10000, 10000, 14000, 10000), 0);
    auto o = g.accept(two(10050, 11000, 14050, 11000), 10 * ms);
    assert(g.counters.railLocks == 1);
    expectPair(o, 10050, 11000, 14050, 11000);
    o = g.accept(two(10650, 13000, 14650, 13000), 20 * ms);  // 5 mm sideways: held
    expectPair(o, 10050, 13000, 14050, 13000);
    o = g.accept(one(1, 10650, 14000), 30 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && o.pointerCount == 0 && g.state == GestureState::Blocked);
    o = g.accept(one(1, 10650, 16000), 40 * ms); assert(!o.trackpad && o.pointerCount == 0);
    o = g.accept(none(), 50 * ms); assert(!o.trackpad && o.pointerCount == 0 && g.state == GestureState::Idle);
    assert(g.counters.railBreakouts == 0);
}

static void motionlessChordCommitsOnTimeout() {
    Gestures g;
    auto o = g.accept(two(1000, 1000, 5000, 1000), 0);
    assert(o.deadline == g.config.chordCommitNs);
    o = g.timeout(g.config.chordCommitNs);
    assert(o.trackpad && o.trackpadFrame.count == 2 && g.state == GestureState::Trackpad);
    o = g.accept(none(), 400 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && o.pointerCount == 0); // no tap afterwards
}

static void slowChordLiftIsNotTap() {
    Gestures g;
    g.accept(two(1000, 1000, 5000, 1000), 0);
    g.accept(one(1, 1000, 1000), 100 * ms);
    auto o = g.timeout(g.config.chordCommitNs);
    assert(!o.trackpad && g.state == GestureState::Blocked);
    o = g.accept(none(), 400 * ms); assert(o.pointerCount == 0);
}

static void palmAndInvalidCancel() {
    Gestures g;
    g.accept(one(1, 1000, 1000), 0);
    Frame palm{}; palm.hasSuppressedContact = true;
    auto o = g.accept(palm, 20 * ms);
    assert(o.pointerCount == 0 && g.state == GestureState::Blocked); // never a tap
    o = g.accept(palm, 30 * ms); assert(g.state == GestureState::Blocked);
    g.accept(none(), 40 * ms); assert(g.state == GestureState::Idle);

    g.accept(two(1000, 1000, 5000, 1000), 100 * ms); g.timeout(100 * ms + g.config.chordCommitNs);
    o = g.cancel();
    assert(o.trackpad && o.trackpadFrame.count == 0 && g.state == GestureState::Blocked);
    o = g.cancel(); assert(!o.trackpad && o.pointerCount == 0); // idempotent

    Gestures d; d.accept(one(1, 1000, 1000), 0); d.accept(one(1, 4000, 1000), 10 * ms);
    Frame bad = two(1000, 1000, 2000, 2000); bad.contacts[1].id = 1;
    o = d.accept(bad, 20 * ms);
    expectPointer(o, 0, 4000, 1000, 0); assert(d.state == GestureState::Blocked);
}

static void secondFingerAfterLongHoldStillGesture() {
    Gestures g;
    g.accept(one(1, 1000, 1000), 0);
    auto o = g.accept(two(1000, 1000, 6000, 6000), 300 * ms);
    assert(g.state == GestureState::PendingChord && o.deadline == 300 * ms + g.config.chordCommitNs);
    o = g.timeout(o.deadline);
    assert(o.trackpad && g.state == GestureState::Trackpad);
}

static void pressAndTapIsSecondaryClickAtHeldFinger() {
    Gestures g;
    g.accept(one(1, 4000, 5000), 0);
    g.accept(two(4000, 5000, 9000, 5000), 250 * ms);
    auto o = g.accept(one(1, 4000, 5000), 330 * ms);
    assert(o.pointerCount == 3 && !o.trackpad);
    expectPointer(o, 1, 4000, 5000, 2);
    assert(g.state == GestureState::Blocked && g.counters.pressTaps == 1);
    o = g.accept(none(), 600 * ms); assert(o.pointerCount == 0 && g.state == GestureState::Idle);
}

static void rightEdgeSwipeDrivesTwoContactTrackpadSwipe() {
    Gestures g;
    g.accept(one(1, 32600, 10000), 0);
    auto o = g.accept(one(1, 31000, 10100), 20 * ms);
    assert(g.state == GestureState::EdgeSwipe && o.trackpad && o.trackpadFrame.count == 2 && o.pointerCount == 0);
    assert(o.trackpadFrame.contacts[0].x == 31000 && o.trackpadFrame.contacts[1].x == 31000);
    o = g.accept(one(1, 28000, 10100), 40 * ms);
    assert(o.trackpad && o.trackpadFrame.contacts[0].x == 28000);
    o = g.accept(none(), 60 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 0 && g.state == GestureState::Idle && g.counters.edgeSwipes == 1);
    // Vertical motion near the right edge is an ordinary drag.
    g.accept(one(2, 32600, 10000), 100 * ms);
    o = g.accept(one(2, 32600, 12000), 120 * ms);
    assert(g.state == GestureState::Pointer && !o.trackpad);
}

static void bottomEdgeSwipeRevealsDock() {
    Gestures g;
    g.accept(one(1, 16000, 32500), 0);
    auto o = g.accept(one(1, 16050, 30500), 20 * ms);
    assert(o.pointerCount == 1 && !o.trackpad); expectPointer(o, 0, 16000, 32767, 0);
    assert(g.state == GestureState::Blocked);
    o = g.accept(none(), 40 * ms); assert(o.pointerCount == 0);
}

static void relativeContactsNeverBecomeDirectPointer() {
    Gestures g; g.wanted.mode = TouchMode::Trackpad;
    // The first frame is delivered immediately; neither hold nor lift clicks.
    auto o = g.accept(one(1, 10000, 12000), 0);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount && !o.deadline);
    o = g.timeout(1000 * ms); assert(!o.pointerCount && !o.trackpad);
    o = g.accept(one(1, 14000, 14000), 1010 * ms);
    assert(o.trackpad && o.trackpadFrame.contacts[0].x == 14000 && !o.pointerCount);
    o = g.accept(two(15000, 14000, 18000, 15000), 1020 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && !o.pointerCount);
    // Returning to the primary finger stays relative, unlike the hybrid mode.
    o = g.accept(one(1, 16000, 14000), 1030 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
    o = g.accept(none(), 1040 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.state == GestureState::Idle);
    assert(!g.counters.taps && !g.counters.lastTapNs && !g.counters.drags && !g.counters.holds && !g.counters.chordTaps);
    // A different contact cannot inherit the primary finger's relative motion.
    g.accept(one(1, 10000, 12000), 2000 * ms);
    o = g.accept(one(2, 20000, 12000), 2010 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.state == GestureState::Blocked);
    o = g.accept(one(2, 21000, 12000), 2020 * ms); assert(!o.trackpad && !o.pointerCount);
    g.accept(none(), 2030 * ms);
    // Pen/transport cancellation share the same bridge release.
    g.accept(one(3, 10000, 12000), 3000 * ms); o = g.cancel();
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    g.accept(none(), 3010 * ms);
    g.accept(two(10000, 12000, 15000, 12000), 3020 * ms);
    o = g.accept(one(2, 15000, 12000), 3030 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.state == GestureState::Blocked);
}

// The touchscreen has no button: in trackpad mode a still, quick one-finger lift is
// handed to the bridge as a tap (it clicks unless macOS's tap-to-click does).
static void relativeTapIsHandedToBridge() {
    Gestures g; g.wanted.mode = TouchMode::Trackpad;
    auto o = g.accept(one(1, 10000, 12000), 0);
    assert(o.trackpad && !o.trackpadTap);
    o = g.accept(one(1, 10100, 12100), 40 * ms); // within slop
    assert(o.trackpad && !o.trackpadTap);
    o = g.accept(none(), 80 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && o.trackpadTap && !o.pointerCount);
    assert(g.counters.relativeTaps == 1 && !g.counters.taps && g.state == GestureState::Idle);
    // A second quick tap is another tap (the system counts the double click).
    g.accept(one(2, 10000, 12000), 200 * ms);
    o = g.accept(none(), 240 * ms); assert(o.trackpadTap && g.counters.relativeTaps == 2);
    // A slow lift, a move beyond the slop and back, and a two-finger sequence are not taps.
    g.accept(one(3, 10000, 12000), 1000 * ms);
    o = g.accept(none(), 1000 * ms + g.config.relativeTapNs + 1); assert(o.trackpad && !o.trackpadTap);
    g.accept(one(4, 10000, 12000), 2000 * ms); g.accept(one(4, 12000, 12000), 2020 * ms);
    g.accept(one(4, 10000, 12000), 2040 * ms);
    o = g.accept(none(), 2060 * ms); assert(o.trackpad && !o.trackpadTap);
    g.accept(two(10000, 12000, 14000, 12000), 3000 * ms);
    g.accept(one(1, 10000, 12000), 3020 * ms);
    o = g.accept(none(), 3040 * ms); assert(!o.trackpadTap);
    // A palm-suppressed empty frame cancels; it is never a tap.
    g.accept(one(5, 10000, 12000), 4000 * ms);
    Frame palm{}; palm.hasSuppressedContact = true;
    o = g.accept(palm, 4020 * ms); assert(o.trackpad && !o.trackpadTap);
    g.accept(none(), 4040 * ms);
    // The direct modes keep their own pointer taps and never hand one to the bridge.
    g.wanted.mode = TouchMode::Gestures;
    g.accept(one(6, 10000, 12000), 5000 * ms);
    o = g.accept(none(), 5040 * ms); assert(pressed(o) && !o.trackpadTap);
    assert(g.counters.relativeTaps == 2);
}

static void relativeSleepRotationAndEdges() {
    Gestures g; g.wanted.mode = TouchMode::Trackpad;
    g.accept(one(1, 10000, 12000), 0); g.displayAsleep = true;
    auto o = g.accept(one(1, 11000, 12000), 10 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    g.accept(none(), 20 * ms);
    o = g.accept(one(2, 10000, 12000), 30 * ms);
    assert(!o.trackpad && !o.pointerCount); // asleep: no absolute wake move
    g.accept(none(), 40 * ms); g.displayAsleep = false;
    g.accept(one(1, 10000, 12000), 50 * ms); g.wanted.rotation = 90;
    o = g.accept(one(1, 11000, 12000), 60 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    g.accept(none(), 70 * ms);
    o = g.accept(one(2, 10000, 12000), 80 * ms);
    assert(o.trackpad && o.trackpadFrame.contacts[0].x == 12000 && o.trackpadFrame.contacts[0].y == 22767);
    g.accept(none(), 90 * ms); g.wanted.rotation = 0;
    g.accept(one(1, 32600, 10000), 100 * ms);
    o = g.accept(one(1, 30000, 10000), 110 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 2 && !o.pointerCount && g.state == GestureState::EdgeSwipe);
    o = g.accept(none(), 120 * ms); assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount);
    // A bottom-edge absolute Dock reveal is not a relative-trackpad operation.
    g.accept(one(1, 10000, 32600), 130 * ms);
    o = g.accept(one(1, 10000, 29000), 140 * ms);
    assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
    g.accept(none(), 150 * ms); g.wanted.shell = Shell::Windows;
    g.accept(one(1, 32000, 32600), 160 * ms);
    o = g.accept(one(1, 32000, 29000), 170 * ms);
    assert(o.shell == ShellAction::ControlCenter && !o.pointerCount && o.trackpad && !o.trackpadFrame.count);
    g.accept(none(), 180 * ms);
    g.accept(one(1, 10000, 32600), 190 * ms);
    o = g.accept(one(1, 10000, 29000), 200 * ms);
    assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && g.state == GestureState::BottomEdge);
    o = g.accept(one(1, 10000, 20000), 210 * ms);
    assert(o.shell == ShellAction::Launcher && !o.pointerCount);
}

static void relativeEdgeJitterWaitsForExistingSlop() {
    struct EdgeCase {
        Shell shell; int32_t x, y, dx, dy;
        GestureState state; ShellAction action; unsigned contacts;
    };
    const EdgeCase edges[] = {
        {Shell::Trackpad, 32600, 10000, -2600, 0, GestureState::EdgeSwipe, ShellAction::None, 2},
        {Shell::Windows, 100, 10000, 2600, 0, GestureState::EdgeSwipe, ShellAction::None, 2},
        {Shell::Windows, 10000, 32600, 0, -3600, GestureState::BottomEdge, ShellAction::None, 0},
        {Shell::Windows, 32000, 32600, 0, -3600, GestureState::Blocked, ShellAction::ControlCenter, 0},
    };
    for (const auto &edge : edges) {
        Gestures g; g.wanted.mode = TouchMode::Trackpad; g.wanted.shell = edge.shell;
        auto o = g.accept(one(1, edge.x, edge.y), 0);
        assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount);
        // A single coordinate of inward jitter must not steal an ordinary tap.
        const int32_t jx = edge.dx ? (edge.dx < 0 ? -1 : 1) : 0;
        const int32_t jy = edge.dy ? (edge.dy < 0 ? -1 : 1) : 0;
        o = g.accept(one(1, edge.x + jx, edge.y + jy), 10 * ms);
        assert(o.trackpad && o.trackpadFrame.count == 1 && !o.pointerCount && !o.deadline);
        assert(o.trackpadFrame.contacts[0].x == edge.x + jx && o.trackpadFrame.contacts[0].y == edge.y + jy);
        assert(g.state == GestureState::Relative && !g.counters.edgeSwipes && o.shell == ShellAction::None);
        // Crossing the same slop threshold as PendingOne admits the shared edge.
        o = g.accept(one(1, edge.x + edge.dx, edge.y + edge.dy), 20 * ms);
        assert(o.trackpad && o.trackpadFrame.count == edge.contacts && !o.pointerCount);
        assert(g.state == edge.state && g.counters.edgeSwipes == 1 && o.shell == edge.action);
        g.accept(none(), 30 * ms);
        // A jitter-only release remains a native trackpad tap, not an edge action.
        g.accept(one(2, edge.x, edge.y), 40 * ms);
        g.accept(one(2, edge.x + jx, edge.y + jy), 50 * ms);
        o = g.accept(none(), 60 * ms);
        assert(o.trackpad && !o.trackpadFrame.count && !o.pointerCount && o.shell == ShellAction::None);
        assert(g.counters.edgeSwipes == 1 && g.state == GestureState::Idle);
    }
}

// #82 steps 2h-2k: one inward swipe from each edge moves only that edge's counter.
// The edges are the rotated screen's: at TouchRotation 90 a swipe up from the
// panel's bottom edge is a swipe in from the right edge of what the user sees.
static void edgeSwipesCountPerScreenEdge() {
    Gestures g; g.wanted.shell = Shell::Windows;
    auto swipe = [&](int32_t x, int32_t y, int32_t dx, int32_t dy, uint64_t at) {
        g.accept(one(1, x, y), at);
        g.accept(one(1, x + dx, y + dy), at + 20 * ms);
        g.accept(none(), at + 40 * ms);
        assert(g.state == GestureState::Idle);
    };
    const auto &c = g.counters;
    swipe(32600, 10000, -2600, 0, 0);
    assert(c.edgeRight == 1 && c.edgeLeft == 0 && c.edgeBottom == 0 && c.edgeTop == 0);
    swipe(100, 10000, 2600, 0, 1000 * ms);
    assert(c.edgeRight == 1 && c.edgeLeft == 1 && c.edgeBottom == 0 && c.edgeTop == 0);
    swipe(10000, 32600, 0, -3600, 2000 * ms);
    assert(c.edgeRight == 1 && c.edgeLeft == 1 && c.edgeBottom == 1 && c.edgeTop == 0);
    swipe(10000, 100, 0, 3600, 3000 * ms);
    assert(c.edgeRight == 1 && c.edgeLeft == 1 && c.edgeBottom == 1 && c.edgeTop == 1 && c.edgeSwipes == 4);
    g.wanted.rotation = 90;
    swipe(10000, 32600, 0, -3600, 4000 * ms);
    assert(c.edgeRight == 2 && c.edgeBottom == 1 && c.edgeSwipes == 5);
}

// #82 2h/2j: the top edge (Mission Control) and the left edge (Notification Center,
// mirrored) in both shells and in the relative trackpad mode; the bands and the
// angle rule are the other edges', so a drag landing just outside a band stays a drag.
static void topAndLeftEdgesInEveryShell() {
    const Shell shells[] = {Shell::Trackpad, Shell::Windows};
    const TouchMode modes[] = {TouchMode::Gestures, TouchMode::Trackpad};
    const GestureConfig cfg;
    for (Shell shell : shells) for (TouchMode mode : modes) {
        Gestures g; g.wanted.shell = shell; g.wanted.mode = mode;
        const bool relative = mode == TouchMode::Trackpad;
        g.accept(one(1, 10000, 100), 0);
        auto o = g.accept(one(1, 10100, 3700), 20 * ms);
        assert(o.shell == ShellAction::MissionControl && !o.pointerCount && g.state == GestureState::Blocked);
        assert(o.trackpad == relative && !o.trackpadFrame.count);
        o = g.accept(none(), 40 * ms); assert(!o.pointerCount && o.shell == ShellAction::None);
        assert(g.counters.edgeTop == 1 && g.counters.edgeSwipes == 1 && g.counters.shellActions == 1);
        g.accept(one(2, 100, 10000), 1000 * ms);
        o = g.accept(one(2, 2700, 10000), 1020 * ms);
        assert(g.state == GestureState::EdgeSwipe && o.trackpad && o.trackpadFrame.count == 2 && !o.pointerCount);
        assert(o.trackpadFrame.contacts[0].x == 32767 - 2700);
        o = g.accept(none(), 1040 * ms); assert(o.trackpad && !o.trackpadFrame.count);
        assert(g.counters.edgeLeft == 1 && g.counters.edgeSwipes == 2 && g.counters.drags == 0);
    }
    // Just below the top band and just right of the left band: ordinary drags.
    Gestures g;
    g.accept(one(1, 10000, cfg.edgeY + 1), 0);
    auto o = g.accept(one(1, 10000, cfg.edgeY + 3600), 20 * ms);
    assert(g.state == GestureState::Pointer && o.pointerCount == 2 && pressed(o) && o.shell == ShellAction::None);
    g.accept(none(), 40 * ms);
    g.accept(one(2, cfg.edgeX + 1, 10000), 1000 * ms);
    o = g.accept(one(2, cfg.edgeX + 2600, 10000), 1020 * ms);
    assert(g.state == GestureState::Pointer && pressed(o) && !o.trackpad);
    g.accept(none(), 1040 * ms);
    // Inside the top band but moving along it: a drag, not Mission Control.
    g.accept(one(3, 10000, 100), 2000 * ms);
    o = g.accept(one(3, 14000, 600), 2020 * ms);
    assert(g.state == GestureState::Pointer && pressed(o) && o.shell == ShellAction::None);
    g.accept(none(), 2040 * ms);
    assert(g.counters.drags == 3 && g.counters.edgeSwipes == 0);
}

// #82: a top swipe from the right fifth opens Control Center, elsewhere Mission
// Control, in both shells and modes; at TouchRotation 90 "right" is the user's.
static void topEdgeRightFifthIsControlCenter() {
    const Shell shells[] = {Shell::Trackpad, Shell::Windows};
    const TouchMode modes[] = {TouchMode::Gestures, TouchMode::Trackpad};
    const GestureConfig cfg;
    for (Shell shell : shells) for (TouchMode mode : modes) {
        Gestures g; g.wanted.shell = shell; g.wanted.mode = mode;
        const int32_t xs[] = {30000, 32767 - 32767 / 5, 16000, 2000};
        const ShellAction want[] = {ShellAction::ControlCenter, ShellAction::ControlCenter,
                                    ShellAction::MissionControl, ShellAction::MissionControl};
        for (unsigned i = 0; i < 4; ++i) {
            const uint64_t t = i * 1000 * ms;
            g.accept(one(1, xs[i], 100), t);
            auto o = g.accept(one(1, xs[i], 3700), t + 20 * ms);
            assert(o.shell == want[i] && !o.pointerCount && g.state == GestureState::Blocked);
            g.accept(none(), t + 40 * ms);
        }
        assert(g.counters.edgeTop == 4 && g.counters.edgeTopRight == 2 && g.counters.shellActions == 4);
    }
    // In the right fifth but just below the band: a drag.
    Gestures g;
    g.accept(one(1, 30000, cfg.edgeY + 1), 0);
    auto o = g.accept(one(1, 30000, cfg.edgeY + 3600), 20 * ms);
    assert(g.state == GestureState::Pointer && pressed(o) && o.shell == ShellAction::None);
    g.accept(none(), 40 * ms);
    assert(!g.counters.edgeTopRight && !g.counters.edgeSwipes);
    // TouchRotation 90: screen (x, y) = (panel y, 32767 - panel x), so the user's
    // top-right is the panel's high x, high y, and "down" is panel -x.
    g.wanted.rotation = 90;
    g.accept(one(2, 32667, 30000), 1000 * ms);
    o = g.accept(one(2, 29067, 30000), 1020 * ms);
    assert(o.shell == ShellAction::ControlCenter && g.counters.edgeTopRight == 1);
    g.accept(none(), 1040 * ms);
    g.accept(one(3, 32667, 10000), 2000 * ms);
    o = g.accept(one(3, 29067, 10000), 2020 * ms);
    assert(o.shell == ShellAction::MissionControl && g.counters.edgeTopRight == 1 && g.counters.edgeTop == 2);
    g.accept(none(), 2040 * ms);
}

int main() {
    edgeSwipesCountPerScreenEdge();
    topAndLeftEdgesInEveryShell();
    topEdgeRightFifthIsControlCenter();
    relativeEdgeJitterWaitsForExistingSlop();
    relativeContactsNeverBecomeDirectPointer();
    relativeTapIsHandedToBridge();
    relativeSleepRotationAndEdges();
    pressAndTapIsSecondaryClickAtHeldFinger();
    rightEdgeSwipeDrivesTwoContactTrackpadSwipe();
    bottomEdgeSwipeRevealsDock();
    tapClicksOnRelease();
    doubleTapSnapsToFirst();
    dragPressesAtLandingPoint();
    primaryLossReleasesAndBlocks();
    holdIsSecondaryClick();
    twoFingerTapIsSecondaryClickAtCentre();
    twoFingerMotionIsTrackpadGesture();
    horizontalPanRailsAndBreaksOut();
    verticalPanRailsUntilRelease();
    motionlessChordCommitsOnTimeout();
    slowChordLiftIsNotTap();
    palmAndInvalidCancel();
    secondFingerAfterLongHoldStillGesture();
    std::puts("gesture tests passed");
}
