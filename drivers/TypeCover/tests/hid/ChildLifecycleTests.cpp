#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/ChildLifecycle.hpp"
#include "../../BigSurfaceHIDDriver/BigSurfaceHIDDriver/InputSession.hpp"
#include <cassert>
#include <cstdio>
#include <initializer_list>

int main() {
    struct Child { bool started, attached, inactive; unsigned stops, detaches, reports; };
    auto cleanup = [](Child &child) {
        TypeCover::cleanupChild(child.started, child.attached,
            [&]() { assert(!child.inactive); ++child.stops; },
            [&]() { ++child.detaches; child.attached = false; });
    };
    // Startup rollback: allocated, attached/not started, and fully started.
    Child allocated {false, false, false, 0, 0, 0};
    cleanup(allocated);
    assert(allocated.stops == 0 && allocated.detaches == 0);
    Child failedStart {false, true, false, 0, 0, 0};
    cleanup(failedStart);
    assert(failedStart.stops == 0 && failedStart.detaches == 1);
    Child live {true, true, false, 0, 0, 0};
    cleanup(live);
    assert(live.stops == 1 && live.detaches == 1 && !live.started);

    // Close while children are live, then simulate IOKit's recursive child
    // stop+detach before the parent's cleanup. No late report or repeated stop.
    TypeCover::InputSession session;
    Child keyboard {true, true, false, 0, 0, 0};
    Child touchpad {true, true, false, 0, 0, 0};
    Child penstash {true, true, false, 0, 0, 0};
    session.open();
    auto neutral = [&]() {
        assert(!keyboard.inactive && !touchpad.inactive);
        ++keyboard.reports; ++touchpad.reports;
    };
    session.close(neutral); // Zero-length close notification before terminate.
    session.close(neutral); // Nub may notify keyboard and touchpad separately.
    assert(keyboard.reports == 1 && touchpad.reports == 1);
    for (Child *child : {&keyboard, &touchpad, &penstash}) {
        ++child->stops; ++child->detaches;
        child->attached = false; child->inactive = true;
    }
    session.close(neutral); // Parent stop must not report through stopped HID.
    cleanup(keyboard); cleanup(touchpad); cleanup(penstash);
    assert(keyboard.reports == 1 && touchpad.reports == 1);
    assert(keyboard.stops == 1 && touchpad.stops == 1);
    assert(keyboard.detaches == 1 && touchpad.detaches == 1);
    assert(penstash.stops == 1 && penstash.detaches == 1 && penstash.reports == 0);
    assert(!keyboard.started && !touchpad.started && !session.isOpen());
    cleanup(keyboard); cleanup(touchpad); cleanup(penstash); // Repeated resource cleanup is safe.
    assert(keyboard.stops == 1 && touchpad.stops == 1);
    std::puts("Child lifecycle: startup rollback, pre-terminate close, recursive child removal, repeat cleanup passed");
}
