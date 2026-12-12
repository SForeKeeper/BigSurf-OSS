#ifndef BIGSURF_WAKE_BINDING_EPOCH_HPP
#define BIGSURF_WAKE_BINDING_EPOCH_HPP
#include <stdint.h>
namespace BigSurfSAMWake {
// Protected by the consumer's state lock. A callback may invalidate a candidate
// while its worker is configuring GPIO; stale work must unwind, never publish.
struct BindingEpoch {
    uint64_t generation {0};
    bool stopping {false};
    uint64_t offer() { return ++generation; }
    void invalidate() { ++generation; }
    bool accepts(uint64_t token) const { return !stopping && token == generation; }
    void stop() { stopping = true; invalidate(); }
};
}
#endif
