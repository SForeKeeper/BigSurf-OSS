// SPDX-License-Identifier: BSD-3-Clause
// The share of time the associated link spends on the air, from the
// firmware's periodic operational statistics. ItlMld requests the statistics
// when the station associates and feeds each STATISTICS_OPER_NOTIF to
// update(); SupplicantScan::type() reads level() to pick the timing of a
// connected scan. Follows Linux mld/stats.c (iwl_mld_request_periodic_fw_stats,
// iwl_mld_process_per_link_stats, iwl_mld_stats_recalc_traffic_load).
#pragma once
#include "Protocol.hpp"
namespace bigsurf {
class TrafficLoad {
public:
    enum class Level:uint8_t {Low,Medium,High};
    // fw/api/commands.h: SYSTEM_STATISTICS_CMD in SYSTEM_GROUP and
    // STATISTICS_OPER_NOTIF in STATISTICS_GROUP. Firmware c107 advertises the
    // command as version 1 and the notification as version 4.
    static constexpr CommandId Command={2,0xf},Notification={0x10,0};
    // iwl_system_statistics_cmd (STATISTICS_FW_CMD_API_S_VER_1): cfg_mask,
    // config_time_sec, type_id_mask, each little-endian 32 bit.
    struct Request {uint8_t bytes[12];};
    // iwl_mld_clear_stats_in_fw: one on-demand notification, after which
    // the firmware restarts its counters.
    static Request clear() {return request(OnDemand,0,Operational|OperationalPart1);}
    // iwl_mld_request_periodic_fw_stats: a notification every 5 s, or none.
    static Request periodic(bool enable) {
        return enable?request(0,PeriodSeconds,Operational|OperationalPart1):request(DisableNotify,0,0);
    }
    // Versions 3 and 4 of the notification share the leading layout read
    // here (they differ in the per-PHY records that follow the links).
    static bool versionSupported(unsigned version) {return version==3 || version==4;}
    // One STATISTICS_OPER_NOTIF: time_stamp (firmware clock, microseconds),
    // then iwl_stats_ntfy_per_link records of 28 bytes whose second word is
    // the link's air time in microseconds since the previous notification.
    // The first notification only sets the reference time. A window shorter
    // than 500 ms counts as no load, as in iwl_mld_stats_load_percentage.
    // Returns false for a payload too short to hold the link's record.
    bool update(Bytes notification,unsigned link) {
        if(!notification.data || link>=MaxLinks || notification.size<4+PerLinkSize*(link+1))return false;
        const uint32_t now=u32(notification.data),airTime=u32(notification.data+4+PerLinkSize*link+4);
        if(reference_) {
            // Unsigned subtraction keeps the window right across a wrap of
            // the 32-bit microsecond clock (every 71.6 minutes).
            const uint32_t elapsed=now-reference_;
            percent_=elapsed<MinWindowMicroseconds?0:static_cast<uint32_t>(100ULL*airTime/elapsed);
            level_=percent_>HighPercent?Level::High:percent_>MediumPercent?Level::Medium:Level::Low;
        }
        // Linux treats a zero reference as "no notification yet"; a time
        // stamp of exactly zero therefore restarts the measurement.
        reference_=now;++updates_;return true;
    }
    Level level() const {return level_;}
    // 100 * air time / window of the last measured window.
    uint32_t percent() const {return percent_;}
    // Notifications accepted since reset().
    uint32_t updates() const {return updates_;}
    // The firmware stopped or the station left its BSS: its clock and
    // counters start over, and a scan before the next measurement sees Low.
    void reset() {reference_=percent_=updates_=0;level_=Level::Low;}
private:
    // fw/api/stats.h: iwl_statistics_cfg_flags, iwl_statistics_notify_type_id.
    static constexpr uint32_t DisableNotify=1U<<0,OnDemand=1U<<1,Operational=1U<<0,OperationalPart1=1U<<1;
    // mld/stats.c: PERIODIC_STATS_SECONDS, IWL_MLD_TRAFFIC_LOAD_MEDIUM_THRESH,
    // IWL_MLD_TRAFFIC_LOAD_HIGH_THRESH, IWL_MLD_TRAFFIC_LOAD_MIN_WINDOW_USEC.
    static constexpr uint32_t PeriodSeconds=5,MediumPercent=10,HighPercent=50,MinWindowMicroseconds=500*1000;
    // IWL_FW_MAX_LINKS records precede the per-PHY part in both versions.
    static constexpr unsigned MaxLinks=4,PerLinkSize=28;
    static Request request(uint32_t configuration,uint32_t seconds,uint32_t types) {
        Request r={};put32(r.bytes,configuration);put32(r.bytes+4,seconds);put32(r.bytes+8,types);return r;
    }
    uint32_t reference_=0,percent_=0,updates_=0;Level level_=Level::Low;
};
}
