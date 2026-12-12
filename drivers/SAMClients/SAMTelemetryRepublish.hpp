#ifndef BIGSURF_SAM_TELEMETRY_REPUBLISH_HPP
#define BIGSURF_SAM_TELEMETRY_REPUBLISH_HPP
#include <stdint.h>
namespace BigSurfSAM {
// #642: a SAM reset (hub Quiesce then Ready) drops the EC's state, so aced must
// write its stored values again. The service publishes itself once more after
// a Ready (registerService delivers kIOMatchedNotification on every call,
// xnu IOService.cpp doServiceMatch); aced treats a repeat match as a reappearance.
// message() runs on the hub's gate and only marks; the workloop action
// republishes, never the provider gate. Readies before the first registration
// are covered by that registration, and several Readies before the workloop
// runs collapse into one republication.
struct ReadyRepublish {
    volatile uint32_t pending {0};
    volatile uint32_t registered {0};
    void ready() { __sync_lock_test_and_set(&pending, 1); }
    void noteRegistered() { __sync_lock_test_and_set(&registered, 1); }
    // On the workloop, with the transport available and the driver not stopping.
    bool take() { return __sync_lock_test_and_set(&pending, 0) && __sync_fetch_and_add(&registered, 0); }
};
}
#endif
