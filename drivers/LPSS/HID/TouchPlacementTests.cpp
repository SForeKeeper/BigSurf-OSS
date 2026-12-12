// SPDX-License-Identifier: BSD-3-Clause
// #688 the touch pointer lands on the panel whatever display the cursor is on.
#include "TouchPlacement.hpp"
#include "TouchGestures.hpp"
#include "PenWire.hpp"
#include <cassert>
#include <cstdio>
using namespace BigSurfTouchPlacement;

using BigSurfTouchOutput::Event;
using BigSurfTouchOutput::Kind;
// Records where PointerHandoff sends each event, in order.
struct Rec {
    struct Item { char what; Event e; uint32_t v; };
    Item items[64]; unsigned n = 0;
    void helperPointer(const Event &e, uint32_t sequence) { items[n++] = Item{'H', e, sequence}; }
    void kernelPointer(const Event &e) { items[n++] = Item{'P', e, 0}; }
    void kernelOther(const Event &e) { items[n++] = Item{'O', e, 0}; }
    void kernelRelease(uint32_t buttons) { items[n++] = Item{'R', Event{}, buttons}; }
};
static Event pointer(int32_t x, int32_t y, uint32_t buttons) { Event e; e.x = x; e.y = y; e.buttons = buttons; return e; }
static Event scroll(int32_t dy) { Event e; e.kind = Kind::Scroll; e.scrollY = dy; return e; }

static Rect external(double x, double y) { return Rect{x, y, 2560, 1440}; }

// A raw panel contact at (x, y) through the kernel's rotation, the bridge report and the
// helper's conversion; every step it posts is inside the panel at the expected corner.
static void tapAt(const Display *list, size_t count, uint16_t rotation, int32_t x, int32_t y,
                  double wantX, double wantY) {
    BigSurfTouch::rotatePoint(rotation, 32767, x, y);
    const int i = panelIndex(list, count, 0);
    assert(i >= 0 && list[i].builtin);
    const Rect &panel = list[i].bounds;
    // The kernel chose the helper (another display online) after an event that went the
    // kernel way and, scaled by macOS, landed on the external display.
    PointerHandoff route; Rec rec;
    route.submit(pointer(x, y, 0), false, 0, rec);
    assert(rec.n == 1 && rec.items[0].what == 'P');
    PointerPoster poster;
    Step steps[5];
    const uint32_t buttons[] = {0, 1, 0};
    unsigned posted = 0;
    for (uint32_t b : buttons) {
        const unsigned before = rec.n;
        route.submit(pointer(x, y, b), helperRoute(list, count), 10, rec);
        assert(rec.n == before + 1 && rec.items[before].what == 'H');
        const auto &sent = rec.items[before];
        uint8_t wire[BigSurfPen::reportSize];
        BigSurfPen::TouchPointer t; t.x = sent.e.x; t.y = sent.e.y; t.buttons = sent.e.buttons;
        BigSurfPen::encodePointer(wire, t, sent.v);
        BigSurfPen::TouchPointer got; uint32_t seq = 0;
        assert(BigSurfPen::decodePointer(wire, sizeof(wire), got, seq) && seq == sent.v);
        route.ack(seq, 11, rec);
        const Point p = toGlobal(panel, got.x, got.y, 32767);
        const unsigned n = poster.accept(got.buttons, p, 1000, 500000000, steps);
        posted += n;
        assert(inside(panel, p));
        for (size_t j = 0; j < count; ++j) if (int(j) != i) assert(!inside(list[j].bounds, p));
        assert(p.x == wantX && p.y == wantY);
    }
    assert(posted == 3);
}

static void corners(const Display *list, size_t count, uint16_t rotation) {
    const int i = panelIndex(list, count, 0);
    const Rect &b = list[i].bounds;
    const double l = b.x, t = b.y, r = b.x + b.width - 1, bo = b.y + b.height - 1;
    if (rotation == 0) {
        tapAt(list, count, 0, 0, 0, l, t);
        tapAt(list, count, 0, 32767, 0, r, t);
        tapAt(list, count, 0, 0, 32767, l, bo);
        tapAt(list, count, 0, 32767, 32767, r, bo);
    } else { // 90: the screen's top-left is the panel's top-right
        tapAt(list, count, 90, 32767, 0, l, t);
        tapAt(list, count, 90, 32767, 32767, r, t);
        tapAt(list, count, 90, 0, 0, l, bo);
        tapAt(list, count, 90, 0, 32767, r, bo);
    }
}

