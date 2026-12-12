// Production MT2 frame clock (#403): frame times from the pad's Scan Time.
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchContact.hpp"
#include <cassert>
#include <cstdio>

typedef unsigned long long u64;
static const u64 kMs = 1000000;              // host ticks are ns here
static const u64 kStart = 5000 * kMs;        // simulator start_timestamp

// The MT2 frame's millisecond clock, as VoodooInputSimulatorDevice.cpp:66-74.
static u64 mt2Ms(u64 t) { return (t - kStart) / kMs; }

static TypeCover::TouchFrameClock clock100us() {
    TypeCover::TouchFrameClock c;
    c.configure(100000, 1000 * kMs, 65536);
    return c;
}

int main() {
    // The Flex over Bluetooth LE (kit 92 MultitouchTouchEvents): a lift, then
    // 245 ms later a touch-down whose next frame arrives 0.3 ms after it,
    // while the pad scanned them 8 ms apart.
    {
        TypeCover::TouchFrameClock c = clock100us();
        const u64 lift = 219536 * kMs + 400000;
        const u64 down = lift + 245 * kMs;
        const u64 next = down + 300000;
        assert(mt2Ms(down) == mt2Ms(next));  // arrival time: one MT2 time stamp for both
        const u64 t0 = c.frame(lift, true, 15263);
        const u64 t1 = c.frame(down, true, 15263 + 2450);
        const u64 t2 = c.frame(next, true, 15263 + 2450 + 80);
        assert(t0 == lift);
        assert(t1 == lift + 245 * kMs);
        assert(mt2Ms(t2) - mt2Ms(t1) == 8);  // the scan interval, as the wired cover delivers
        // The burst catches up: the next connection event 15 ms later, two frames.
        const u64 t3 = c.frame(next + 15 * kMs, true, 15263 + 2450 + 160);
        const u64 t4 = c.frame(next + 15 * kMs + 200000, true, 15263 + 2450 + 240);
        assert(t3 - t2 == 8 * kMs && t4 - t3 == 8 * kMs);
    }
    // The wired cover: reports one 8 ms scan apart, frame times are the arrival times.
    {
        TypeCover::TouchFrameClock c = clock100us();
        u64 a = 711326 * kMs;
        unsigned s = 39443;
        for (int i = 0; i < 50; i++, a += 8 * kMs, s += 80)
            assert(c.frame(a, true, s) == a);
    }
    // Scan Time wraps at its logical range.
    {
        TypeCover::TouchFrameClock c = clock100us();
        const u64 t0 = c.frame(100 * kMs, true, 65500);
        const u64 t1 = c.frame(100 * kMs + 100000, true, 44);
        assert(t1 - t0 == 8 * kMs);
    }
    // After more than 1 s without a report the clock resyncs to arrival
    // (hid-multitouch MAX_TIMESTAMP_INTERVAL); a gap under it follows the scan.
    {
        TypeCover::TouchFrameClock c = clock100us();
        c.frame(100 * kMs, true, 1000);
        assert(c.frame(1200 * kMs, true, 9) == 1200 * kMs);
        assert(c.frame(1900 * kMs, true, 9 + 6990) == 1200 * kMs + 699 * kMs);
    }
    // Without a Scan Time in the report the arrival time is used.
    {
        TypeCover::TouchFrameClock c = clock100us();
        assert(c.frame(100 * kMs, false, 0) == 100 * kMs);
        assert(c.frame(100 * kMs + 300000, false, 0) == 100 * kMs + 300000);
        TypeCover::TouchFrameClock unset;
        assert(unset.frame(7 * kMs, true, 80) == 7 * kMs);
    }
    // Flex idle Scan Time reset under 1.0 s: resyncs to arrival without
    // jumping seconds into the future, then tracks the 8 ms burst normally.
    {
        TypeCover::TouchFrameClock c = clock100us();
        const u64 t0 = c.frame(1000 * kMs, true, 31199);
        const u64 t1 = c.frame(1500 * kMs, true, 143);
        const u64 t2 = c.frame(1500 * kMs + 300000, true, 223);
        assert(t0 == 1000 * kMs);
        assert(t1 == 1500 * kMs);
        assert(t2 == 1508 * kMs);
    }
    // Idle Scan Time reset where scanDelta << arrivalDelta: resyncs to
    // arrival instead of lagging >100 ms behind arrival.
    {
        TypeCover::TouchFrameClock c = clock100us();
        const u64 t0 = c.frame(1000 * kMs, true, 100);
        const u64 t1 = c.frame(1500 * kMs, true, 143);
        assert(t0 == 1000 * kMs);
        assert(t1 == 1500 * kMs);
    }
    // Duplicate Scan Time on consecutive frames advances monotonically.
    {
        TypeCover::TouchFrameClock c = clock100us();
        const u64 t0 = c.frame(1000 * kMs, true, 500);
        const u64 t1 = c.frame(1000 * kMs + 300000, true, 500);
        const u64 t2 = c.frame(1000 * kMs + 300000, true, 500);
        assert(t0 == 1000 * kMs);
        assert(t1 > t0 && t1 == 1000 * kMs + 300000);
        assert(t2 > t1);
    }
    // hasScan == false never moves backwards behind an already-advanced frame.
    {
        TypeCover::TouchFrameClock c = clock100us();
        const u64 t0 = c.frame(1000 * kMs, true, 500);
        const u64 t1 = c.frame(1000 * kMs + 300000, true, 580);
        const u64 t2 = c.frame(1001 * kMs, false, 0);
        const u64 t3 = c.frame(1010 * kMs, false, 0);
        const u64 t4 = c.frame(1010 * kMs, true, 600);
        assert(t0 == 1000 * kMs);
        assert(t1 == 1008 * kMs);
        assert(t2 >= t1 && t2 == t1);
        assert(t3 == 1010 * kMs);
        assert(t4 > t3);
    }
    std::puts("TouchFrameClock tests passed");
    return 0;
}
