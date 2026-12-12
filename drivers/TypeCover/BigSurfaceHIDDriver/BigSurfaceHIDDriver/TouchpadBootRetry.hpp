#ifndef BIGSURF_TOUCHPAD_BOOT_RETRY_HPP
#define BIGSURF_TOUCHPAD_BOOT_RETRY_HPP
#include <stdint.h>
namespace TypeCover {
// #635: a Flex attached through a host boot answers the touchpad's descriptor
// read with an empty slice, while the same cover attached after boot answers
// at once (kit 44 swap: HIDIdentityTouchpadProduct 3213 on its first read).
// Linux gives up (-EPROTO). Here the driver asks the hub for its reattach pass
// (keep children, close input, 250 ms, re-query, restore event registrations,
// reopen), whose reopen attaches the touchpad again.
//
// Delays: the boot read already came at least 500 ms after the boot KIP
// connect event, past Linux's 250 ms connect delay, so waiting alone is not
// what the reattach path adds; the first retry comes 1 s after the failure to
// try that pass itself, then 5 s and 15 s for a cover that settles slower.
// Three retries, then the touchpad waits for a reattach as before. Any other
// failure (timeout, refusal, bad descriptor) and any success end the retries:
// a Type Cover that answers first time never arms them.
struct TouchpadBootRetry {
    static const unsigned kMaximum = 3;
    static uint32_t delayMs(unsigned retry) { return retry == 0 ? 1000 : retry == 1 ? 5000 : 15000; }
    unsigned retries {0};
    bool armed {false};
    // After every touchpad attach attempt: the delay before the next retry,
    // 0 for none.
    uint32_t afterAttempt(bool published, bool emptySlice) {
        armed = !published && emptySlice && retries < kMaximum;
        return armed ? delayMs(retries) : 0;
    }
    // The delay expired: true to ask the hub for the reattach pass.
    bool fire() {
        if (!armed) return false;
        armed = false;
        ++retries;
        return true;
    }
    // The hub refused the pass (stopping, no nub): nothing more is tried.
    void refused() { armed = false; }
};
}
#endif
