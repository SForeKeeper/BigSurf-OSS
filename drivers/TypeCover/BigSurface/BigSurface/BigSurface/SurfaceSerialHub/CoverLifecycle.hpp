#ifndef BIGSURF_COVER_LIFECYCLE_HPP
#define BIGSURF_COVER_LIFECYCLE_HPP
#include <stdint.h>
namespace BigSurfSAM {
// The caller supplies the platform mutex operations. Keep the entire UART/SAM
// transition inside action; acquiring the same mutex again inside it is illegal.
template<class Lock, class Unlock, class Action>
auto serializedLifecycle(Lock lock, Unlock unlock, Action action) -> decltype(action()) {
    lock();
    auto result = action();
    unlock();
    return result;
}

// Protected by the SAM receive lock. A query/descriptor transaction may only
// publish if no connection hint or local power transition intervened.
class CoverEpoch {
    uint64_t value {0};
public:
    void invalidate() { ++value; }
    uint64_t snapshot() const { return value; }
    bool accepts(uint64_t token, bool queryOK, bool connected) const {
        return token == value && queryOK && connected;
    }
};
// Linux surface_aggregator_hub.c (ssam_hub_update / ssam_hub_update_workfn):
// a disconnect marks the KIP children hot-removed; the worker then removes
// them even if the controller already reports the cover again, and registers
// fresh children (descriptors, event enable, touchpad mode) after the connect
// delay. Only a power transition keeps the same children and reopens input.
// A failed state query changes nothing (ssam_hub_update_workfn returns).
struct CoverPlan {
    bool removeChildren {false}; // terminate the HID nub subtree
    bool publish {false};        // settle, query again, then create fresh children
    bool reopen {false};         // same children; re-enable events and input
    bool unchanged {false};      // a KIP event while input stays open: nothing to redo
};
static inline CoverPlan planCover(bool queryOK, bool connected, bool hotRemoved,
                                  bool published, bool inputOpen, bool epochCurrent) {
    CoverPlan plan;
    if (!queryOK) return plan;
    if (published && (!connected || hotRemoved)) plan.removeChildren = true;
    if (!connected) return plan;
    if (!published || plan.removeChildren) plan.publish = true;
    else if (!inputOpen) plan.reopen = true;
    // #632: a connect event with the same children still open (the boot/attach
    // events within the missed-disconnect grace) is no state change. Linux's
    // ssam_hub_update_workfn returns when hub->state == state; the touchpad
    // keeps its mode, so reconfiguring it only opened a window of dropped reports.
    else if (!epochCurrent) plan.unchanged = true;
    return plan;
}

// #281: detach/reattach cycles of a kept (started, never terminated) HID
// subtree. HIDTerminationsAvoided also counts touchpad re-probes, the start
// watchdog and every further pass while the cover is away; a cycle counts
// once: the first pass whose query reads "disconnected", then the reopen of
// the same children once the cover answers "connected" again.
class DetachCycle {
    bool detached {false};
public:
    bool keptDisconnected() { if (detached) return false; detached = true; return true; }
    bool reopened() { if (!detached) return false; detached = false; return true; }
};

// Linux has no host-side signal for a cover that reset without a KIP event;
// a configured precision touchpad that reports in mouse mode is one. Admit
// such a re-probe only for children that have been up a while, and not more
// often than the interval, so a cover that keeps falling back cannot loop.
class ReprobeLimiter {
    uint64_t last {0};
    bool admitted {false};
public:
    static const uint64_t kMinimumAgeNs = 10000000000ULL;      // 10 s after publication
    static const uint64_t kMinimumIntervalNs = 30000000000ULL; // 30 s between requests
    bool admit(uint64_t now, bool published, uint64_t publishedAt) {
        if (!published || now - publishedAt < kMinimumAgeNs) return false;
        if (admitted && now - last < kMinimumIntervalNs) return false;
        admitted = true;
        last = now;
        return true;
    }
};

// A published nub whose SurfaceHIDDriver never started leaves the cover with
// no input and nothing that retries (IOKit does not re-run a failed start).
// Re-probe it after 5, 10, 20, 40, 40, 40 s, then give up until something
// else (a KIP event, a successful start) resets the count.
class StartWatchdog {
    unsigned attempts {0};
public:
    static const unsigned kMaximumAttempts = 6;
    static uint64_t timeoutNs(unsigned attempt) {
        return 5000000000ULL << (attempt < 3 ? attempt : 3);
    }
    bool due(bool published, bool started, uint64_t now, uint64_t publishedAt) {
        if (!published || started) return false;
        if (attempts >= kMaximumAttempts) return false;
        return now - publishedAt >= timeoutNs(attempts);
    }
    // Time until due() turns true for this nub; 0 when due, None when it never will.
    static const uint64_t None = ~0ULL;
    uint64_t remainingNs(bool published, bool started, uint64_t now, uint64_t publishedAt) const {
        if (!published || started || attempts >= kMaximumAttempts) return None;
        uint64_t due = publishedAt + timeoutNs(attempts);
        return now >= due ? 0 : due - now;
    }
    void fired() { ++attempts; }
    void reset() { attempts = 0; }
    unsigned count() const { return attempts; }
};

// Linux runs ssam_hub_update_workfn on the KIP event (after the connect delay),
// on resume and at probe; nothing polls the cover. A lifecycle pass here asks
// for another one only for work it could not finish: an event, removal or
// publication left unresolved (a failed query or descriptor read, a removal
// deferred behind PM), battery events not restored, or the start watchdog's
// next check. Unresolved work backs off 1, 2, 4, 8, then every 16 s; a new
// cover epoch starts the backoff again. 0: no further pass.
class PassFollowUp {
    unsigned retries {0};
    uint64_t epoch {~0ULL};
public:
    static const unsigned kFirstRetryMs = 1000;
    static const unsigned kMaximumShift = 4; // 16 s
    unsigned delayMs(bool unresolved, uint64_t coverEpoch, uint64_t watchdogMs) {
        if (coverEpoch != epoch) { epoch = coverEpoch; retries = 0; }
        uint64_t delay = StartWatchdog::None;
        if (unresolved) {
            delay = uint64_t(kFirstRetryMs) << (retries < kMaximumShift ? retries : kMaximumShift);
            if (retries < kMaximumShift) ++retries;
        } else retries = 0;
        if (watchdogMs != StartWatchdog::None && (delay == StartWatchdog::None || watchdogMs < delay))
            delay = watchdogMs ? watchdogMs : 1;
        return delay == StartWatchdog::None ? 0 : static_cast<unsigned>(delay);
    }
};

// SurfaceHIDDriver::start attaches HID devices and, on failure, detaches and
// releases them again. Terminating the nub meanwhile let that rollback free a
// device that IOService::actionWillTerminate was visiting (2026-11-04 panic in
// IOHIDDevice::willTerminate from removeHIDNub). The hub claims removal only
// from Idle; a start that begins after the claim creates no children. When a
// start ends after a refused claim, the owner runs another lifecycle pass.
class StartRemovalGate {
    enum : uint32_t { Idle, Starting, Removing };
    uint32_t state {Idle};
    bool deferred {false};
public:
    bool beginStart() {
        uint32_t expected = Idle;
        return __atomic_compare_exchange_n(&state, &expected, Starting, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    // True: a removal was refused during this start; schedule a pass now.
    bool endStart() {
        uint32_t expected = Starting;
        __atomic_compare_exchange_n(&state, &expected, Idle, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        return __atomic_exchange_n(&deferred, false, __ATOMIC_ACQ_REL);
    }
    bool beginRemoval() {
        // Published before the claim, so a start ending after a refusal sees it.
        __atomic_store_n(&deferred, true, __ATOMIC_RELEASE);
        uint32_t expected = Idle;
        if (__atomic_compare_exchange_n(&state, &expected, Removing, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ||
            expected == Removing) {
            __atomic_store_n(&deferred, false, __ATOMIC_RELEASE);
            return true;
        }
        return false;
    }
    bool starting() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) == Starting; }
};

// A KIP connect event while children are published means the disconnect edge
// was missed (the EC sends 0x2c only on change). Ignore it right after our
// own publication, when it is the boot/attach event that led to it.
static inline bool connectEventMeansMissedDisconnect(bool published, uint64_t now, uint64_t publishedAt) {
    return published && now - publishedAt >= 2000000000ULL;
}

enum class GPIORecoveryAction { Idle, WaitForOwnPM, Restore };
static inline GPIORecoveryAction gpioRecoveryAction(bool gpioRequestedOn, bool ownTargetOn, bool ownPMPending) {
    if (!gpioRequestedOn || !ownTargetOn) return GPIORecoveryAction::Idle;
    return ownPMPending ? GPIORecoveryAction::WaitForOwnPM : GPIORecoveryAction::Restore;
}
// Linux surface_aggregator_tabletsw.c: ssam_kip_cover_state (TC=0x0e, CID=0x1d)
// and ssam_pos_cover_state (TC=0x26, CID=0x02/0x03) share posture values 0x01..0x06.
enum class CoverPosture : uint8_t {
    Disconnected = 0x01,
    Closed       = 0x02,
    Laptop       = 0x03,
    FoldedCanvas = 0x04,
    FoldedBack   = 0x05,
    Book         = 0x06,
};
static inline const char *coverPostureName(uint8_t state) {
    switch (static_cast<CoverPosture>(state)) {
        case CoverPosture::Disconnected: return "disconnected";
        case CoverPosture::Closed:       return "closed";
        case CoverPosture::Laptop:       return "laptop";
        case CoverPosture::FoldedCanvas: return "folded-canvas";
        case CoverPosture::FoldedBack:   return "folded-back";
        case CoverPosture::Book:         return "book";
        default:                         return "unknown";
    }
}
static inline bool coverPostureTabletMode(uint8_t state) {
    switch (static_cast<CoverPosture>(state)) {
        case CoverPosture::Closed:
        case CoverPosture::Laptop:
            return false;
        case CoverPosture::Disconnected:
        case CoverPosture::FoldedCanvas:
        case CoverPosture::FoldedBack:
        case CoverPosture::Book:
        default:
            return true;
    }
}
static inline bool coverPostureFolded(uint8_t state) {
    switch (static_cast<CoverPosture>(state)) {
        case CoverPosture::FoldedCanvas:
        case CoverPosture::FoldedBack:
        case CoverPosture::Book:
            return true;
        default:
            return false;
    }
}
// Protected by lifecycle_lock, including invocation of both callbacks. Desired
// power is independent of a failed restoration's actual suspended state.
class ResumeRecovery {
    bool requested_on {true};
    bool local_off {false};
    unsigned failures {0};
public:
    // A device-local off is an override until an explicit local on. Stale PM
    // on workers and GPIO hints must not reopen the deliberately powered-off UART.
    void requestLocalPower(bool on) { local_off = !on; requestPower(on); }
    void requestPower(bool on) {
        on = on && !local_off;
        if (on != requested_on) failures = 0;
        requested_on = on;
    }
    // A native request still changes the desired state while display standby
    // owns the UART. An observed parent resume releases the child for recovery.
    bool deferNativePower(bool on, bool held, bool parentResumed) {
        requestPower(on);
        return held && !parentResumed;
    }
    bool requestedOn() const { return requested_on; }
    unsigned retryDelayMs() const {
        unsigned shift = failures > 5 ? 4 : (failures ? failures - 1 : 0);
        return 1000U << shift; // 1, 2, 4, 8, 16 seconds, then capped.
    }
    template<class RestoreUART, class Restore, class Requery>
    bool recover(bool &suspended, RestoreUART restoreUART, Restore restore, Requery requery) {
        if (!requested_on || !suspended) return false;
        // Retry the real UART D0/map step too. A SAM reconnect alone cannot
        // recover a UART whose earlier power-on left it asleep/unmapped.
        if (!restoreUART() || !restore()) {
            if (failures < 5) ++failures;
            return false;
        }
        failures = 0;
        suspended = false;
        requery();
        return true;
    }
};
}
#endif
