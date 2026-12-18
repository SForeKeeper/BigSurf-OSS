// SPDX-License-Identifier: MIT
// Stage watchdog policy and the fire/complete arbiter (glue-plan.md §2.2-2.3).
//
// The kernel arms a thread_call for each stage; when the stage finishes and the timer fires at the same time,
// exactly one of them wins through WatchdogArbiter, lock-free, before either takes the service lock.
#ifndef BSXE_WATCHDOG_HPP
#define BSXE_WATCHDOG_HPP

#include "Core.hpp"

namespace bsxe {

constexpr uint32_t kWatchdogMinSeconds = 5;
constexpr uint32_t kWatchdogMaxSeconds = 600;

// Per-stage default (S1 120 s, S2 30, S3 90, S4 60, S5 60, S6 60, R 150, U 30 for each of its open and close
// work items). Stage 0 or out of range: 0.
// S1 covers the shim self-test's worst case: on the failure paths it exists to catch (lost wakeup, RCU stall)
// its summed timeouts exceed 10 s, and an overrun would quarantine a session that touched no device (A38, F9).
uint32_t watchdogDefaultSeconds(int stage);
// `debug.bigsurfxe_wdog` value for the next stage: 0 = default, otherwise clamped to [5, 600]. A negative
// override is rejected by the sysctl (watchdogOverrideValid) and treated as 0 here.
uint32_t watchdogEffectiveSeconds(int stage, int32_t overrideSeconds);
bool watchdogOverrideValid(int32_t overrideSeconds);
// now + seconds in nanoseconds, saturating at UINT64_MAX.
uint64_t watchdogDeadlineNs(uint64_t nowNs, uint32_t seconds);

enum class Claim : uint8_t {
    Won,          // this side decides the stage outcome
    LostToFire,   // complete() after the watchdog fired: record a late completion
    LostToComplete,  // fire() after completion: do nothing
    Stale,        // epoch is not the armed one (cancel after fire, a fire for an older stage, ...)
};

class WatchdogArbiter {
public:
    WatchdogArbiter() : word_(0) {}
    // Starts a new epoch in the armed state and returns it (never 0).
    uint64_t arm();
    // Stage completion (or cancel at a gate) for `epoch`.
    Claim complete(uint64_t epoch);
    // Timer callback for `epoch`.
    Claim fire(uint64_t epoch);
    uint64_t epoch() const;
    // 0 idle, 1 armed, 2 completed, 3 fired.
    unsigned phase() const;

private:
    Claim resolve(uint64_t epoch, uint64_t winningPhase);
    // epoch << 2 | phase
    uint64_t word_;
};

}  // namespace bsxe

#endif
