#ifndef BIGSURF_LEGACY_BATTERY_STATE_HPP
#define BIGSURF_LEGACY_BATTERY_STATE_HPP
#include <stdint.h>
namespace BigSurfLegacyBattery {
constexpr uint32_t unknown=0xffffffffU;
inline bool convertible(uint32_t rate,uint32_t remaining,uint32_t voltage,bool energy,uint32_t &convertedRate,uint32_t &convertedRemaining) {
    if(!voltage||voltage==unknown||voltage>5000000||rate==unknown||remaining==unknown)return false;
    uint64_t r=energy?uint64_t(rate)*1000/voltage:rate;
    uint64_t c=energy?uint64_t(remaining)*1000/voltage:remaining;
    if(r>0x7fffffffU||c>0x7fffffffU)return false;
    convertedRate=uint32_t(r);convertedRemaining=uint32_t(c);return true;
}
inline bool decodePresence(uint32_t sta,bool &connected) {
    if(sta==unknown)return false;
    connected=(sta&0x10)!=0;return true;
}
enum class Presence { Unknown, Absent, Present };
struct Connection {
    Presence state=Presence::Unknown;
    bool informationRequired=true;
    // A failed _STA request is unavailable, never evidence of physical absence.
    // Linux surface_battery.c:spwr_battery_update distinguishes request status
    // from SAM_BATTERY_STA_PRESENT; absence does not prevent later refreshes.
    bool observe(bool succeeded,bool connected) {
        Presence next=!succeeded?Presence::Unknown:connected?Presence::Present:Presence::Absent;
        bool reset=next==Presence::Absent&&state!=Presence::Absent;
        if(next!=Presence::Present||state!=Presence::Present)informationRequired=true;
        state=next;return reset;
    }
    void informationComplete(){informationRequired=false;}
};
enum class Direction { Idle, Discharging, Charging, Unknown };
struct Status {Direction direction;bool full;};
inline Status status(uint32_t state,uint32_t remaining,uint32_t full) {
    // Linux surface_battery.c:spwr_battery_prop_status gives discharge priority;
    // spwr_battery_is_full requires state==0 and real nonzero/known capacity.
    Direction direction=state==unknown?Direction::Unknown:
        state&1?Direction::Discharging:state&2?Direction::Charging:Direction::Idle;
    return {direction,state==0&&full&&full!=unknown&&remaining!=unknown&&remaining>=full};
}
}
#endif
