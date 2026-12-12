// #372/#403: the precision touchpad's per-touch counters (contact counts, clicks, gestures).
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchGestureCounts.hpp"
#include <cassert>
#include <cstdio>

using TypeCover::GesturePoint;
using TypeCover::TouchGestureCounts;

static const int32_t kMaxX = 3000, kMaxY = 2000; // logical units, not square

// One touch of n contacts, moved from (x0, y0) by (dx, dy) over 10 frames;
// spread is each contact's offset from the centroid in x, grown by dspread.
static bool touch(TouchGestureCounts& c, uint8_t n, int32_t x0, int32_t y0, int32_t dx, int32_t dy,
                  int32_t spread = 100, int32_t dspread = 0, bool click_at_5 = false) {
    bool changed = false;
    for (int f = 0; f <= 10; f++) {
        GesturePoint p[5];
        for (uint8_t i = 0; i < n; i++) {
            const int32_t off = (spread + dspread * f / 10) * (2 * int32_t(i) - (n - 1));
            p[i].x = x0 + dx * f / 10 + off;
            p[i].y = y0 + dy * f / 10;
        }
        changed |= c.onFrame(p, n, click_at_5 && f >= 5 && f <= 7, kMaxX, kMaxY);
    }
    changed |= c.onFrame(nullptr, 0, false, kMaxX, kMaxY);
    return changed;
}

int main() {
    TouchGestureCounts c;
    // 11a/11b: a still 3- and 4-finger touch count once each, no swipe.
    assert(touch(c, 3, 1500, 1000, 0, 0));
    assert(c.touches3 == 1 && c.touches4 == 0 && c.swipes3 == 0);
    assert(touch(c, 4, 1500, 1000, 10, 0));
    assert(c.touches4 == 1 && c.swipes4 == 0 && c.touches3 == 1);
    // Fingers landing one by one: the touch counts at its largest count only.
    {
        TouchGestureCounts d;
        GesturePoint p[4] = {{1000, 1000}, {1200, 1000}, {1400, 1000}, {1600, 1000}};
        for (uint8_t n = 1; n <= 4; n++)
            assert(!d.onFrame(p, n, false, kMaxX, kMaxY));
        assert(!d.onFrame(p, 3, false, kMaxX, kMaxY)); // one finger lifts first
        assert(d.onFrame(p, 0, false, kMaxX, kMaxY));
        assert(d.touches4 == 1 && d.touches3 == 0 && d.scrolls == 0);
    }
    // 11c: one press is one click, counted on its frame; holding is not another.
    assert(touch(c, 1, 1500, 1000, 0, 0, 0, 0, true));
    assert(c.clicks == 1 && c.scrolls == 0 && c.pinches == 0);
    // 12b: two fingers moving together by 10% of the pad height is a scroll.
    assert(touch(c, 2, 1500, 800, 0, 200));
    assert(c.scrolls == 1 && c.pinches == 0);
    // A short 2-finger rest (3% of the pad) is neither.
    assert(!touch(c, 2, 1500, 800, 0, 60));
    assert(c.scrolls == 1 && c.pinches == 0);
    // 12c: two fingers spreading apart is a pinch, not a scroll, also with some drift.
    assert(touch(c, 2, 1500, 1000, 0, 100, 150, 250));
    assert(c.pinches == 1 && c.scrolls == 1);
    // 12d: a 3-finger swipe across 20% of the pad width is a touch and a swipe.
    assert(touch(c, 3, 1200, 1000, 600, 0));
    assert(c.swipes3 == 1 && c.touches3 == 2 && c.swipes4 == 0);
    // A 4-finger swipe up.
    assert(touch(c, 4, 1500, 1400, 0, -400));
    assert(c.swipes4 == 1 && c.touches4 == 2);
    // One finger moving (pointer) counts nothing.
    assert(!touch(c, 1, 500, 500, 2000, 1000));
    assert(c.touches3 == 2 && c.touches4 == 2 && c.scrolls == 1 && c.pinches == 1 && c.clicks == 1);
    // A click with three fingers resting counts the click and the touch.
    assert(touch(c, 3, 1500, 1000, 0, 0, 100, 0, true));
    assert(c.clicks == 2 && c.touches3 == 3);
    std::puts("TouchGestureCountsTests: pass");
    return 0;
}
