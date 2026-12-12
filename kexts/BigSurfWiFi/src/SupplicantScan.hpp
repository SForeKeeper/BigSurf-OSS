// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "TrafficLoad.hpp"
#include "Wire.hpp"
namespace bigsurf {
// Timing of the scans requested while associated, read from the registry.
// All times are milliseconds of system uptime; ItlMld calls start() when a
// connected scan's first part is accepted by the firmware and finish() when
// the scan ends (completed, aborted, or stopped with the firmware). A split
// scan (2.4/5 GHz, then 6 GHz) is one scan. The scans come from the bound
// supplicant (its bgscan timer or an explicit request); the kernel has no
// scan timer of its own, as mac80211 has none.
struct ScanCadence {
    uint32_t count=0;
    // From the end of one connected scan to the start of the next: last,
    // smallest and largest. wpa_supplicant's bgscan_simple arms its timer
    // when a scan's results arrive, so this gap is its interval.
    uint32_t gap=0,gapMin=0,gapMax=0;
    uint32_t duration=0,durationMax=0;
    uint64_t started=0,finished=0;bool running=false;
    void start(uint64_t now) {
        if(finished) {
            gap=clamp(now-finished);
            if(count==1 || gap<gapMin)gapMin=gap;
            if(gap>gapMax)gapMax=gap;
        }
        ++count;started=now;running=true;
    }
    // False when no connected scan was running.
    bool finish(uint64_t now) {
        if(!running)return false;
        running=false;finished=now;duration=clamp(now-started);
        if(duration>durationMax)durationMax=duration;
        return true;
    }
private:
    static uint32_t clamp(uint64_t v) {return v>UINT32_MAX?UINT32_MAX:static_cast<uint32_t>(v);}
};
class SupplicantScan {
    // fw/api/scan.h: iwl_umac_scan_general_flags_v2, iwl_scan_channel_flags.
    static constexpr uint16_t GenPassAll=1U<<1,GenFragmentedLmac1=1U<<3,GenAllRxChains=1U<<6,GenAdaptiveDwell=1U<<7,GenForcePassive=1U<<11;
    static constexpr uint8_t ChannelEbsFragmented=1U<<3,ChannelEnableOrder=1U<<5;
    static bool same(const BSSupplicantScanSsid &a,const BSSupplicantScanSsid &b) {
        if(a.length!=b.length)return false;
        for(unsigned i=0;i<a.length;++i)if(a.data[i]!=b.data[i])return false;return true;
    }
public:
    struct Channel {uint16_t number;bool passive;};
    // Linux mld/scan.c iwl_mld_scan_type and scan_timing[]: how long the
    // firmware may stay off the operating channel (maxOut) and how long it
    // returns to it between absences (suspend), both in TU. The busier the
    // link, the shorter the absences and the longer the returns, so a scan
    // slows down instead of holding back the connection's traffic.
    enum class Type:uint8_t {Unassociated,Wild,Mild,Fragmented};
    struct Timing {uint32_t suspend,maxOut;};
    static Timing timing(Type type) {
        switch(type) {
        case Type::Wild:return {30,120};
        case Type::Mild:return {120,120};
        case Type::Fragmented:return {95,44};
        default:return {0,0};
        }
    }
    // iwl_mld_get_scan_type for one station interface: no active link is
    // UNASSOC, high load FRAGMENTED, medium load MILD, else WILD. Linux also
    // selects FRAGMENTED or MILD for a low-latency interface (more than 100
    // voice/video frames in 10 s, with MAC LOW_LATENCY_CMD sent to the
    // firmware); this driver sends all data on TID 0 and has no low-latency
    // mode, so only the load decides. The AP, P2P and EMLSR cases do not
    // exist here.
    static Type type(bool associated,TrafficLoad::Level load) {
        if(!associated)return Type::Unassociated;
        return load==TrafficLoad::Level::High?Type::Fragmented:load==TrafficLoad::Level::Medium?Type::Mild:Type::Wild;
    }
    // Watchdog budget for one firmware scan part, in 100 ms ticks. Linux has
    // no such timer; here an expiry restarts the firmware, so the budget must
    // exceed the longest legitimate scan. Longest case: 51 passive channels
    // of 110 TU. Each adds one suspend (WILD 30 TU, MILD 120 TU) or, split
    // into three fragments, three suspends of 95 TU: about 7 s, 12 s and
    // 21 s. The budgets leave at least twice that.
    static unsigned watchdogTicks(Type type) {
        return type==Type::Fragmented?600:type==Type::Mild?300:150;
    }
    // A connected scan shares the 32-entry event ring with EAPOL (rekey),
    // protected management and TX status, whose push failure is a fault.
    // Scan frames leave this many slots free and count as drops beyond it.
    static constexpr unsigned ConnectedReserve=8;
    // A finished scan goes to the bound supplicant. Unbound, net80211 selects
    // a BSS only for an explicit connect (desired SSID set); otherwise the
    // scan just ends. Linux never joins on its own: authentication starts
    // only from userspace (mac80211 cfg.c ieee80211_auth). #700 R5: the
    // unbound boot scan joined a net80211-chosen BSS, and LINK_CONFIG
    // activation for it raised a firmware assert (LMAC 0x71, UMAC 0x2010303E).
    enum class Completion {Report,Select,Idle};
    static Completion completion(bool bound,unsigned desiredSsidLength) {
        return bound?Completion::Report:desiredSsidLength?Completion::Select:Completion::Idle;
    }
    // SCAN_DONE flags. Linux reports a scan aborted only when the firmware
    // says so (iwl_mld_handle_scan_complete_notif); it has no notion of a
    // scan aborted for missed results. The owner (driver_bigsurf.c) reports
    // any nonzero flags as an aborted scan, and wpa_supplicant's
    // bgscan_simple re-arms its timer only from a scan that was not
    // aborted, so a frame dropped by the event ring must not set a flag or
    // the periodic scans stop. Drops are read from the registry instead
    // (ScanFrameDropsTotal, SupplicantEventDropsScanFrame).
    static uint32_t doneFlags(bool firmwareAborted) {return firmwareAborted?BS_SUPPLICANT_SCAN_DONE_ABORTED:0;}
    enum class Observation {Ignore,Report,Drop};
    static Observation observe(const uint8_t *frame,size_t length,bool connected,unsigned queued,unsigned capacity=32) {
        if(!frame || length<24 || (frame[0]&0x0c) || ((frame[0]&0xf0)!=0x80 && (frame[0]&0xf0)!=0x50))return Observation::Ignore;
        return connected && queued+ConnectedReserve>=capacity?Observation::Drop:Observation::Report;
    }
    static unsigned frequency(unsigned channel) {
        return channel<=14?(channel==14?2484:2407+channel*5):5000+channel*5;
    }
    // #672 6 GHz: channels 1..233 every 4 (the NVM's UHB list), 5950 + 5 * n.
    static bool sixGhzFrequency(unsigned f) {return f>=5955 && f<=7115 && (f-5950)%20==5;}
    static bool lowFrequency(unsigned f) {
        return f==2484 || (f>=2412 && f<=2472 && !((f-2412)%5)) || (f>=5180 && f<=5905 && !(f%5));
    }
    static bool validFrequency(unsigned f) {return lowFrequency(f) || sixGhzFrequency(f);}
    static bool valid(const BSSupplicantScan &r) {
        if(r.lease.version!=BS_SUPPLICANT_ABI_VERSION || r.lease.size!=sizeof(r.lease) || !r.lease.generation ||
           r.ssidCount>BS_SUPPLICANT_MAX_SCAN_SSIDS || r.frequencyCount>BS_SUPPLICANT_MAX_SCAN_FREQUENCIES ||
           r.reserved[0] || r.reserved[1])return false;
        for(unsigned i=0;i<BS_SUPPLICANT_MAX_SCAN_SSIDS;++i) {
            const auto &s=r.ssids[i];if(s.length>32 || s.reserved[0] || s.reserved[1] || s.reserved[2] ||
                (i>=r.ssidCount && s.length))return false;
            for(unsigned j=i<r.ssidCount?s.length:0;j<32;++j)if(s.data[j])return false;
            if(i<r.ssidCount)for(unsigned j=0;j<i;++j)if(same(s,r.ssids[j]))return false;
        }
        for(unsigned i=0;i<BS_SUPPLICANT_MAX_SCAN_FREQUENCIES;++i) {
            if(i>=r.frequencyCount){if(r.frequencies[i])return false;continue;}
            if(!validFrequency(r.frequencies[i]))return false;
            for(unsigned j=0;j<i;++j)if(r.frequencies[i]==r.frequencies[j])return false;
        }
        return true;
    }
    // hostap wpa_supplicant_ml_probe_ie requests complete profiles from the
    // receiving AP or a named AP MLD. The selector accepts only that template.
    static bool validTarget(const BSSupplicantScan &scan,const BSMlProbeTarget &t) {
        if(scan.frequencyCount!=1 || scan.ssidCount!=1 || (t.bssid[0]&1) ||
           !(t.bssid[0]|t.bssid[1]|t.bssid[2]|t.bssid[3]|t.bssid[4]|t.bssid[5]))return false;
        const auto *ie=t.ie;
        if(t.length<6 || t.length>sizeof(t.ie) || ie[0]!=255 || ie[1]!=t.length-2 ||
           ie[2]!=107 || (ie[3]!=1 && ie[3]!=17) || ie[4]!=0 ||
           ie[5]!=(ie[3]==1?1:2))return false;
        const unsigned start=5+ie[5];
        if(t.length<start || (t.length-start)%4)return false;
        unsigned seen=0;
        for(unsigned i=start;i<t.length;i+=4) {
            if(ie[i]!=0 || ie[i+1]!=2 || (ie[i+2]&0xf0)!=0x10 || (ie[i+2]&15)==15 || ie[i+3])return false;
            const unsigned bit=1U<<(ie[i+2]&15);
            if(seen&bit)return false;
            seen|=bit;
        }
        return true;
    }
    // iwl_mld_scan_build_probe_req keeps DA broadcast and sets the third address
    // to the requested BSSID. Common IEs follow the final band's segment.
    static bool direct(wire::ScanRequest &out,const BSMlProbeTarget &target) {
        if(out.common.offset+target.length>sizeof(out.probe))return false;
        for(unsigned i=0;i<6;++i)out.probe[16+i]=target.bssid[i];
        for(unsigned i=0;i<target.length;++i)out.probe[out.common.offset+i]=target.ie[i];
        out.common.length=target.length;
        return true;
    }
    // Shared by both parts of a split scan: general parameters and dwell
    // (iwl_mld_scan_get_cmd_gen_flags, iwl_mld_scan_cmd_set_dwell).
    static void general(const BSSupplicantScan &r,uint32_t uid,Type type,wire::ScanRequest &out) {
        out={};out.uid=uid;out.priority=6;
        // iwl_mld_scan_get_cmd_gen_flags: PASS_ALL, FORCE_PASSIVE without
        // SSIDs or USE_ALL_RX_CHAINS for one directed SSID, and always
        // ADAPTIVE_DWELL. Without adaptive dwell the firmware leaves an
        // active channel after the bare 10 TU dwell and hears few responses.
        out.general.flags=GenPassAll|GenAdaptiveDwell;
        if(!r.ssidCount)out.general.flags|=GenForcePassive;
        else if(r.ssidCount==1 && r.ssids[0].length)out.general.flags|=GenAllRxChains;
        // iwl_mld_scan_cmd_set_dwell: adaptive-dwell AP counts and budget.
        out.general.default2G=2;out.general.default5G=8;out.general.social=10;
        out.general.budget=r.ssidCount && r.ssids[0].length?100:300;
        // scan_timing[] on the low-band LMAC only, as Linux fills it.
        const auto time=timing(type);out.general.maxOut[0]=time.maxOut;out.general.suspend[0]=time.suspend;
        // iwl_mld_scan_get_cmd_gen_flags and iwl_mld_scan_cmd_set_gen_params:
        // a fragmented scan splits each dwell into IWL_SCAN_NUM_OF_FRAGS (3).
        if(type==Type::Fragmented){out.general.flags|=GenFragmentedLmac1;out.general.fragments[0]=3;}
        out.general.activeDwell[0]=out.general.activeDwell[1]=10;
        out.general.passiveDwell[0]=out.general.passiveDwell[1]=110;
        out.general.priority=6;out.scheduleIterations=1;
    }
    // Probe template: header, per-band elements (2.4, 5, then 6 GHz when
    // given), common part. ieee80211_build_preq_ies puts each band's rates
    // and capability elements in that band's segment.
    static void probe(wire::ScanRequest &out,const uint8_t address[6],const uint8_t *six=nullptr,unsigned sixLength=0) {
        out.probe[0]=0x40;for(unsigned i=0;i<6;++i){out.probe[4+i]=out.probe[16+i]=255;out.probe[10+i]=address[i];}
        out.header={0,26}; // Management header plus wildcard SSID IE.
        // mac80211 splits 2.4 GHz rates into Supported/Extended Supported
        // Rates; iwl_mld_scan_add_2ghz_elems then appends a DS Parameter Set
        // placeholder whose channel the firmware fills per channel.
        const uint8_t low[]={1,8,0x82,0x84,0x8b,0x96,12,18,24,36,50,4,48,72,96,108,3,1,0};
        const uint8_t high[]={1,8,0x8c,18,0x98,36,0xb0,72,96,108};
        unsigned offset=26;
        for(unsigned i=0;i<sizeof(low);++i)out.probe[offset+i]=low[i];out.bands[0]={static_cast<uint16_t>(offset),sizeof(low)};offset+=sizeof(low);
        for(unsigned i=0;i<sizeof(high);++i)out.probe[offset+i]=high[i];out.bands[1]={static_cast<uint16_t>(offset),sizeof(high)};offset+=sizeof(high);
        if(six && sixLength && offset+sixLength<=sizeof(out.probe)) {
            for(unsigned i=0;i<sixLength;++i)out.probe[offset+i]=six[i];
            out.bands[2]={static_cast<uint16_t>(offset),static_cast<uint16_t>(sixLength)};offset+=sixLength;
        }
        out.common={static_cast<uint16_t>(offset),0};
    }
    // The request names at least one of these 2.4/5 GHz channels (all of
    // them when it lists no frequency).
    static bool selects(const BSSupplicantScan &r,const Channel *channels,unsigned count) {
        for(unsigned i=0;channels && i<count;++i) {
            if(!r.frequencyCount)return true;
            for(unsigned j=0;j<r.frequencyCount;++j)if(frequency(channels[i].number)==r.frequencies[j])return true;
        }
        return false;
    }
    // Field values follow Linux mld/scan.c:iwl_mld_scan_build_cmd for a
    // regular (one plan, one iteration) station scan with pass_all set.
    static bool build(const BSSupplicantScan &r,const Channel *channels,unsigned count,
                      const uint8_t address[6],uint32_t uid,wire::ScanRequest &out,Type type=Type::Unassociated) {
        if(!valid(r) || !channels || !count || count>68 || !address || (address[0]&1) || uid>3)return false;
        unsigned any=0;for(unsigned i=0;i<6;++i)any|=address[i];if(!any)return false;
        // 6 GHz frequencies belong to the second part of the split scan
        // (cfg80211_scan, WIPHY_FLAG_SPLIT_SCAN_6GHZ); this builds the first.
        for(unsigned i=0;i<r.frequencyCount;++i) {
            if(sixGhzFrequency(r.frequencies[i]))continue;
            bool found=false;for(unsigned j=0;j<count;++j)if(frequency(channels[j].number)==r.frequencies[i])found=true;
            if(!found)return false;
        }
        general(r,uid,type,out);
        // iwl_mld_scan_cmd_set_chan_flags without EBS (EBS needs the uCode
        // EBS_SUPPORT flag and last_ebs_failed tracking) and the default
        // n_aps_override pair from iwl_mld_scan_cmd_set_chan_params. Per
        // channel override bits 20/21 are P2P-device only, so stay clear.
        // A fragmented scan sets EBS_FRAG whether or not EBS is in use.
        out.channelFlags=ChannelEnableOrder|(type==Type::Fragmented?ChannelEbsFragmented:0);out.aps[0]=10;out.aps[1]=2;
        // Linux mld/scan.c reverses the SSID list because firmware reverses it.
        for(unsigned i=0;i<r.ssidCount;++i) {
            const auto &source=r.ssids[r.ssidCount-i-1];out.ssids[i].length=source.length;
            for(unsigned j=0;j<source.length;++j)out.ssids[i].data[j]=source.data[j];
        }
        const uint32_t bitmap=r.ssidCount?(1U<<r.ssidCount)-1:0;
        for(unsigned i=0;i<count;++i) {
            bool selected=!r.frequencyCount;
            for(unsigned j=0;j<r.frequencyCount;++j)if(frequency(channels[i].number)==r.frequencies[j])selected=true;
            if(!selected)continue;
            if(!lowFrequency(frequency(channels[i].number)))return false;
            auto &target=out.channels[out.count++];target.number=static_cast<uint8_t>(channels[i].number);target.iterations=1;
            target.flags=scanChannelBandFlag(channels[i].number)|(channels[i].passive?0:bitmap);
        }
        if(!out.count)return false;
        probe(out,address);return true;
    }
};
static_assert(sizeof(BSSupplicantScan)==864,"typed scan ABI");
}