int main() {
    // External to the left, the panel main.
    const Display left[] = {{1, true, {0, 0, 1440, 960}}, {2, false, external(-2560, -300)}};
    corners(left, 2, 0);
    // External to the right and main: the panel has a negative origin.
    const Display right[] = {{2, false, external(0, 0)}, {1, true, {-1440, 240, 1440, 960}}};
    corners(right, 2, 0);
    // External above.
    const Display above[] = {{1, true, {0, 0, 1440, 960}}, {2, false, external(-560, -1440)}};
    corners(above, 2, 0);
    // Panel rotated 90 (portrait bounds), external to the right.
    const Display turned[] = {{2, false, external(960, 0)}, {1, true, {0, 0, 960, 1440}}};
    corners(turned, 2, 90);

    // Routing: the helper takes the pointer only with another display beside the panel.
    const Display alone[] = {{1, true, {0, 0, 1440, 960}}};
    const Display lid[] = {{2, false, external(0, 0)}};
    assert(!helperRoute(alone, 1) && !helperRoute(lid, 1) && helperRoute(left, 2) && !helperRoute(left, 0));
    assert(panelIndex(right, 2, 0) == 1 && panelIndex(lid, 1, 0) == 0 && panelIndex(right, 2, 2) == 0);
    assert(panelIndex(right, 2, 9) == -1 && panelIndex(right, 0, 0) == -1);
    // A route change mid-press waits for all-up.
    {
        PointerHandoff h; Rec r;
        h.submit(pointer(1, 1, 1), true, 0, r); h.ack(1, 0, r);
        h.submit(pointer(2, 2, 1), true, 0, r); h.ack(2, 0, r);
        assert(r.n == 2 && r.items[1].what == 'H' && h.helper);
        h.submit(pointer(2, 2, 0), true, 0, r); h.ack(3, 0, r);
        h.submit(pointer(3, 3, 2), false, 0, r);                       // helper stopped asking at all-up
        assert(r.n == 4 && r.items[3].what == 'P' && !h.helper);
        h.submit(pointer(3, 3, 2), true, 0, r);                        // asks again mid-press: stays kernel
        assert(r.items[4].what == 'P' && !h.helper);
    }
    // Helper gone with a button held: one kernel release, the rest of the press dropped, route kernel.
    {
        PointerHandoff h; Rec r; BigSurfTouchOutput::Ledger output;
        auto send = [&](const Event &event, bool ready, uint64_t time) {
            BigSurfTouchOutput::Batch batch; assert(output.accept(event, batch));
            for (unsigned i = 0; i < batch.count; ++i) h.submit(batch.events[i], ready, time, r);
        };
        const auto initial = h.state(output);
        assert(initial.outputNeutral && !initial.buttons && !initial.pending && !initial.queued &&
            !initial.fallbacks && !initial.draining && !initial.helper);
        send(pointer(5, 5, 0), true, 0); h.ack(1, 0, r);
        send(pointer(5, 5, 1), true, 0); h.ack(2, 0, r);
        const auto held = h.state(output);
        assert(held.buttons == 1 && held.helper && !held.pending && !held.outputNeutral && !(held == initial));
        assert(h.waiting());
        h.poll(false, 10, r);                                          // bridge closed
        assert(r.n == 3 && r.items[2].what == 'R' && r.items[2].v == 1 && !h.helper && h.fallbacks == 1);
        const auto failed = h.state(output);
        assert(!failed.buttons && !failed.pending && !failed.queued && !failed.helper &&
            failed.fallbacks == 1 && failed.draining && !failed.outputNeutral);
        h.poll(false, 20, r); assert(r.n == 3 && h.state(output) == failed); // once
        send(pointer(6, 6, 1), false, 30);                            // drag and lift of that press
        assert(h.state(output) == failed);
        send(pointer(6, 6, 0), false, 40);
        const auto lifted = h.state(output);
        assert(r.n == 3 && lifted.outputNeutral && !lifted.draining && !lifted.buttons &&
            !lifted.pending && !lifted.queued && lifted.fallbacks == 1);
        send(pointer(7, 7, 0), false, 50);                            // next sequence: the kernel's
        assert(r.n == 4 && r.items[3].what == 'P' && !h.waiting() && h.state(output) == lifted);
    }
    // An unacknowledged report: falls back after ackTimeoutNs, not before.
    {
        PointerHandoff h; Rec r; BigSurfTouchOutput::Ledger output; const uint64_t t0 = 1000;
        BigSurfTouchOutput::Batch batch; assert(output.accept(pointer(5, 5, 1), batch));
        h.submit(batch.events[0], true, t0, r);
        auto pending = h.state(output);
        assert(pending.pending == 1 && pending.buttons == 1 && pending.helper && !pending.outputNeutral);
        h.poll(true, t0 + PointerHandoff::ackTimeoutNs, r);
        assert(r.n == 1 && h.state(output) == pending);
        h.poll(true, t0 + PointerHandoff::ackTimeoutNs + 1, r);
        assert(r.n == 2 && r.items[1].what == 'R' && r.items[1].v == 1 && !h.helper && h.fallbacks == 1);
        const auto failed = h.state(output);
        assert(!failed.pending && !failed.buttons && !failed.queued && failed.draining && !failed.outputNeutral);
        h.ack(1, t0 + 2 * PointerHandoff::ackTimeoutNs, r);
        assert(r.n == 2 && h.state(output) == failed);                 // late ack changes nothing
        batch = output.cancel();
        for (unsigned i = 0; i < batch.count; ++i) h.submit(batch.events[i], false, t0 + 3 * PointerHandoff::ackTimeoutNs, r);
        assert(h.state(output).outputNeutral && !h.state(output).draining && r.n == 2);
    }
    // A press arriving after the helper went away releases first.
    {
        PointerHandoff h; Rec r;
        h.submit(pointer(5, 5, 2), true, 0, r); h.ack(1, 0, r);
        h.submit(pointer(9, 9, 2), false, 5, r);
        assert(r.n == 2 && r.items[1].what == 'R' && r.items[1].v == 2 && !h.helper);
    }
    // Ordering: a gesture's scroll waits for the helper to acknowledge its anchor move.
    {
        PointerHandoff h; Rec r; BigSurfTouchOutput::Ledger output;
        h.submit(pointer(4, 4, 0), true, 0, r);                        // anchor
        h.submit(scroll(10), true, 0, r); h.submit(scroll(20), true, 0, r);
        assert(r.n == 1 && r.items[0].what == 'H' && h.heldCount == 2);
        assert(h.state(output).pending == 1 && h.state(output).queued == 2);
        h.ack(1, 1, r);
        assert(r.n == 3 && r.items[1].what == 'O' && r.items[1].e.scrollY == 10 && r.items[2].e.scrollY == 20);
        assert(!h.state(output).pending && !h.state(output).queued);
        h.submit(scroll(30), true, 2, r); assert(r.n == 4 && r.items[3].what == 'O');   // nothing owed
        // pointer, scroll, pointer, scroll: each scroll after its own anchor's ack, in order.
        h.submit(pointer(5, 5, 0), true, 3, r); h.submit(scroll(40), true, 3, r);
        h.submit(pointer(6, 6, 0), true, 3, r); h.submit(scroll(50), true, 3, r);
        assert(r.n == 5 && r.items[4].what == 'H' && r.items[4].v == 2);
        h.ack(2, 4, r);
        assert(r.n == 7 && r.items[5].what == 'O' && r.items[5].e.scrollY == 40 && r.items[6].what == 'H' && r.items[6].v == 3);
        h.ack(3, 5, r);
        assert(r.n == 8 && r.items[7].what == 'O' && r.items[7].e.scrollY == 50 && h.heldCount == 0 && !h.waiting());
        assert(!h.state(output).pending && !h.state(output).queued);
        // An ack for a report never sent is ignored.
        h.submit(pointer(7, 7, 0), true, 6, r); h.submit(scroll(60), true, 6, r);
        const auto pending = h.state(output);
        h.ack(9, 7, r); assert(r.n == 9 && h.heldCount == 1 && h.state(output) == pending);
        // The helper goes away before acknowledging: the held scroll goes out through the kernel.
        h.poll(false, 8, r);
        assert(r.n == 10 && r.items[9].what == 'O' && r.items[9].e.scrollY == 60 && h.fallbacks == 1 && !h.helper);
        const auto failed = h.state(output);
        assert(!failed.pending && !failed.queued && !failed.buttons && !failed.draining && failed.fallbacks == 1);
    }

    // Clicks: a second tap at the snapped point within the interval is a double click.
    PointerPoster p; Step s[5];
    const Point a{100, 100}, far{300, 300};
    assert(p.accept(0, a, 0, 500, s) == 1 && s[0].kind == Mouse::Moved);
    assert(p.accept(1, a, 10, 500, s) == 1 && s[0].kind == Mouse::LeftDown && s[0].clicks == 1);
    assert(p.accept(0, a, 20, 500, s) == 1 && s[0].kind == Mouse::LeftUp && s[0].clicks == 1);
    assert(p.accept(1, a, 200, 500, s) == 1 && s[0].clicks == 2);
    assert(p.accept(0, a, 210, 500, s) == 1 && s[0].kind == Mouse::LeftUp && s[0].clicks == 2);
    assert(p.accept(1, a, 900, 500, s) == 1 && s[0].clicks == 1);                     // too late
    assert(p.accept(0, a, 910, 500, s) == 1);
    assert(p.accept(1, far, 950, 500, s) == 1 && s[0].clicks == 1);                    // elsewhere
    assert(p.accept(1, a, 960, 500, s) == 1 && s[0].kind == Mouse::LeftDragged && s[0].clicks == 0);
    assert(p.accept(0, a, 970, 500, s) == 1 && s[0].kind == Mouse::LeftUp);
    // Secondary click (hold, two-finger tap), then a release with a button held.
    assert(p.accept(2, a, 2000, 500, s) == 1 && s[0].kind == Mouse::RightDown && s[0].clicks == 1);
    assert(p.accept(2, far, 2010, 500, s) == 1 && s[0].kind == Mouse::RightDragged);
    assert(p.release(s) == 1 && s[0].kind == Mouse::RightUp && p.buttons == 0 && p.release(s) == 0);

    // Wire: report 2 and 3 reject what the kernel never writes; bytes 12..15 carry displayID (#814).
    uint8_t w[BigSurfPen::reportSize]; BigSurfPen::TouchPointer t; uint32_t seq; bool helper = false;
    t.x = 32767; t.y = 0; t.buttons = 2; t.displayID = 0; BigSurfPen::encodePointer(w, t, 1);
    assert(w[12] == 0 && w[13] == 0 && w[14] == 0 && w[15] == 0);
    assert(BigSurfPen::decodePointer(w, sizeof(w), t, seq) && t.x == 32767 && t.buttons == 2 && t.displayID == 0);
    t.displayID = 0xa1b2c3d4u; BigSurfPen::encodePointer(w, t, 9);
    assert(w[12] == 0xd4 && w[13] == 0xc3 && w[14] == 0xb2 && w[15] == 0xa1);
    BigSurfPen::TouchPointer decoded{};
    assert(BigSurfPen::decodePointer(w, sizeof(w), decoded, seq) && seq == 9 && decoded.displayID == 0xa1b2c3d4u);
    w[16] = 1; assert(!BigSurfPen::decodePointer(w, sizeof(w), decoded, seq));
    BigSurfPen::encodePointer(w, t, 1); w[9] = 0x80; assert(!BigSurfPen::decodePointer(w, sizeof(w), t, seq));
    BigSurfPen::encodePointer(w, t, 1); w[2] = 4; assert(!BigSurfPen::decodePointer(w, sizeof(w), t, seq));
    uint32_t ack = 0;
    BigSurfPen::encodeRoute(w, true, 77); assert(BigSurfPen::decodeRoute(w, sizeof(w), helper, ack) && helper && ack == 77);
    assert(!BigSurfPen::decodeRoute(w, sizeof(w) - 1, helper, ack));
    w[9] = 1; assert(!BigSurfPen::decodeRoute(w, sizeof(w), helper, ack));
    BigSurfPen::encodeRoute(w, false); w[0] = 2; assert(!BigSurfPen::decodeRoute(w, sizeof(w), helper, ack));

    // #814 boundDisplayIndex: exact non-zero online display match, never falling back to panel or main.
    const Display emptyBounds[] = {{7, false, {0, 0, 0, 1080}}};
    assert(boundDisplayIndex(right, 2, 0) == -1 && boundDisplayIndex(right, 2, 99) == -1);
    assert(boundDisplayIndex(right, 2, 1) == 1 && boundDisplayIndex(right, 2, 2) == 0);
    assert(boundDisplayIndex(emptyBounds, 1, 7) == -1);

    // #814 PointerHandoff with requireHelper: drops and counts without helper or on timeout,
    // keeping fallbacks == 0 and never dispatching kernel pointer or kernel release events.
    {
        PointerHandoff h; h.requireHelper = true; Rec r; BigSurfTouchOutput::Ledger output;
        auto send = [&](const Event &event, bool ready, uint64_t time) {
            BigSurfTouchOutput::Batch batch; assert(output.accept(event, batch));
            for (unsigned i = 0; i < batch.count; ++i) h.submit(batch.events[i], ready, time, r);
        };
        // No helper: tap drops all 3 pointer events with zero kernel dispatches and fallbacks == 0.
        send(pointer(100, 200, 0), false, 10);
        send(pointer(100, 200, 1), false, 20);
        assert(!h.state(output).outputNeutral && h.dropped == 2 && h.fallbacks == 0 && r.n == 0);
        send(pointer(100, 200, 0), false, 30);
        assert(h.state(output).outputNeutral && h.dropped == 3 && h.fallbacks == 0 && r.n == 0 && !h.helper);

        // Helper connects via report 3: route becomes helper immediately while idle.
        h.routeChanged(true);
        assert(h.helper && h.state(output).helper);

        // Unacknowledged press times out after 100 ms: drops without kernel release, fallbacks stays 0.
        const uint64_t t0 = 1000;
        send(pointer(300, 400, 1), true, t0);
        assert(r.n == 1 && r.items[0].what == 'H' && h.state(output).pending == 1);
        h.poll(true, t0 + PointerHandoff::ackTimeoutNs + 1, r);
        assert(r.n == 1 && !h.helper && h.fallbacks == 0 && h.dropped == 4 && h.draining);
        send(pointer(350, 400, 1), true, t0 + 2 * PointerHandoff::ackTimeoutNs);
        send(pointer(350, 400, 0), true, t0 + 3 * PointerHandoff::ackTimeoutNs);
        assert(r.n == 1 && !h.draining && h.dropped == 6 && h.fallbacks == 0 && h.state(output).outputNeutral);

        // Next tap with healthy helper succeeds cleanly.
        send(pointer(500, 600, 1), true, t0 + 4 * PointerHandoff::ackTimeoutNs);
        h.ack(1, t0 + 4 * PointerHandoff::ackTimeoutNs + 1, r);
        send(pointer(500, 600, 0), true, t0 + 4 * PointerHandoff::ackTimeoutNs + 2);
        h.ack(2, t0 + 4 * PointerHandoff::ackTimeoutNs + 3, r);
        assert(r.n == 3 && r.items[1].what == 'H' && r.items[2].what == 'H' && h.helper && h.fallbacks == 0 && h.dropped == 6);
    }

    std::puts("PASS touch placement: panel corners in global bounds with the external display left, right, above and the panel at 90, helper route, bound-display lookup and helper-only drop without fallback, fallback on helper loss or a 100 ms silence with one kernel release, scroll held until its anchor is acknowledged, click counts, wire");
}
