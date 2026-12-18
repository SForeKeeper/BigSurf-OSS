// SPDX-License-Identifier: MIT
#include "Watchdog.hpp"

namespace bsxe {

namespace {
constexpr uint64_t kIdle = 0, kArmed = 1, kCompleted = 2, kFired = 3;
constexpr uint32_t kDefaults[kStageCount] = {0, 120, 30, 90, 60, 60, 60, 150, 30};  // S5 60: A55 late wait
}  // namespace

uint32_t watchdogDefaultSeconds(int stage) {
    return stage >= 1 && stage < kStageCount ? kDefaults[stage] : 0;
}

bool watchdogOverrideValid(int32_t overrideSeconds) { return overrideSeconds >= 0; }

uint32_t watchdogEffectiveSeconds(int stage, int32_t overrideSeconds) {
    if (overrideSeconds <= 0) return watchdogDefaultSeconds(stage);
    auto s = static_cast<uint32_t>(overrideSeconds);
    if (s < kWatchdogMinSeconds) return kWatchdogMinSeconds;
    if (s > kWatchdogMaxSeconds) return kWatchdogMaxSeconds;
    return s;
}

uint64_t watchdogDeadlineNs(uint64_t nowNs, uint32_t seconds) {
    const uint64_t delta = static_cast<uint64_t>(seconds) * 1000000000ULL;
    return nowNs > UINT64_MAX - delta ? UINT64_MAX : nowNs + delta;
}

uint64_t WatchdogArbiter::arm() {
    uint64_t cur = __atomic_load_n(&word_, __ATOMIC_ACQUIRE);
    for (;;) {
        uint64_t next = (((cur >> 2) + 1) << 2) | kArmed;
        if (__atomic_compare_exchange_n(&word_, &cur, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return next >> 2;
    }
}

Claim WatchdogArbiter::resolve(uint64_t epoch, uint64_t winningPhase) {
    uint64_t expected = (epoch << 2) | kArmed;
    uint64_t desired = (epoch << 2) | winningPhase;
    if (__atomic_compare_exchange_n(&word_, &expected, desired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return Claim::Won;
    if ((expected >> 2) != epoch) return Claim::Stale;
    uint64_t phase = expected & 3;
    if (winningPhase == kCompleted && phase == kFired) return Claim::LostToFire;
    if (winningPhase == kFired && phase == kCompleted) return Claim::LostToComplete;
    return Claim::Stale;  // same side twice, or idle
}

Claim WatchdogArbiter::complete(uint64_t epoch) { return resolve(epoch, kCompleted); }
Claim WatchdogArbiter::fire(uint64_t epoch) { return resolve(epoch, kFired); }

uint64_t WatchdogArbiter::epoch() const { return __atomic_load_n(&word_, __ATOMIC_ACQUIRE) >> 2; }
unsigned WatchdogArbiter::phase() const {
    return static_cast<unsigned>(__atomic_load_n(&word_, __ATOMIC_ACQUIRE) & 3);
}

static_assert(kIdle == 0, "idle phase is the zero word");

}  // namespace bsxe
