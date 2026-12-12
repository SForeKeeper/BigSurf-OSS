#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/CoverLifecycle.hpp"
#include <cassert>
#include <cstdio>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <string>
#include <vector>
int main() {
    BigSurfSAM::CoverEpoch state;
    auto initial = state.snapshot();
    assert(!state.accepts(initial, true, false)); // Boot unplugged.
    assert(!state.accepts(initial, false, true)); // Timeout is not attachment.
    assert(state.accepts(initial, true, true));
    state.invalidate(); // Detach while descriptor request sleeps.
    assert(!state.accepts(initial, true, true));
    auto detached = state.snapshot();
    state.invalidate(); // Reattach before detach worker executes.
    assert(!state.accepts(detached, true, true));
    auto reattached = state.snapshot();
    assert(state.accepts(reattached, true, true));
    state.invalidate(); // Power loss invalidates pre-suspend descriptors.
    assert(!state.accepts(reattached, true, true));
    auto resumed = state.snapshot();
    assert(!state.accepts(resumed, false, true));
    assert(!state.accepts(resumed, true, false));
    assert(state.accepts(resumed, true, true));
    // Independent fixture: UART/SAM transient failure twice, then successful
    // handshake. Only the successful handshake may query/publish live state.
    BigSurfSAM::ResumeRecovery recovery;
    bool suspended = true;
    unsigned attempts = 0, queries = 0;
    const bool replies[] = {false, false, true};
    auto restore = [&]() { assert(attempts < 3); return replies[attempts++]; };
    auto query = [&]() { ++queries; };
    assert(!recovery.recover(suspended, []() { return true; }, restore, query));
    assert(suspended && attempts == 1 && queries == 0 && recovery.retryDelayMs() == 1000);
    assert(!recovery.recover(suspended, []() { return true; }, restore, query));
    assert(suspended && attempts == 2 && queries == 0 && recovery.retryDelayMs() == 2000);
    assert(recovery.recover(suspended, []() { return true; }, restore, query));
    assert(!suspended && attempts == 3 && queries == 1 && recovery.retryDelayMs() == 1000);
    assert(!recovery.recover(suspended, []() { return true; }, restore, query)); // No duplicate restore.
    suspended = true;
    recovery.requestPower(false); // Local off / stop cancels pending recovery.
    assert(!recovery.recover(suspended, []() { return true; }, restore, query));
    assert(attempts == 3 && queries == 1);
    recovery.requestPower(true);
    for (unsigned index = 0; index < 12; ++index) {
        assert(!recovery.recover(suspended, []() { return true; }, []() { return false; }, query));
        assert(queries == 1 && suspended);
        const unsigned expected[] = {1000, 2000, 4000, 8000, 16000};
        assert(recovery.retryDelayMs() == expected[index < 5 ? index : 4]);
    }
    recovery.requestPower(false);
    assert(!recovery.recover(suspended, []() { return true; }, []() { assert(false); return true; }, query));
    recovery.requestPower(true);
    assert(recovery.recover(suspended, []() { return true; }, []() { return true; }, query));
    assert(!suspended && queries == 2);
    // Force an on caller to arrive after SAM-off, before UART-off. The shared
    // production transaction must keep that caller outside both off steps.
    std::mutex lifecycleMutex, barrierMutex;
    std::condition_variable barrier;
    bool samOffReached = false, onArrived = false;
    bool uartOn = true, samOn = true;
    std::vector<unsigned> transitions;
    auto lock = [&]() { lifecycleMutex.lock(); };
    auto unlock = [&]() { lifecycleMutex.unlock(); };
    std::thread off([&]() {
        BigSurfSAM::serializedLifecycle(lock, unlock, [&]() {
            samOn = false; transitions.push_back(1);
            std::unique_lock<std::mutex> wait(barrierMutex);
            samOffReached = true; barrier.notify_all();
            barrier.wait(wait, [&]() { return onArrived; });
            // The contender has reached the mutex. It cannot power SAM back on
            // before this transaction completes the final UART-off step.
            assert(!samOn && uartOn);
            uartOn = false; transitions.push_back(2);
            return 0;
        });
    });
    std::thread on([&]() {
        {
            std::unique_lock<std::mutex> wait(barrierMutex);
            barrier.wait(wait, [&]() { return samOffReached; });
            onArrived = true; barrier.notify_all();
        }
        BigSurfSAM::serializedLifecycle(lock, unlock, [&]() {
            assert(!samOn && !uartOn);
            uartOn = true; transitions.push_back(3);
            samOn = true; transitions.push_back(4);
            return 0;
        });
    });
    off.join(); on.join();
    assert(samOn && uartOn);
    assert((transitions == std::vector<unsigned>{1, 2, 3, 4}));
    // KIP/POS cover posture states (surface_aggregator_tabletsw.c):
    // 0x01 Disconnected, 0x02 Closed, 0x03 Laptop, 0x04 FoldedCanvas,
    // 0x05 FoldedBack, 0x06 Book.
    assert(std::string(BigSurfSAM::coverPostureName(0x01)) == "disconnected");
    assert(std::string(BigSurfSAM::coverPostureName(0x02)) == "closed");
    assert(std::string(BigSurfSAM::coverPostureName(0x03)) == "laptop");
    assert(std::string(BigSurfSAM::coverPostureName(0x04)) == "folded-canvas");
    assert(std::string(BigSurfSAM::coverPostureName(0x05)) == "folded-back");
    assert(std::string(BigSurfSAM::coverPostureName(0x06)) == "book");
    assert(std::string(BigSurfSAM::coverPostureName(0x99)) == "unknown");
    assert(BigSurfSAM::coverPostureTabletMode(0x01));
    assert(!BigSurfSAM::coverPostureTabletMode(0x02));
    assert(!BigSurfSAM::coverPostureTabletMode(0x03));
    assert(BigSurfSAM::coverPostureTabletMode(0x04));
    assert(BigSurfSAM::coverPostureTabletMode(0x05));
    assert(BigSurfSAM::coverPostureTabletMode(0x06));
    assert(BigSurfSAM::coverPostureTabletMode(0x99));
    assert(!BigSurfSAM::coverPostureFolded(0x01));
    assert(!BigSurfSAM::coverPostureFolded(0x02));
    assert(!BigSurfSAM::coverPostureFolded(0x03));
    assert(BigSurfSAM::coverPostureFolded(0x04));
    assert(BigSurfSAM::coverPostureFolded(0x05));
    assert(BigSurfSAM::coverPostureFolded(0x06));
    assert(!BigSurfSAM::coverPostureFolded(0x99));
    std::puts("KIP lifecycle: unplugged, timeout, detach-during-query, quick reattach, suspend invalidation, posture states passed");
}
