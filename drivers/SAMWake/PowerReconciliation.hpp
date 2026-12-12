#ifndef BIGSURF_WAKE_POWER_RECONCILIATION_HPP
#define BIGSURF_WAKE_POWER_RECONCILIATION_HPP
#include <stdint.h>
namespace BigSurfSAMWake {
// Protected by power_lock. A retained old-provider PM ACK owns no recovery
// intent. Only service of this exact token, explicit off, unbind, or stop
// consumes it.
struct PowerReconciliation {
    uint64_t requested {0}, serviced {0}, bindingGeneration {0};
    bool stopping {false}, bindingReady {false};
    // Publish intent before registering interest so synchronous off can cancel
    // it, but admit no recovery until registration has returned.
    uint64_t beginBinding() { bindingReady = false; request(); return ++bindingGeneration; }
    void finishBinding(uint64_t token) {
        if (!stopping && token == bindingGeneration) bindingReady = true;
    }
    void unbind() { bindingReady = false; ++bindingGeneration; cancel(); }
    void request() { if (!stopping) ++requested; }
    void cancel() { serviced = ++requested; }
    void stop() { unbind(); stopping = true; }
    bool pending() const { return !stopping && requested != serviced; }
    bool admitted() const { return bindingReady && pending(); }
    void complete(uint64_t token) { if (token == requested) serviced = token; }
};
}
#endif
