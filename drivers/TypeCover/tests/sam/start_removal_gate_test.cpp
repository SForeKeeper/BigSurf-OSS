// Start/removal handshake between SurfaceHIDDriver::start and the SAM hub's
// removeHIDNub (2026-11-04 panic: a start rollback freed an IOHIDDevice that
// the terminate walk was visiting).
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>

using BigSurfSAM::StartRemovalGate;

int main() {
    {   // No start yet: removal is claimed, and a later start creates nothing.
        StartRemovalGate gate;
        assert(gate.beginRemoval());
        assert(gate.beginRemoval());            // a second pass may remove again
        assert(!gate.beginStart());
        assert(!gate.starting());
    }
    {   // Removal during start is refused; ending the start asks for a pass.
        StartRemovalGate gate;
        assert(gate.beginStart() && gate.starting());
        assert(!gate.beginRemoval());
        assert(!gate.beginRemoval());
        assert(gate.endStart());                // deferred removal -> schedule
        assert(!gate.starting());
        assert(gate.beginRemoval());
        assert(!gate.beginStart());
    }
    {   // A start with no refused removal does not schedule anything.
        StartRemovalGate gate;
        assert(gate.beginStart());
        assert(!gate.endStart());
        assert(gate.beginRemoval());
    }
    {   // A claimed removal does not leave a stale deferral behind.
        StartRemovalGate gate;
        assert(gate.beginRemoval());
        assert(!gate.endStart());
    }
    // Race: removal is never claimed while a start is between begin and end,
    // and every refused removal is followed by a pass request or a claim.
    for (int round = 0; round < 2000; ++round) {
        StartRemovalGate gate;
        std::atomic<bool> inStart {false}, overlap {false}, go {false};
        bool started = false, scheduled = false, claimed = false;
        std::thread starter([&]() {
            while (!go.load()) {}
            if (!gate.beginStart()) return;
            started = true;
            inStart.store(true);
            std::this_thread::yield();
            inStart.store(false);
            scheduled = gate.endStart();
        });
        std::thread remover([&]() {
            while (!go.load()) {}
            for (int attempt = 0; attempt < 4 && !claimed; ++attempt) {
                if (gate.beginRemoval()) {
                    claimed = true;
                    if (inStart.load()) overlap.store(true);
                } else std::this_thread::yield();
            }
        });
        go.store(true);
        starter.join();
        remover.join();
        assert(!overlap.load());
        assert(started || claimed);
        // Refused every time it tried while the start ran: the start's end
        // must have asked for another lifecycle pass.
        if (!claimed) assert(started && scheduled);
        if (!claimed) assert(gate.beginRemoval());
    }
    std::puts("start removal gate ok");
}
