// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Protocol.hpp"
#include "SupplicantABI.h"
#include "SupplicantChannel.hpp"
namespace bigsurf {
// A recovery creates a fresh epoch; it never replays commands, keys or packets.
// At most three firmware/time-out/thermal failures per 60 seconds in one lease.
// Exhaustion is terminal until an explicit new binding; no background retry loop.
class RecoveryBudget {
    uint64_t first_=0,last_=0;
    uint32_t attempts_=0;
    bool exhausted_=false;
public:
    void reset(){first_=last_=0;attempts_=0;exhausted_=false;}
    // Non-destructive check for voluntary pre-stop admission so a refused fourth
    // manual write within 60 s returns EBUSY without permanently exhausting
    // automatic fault recovery for the remainder of the supplicant lease.
    bool canBegin(Error error,uint64_t generation,uint64_t milliseconds) const {
        if(exhausted_ || !generation || generation==UINT64_MAX ||
           (error!=Error::Firmware && error!=Error::Timeout && error!=Error::Thermal))return false;
        if(attempts_ && milliseconds<last_)return false;
        if(attempts_==3 && milliseconds-first_<60000)return false;
        return true;
    }
    bool begin(Error error,uint64_t generation,uint64_t milliseconds,BSSupplicantRecovery &event) {
        if(exhausted_ || !generation || generation==UINT64_MAX ||
           (error!=Error::Firmware && error!=Error::Timeout && error!=Error::Thermal))return false;
        if(attempts_ && milliseconds<last_){exhausted_=true;return false;}
        if(!attempts_ || milliseconds-first_>=60000){first_=milliseconds;attempts_=0;}
        last_=milliseconds;
        if(attempts_==3){exhausted_=true;return false;}
        event={generation,error==Error::Firmware?BS_SUPPLICANT_RECOVERY_FIRMWARE:
            error==Error::Thermal?BS_SUPPLICANT_RECOVERY_THERMAL:BS_SUPPLICANT_RECOVERY_TIMEOUT,++attempts_};
        return true;
    }
    bool exhausted() const {return exhausted_;}
};
inline bool publishRecoveryEpoch(SupplicantChannel &channel,const BSSupplicantRecovery &event,bool dmaStopped) {
    if(!dmaStopped || !event.previousGeneration || event.previousGeneration==UINT64_MAX ||
       channel.generation()!=event.previousGeneration+1 || !event.attempt || event.attempt>3 ||
       (event.reason!=BS_SUPPLICANT_RECOVERY_FIRMWARE && event.reason!=BS_SUPPLICANT_RECOVERY_TIMEOUT &&
        event.reason!=BS_SUPPLICANT_RECOVERY_THERMAL) ||
       channel.queued()!=1 || channel.front()->kind!=BS_SUPPLICANT_EVENT_STATE || channel.front()->length)return false;
    channel.pop();return channel.push(BS_SUPPLICANT_EVENT_RECOVERY,reinterpret_cast<const uint8_t *>(&event),sizeof(event));
}
static_assert(sizeof(BSSupplicantRecovery)==16,"firmware recovery event ABI");
}
