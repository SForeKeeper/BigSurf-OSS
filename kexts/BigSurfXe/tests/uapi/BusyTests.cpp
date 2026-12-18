// SPDX-License-Identifier: MIT
// #1050: the arithmetic of glue/include/bsxe_busy.h, shared by bsxe_clients.c (run ticks to nanoseconds) and
// BigSurfAccel's "Device Utilization %" (the window between two registry reads).
#include "bsxe_busy.h"
#include "../core/Check.hpp"

namespace {
uint64_t exact(uint64_t run, uint32_t clockHz) {
    return static_cast<uint64_t>(static_cast<unsigned __int128>(run) * 1000000000u / clockHz);
}

void ticksToNs() {
    const uint32_t lnl = 19200000;   // Lunar Lake's GT reference clock
    CHECK_EQ(bsxe_busy_ticks_to_ns(0, lnl), 0u);
    CHECK_EQ(bsxe_busy_ticks_to_ns(lnl, lnl), 1000000000u);
    CHECK_EQ(bsxe_busy_ticks_to_ns(lnl / 2, lnl), 500000000u);
    CHECK_EQ(bsxe_busy_ticks_to_ns(123, 0), 0u);   // a class no GT exposes
    // Around every bound a one-step run * 1e9 or a 32-bit count would break at: 2^32 ticks (CTX_TIMESTAMP's
    // width, 224 s), 2^64 / 1e9 ticks (16 minutes), a day, a year, and the last value that fits in nanoseconds.
    const uint64_t day = uint64_t{lnl} * 86400;
    for (uint64_t run : {uint64_t{1} << 32, (uint64_t{1} << 32) + 1, UINT64_MAX / 1000000000u,
                         UINT64_MAX / 1000000000u + 1, day, day * 365, UINT64_MAX / 1000000000u * lnl})
        for (uint64_t near : {run - 1, run, run + 1})
            for (uint32_t clockHz : {lnl, 12000000u, 25000000u, 38400000u, 1u, UINT32_MAX})
                if (near / clockHz <= UINT64_MAX / 1000000000u - 1) CHECK_EQ(bsxe_busy_ticks_to_ns(near, clockHz), exact(near, clockHz));
    // never falls as the count grows
    uint64_t last = 0;
    for (uint64_t run = 0; run < uint64_t{lnl} * 4000; run += 7777777) {
        const uint64_t ns = bsxe_busy_ticks_to_ns(run, lnl);
        CHECK(ns >= last);
        last = ns;
    }
}

// One device reading: render (1 engine), video decode (2 engines), copy (1 engine), as Lunar Lake exposes them.
enum { kRender = 0, kDecode = 1, kCopy = 3 };
bsxe_busy_reading device(uint64_t render, uint64_t decode = 0, uint64_t copy = 0) {
    bsxe_busy_reading r = {};
    r.ns[kRender] = render; r.engines[kRender] = 1;
    r.ns[kDecode] = decode; r.engines[kDecode] = 2;
    r.ns[kCopy] = copy; r.engines[kCopy] = 1;
    return r;
}
uint32_t close(bsxe_busy_window &w, uint64_t now, const bsxe_busy_reading &r) { return bsxe_busy_window_close(&w, now, &r); }

void readingTotal() {
    bsxe_busy_reading r = {};
    for (unsigned c = 0; c < BSXE_BUSY_CLASSES; c++) r.ns[c] = (c + 1) * 1000;
    CHECK_EQ(bsxe_busy_reading_total(&r), 21000u);   // every class, whatever its engine count
}

void window() {
    const uint64_t s = 1000000000;
    bsxe_busy_window w = {};
    // the first reading has no interval: 0, and it is due at once
    CHECK(bsxe_busy_window_due(&w, 5 * s));
    CHECK_EQ(close(w, 5 * s, device(40 * s)), 0u);
    CHECK_EQ(w.percent, 0u);
    // readings closer than the minimum window are not due; the last percentage stands
    CHECK(!bsxe_busy_window_due(&w, 5 * s + BSXE_BUSY_MIN_WINDOW_NS - 1));
    CHECK(bsxe_busy_window_due(&w, 5 * s + BSXE_BUSY_MIN_WINDOW_NS));
    // busy over wall, rounded down
    CHECK_EQ(close(w, 6 * s, device(40 * s + s / 2)), 50u);
    CHECK_EQ(close(w, 7 * s, device(40 * s + s / 2)), 0u);              // idle
    CHECK_EQ(close(w, 8 * s, device(41 * s + s / 2 - 1)), 99u);
    CHECK_EQ(close(w, 9 * s, device(41 * s + s / 2 - 1 + s / 100 - 1)), 0u);   // under 1 %
    // a context's time arriving at its switch-out: at most 100
    CHECK_EQ(close(w, 10 * s, device(45 * s)), 100u);
    CHECK_EQ(close(w, 11 * s, device(46 * s)), 100u);
    // A client with 20 s of run time exits: its time is missing from the sum until its queues are destroyed.
    // The dip repeats the last percentage and the window stays open, so the reading after it divides the busy
    // time of both intervals (0.5 s) by both (2 s), and the exited client's 20 s never appear as load.
    CHECK_EQ(close(w, 12 * s, device(26 * s + s / 4)), 100u);
    CHECK_EQ(w.at_ns, 11 * s);
    CHECK_EQ(close(w, 13 * s, device(46 * s + s / 2)), 25u);
    CHECK_EQ(w.at_ns, 13 * s);
    // a dip that outlasts the hold is no client exit: the window restarts at the lower sum with 0
    CHECK_EQ(close(w, 14 * s, device(30 * s)), 25u);
    CHECK_EQ(close(w, 13 * s + BSXE_BUSY_DIP_HOLD_NS - 1, device(30 * s)), 25u);
    CHECK_EQ(close(w, 13 * s + BSXE_BUSY_DIP_HOLD_NS, device(30 * s)), 0u);
    CHECK_EQ(close(w, 24 * s, device(30 * s + s / 4)), 25u);
    // a clock that did not move gives 0 and no division
    CHECK_EQ(close(w, 24 * s, device(31 * s)), 0u);
    CHECK_EQ(w.percent, 0u);
    // a year between two readings: the product busy * 100 still fits
    bsxe_busy_window y = {};
    const uint64_t year = 365 * 86400 * s;
    close(y, s, device(0, 0));
    CHECK_EQ(close(y, s + year, device(year / 3, year)), 50u);
}

// The engine classes are separate: the result is the busiest class's share of its own engines' time.
void classes() {
    const uint64_t s = 1000000000;
    bsxe_busy_window w = {};
    close(w, s, device(0));
    // compositing at 60 % beside one of two decoders at 100 % (50 % of the class): 60, not 100 and not 160
    CHECK_EQ(close(w, 2 * s, device(6 * s / 10, s)), 60u);
    // both decoders busy, render idle: the class is full
    CHECK_EQ(close(w, 3 * s, device(6 * s / 10, 3 * s)), 100u);
    // one decoder at 30 %: 15 % of the class's two engines
    CHECK_EQ(close(w, 4 * s, device(6 * s / 10, 3 * s + 3 * s / 10)), 15u);
    // a copy beside the renderer: the larger of the two
    CHECK_EQ(close(w, 5 * s, device(6 * s / 10 + s / 5, 3 * s + 3 * s / 10, 7 * s / 10)), 70u);
    // a two-engine class can take two seconds of run time per second before it clamps
    CHECK_EQ(close(w, 6 * s, device(8 * s / 10, 3 * s + 3 * s / 10 + 3 * s / 2, 7 * s / 10)), 75u);
    // a dip in one class (its client exited) holds the window although another class advanced
    const bsxe_busy_reading before = device(8 * s / 10, 3 * s + 3 * s / 10 + 3 * s / 2, 7 * s / 10);
    bsxe_busy_reading dip = before;
    dip.ns[kDecode] -= 2 * s; dip.ns[kRender] += s / 2;
    CHECK_EQ(close(w, 7 * s, dip), 75u);
    CHECK_EQ(w.at_ns, 6 * s);
    bsxe_busy_reading back = before;
    back.ns[kRender] += s;   // 1 s of render over the 2 s both intervals cover
    CHECK_EQ(close(w, 8 * s, back), 50u);
    // run time in a class the device reports no engines for is left out
    bsxe_busy_reading odd = back;
    odd.ns[BSXE_BUSY_CLASSES - 1] = 5 * s;
    CHECK_EQ(close(w, 9 * s, odd), 0u);
}
}  // namespace

int main() {
    ticksToNs();
    readingTotal();
    window();
    classes();
    return finishSuite("uapi-busy");
}
