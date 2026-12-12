#include "../CallbackHandoff.hpp"
#include <assert.h>
#include <stdio.h>
#include <thread>
#include <mutex>
#include <condition_variable>
using BigSurfSAM::CallbackHandoff;
int main() {
    CallbackHandoff early;
    // Attached-before-start PM messages cannot obtain an event-source lease.
    assert(!early.enter() && early.drained());
    assert(early.open());
    assert(early.enter());
    early.close();
    assert(!early.enter() && !early.drained());
    // Cleanup must hold event-source attachment until this admitted signal ends.
    early.leave();
    assert(early.drained() && !early.enter() && !early.open());
    CallbackHandoff failedStart;
    failedStart.close();
    assert(failedStart.drained() && !failedStart.open() && !failedStart.enter());
    // Failed initial registration -> refresh retry overlaps shutdown. The
    // workloop drain must finish its registration before final unsubscribe.
    CallbackHandoff shutdown;
    assert(shutdown.open());
    bool subscribed = false, refreshRunning = false, stopping = false;
    bool permitRegistration = false, shutdownStarted = false;
    std::mutex gate, schedule;
    std::condition_variable changed;
    std::thread refresh([&] {
        std::lock_guard<std::mutex> workloop(gate);
        std::unique_lock<std::mutex> scheduling(schedule);
        refreshRunning = true; changed.notify_all();
        changed.wait(scheduling, [&] { return permitRegistration; });
        subscribed = true; // Retry succeeds while cleanup waits to drain gate.
    });
    {
        std::unique_lock<std::mutex> scheduling(schedule);
        changed.wait(scheduling, [&] { return refreshRunning; });
    }
    std::thread cleanup([&] {
        shutdown.close();
        {
            std::lock_guard<std::mutex> scheduling(schedule);
            shutdownStarted = true; changed.notify_all();
        }
        { std::lock_guard<std::mutex> workloop(gate); stopping = true; }
        // Provider unregistration is outside the private gate and sees final flags.
        assert(subscribed);
        subscribed = false;
    });
    {
        std::unique_lock<std::mutex> scheduling(schedule);
        changed.wait(scheduling, [&] { return shutdownStarted; });
        assert(!shutdown.enter());
        permitRegistration = true; changed.notify_all();
    }
    refresh.join(); cleanup.join();
    assert(stopping && !subscribed && shutdown.drained());
    puts("PASS: early message denial, in-flight signal drain, permanent teardown closure and registration-retry shutdown ordering");
}
