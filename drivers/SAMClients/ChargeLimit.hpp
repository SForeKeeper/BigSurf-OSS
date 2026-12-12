#ifndef BIGSURF_SAM_CHARGE_LIMIT_HPP
#define BIGSURF_SAM_CHARGE_LIMIT_HPP
#include <stdint.h>
namespace BigSurfSAM {
// Battery charge limit (#736), as refs/sp12-linux/dkms/patches/
// 0024-power-supply-surface-battery-add-a-charge-limit.patch adds it to
// surface_battery. Mainline surface_battery.c has no such request.
//
// Protection policy: SSAM_DEFINE_SYNC_REQUEST_R ssam_get_protection_policy
// (patch :54-59) -- TC 0x01 (SAM), TID 0x01, CID 0x3a, IID 0x00, no payload,
// response expected (controller.h:448) of exactly sizeof(u8) (:460).
constexpr uint8_t PolicyCategory = 0x01, PolicyTarget = 0x01, PolicyInstance = 0x00, PolicyCommand = 0x3a;
constexpr uint16_t PolicyResponseLength = 1;
// SAM_PROTECTION_POLICY_CHARGE_LIMIT, BIT(4) (patch :51).
constexpr uint8_t PolicyChargeLimit = 0x10;
// User charge mode: SSAM_DEFINE_SYNC_REQUEST_CL_W ssam_bat_set_charge_mode
// (patch :45-48) -- TC 0x02 (BAT), CID 0x0a; TID and IID from the main
// battery's uid ssam:01:02:01:01:00 (surface_aggregator_registry.c:62,
// bus.c:97-99), so TID 0x01, IID 0x01 (device.h:492-493); flags 0, no
// response (controller.h:608); payload sizeof(struct spwr_user_charge_mode)
// == 5 (patch :37-42, controller.h:609): u8 mode, __le32 threshold.
constexpr uint8_t ChargeModeCategory = 0x02, ChargeModeTarget = 0x01, ChargeModeInstance = 0x01, ChargeModeCommand = 0x0a;
constexpr uint16_t ChargeModeLength = 5;
// SPWR_CHARGE_MODE_ADAPTIVE 0, SPWR_CHARGE_MODE_USER_LIMIT 1 (patch :32-35).
constexpr uint8_t ChargeModeAdaptive = 0, ChargeModeUserLimit = 1;
// spwr_battery_set_property accepts SPWR_CHARGE_LIMIT_MIN (50) to 100 (patch :62, :138).
constexpr uint32_t ChargeLimitMinimum = 50, ChargeLimitAdaptive = 100;

inline bool chargeLimitInRange(uint64_t limit) { return limit >= ChargeLimitMinimum && limit <= ChargeLimitAdaptive; }

// spwr_battery_set_charge_limit_unlocked (patch :88-109): 100 selects
// adaptive charging with a zero threshold, 50-99 a user limit at that percent.
inline void chargeModePayload(uint32_t limit, uint8_t (&payload)[ChargeModeLength]) {
    const bool adaptive = limit >= ChargeLimitAdaptive;
    const uint32_t threshold = adaptive ? 0 : limit;
    payload[0] = adaptive ? ChargeModeAdaptive : ChargeModeUserLimit;
    payload[1] = uint8_t(threshold); payload[2] = uint8_t(threshold >> 8);
    payload[3] = uint8_t(threshold >> 16); payload[4] = uint8_t(threshold >> 24);
}

// SAM has no request that reads the charge mode back (patch :18), so the
// readout is the last limit SAM acknowledged, as Linux's bat->charge_limit.
struct ChargeLimitState {
    bool policyRead = false, supported = false, valid = false;
    uint8_t policy = 0;
    uint32_t limit = 0;
    void policyAnswered(uint8_t value) { policyRead = true; policy = value; supported = (value & PolicyChargeLimit) != 0; }
    // Linux records the limit only after the request succeeded (patch :103-108).
    void acknowledged(uint32_t value) { limit = value >= ChargeLimitAdaptive ? ChargeLimitAdaptive : value; valid = true; }
    // A restore after a SAM reset failed: the mode is unknown until written again.
    void reset() { valid = false; }
};
}
#endif
