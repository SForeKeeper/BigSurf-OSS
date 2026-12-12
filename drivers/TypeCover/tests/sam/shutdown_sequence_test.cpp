// #635 stage A: Linux ssam_serial_hub_shutdown order and the hub's bound.
#include "../../BigSurface/BigSurface/BigSurface/SurfaceSerialHub/SamLifecycle.hpp"
#include <cassert>
#include <cstdio>
#include <string>

using namespace BigSurfSAM;
static const uint64_t ms = 1000000ULL;
static const uint64_t kRequestWorst = 6000 * ms; // SSH_REQUEST_DEADLINE

// A link where each request takes `cost` and admission follows the hub's
// requestFitsSuspend with the shutdown deadline.
struct Link {
    uint64_t now {0}, deadline {0}, cost {0};
    unsigned sent {0};
    int request() {
        if (!requestFits(deadline, now, kRequestWorst)) return -1; // aborted
        ++sent;
        now += cost;
        return cost >= kRequestWorst ? -2 : 0;                 // timeout or ok
    }
};

int main() {
    // Order: events, display-off, D0-exit; an error never skips a later step.
    std::string order;
    auto sequence = runShutdownSequence<int>(
        [&]() { order += "E"; return -2; },
        [&]() { order += "D"; return -2; },
        [&]() { order += "0"; return 0; });
    assert(order == "ED0" && sequence.events == -2 && sequence.display == -2 && sequence.d0 == 0);

    // A healthy link: every registered event (keyboard, touchpad, pen stash,
    // pairing, battery, KIP) is disabled, then both notifications go out.
    Link healthy;
    healthy.cost = 20 * ms;
    healthy.deadline = uint64_t(kShutdownProtocolBudgetMs) * ms;
    auto good = runShutdownSequence<int>(
        [&]() { int r = 0; for (int i = 0; i < 6; ++i) if (int s = healthy.request()) r = s; return r; },
        [&]() { return healthy.request(); },
        [&]() { return healthy.request(); });
    assert(good.events == 0 && good.display == 0 && good.d0 == 0 && healthy.sent == 8);

    // A dead link: each request times out after its full worst case. The
    // deadline admits three, so shutdown waits at most 18 s; the rest abort.
    Link dead;
    dead.cost = kRequestWorst;
    dead.deadline = uint64_t(kShutdownProtocolBudgetMs) * ms;
    auto bad = runShutdownSequence<int>(
        [&]() { int r = 0; for (int i = 0; i < 6; ++i) if (int s = dead.request()) r = s; return r; },
        [&]() { return dead.request(); },
        [&]() { return dead.request(); });
    assert(dead.sent == 3 && dead.now <= uint64_t(kShutdownProtocolBudgetMs) * ms);
    assert(bad.display == -1 && bad.d0 == -1);
    // Within Linux's own window for one request: ssam_retry's three attempts.
    assert(kShutdownProtocolBudgetMs <= 3 * 6000);

    std::puts("shutdown_sequence_test: pass");
    return 0;
}
