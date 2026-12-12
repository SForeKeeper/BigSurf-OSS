// SAM request admission for HID children (kit104/105: SurfaceHIDDriver start
// failed at keyboard-attach / hid-descriptor with kIOReturnNotReady).
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamLifecycle.hpp"
#include <cassert>
#include <cstdio>

using namespace BigSurfSAM;
enum Status { Success = 0, NotReady = 1, Timeout = 2, IOError = 3, BadArgument = 4 };

// Hub readiness as SurfaceSerialHubDriver keeps it, plus which thread asks.
struct Hub {
    bool clientsReady {true}, awake {true}, stopping {false};
    unsigned served {0}, refused {0};
    Status request(bool lifecycleThread) {
        if (admitRequest(clientsReady, lifecycleThread, awake, stopping) != Admission::Admit) { ++refused; return NotReady; }
        ++served;
        return Success;
    }
};

// A nub publication: nub start fetches the keyboard descriptor on the
// publishing thread, then registerService() starts SurfaceHIDDriver, here
// synchronously inside it on a matching thread (worst case), which fetches
// descriptors for keyboard and touchpad before the publisher returns.
struct Publication {
    bool nubStarted {false}, driverStarted {false};
    unsigned devices {0};
    void run(Hub &hub, bool publisherIsLifecycleThread, unsigned &waits, bool (*onWait)(Hub &)) {
        auto transient = [](Status s) { return s == Timeout || s == IOError; };
        auto wait = [&]() { ++waits; return onWait(hub); };
        nubStarted = retryWithAdmission(NotReady, [&]() { return hub.request(publisherIsLifecycleThread); }, transient, wait) == Success;
        if (!nubStarted) return;
        // registerService(): the driver's start runs before publication completes.
        for (unsigned device = 0; device < 2; ++device) {
            if (retryWithAdmission(NotReady, [&]() { return hub.request(false); }, transient, wait) != Success) return;
            ++devices;
        }
        driverStarted = true;
        devices += 2; // optional pen stash and pairing
    }
};

static bool neverReady(Hub &) { return false; }
static bool restoreDuringWait(Hub &hub) { hub.clientsReady = true; hub.awake = true; return true; }

int main() {
    // Admission table.
    assert(admitRequest(true, false, true, false) == Admission::Admit);
    assert(admitRequest(false, true, true, false) == Admission::Admit);   // lifecycle thread during quiesce
    assert(admitRequest(false, false, true, false) == Admission::Quiesced);
    assert(admitRequest(true, true, false, false) == Admission::Asleep);
    assert(admitRequest(true, true, true, true) == Admission::Stopping);
    assert(waitableAdmission(Admission::Quiesced) && waitableAdmission(Admission::Asleep));
    assert(!waitableAdmission(Admission::Stopping) && !waitableAdmission(Admission::Admit));

    // Boot: hub start() publishes, driver start inside registerService succeeds.
    {
        Hub hub; unsigned waits = 0; Publication p;
        p.run(hub, false, waits, neverReady);
        assert(p.nubStarted && p.driverStarted && p.devices == 4 && waits == 0 && hub.refused == 0);
    }
    // Watchdog/KIP re-probe: publisher is the lifecycle thread, driver start a
    // matching thread. Both are admitted in the ready state.
    {
        Hub hub; unsigned waits = 0; Publication p;
        p.run(hub, true, waits, neverReady);
        assert(p.driverStarted && p.devices == 4 && hub.refused == 0);
    }
    // A PM quiesce overlapping publication: the lifecycle thread may publish,
    // the driver's start waits for admission instead of failing NotReady.
    {
        Hub hub; hub.clientsReady = false; unsigned waits = 0; Publication p;
        p.run(hub, true, waits, restoreDuringWait);
        assert(p.nubStarted && p.driverStarted && p.devices == 4 && waits == 1 && hub.refused == 1);
    }
    // Quiesce that never ends: bounded (two waits), driver start fails cleanly.
    {
        Hub hub; hub.clientsReady = false; unsigned waits = 0; Publication p;
        p.run(hub, true, waits, neverReady);
        assert(p.nubStarted && !p.driverStarted && waits == 1); // wait() refused -> stop
    }
    // Stopping hub: no retry loop.
    {
        Hub hub; hub.stopping = true; unsigned calls = 0;
        Status s = retryWithAdmission(NotReady, [&]() { ++calls; return hub.request(false); },
            [](Status) { return false; }, []() { return false; });
        assert(s == NotReady && calls == 1);
    }
    // Transient transport errors keep ssam_retry's three attempts; admission
    // waits do not consume them, and at most two waits are taken.
    {
        unsigned calls = 0, waits = 0;
        const Status script[] = {NotReady, Timeout, NotReady, IOError, Timeout, Success};
        Status s = retryWithAdmission(NotReady, [&]() { return script[calls++]; },
            [](Status r) { return r == Timeout || r == IOError; }, [&]() { ++waits; return true; });
        assert(s == Timeout && calls == 5 && waits == 2); // third transient ends it
        calls = 0; waits = 0;
        const Status always[] = {NotReady, NotReady, NotReady, NotReady};
        s = retryWithAdmission(NotReady, [&]() { return always[calls++]; },
            [](Status) { return false; }, [&]() { ++waits; return true; });
        assert(s == NotReady && calls == 3 && waits == 2);
        calls = 0;
        s = retryWithAdmission(NotReady, [&]() { ++calls; return BadArgument; },
            [](Status) { return false; }, []() { return true; });
        assert(s == BadArgument && calls == 1);
    }
    std::puts("request admission: driver start inside registerService admitted, quiesce waits, stopping final, retry budget passed");
}
