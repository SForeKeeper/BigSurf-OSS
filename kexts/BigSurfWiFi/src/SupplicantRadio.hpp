// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Protocol.hpp"
#include "SupplicantABI.h"
namespace bigsurf {
// Owner-requested radio power. Only a bound owner's current lease changes the
// intent; it survives unbind/rebind (like the thermal holdoff) so a restarted
// service cannot silently re-enable a radio its owner turned off. The observed
// state is derived from teardown evidence, never from intent alone:
// - a failed hardware DMA stop (quarantined mappings) or failed transition is
//   FAILED, never OFF;
// - OFF additionally requires stopped firmware and no pending teardown.
// DISCONNECT, scan completion and service exit do not change the intent.
class RadioPower {
    bool off_=false;
    uint32_t failure_=0;
public:
    static bool valid(const BSSupplicantRadio &request) {
        return !request.reserved && (request.intent==BS_SUPPLICANT_RADIO_INTENT_OFF ||
                                     request.intent==BS_SUPPLICANT_RADIO_INTENT_ON);
    }
    bool off() const {return off_;}
    uint32_t failure() const {return failure_;}
    void request(bool off) {off_=off;}
    void failed(Error error) {failure_=error==Error::None?static_cast<uint32_t>(Error::Firmware):static_cast<uint32_t>(error);}
    void succeeded() {failure_=0;}
    uint32_t state(bool quarantined,bool transitioning,bool firmwareRunning) const {
        if(quarantined || failure_)return BS_SUPPLICANT_RADIO_STATE_FAILED;
        if(transitioning || (off_ && firmwareRunning))return BS_SUPPLICANT_RADIO_STATE_TRANSITIONING;
        return off_?BS_SUPPLICANT_RADIO_STATE_OFF:BS_SUPPLICANT_RADIO_STATE_ON;
    }
    BSSupplicantRadioStatus status(uint64_t generation,bool bound,bool quarantined,bool transitioning,bool firmwareRunning) const {
        BSSupplicantRadioStatus status={};
        status.version=BS_SUPPLICANT_ABI_VERSION;status.size=sizeof(status);status.generation=generation;
        status.intent=off_?BS_SUPPLICANT_RADIO_INTENT_OFF:BS_SUPPLICANT_RADIO_INTENT_ON;
        status.state=state(quarantined,transitioning,firmwareRunning);
        status.hardwareKill=BS_SUPPLICANT_RFKILL_UNKNOWN; // No RF-kill line is read.
        status.firmwareRunning=firmwareRunning?1U:0U;status.bound=bound?1U:0U;status.failure=failure_;
        return status;
    }
};
static_assert(sizeof(BSSupplicantRadio)==24,"radio request ABI");
static_assert(sizeof(BSSupplicantRadioStatus)==40,"radio status ABI");
}
