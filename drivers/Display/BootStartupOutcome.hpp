// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

namespace BigSurfBoot {
constexpr uint32_t version = 1;
constexpr char getOutcome[] = "BigSurfBootGetOutcome";
constexpr char finishOutcome[] = "BigSurfBootFinishOutcome";
constexpr char failOutcome[] = "BigSurfBootFailOutcome";
constexpr uint32_t changedMessage = 0x42534201;
enum class State : uint32_t { Pending = 0, Ready = 1, Fallback = 2, Stopped = 3 };
struct Outcome {
    uint32_t version;
    uint32_t size;
    uint64_t deadline;
    uint32_t state;
};
inline State load(const Outcome *o) {
    return static_cast<State>(__atomic_load_n(&o->state, __ATOMIC_SEQ_CST));
}
inline bool decide(Outcome *o, State from, State to) {
    uint32_t expected = static_cast<uint32_t>(from);
    return __atomic_compare_exchange_n(&o->state, &expected, static_cast<uint32_t>(to), false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
}
