#ifndef BIGSURF_CALLBACK_HANDOFF_HPP
#define BIGSURF_CALLBACK_HANDOFF_HPP
#include <stdint.h>
namespace BigSurfSAM {
// No allocation or event-source pointer is exposed until open(). Close prevents
// new leases; the owner must drain existing leases before removing event sources.
// Leases cover only a nonblocking signal, never a gate wait or SAM operation.
class CallbackHandoff {
    static constexpr uint32_t Closed = uint32_t(1) << 31;
    static constexpr uint32_t NotReady = uint32_t(1) << 30;
    static constexpr uint32_t CountMask = NotReady - 1;
    volatile uint32_t state {NotReady};
public:
    bool enter() {
        uint32_t value = __sync_fetch_and_add(&state, 0);
        while (!(value & (Closed | NotReady))) {
            if ((value & CountMask) == CountMask) return false;
            if (__sync_bool_compare_and_swap(&state, value, value + 1)) return true;
            value = __sync_fetch_and_add(&state, 0);
        }
        return false;
    }
    void leave() { __sync_fetch_and_sub(&state, 1); }
    bool open() { return __sync_bool_compare_and_swap(&state, NotReady, 0); }
    void close() { __sync_fetch_and_or(&state, Closed); }
    bool drained() { return (__sync_fetch_and_add(&state, 0) & CountMask) == 0; }
};
}
#endif
