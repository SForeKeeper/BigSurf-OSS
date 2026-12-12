// Production rate limit, change detection and transition ring for
// MultitouchLive (#403).
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchLive.hpp"
#include <cassert>
#include <cstdio>

static void gate() {
    TypeCover::TouchLiveGate g;
    // First frame always publishes.
    assert(g.onFrame(1000, 1, 1));
    // Steady single finger at 7 ms frames: one publish per 56 ms (8 frames).
    unsigned published = 0;
    for (unsigned long long t = 1007; t < 1500; t += 7)
        published += g.onFrame(t, 1, 1);
    assert(published == 8);
    // A lift (tip 1 -> 0, same count) publishes at once.
    const unsigned long long last = g.last_ms;
    assert(g.onFrame(last + 1, 1, 0));
    // Same state right after is rate limited.
    assert(!g.onFrame(last + 2, 1, 0));
    // Count change publishes at once.
    assert(g.onFrame(last + 3, 0, 0));
    // A new touch right after a lift publishes at once (the #403 stall case).
    assert(g.onFrame(last + 4, 1, 1));
    // Second finger: count and mask change.
    assert(g.onFrame(last + 5, 2, 3));
    // Second finger lifts while first stays: mask change only.
    assert(g.onFrame(last + 6, 2, 1));
    // Interval reached without change publishes.
    assert(!g.onFrame(last + 55, 2, 1));
    assert(g.onFrame(last + 56, 2, 1));
}

static void ring() {
    TypeCover::TouchLiveRing r;
    unsigned ids[2] = {5, 0};
    // A 14 ms slide and lift, then the frame that drops the contact.
    r.onFrame(100, 1, 1, ids, 1);
    r.onFrame(107, 2, 1, ids, 1);
    r.onFrame(114, 3, 1, ids, 0);
    r.onFrame(121, 4, 0, ids, 0);
    assert(r.count == 2);
    assert(r.at(0).id == 5 && r.at(0).down && r.at(0).ms == 100 && r.at(0).frame == 1);
    assert(r.at(1).id == 5 && !r.at(1).down && r.at(1).ms == 114 && r.at(1).frame == 3);
    // A contact that leaves the frame while touching lifts with its last id.
    ids[0] = 6;
    r.onFrame(200, 5, 1, ids, 1);
    r.onFrame(207, 6, 0, ids, 0);
    assert(r.count == 4 && r.at(3).id == 6 && !r.at(3).down && r.at(3).frame == 6);
    // An id change in a touching slot is a lift and a touch.
    r.onFrame(300, 7, 1, ids, 1);
    ids[0] = 7;
    r.onFrame(307, 8, 1, ids, 1);
    assert(r.count == 7);
    assert(r.at(5).id == 6 && !r.at(5).down && r.at(6).id == 7 && r.at(6).down);
    // Two fingers; the ring keeps the newest 8, oldest first.
    ids[1] = 8;
    r.onFrame(400, 9, 2, ids, 3);
    r.onFrame(410, 10, 2, ids, 1);
    assert(r.count == 8);
    assert(r.at(0).frame == 3 && !r.at(0).down);
    assert(r.at(6).id == 8 && r.at(6).down && r.at(7).id == 8 && !r.at(7).down);
    // Steady frames record nothing.
    r.onFrame(417, 11, 2, ids, 1);
    assert(r.at(7).frame == 10);
}

int main() {
    gate();
    ring();
    std::puts("TouchLiveTests: ok");
    return 0;
}
