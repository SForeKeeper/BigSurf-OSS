// SPDX-License-Identifier: BSD-3-Clause
#include "TouchOutput.hpp"
#include "ContactOwnership.hpp"
#include <assert.h>
#include <stdio.h>
#include <initializer_list>
using namespace BigSurfTouchOutput;
static Event pointer(uint32_t buttons, int32_t x = 123, int32_t y = 456) {
    Event e; e.buttons = buttons; e.x = x; e.y = y; return e;
}
static Event scroll(Kind kind, Phase phase, int32_t x = 0, int32_t y = 0) {
    Event e; e.kind = kind; e.phase = phase; e.scrollX = x; e.scrollY = y; return e;
}
static void pointerLifecycle() {
    Ledger ledger; Batch out;
    assert(ledger.neutral() && !ledger.cancel().count);
    assert(ledger.accept(pointer(1), out) && out.count == 1 && ledger.buttons() == 1);
    assert(ledger.accept(pointer(1, 600, 700), out));
    out = ledger.cancel();
    assert(out.count == 1 && out.events[0].kind == Kind::Pointer && !out.events[0].buttons);
    assert(out.events[0].x == 600 && out.events[0].y == 700 && ledger.neutral());
    assert(!ledger.cancel().count); // stop/free/repeated loss cannot emit duplicate ups
    for (uint32_t mask = 0; mask <= allowedButtons; ++mask) {
        assert(ledger.accept(pointer(mask, 0, coordinateMax), out));
        assert(ledger.buttons() == mask);
        out = ledger.cancel(); assert(out.count == (mask ? 1u : 0u));
        assert(ledger.neutral());
    }
}
static void scrollLifecycle() {
    Ledger ledger; Batch out;
    for (Kind kind : {Kind::Scroll, Kind::Momentum}) {
        assert(!ledger.accept(scroll(kind, Phase::Changed, 65536, 0), out));
        assert(!ledger.accept(scroll(kind, Phase::Ended), out));
        assert(ledger.accept(scroll(kind, Phase::Began), out)); // zero-delta begin must not disappear
        assert(out.count == 1 && out.events[0].phase == Phase::Began);
        assert(!ledger.accept(scroll(kind, Phase::Began), out));
        assert(!ledger.accept(pointer(1), out)); // no drag/scroll double authority
        assert(!ledger.accept(pointer(0), out)); // positioning waits for phase cleanup too
        assert(!ledger.accept(scroll(kind == Kind::Scroll ? Kind::Momentum : Kind::Scroll, Phase::Began), out));
        assert(ledger.accept(scroll(kind, Phase::Changed, -maximumScrollDelta, maximumScrollDelta), out));
        assert(out.events[0].scrollX == -maximumScrollDelta && out.events[0].scrollY == maximumScrollDelta);
        out = ledger.cancel();
        assert(out.count == 1 && out.events[0].kind == kind && out.events[0].phase == Phase::Cancelled);
        assert(!out.events[0].scrollX && !out.events[0].scrollY && ledger.neutral());
        assert(!ledger.cancel().count);
        assert(ledger.accept(scroll(kind, Phase::Began), out));
        assert(ledger.accept(scroll(kind, Phase::Ended), out) && out.count == 1 && ledger.neutral());
    }
    assert(ledger.accept(pointer(1), out));
    assert(!ledger.accept(scroll(Kind::Scroll, Phase::Began), out));
    assert(ledger.buttons() == 1);
    ledger.cancel();
    assert(ledger.accept(scroll(Kind::Scroll, Phase::Began), out));
    assert(ledger.accept(scroll(Kind::Scroll, Phase::Ended), out));
    assert(ledger.accept(scroll(Kind::Momentum, Phase::Began), out));
    assert(ledger.accept(scroll(Kind::Momentum, Phase::Changed, 1000, -2000), out));
    ledger.cancel(); assert(ledger.accept(pointer(0), out)); // fresh contact interrupts inertia first
}
static void malformedIsAtomic() {
    Ledger ledger; Batch out; out.count = 2; out.events[0].x = 111;
    Event invalid[] = {pointer(8), pointer(1, -1), pointer(1, coordinateMax + 1),
        scroll(Kind::Scroll, Phase::None), scroll(Kind::Scroll, Phase::Began, INT32_MIN),
        scroll(Kind::Scroll, Phase::Began, INT32_MAX), scroll(Kind::Scroll, Phase::Ended, 1)};
    for (const auto &e : invalid) {
        assert(!ledger.accept(e, out));
        assert(ledger.neutral() && out.count == 2 && out.events[0].x == 111);
    }
    auto e = pointer(1); e.kind = Kind(255); assert(!ledger.accept(e, out));
    e = pointer(1); e.phase = Phase::Began; assert(!ledger.accept(e, out));
    e = scroll(Kind::Scroll, Phase::Began); e.x = 1; assert(!ledger.accept(e, out));
    e.x = 0; e.buttons = 1; assert(!ledger.accept(e, out));
    assert(ledger.neutral());
    assert(ledger.accept(scroll(Kind::Scroll, Phase::Began), out));
    e = scroll(Kind::Scroll, Phase::Cancelled, 1);
    assert(!ledger.accept(e, out) && ledger.scrolling()); // malformed end cannot erase held state
    assert(ledger.cancel().count == 1);
}
static void nativeScrollMapping() {
    ScrollDispatch args;
    assert(scrollDispatch(scroll(Kind::Scroll, Phase::Changed, -65536, 2 * 65536), args));
    assert(args.axis1 == 2 * 65536 && args.axis2 == -65536 && args.options == (noAcceleration | phaseChanged));
    assert(scrollDispatch(scroll(Kind::Scroll, Phase::Began), args) && args.options == (noAcceleration | phaseBegan));
    assert(scrollDispatch(scroll(Kind::Scroll, Phase::Ended), args) && args.options == (noAcceleration | phaseEnded));
    assert(scrollDispatch(scroll(Kind::Scroll, Phase::Cancelled), args) && args.options == (noAcceleration | phaseCancelled));
    assert(scrollDispatch(scroll(Kind::Momentum, Phase::Began), args) && args.options == (noAcceleration | momentumStart));
    assert(scrollDispatch(scroll(Kind::Momentum, Phase::Changed, 100, 200), args) && args.options == (noAcceleration | momentumContinue));
    assert(scrollDispatch(scroll(Kind::Momentum, Phase::Ended), args) && args.options == (noAcceleration | momentumEnd));
    assert(scrollDispatch(scroll(Kind::Momentum, Phase::Cancelled), args) && args.options == (noAcceleration | momentumEnd));
    assert(!args.axis1 && !args.axis2);
    assert(!scrollDispatch(pointer(0), args) && args.options == (noAcceleration | momentumEnd));
}
static void ownershipCleanupBarrier() {
    using namespace BigSurfContact;
    Ownership owner; Ledger sink; Batch out;
    auto transport = owner.setTransport(1, true);
    assert(owner.acknowledgeNeutral(transport.outputGeneration));
    Frame f; f.flags = TrueAllUp;
    assert(owner.observe(f).decision == Decision::Accepted);
    Command c; c.operation = Operation::Claim; c.token = {1, 2};
    c.outputGeneration = owner.outputGeneration(); c.observedFrameSequence = f.header.sequence;
    auto acquired = owner.command(9, true, c);
    assert(acquired.decision == Decision::Accepted && acquired.neutralize);
    sink.cancel(); assert(sink.neutral() && owner.acknowledgeNeutral(acquired.outputGeneration));
    c.operation = Operation::ValidateOutput; ++c.header.sequence; c.outputGeneration = acquired.outputGeneration;
    assert(owner.command(9, true, c).decision == Decision::Accepted);
    assert(sink.accept(scroll(BigSurfTouchOutput::Kind::Scroll, Phase::Began), out));
    auto lost = owner.disconnected(9);
    assert(lost.neutralize && !owner.fallbackAllowed());
    out = sink.cancel();
    assert(out.count == 1 && out.events[0].phase == Phase::Cancelled);
    // Integration may acknowledge only after this batch is submitted to the sink.
    assert(sink.neutral() && owner.acknowledgeNeutral(lost.outputGeneration));
    assert(owner.fallbackAllowed());
    ++c.header.sequence;
    assert(owner.command(9, true, c).decision == Decision::Stale);
}
int main() {
    pointerLifecycle(); scrollLifecycle(); malformedIsAtomic(); nativeScrollMapping(); ownershipCleanupBarrier();
    puts("PASS controlled touch output: button masks, bounded phased scroll/momentum, exclusion, idempotent cleanup and ownership barrier; no live delivery claim");
}
