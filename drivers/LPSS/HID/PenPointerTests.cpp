// SPDX-License-Identifier: BSD-3-Clause
#include "PenPointer.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouch;
int main() {
    PenPointer p; PenDispatch d;
    Pen pen{};
    assert(!p.accept(pen, d));                       // out of range, nothing to send
    pen.range = true; pen.x = 65535; pen.y = 0;
    assert(p.accept(pen, d) && d.inRange && d.buttons == 0 && d.x == 0x10000 && d.y == 0 && !d.invert);
    pen.tip = true; pen.hasPressure = true; pen.pressure = 32768;
    assert(p.accept(pen, d) && d.buttons == 1 && d.pressure > 0x7fff && d.pressure < 0x8002);
    pen.barrel = true;
    assert(p.accept(pen, d) && d.buttons == 2);       // barrel + tip = secondary
    pen.tip = false;
    assert(p.accept(pen, d) && d.buttons == 0);       // barrel while hovering clicks nothing
    pen.barrel = false; pen.eraser = true; pen.tip = true;
    assert(p.accept(pen, d) && d.invert && d.buttons == 1);
    pen.hasPressure = false;
    assert(p.accept(pen, d) && d.pressure == 0x10000); // no pressure field: full contact
    pen.hasTiltX = true; pen.tiltX = -30 * 65536;
    assert(p.accept(pen, d) && d.tiltX == -30 * 65536 && d.tiltY == 0);
    assert(p.release(d) && !d.inRange && d.buttons == 0);
    assert(!p.release(d));                           // idempotent
    // #391 hand-off: the kernel pointer and the helper never both deliver.
    PenHandoff h; Pen hover{}; hover.range = true; hover.x = 1000; hover.y = 1000;
    Pen down = hover; down.tip = true; Pen away{};
    assert(h.route(false, hover) == PenRoute::Kernel);
    assert(h.route(true, hover) == PenRoute::Release && h.handoffs == 1); // helper opens mid-hover
    assert(h.route(true, down) == PenRoute::Helper && h.route(true, hover) == PenRoute::Helper);
    assert(h.route(false, down) == PenRoute::Helper && h.handoffs == 2);   // helper died mid-stroke
    assert(h.route(false, down) == PenRoute::Helper);
    assert(h.route(false, hover) == PenRoute::Kernel);                     // tip up: kernel resumes
    assert(h.route(false, down) == PenRoute::Kernel);
    assert(h.route(true, away) == PenRoute::Release);                      // out of range is released once
    assert(h.route(true, away) == PenRoute::Helper);
    assert(h.route(false, away) == PenRoute::Kernel && !h.kernelInRange);  // nothing held, resumes at once
    std::puts("PASS pen pointer: hover, tip, barrel secondary, eraser invert, pressure/tilt units, idempotent release, helper hand-off");
}
