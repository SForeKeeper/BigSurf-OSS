// SPDX-License-Identifier: MIT
// Watchdog policy (defaults, clamp, deadline) and the fire/complete arbiter, driven deterministically.
#include "Harness.hpp"
#include "../../glue/core/Watchdog.hpp"

using namespace bsxe;
using namespace bsxe_test;

namespace {

void policy() {
    const uint32_t want[] = {0, 120, 30, 90, 60, 60, 60, 150, 30};  // 8 = U, per open and close item
    for (int s = 0; s < 9; ++s) CHECK_EQ(watchdogDefaultSeconds(s), want[s]);
    CHECK_EQ(watchdogDefaultSeconds(9), 0u);
    CHECK_EQ(watchdogDefaultSeconds(-1), 0u);
    for (int s = 1; s < 9; ++s) {
        CHECK_EQ(watchdogEffectiveSeconds(s, 0), want[s]);
        CHECK_EQ(watchdogEffectiveSeconds(s, -3), want[s]);
        CHECK_EQ(watchdogEffectiveSeconds(s, 1), 5u);
        CHECK_EQ(watchdogEffectiveSeconds(s, 4), 5u);
        CHECK_EQ(watchdogEffectiveSeconds(s, 5), 5u);
        CHECK_EQ(watchdogEffectiveSeconds(s, 77), 77u);
        CHECK_EQ(watchdogEffectiveSeconds(s, 600), 600u);
        CHECK_EQ(watchdogEffectiveSeconds(s, 601), 600u);
        CHECK_EQ(watchdogEffectiveSeconds(s, INT32_MAX), 600u);
    }
    CHECK(watchdogOverrideValid(0));
    CHECK(watchdogOverrideValid(600));
    CHECK(!watchdogOverrideValid(-1));
    CHECK_EQ(watchdogDeadlineNs(1000, 5), 5000001000ull);
    CHECK_EQ(watchdogDeadlineNs(UINT64_MAX - 10, 1), UINT64_MAX);
    CHECK_EQ(watchdogDeadlineNs(UINT64_MAX - 600000000000ull, 600), UINT64_MAX);
    CHECK_EQ(watchdogDeadlineNs(UINT64_MAX - 600000000001ull, 600), UINT64_MAX - 1);
}

void arbiter() {
    WatchdogArbiter a;
    CHECK_EQ(a.epoch(), 0u);
    CHECK_EQ(a.phase(), 0u);
    CHECK(a.complete(0) == Claim::Stale);
    CHECK(a.fire(0) == Claim::Stale);
    uint64_t e1 = a.arm();
    CHECK_EQ(e1, 1u);
    CHECK_EQ(a.phase(), 1u);
    CHECK(a.complete(e1) == Claim::Won);
    CHECK(a.fire(e1) == Claim::LostToComplete);
    CHECK(a.complete(e1) == Claim::Stale);  // second completion
    uint64_t e2 = a.arm();
    CHECK_EQ(e2, 2u);
    CHECK(a.fire(e1) == Claim::Stale);       // timer of the previous stage
    CHECK(a.fire(e2) == Claim::Won);
    CHECK_EQ(a.phase(), 3u);
    CHECK(a.complete(e2) == Claim::LostToFire);  // cancel after fire does nothing but report lateness
    CHECK(a.fire(e2) == Claim::Stale);
    uint64_t e3 = a.arm();
    CHECK(a.complete(e2) == Claim::Stale);
    CHECK(a.complete(e3) == Claim::Won);
}

// The three orders the X6 worker and timer can take after the lock-free claim.
void machineOrders() {
    {   // completion wins
        Harness h; h.arm(); CHECK_EQ(h.request(1), 0);
        auto w = h.next();
        CHECK(h.end(w, 0, EndKind::Returned) == Claim::Won);
        CHECK(h.fire(w.epoch) == Claim::LostToComplete);
        CHECK_EQ(h.state(), std::string("armed-idle"));
        CHECK_EQ(h.m->result(1), 1);
        CHECK_EQ(h.irqDisabled, 0u);
    }
    {   // timer wins, completion arrives late
        Harness h; h.arm(); CHECK_EQ(h.request(1), 0);
        auto w = h.next();
        h.now = 10000;
        CHECK(h.fire(w.epoch) == Claim::Won);
        h.now = 12000;
        CHECK(h.end(w, 0, EndKind::Returned) == Claim::LostToFire);
        CHECK_EQ(h.state(), std::string("quarantined:1:1000"));
        CHECK(h.m->record(1).late);
        CHECK_EQ(h.m->record(1).lateMs, 12000u);
    }
    {   // timer claimed first, but the late completion takes the lock before watchdogFired runs
        Harness h; h.arm(); CHECK_EQ(h.request(1), 0);
        auto w = h.next();
        CHECK(h.m->arbiter().fire(w.epoch) == Claim::Won);
        CHECK(h.m->arbiter().complete(w.epoch) == Claim::LostToFire);
        Actions a;
        h.m->late(w.epoch, 0, 20, a);
        h.perform(a);
        CHECK(h.next().work == Work::None);  // the stage is still active: nothing new starts
        Actions b;
        CHECK(h.m->watchdogFired(w.epoch, 30, b));
        h.perform(b);
        CHECK_EQ(h.state(), std::string("quarantined:1:1000"));
        CHECK(h.m->record(1).late);
        CHECK_EQ(h.m->result(1), kRcWatchdog);
    }
}

}  // namespace

int main() {
    policy();
    arbiter();
    machineOrders();
    return finishSuite("watchdog");
}
