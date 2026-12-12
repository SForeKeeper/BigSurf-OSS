// SPDX-License-Identifier: GPL-2.0-or-later
// The single registered client receives one notification per thread leaving a CPU.
// The callback path must stay nonblocking, with only one acquire load before the call.
#pragma once
#include <stdint.h>

namespace bsp {
namespace offcore {
constexpr uint32_t Version = 1;

// void pmThreadGoingOffCore(thread_t old_thread, boolean_t thread_terminating, uint64_t last_dispatch,
// boolean_t thread_runnable)
using Fn = void (*)(uint64_t thread, int terminating, uint64_t lastDispatch, int runnable);

struct Block {
    uint32_t version, size;  // Version, sizeof(Block): a peer refuses any other block
    uint8_t forwarding;      // atomic; set (release) once the forwarding entry is in the registered table's
                             // pmThreadGoingOffCore and pmInitComplete has run; never cleared
    Fn client;               // atomic; the registered client, null = none. Written only by registerClient and
                             // unregisterClient (compare-exchange); read by forward on every switch
};

inline bool usable(const Block *b) { return b && b->version == Version && b->size == sizeof(Block); }

enum class Reg : uint8_t { Registered, NoBlock, NotForwarding, Taken };

// A peer's control path (thread context). A client is registered only while the forward runs, so a peer that
// needs every switch to reach it (BigSurfSched's bind clear) knows from Registered that it does. One client: a
// second registration, including the same function again, is refused.
inline Reg registerClient(Block *b, Fn fn) {
    if (!usable(b) || !fn) return Reg::NoBlock;
    if (!__atomic_load_n(&b->forwarding, __ATOMIC_ACQUIRE)) return Reg::NotForwarding;
    Fn expected = nullptr;
    return __atomic_compare_exchange_n(&b->client, &expected, fn, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)
               ? Reg::Registered
               : Reg::Taken;
}

// Clears the slot when fn holds it. A CPU that loaded fn before the store may still be inside it: the forward
// runs with interrupts off, so the caller runs an all-CPU rendezvous (one action per CPU with interrupts off)
// after this returns true and before fn's code or data go away.
inline bool unregisterClient(Block *b, Fn fn) {
    if (!usable(b) || !fn) return false;
    Fn expected = fn;
    return __atomic_compare_exchange_n(&b->client, &expected, Fn(nullptr), false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

// BigSurfPower's pmThreadGoingOffCore entry, per switch.
inline void forward(Block &b, uint64_t thread, int terminating, uint64_t lastDispatch, int runnable) {
    if (Fn f = __atomic_load_n(&b.client, __ATOMIC_ACQUIRE)) f(thread, terminating, lastDispatch, runnable);
}
}  // namespace offcore
}  // namespace bsp
