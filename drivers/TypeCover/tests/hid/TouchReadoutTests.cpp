// #403/#603: the Flex touchpad's new-contact and silence readout.
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/TouchReadout.hpp"
#include <cassert>
#include <cstdio>

using TypeCover::TouchFrame;
using TypeCover::TouchReadout;

static TouchFrame frame(uint64_t ms, uint8_t touching, uint16_t bits, uint16_t scan, uint8_t buttons = 0) {
    TouchFrame f = {};
    f.ms = ms;
    f.touching = touching;
    f.bits = bits;
    f.scan = scan;
    f.buttons = buttons;
    return f;
}

int main() {
    TouchReadout r;
    // A finger moves, lifts (the lift report keeps the contact, tip off),
    // and touches again 800 ms later: a down after a silence after a lift.
    TouchReadout::Result x = r.onFrame(frame(1000, 1, 1100, 10));
    assert(x.touchEvent && r.downs == 1 && r.touchCount() == 1 && r.touch(0).delay_ms == 0);
    r.onFrame(frame(1008, 1, 1100, 90));
    x = r.onFrame(frame(1016, 0, 100, 170));
    assert(!x.touchEvent && !x.silenceEvent);
    r.noteOtherReport();
    x = r.onFrame(frame(1816, 1, 1100, 0));
    assert(x.touchEvent && x.silenceEvent && r.downs == 2 && r.silencesAfterLift == 1 && r.silencesInContact == 0);
    assert(r.silenceCount() == 1 && r.silence(0).delay_ms == 800 && r.silence(0).before.bits == 100 &&
           r.silence(0).after.scan == 0 && r.silence(0).other_reports == 1);
    assert(r.touch(1).kind == TouchReadout::kDown && r.touch(1).delay_ms == 800 && r.touch(1).next_ms == 0);
    x = r.onFrame(frame(1824, 1, 1100, 80));
    assert(x.nextFilled && !x.newContactStall && r.touch(1).next_ms == 8 && r.touch(1).other_reports == 1);
    // A second finger lands with the button down, and the next frame
    // comes 3 s later: an add, a new-contact stall, a silence in contact.
    x = r.onFrame(frame(1832, 2, 1111, 160, 1));
    assert(x.touchEvent && r.adds == 1 && r.touch(2).kind == TouchReadout::kAdd && r.touch(2).after.buttons == 1);
    x = r.onFrame(frame(4832, 2, 1111, 240, 1));
    assert(x.newContactStall && x.silenceEvent && r.newContactStalls == 1 && r.silencesInContact == 1 &&
           r.touch(2).next_ms == 3000 && r.maxSilenceMS == 3000 && r.silence(1).before.touching == 2);
    // The same count again is no event; a drop to one finger is no event.
    x = r.onFrame(frame(4840, 1, 1100, 320));
    assert(!x.touchEvent && !x.silenceEvent && r.touchCount() == 3);
    // Idle of 30 s or more is not a silence; the touch after it is a down.
    r.onFrame(frame(4848, 0, 100, 400));
    x = r.onFrame(frame(40000, 1, 1100, 0));
    assert(x.touchEvent && !x.silenceEvent && r.silences == 2 && r.touch(3).delay_ms == 40000 - 4848);
    // The ring keeps the last 16, oldest first (the first loop frame continues
    // the touch at 40000, so 19 downs).
    for (uint64_t i = 0; i < 20; i++) {
        r.onFrame(frame(50000 + i * 20, 1, 1100, 0));
        r.onFrame(frame(50010 + i * 20, 0, 100, 0));
    }
    assert(r.touchCount() == TouchReadout::kTouchRing && r.touch(0).ms == 50000 + 4 * 20 &&
           r.touch(15).ms == 50000 + 19 * 20 && r.downs == 3 + 19);
    std::puts("TouchReadoutTests: pass");
    return 0;
}
