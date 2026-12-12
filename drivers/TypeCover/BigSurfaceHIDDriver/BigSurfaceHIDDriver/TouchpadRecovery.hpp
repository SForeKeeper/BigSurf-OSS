#ifndef BIGSURF_TOUCHPAD_RECOVERY_HPP
#define BIGSURF_TOUCHPAD_RECOVERY_HPP
#include <stdint.h>
namespace TypeCover {
// What a precision touchpad driver does with one input report. Times are ns.
//
// - Unconfigured: drop the report. If the last configuration finished with a
//   failure (e.g. the mode write raced a cover that was not ready), a report
//   proves the device is talking again: retry, at most once a second. Before
//   this, a failed write left the pad gated forever, dropping even the mouse
//   reports that would have triggered a retry.
// - Configured, non-touch report with no touch report for 500 ms: the device
//   fell back to mouse mode. Re-send the mode at most once a second. Shortly
//   after start this is the known Flex behaviour after its first write; later
//   it means the cover was reset (reattached) without a KIP event, so also ask
//   the hub for a full re-probe, as Linux re-creates the children on reattach.
struct TouchpadRecovery {
    enum class Action { Deliver, Drop, Reconfigure, ReconfigureAndReprobe };
    static const uint64_t kRetryIntervalNs = 1000000000ULL;
    static const uint64_t kTouchSilenceNs = 500000000ULL;
    static const uint64_t kSettledNs = 10000000000ULL;
    static Action onReport(bool ready, bool configuring, bool lastFailed, bool touchReport,
                           bool mouseFallbackDetectable, uint64_t now, uint64_t lastTouch,
                           uint64_t lastRetry, bool retried, uint64_t startedAt) {
        const bool retryDue = !retried || now - lastRetry > kRetryIntervalNs;
        if (!ready)
            return lastFailed && !configuring && retryDue ? Action::Reconfigure : Action::Drop;
        if (touchReport || !mouseFallbackDetectable) return Action::Deliver;
        if (now - lastTouch <= kTouchSilenceNs || !retryDue) return Action::Drop;
        return now - startedAt >= kSettledNs ? Action::ReconfigureAndReprobe : Action::Reconfigure;
    }
};
}
#endif
