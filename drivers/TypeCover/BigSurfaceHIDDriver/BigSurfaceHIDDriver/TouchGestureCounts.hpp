#ifndef BIGSURF_TOUCH_GESTURE_COUNTS_HPP
#define BIGSURF_TOUCH_GESTURE_COUNTS_HPP
#include <stdint.h>
namespace TypeCover {
// #372/#403 per-touch readout of the precision touchpad, always on, one set per
// driver instance (the wired Flex/Type Cover instance has Transport "Surface
// Serial Hub", the detached Flex the BLE instance, ProductID 3194), so a
// single 3-finger touch, click, scroll, pinch or swipe is read from the
// registry without diagnostics and without sampling.
//
// A touch is the frames from the first frame with a contact (tip, valid, not
// palm: what VoodooInput is handed) to the next frame with none. It is
// classified when it ends, by its largest contact count and by its contacts
// while that count was down (positions scaled to 0..kScale of the pad):
// - 3 contacts: touches3; with the centroid moved by kSwipeTravel or more, also swipes3;
// - 4 or more: touches4; with that travel, also swipes4;
// - 2 contacts: a pinch when their distance changed by kPinchChange or more,
//   otherwise a scroll when the centroid moved by kScrollTravel or more.
// A click is a rising edge of the pad's button, counted on its frame.
struct GesturePoint {
    int32_t x, y;
};

class TouchGestureCounts {
public:
    static const int32_t kScale = 1000;
    static const int32_t kScrollTravel = 60;
    static const int32_t kPinchChange = 120;
    static const int32_t kSwipeTravel = 150;
    static const uint8_t kMaxPoints = 16;
    uint64_t touches3 = 0, touches4 = 0, clicks = 0;
    uint64_t scrolls = 0, pinches = 0, swipes3 = 0, swipes4 = 0;

    // True when a counter changed (the caller publishes then).
    bool onFrame(const GesturePoint* points, uint8_t count, bool button, int32_t max_x, int32_t max_y) {
        bool changed = false;
        if (button && !button_) {
            ++clicks;
            changed = true;
        }
        button_ = button;
        if (count > kMaxPoints)
            count = kMaxPoints;
        if (!count) {
            if (max_)
                changed |= finish();
            max_ = 0;
            return changed;
        }
        int64_t cx = 0, cy = 0;
        int32_t x[2] = {}, y[2] = {};
        for (uint8_t i = 0; i < count; i++) {
            const int32_t px = scale(points[i].x, max_x), py = scale(points[i].y, max_y);
            cx += px;
            cy += py;
            if (i < 2) {
                x[i] = px;
                y[i] = py;
            }
        }
        cx /= count;
        cy /= count;
        const int32_t d = count == 2 ? length(x[1] - x[0], y[1] - y[0]) : 0;
        if (count > max_) {
            max_ = count;
            start_x_ = int32_t(cx);
            start_y_ = int32_t(cy);
            start_d_ = d;
        }
        if (count == max_) {
            last_x_ = int32_t(cx);
            last_y_ = int32_t(cy);
            last_d_ = d;
        }
        return changed;
    }

private:
    uint8_t max_ = 0;
    bool button_ = false;
    int32_t start_x_ = 0, start_y_ = 0, start_d_ = 0;
    int32_t last_x_ = 0, last_y_ = 0, last_d_ = 0;

    static int32_t scale(int32_t v, int32_t max) {
        return max > 0 ? int32_t(int64_t(v) * kScale / max) : v;
    }
    static int32_t length(int64_t dx, int64_t dy) {
        const uint64_t s = uint64_t(dx * dx + dy * dy);
        uint64_t r = 0, bit = uint64_t(1) << 62;
        uint64_t n = s;
        while (bit > n)
            bit >>= 2;
        while (bit) {
            if (n >= r + bit) {
                n -= r + bit;
                r = (r >> 1) + bit;
            } else {
                r >>= 1;
            }
            bit >>= 2;
        }
        return int32_t(r);
    }
    bool finish() {
        const int32_t travel = length(last_x_ - start_x_, last_y_ - start_y_);
        if (max_ >= 3) {
            if (max_ == 3) {
                ++touches3;
                if (travel >= kSwipeTravel)
                    ++swipes3;
            } else {
                ++touches4;
                if (travel >= kSwipeTravel)
                    ++swipes4;
            }
            return true;
        }
        if (max_ == 2) {
            const int32_t change = last_d_ > start_d_ ? last_d_ - start_d_ : start_d_ - last_d_;
            if (change >= kPinchChange) {
                ++pinches;
                return true;
            }
            if (travel >= kScrollTravel) {
                ++scrolls;
                return true;
            }
        }
        return false;
    }
};
}
#endif
