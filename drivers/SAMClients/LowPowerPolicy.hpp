#ifndef BIGSURF_LOW_POWER_POLICY_HPP
#define BIGSURF_LOW_POWER_POLICY_HPP
#include <stdint.h>
namespace BigSurfSAM {
// User-space policy only. Actions require conditional firmware write/readback.
struct LowPowerPolicy {
    bool owns = false, relinquished = false;
    uint32_t previous = 0, pending = 0;
    uint32_t step(bool low, bool available, uint32_t observed, bool exiting) {
        pending = 0;
        if (!low && !owns) relinquished = false;
        if (!available || observed < 1 || observed > 4) return 0;
        if (owns && observed != 2) { owns = false; relinquished = true; }
        if (exiting || !low) {
            if (owns) pending = previous;
        } else if (!owns && !relinquished && observed != 2) {
            previous = observed; pending = 2;
        }
        return pending;
    }
    void complete(bool succeeded) {
        if (succeeded && pending) owns = pending == 2;
        pending = 0;
    }
};
}
#endif
