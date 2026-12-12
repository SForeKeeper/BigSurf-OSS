// SPDX-License-Identifier: MIT
#pragma once
#include "InheritedPower.hpp"
#include "LunarNative.hpp"

namespace BigSurfDisplay {
struct FlipQueueProfile {
    // The owner has verified the running pipe DMC implements the LNL flip-queue
    // preemption protocol. Required only when the pipe DMC is enabled;
    // display IP alone does not identify firmware behavior.
    bool firmwareQualified=false;
    uint32_t cdclkKHz=0; // actual retained clock, not a desired mode clock
    uint16_t sagvBlockUs=0; // actual observed block time
};
enum class FlipQueuePauseState : uint8_t { Empty, Held, Faulted };
// Preserve queued work while preventing its execution. Requires exclusive
// producer/reset/modeset ownership and retained pipe power for the full lifetime.
// Does not disable DMC, erase queue entries, alter head/tail pointers, or qualify
// other firmware event handlers. Pending plane latches/DSBs still need retirement.
// A hardware-disabled, idle pipe DMC is adopted without writes or a firmware
// assumption; its enable/control state must remain unchanged while held.
class FlipQueuePause final {
public:
    FlipQueuePause(Registers &r,Delay &d,DisplayCoreLease &owner,const InheritedPower &power,
                   uint8_t pipe,FlipQueueProfile profile)
        :registers_(r),delay_(d),owner_(owner),power_(power),pipe_(pipe),profile_(profile) {}
    FlipQueuePause(const FlipQueuePause &)=delete;
    FlipQueuePause &operator=(const FlipQueuePause &)=delete;
    Status acquire();
    Status ready() const;
    // Caller must first restore the inherited plane/state and retain everything
    // that queued commands can reference. A restore write may restart execution
    // even when it reports failure. Retain this object and owner for retry.
    Status restore();
    FlipQueuePauseState state() const {return state_;}
    bool restoreAttempted() const {return restoring_;}
    uint32_t timeoutUs() const {return timeoutUs_;}
private:
    Registers &registers_;Delay &delay_;DisplayCoreLease &owner_;const InheritedPower &power_;
    uint8_t pipe_;FlipQueueProfile profile_;
    FlipQueuePauseState state_=FlipQueuePauseState::Empty;
    uint32_t original_=0,dmcControl_=0,timeoutUs_=0;
    bool added_=false,restoring_=false,confirmed_=false,passive_=false;
    Status prerequisites() const;
    Status inspect(uint32_t &control,uint32_t &status) const;
    uint32_t base() const {return 0x5f000+uint32_t(pipe_)*0x400;}
};
}
