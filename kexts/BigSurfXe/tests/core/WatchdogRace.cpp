// SPDX-License-Identifier: MIT
// Fire/complete race under ThreadSanitizer: 10^5 rounds, each a fresh StageMachine whose stage completion
// (worker thread) races its watchdog (timer thread). Even rounds end stage 1 by returning; odd rounds end
// stage 2 at gate G2 through StageMachine::gate(). Exactly one side must win every round, and the final state
// must match the winner (a gate that lost parks for good).
#include "../../glue/core/StageMachine.hpp"
#include "Check.hpp"

#include <atomic>
#include <memory>
#include <mutex>
#include <thread>

using namespace bsxe;

namespace {

constexpr unsigned kRounds = 100000;

struct Round {
    std::unique_ptr<LogSequencer> seq;
    std::unique_ptr<StageMachine> m;
    uint64_t epoch = 0;
    bool atGate = false;
    GateOutcome outcome = GateOutcome::Park;
    Claim worker = Claim::Stale, timer = Claim::Stale;
};

std::mutex lock;
Round round_;
std::atomic<unsigned> go{0}, done{0};

void wait(unsigned generation) {
    while (go.load(std::memory_order_acquire) < generation) std::this_thread::yield();
}

void workerSide() {
    for (unsigned g = 1; g <= kRounds; ++g) {
        wait(g);
        Claim c = round_.m->arbiter().complete(round_.epoch);
        {
            std::lock_guard<std::mutex> l(lock);
            Actions a;
            if (round_.atGate) round_.outcome = round_.m->gate(c, round_.epoch, 2, 0, 2, a);
            else if (c == Claim::Won) round_.m->end(round_.epoch, 0, EndKind::Returned, 2, a);
            else if (c == Claim::LostToFire) round_.m->late(round_.epoch, 0, 3, a);
            round_.worker = c;
        }
        done.fetch_add(1, std::memory_order_acq_rel);
    }
}

void timerSide() {
    for (unsigned g = 1; g <= kRounds; ++g) {
        wait(g);
        Claim c = round_.m->arbiter().fire(round_.epoch);
        {
            std::lock_guard<std::mutex> l(lock);
            Actions a;
            if (c == Claim::Won) round_.m->watchdogFired(round_.epoch, 4, a);
            round_.timer = c;
        }
        done.fetch_add(1, std::memory_order_acq_rel);
    }
}

}  // namespace

int main() {
    std::thread w(workerSide), t(timerSide);
    unsigned completeWins = 0, fireWins = 0;
    for (unsigned g = 1; g <= kRounds; ++g) {
        {
            std::lock_guard<std::mutex> l(lock);
            round_.seq.reset(new LogSequencer);
            round_.m.reset(new StageMachine(*round_.seq, nullptr));
            Actions a;
            StageConfig c;
            round_.m->arm(c, nullptr, 0, a);
            a.clear();
            round_.atGate = (g & 1) != 0;
            CHECK_EQ(round_.m->requestStage(round_.atGate ? 2 : 1, 0, a), 0);
            a.clear();
            WorkItem item = round_.m->next(1, a);
            CHECK(item.work == Work::Stage1);
            if (round_.atGate) {
                CHECK(round_.m->arbiter().complete(item.epoch) == Claim::Won);
                a.clear();
                round_.m->end(item.epoch, 0, EndKind::Returned, 1, a);
                a.clear();
                item = round_.m->next(1, a);
                CHECK(item.work == Work::ProbeStart);
            }
            round_.epoch = item.epoch;
        }
        go.store(g, std::memory_order_release);
        while (done.load(std::memory_order_acquire) < 2 * g) std::this_thread::yield();
        std::lock_guard<std::mutex> l(lock);
        const bool workerWon = round_.worker == Claim::Won;
        const bool timerWon = round_.timer == Claim::Won;
        CHECK(workerWon != timerWon);
        const int s = round_.atGate ? 2 : 1;
        if (workerWon) {
            ++completeWins;
            CHECK(round_.timer == Claim::LostToComplete);
            CHECK(round_.m->state() == (round_.atGate ? State::Gated : State::ArmedIdle));
            CHECK_EQ(round_.m->result(s), kRcPass);
            if (round_.atGate) CHECK(round_.outcome == GateOutcome::Park && round_.m->parkedGate() == 2);
        } else {
            ++fireWins;
            CHECK(round_.worker == Claim::LostToFire);
            CHECK(round_.m->state() == State::Quarantined);
            CHECK_EQ(round_.m->result(s), kRcWatchdog);
            CHECK(round_.m->record(s).late);
            if (round_.atGate) CHECK(round_.outcome == GateOutcome::ParkForever && round_.m->parkedForever() &&
                                     round_.m->parkedGate() == 0);
        }
    }
    w.join();
    t.join();
    char extra[96];
    std::snprintf(extra, sizeof extra, "\"rounds\":%u,\"complete_wins\":%u,\"fire_wins\":%u", kRounds, completeWins,
                  fireWins);
    return finishSuite("watchdog-race", extra);
}
