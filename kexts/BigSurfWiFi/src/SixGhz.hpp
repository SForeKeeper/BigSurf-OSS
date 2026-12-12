// SPDX-License-Identifier: BSD-3-Clause
// #672 6 GHz discovery: the band's channels from the NVM and the MCC map,
// reduced neighbour reports (RNR) from 2.4/5 GHz beacons, and the 6 GHz part
// of a split scan. Pure and host-testable.
//
// References (refs/linux): iwlwifi iwl-nvm-parse.c (iwl_init_channel_map,
// iwl_nvm_get_regdom_bw_flags, iwl_init_he_6ghz_capa), mld/scan.c
// (iwl_mld_scan_cmd_set_channels, iwl_mld_scan_cfg_channels_6g,
// iwl_mld_scan_fill_6g_chan_list, iwl_mld_scan_cmd_set_6ghz_chan_params,
// iwl_mld_scan_get_cmd_gen_flags2), fw/api/scan.h; net/wireless/scan.c
// (cfg80211_scan, cfg80211_scan_6ghz, cfg80211_iter_rnr,
// cfg80211_parse_colocated_ap, cfg80211_parse_ap_info,
// cfg80211_find_ssid_match), net/wireless/util.c
// ieee80211_operating_class_to_band; net/mac80211/util.c
// ieee80211_put_preq_ies_band and ieee80211_put_he_6ghz_cap.
#pragma once
#include "SupplicantScan.hpp"
#include "Negotiation.hpp"
namespace bigsurf { namespace six {

// The UHB NVM list (iwl_uhb_nvm_channels): 51 2.4/5 GHz entries, then the 59
// 6 GHz channels 1, 5, ... 233. PSC channels are those with n % 16 == 5
// (cfg80211_channel_is_psc).
constexpr unsigned NvmFirst=51,Count=59;
constexpr unsigned channelAt(unsigned index) {return 1+4*index;}
constexpr unsigned frequency(unsigned channel) {return 5950+5*channel;}
inline unsigned channelOf(unsigned f) {return SupplicantScan::sixGhzFrequency(f)?(f-5950)/5:0;}
inline unsigned indexOf(unsigned channel) {return channel>=1 && channel<=233 && channel%4==1?(channel-1)/4:Count;}
constexpr bool psc(unsigned channel) {return channel%16==5;}
inline bool same(const uint8_t *a,const uint8_t *b,unsigned n) {for(unsigned i=0;i<n;++i)if(a[i]!=b[i])return false;return true;}

// NVM / MCC channel flags (iwl-nvm-parse.h): VALID B0, ACTIVE B3, RADAR B4,
// VLP B13, AFC B14.
constexpr uint32_t FlagValid=1U<<0,FlagActive=1U<<3,FlagRadar=1U<<4,FlagVlp=1U<<13,FlagAfc=1U<<14;
struct Channel {
    uint8_t number=0;bool enabled=false,passive=true;
    // iwl_nvm_get_regdom_bw_flags: NL80211_RRF_NO_6GHZ_VLP_CLIENT without
    // VLP, NO_6GHZ_AFC_CLIENT without AFC.
    bool noVlpClient=true,noAfcClient=true;
};
// The 6 GHz sband. cfg80211_scan_6ghz needs HE iftype data on it, which
// iwlwifi installs only with NVM_MAC_SKU_FLAGS_802_11AX_ENABLED.
struct Band {
    Channel channels[Count];bool he=false;
    // Before an MCC map: the NVM alone (iwl_init_channel_map).
    void nvm(const uint32_t *flags,unsigned count,uint32_t sku) {
        *this=Band();he=(sku&ht::Sku11ax)!=0;
        for(unsigned i=0;i<Count;++i) {
            auto &c=channels[i];c.number=static_cast<uint8_t>(channelAt(i));
            const uint32_t f=flags && NvmFirst+i<count?flags[NvmFirst+i]:0;
            c.enabled=f&FlagValid;
            c.passive=!c.enabled || !(f&FlagActive) || (f&FlagRadar);
            c.noVlpClient=!(f&FlagVlp);c.noAfcClient=!(f&FlagAfc);
        }
    }
    // An applied MCC map, intersected with the NVM as MccEffectivePolicy
    // does for 2.4/5 GHz: entries in NVM order, a shorter (non-UHB) map
    // leaves 6 GHz closed. VLP/AFC come from the map.
    void mcc(const uint32_t *nvmFlags,unsigned nvmCount,const uint32_t *mccFlags,unsigned mccCount,uint32_t sku) {
        *this=Band();he=(sku&ht::Sku11ax)!=0;
        for(unsigned i=0;i<Count;++i) {
            auto &c=channels[i];c.number=static_cast<uint8_t>(channelAt(i));
            const uint32_t n=nvmFlags && NvmFirst+i<nvmCount?nvmFlags[NvmFirst+i]:0;
            const uint32_t m=mccFlags && NvmFirst+i<mccCount?mccFlags[NvmFirst+i]:0;
            c.enabled=(n&FlagValid) && (m&FlagValid);
            c.passive=!c.enabled || !(n&FlagActive) || (n&FlagRadar) || !(m&FlagActive) || (m&FlagRadar);
            c.noVlpClient=!(m&FlagVlp);c.noAfcClient=!(m&FlagAfc);
        }
    }
    bool usable(unsigned channel) const {const unsigned i=indexOf(channel);return he && i<Count && channels[i].enabled;}
    // ieee80211_put_reg_conn SP value: no enabled channel has NO_6GHZ_AFC_CLIENT.
    bool afcClient() const {bool any=false;for(const auto &c:channels)if(c.enabled){if(c.noAfcClient)return false;any=true;}return he && any;}
    unsigned enabledCount() const {unsigned n=0;for(const auto &c:channels)n+=c.enabled;return he?n:0;}
    unsigned pscCount() const {unsigned n=0;for(const auto &c:channels)n+=c.enabled && psc(c.number);return he?n:0;}
};

// ~crc32_le(~0, ...), the short SSID (cfg80211_calc_short_ssid).
inline uint32_t shortSsid(const uint8_t *p,unsigned length) {
    uint32_t crc=0xffffffffU;
    for(unsigned i=0;i<length;++i){crc^=p[i];for(unsigned b=0;b<8;++b)crc=(crc>>1)^(0xedb88320U&(0U-(crc&1U)));}
    return ~crc;
}

// A 6 GHz AP named in an RNR (cfg80211_colocated_ap). BSS parameters
// (802.11-2020 9.4.2.170.2): OCT recommended B0, same SSID B1, multiple
// BSSID B2, transmitted BSSID B3, member of colocated ESS B4, unsolicited
// probe responses active B5, colocated AP B6. PSD 127 is reserved.
constexpr int8_t PsdReserved=127;
struct Colocated {
    uint8_t bssid[6]={},channel=0,ssid[32]={},ssidLength=0;uint32_t shortSsid=0;
    bool shortValid=false,sameSsid=false,multiBss=false,transmitted=false,unsolicited=false,colocatedEss=false;
    int8_t psd=PsdReserved;
};
struct ColocatedList {
    static constexpr unsigned Capacity=32;
    Colocated aps[Capacity];unsigned count=0,dropped=0;
    void reset() {*this=ColocatedList();}
    // cfg80211_parse_colocated_ap over one beacon or probe response's
    // elements: needs the reporting BSS's SSID element; a malformed RNR
    // discards that BSS's entries; TBTT info of type 0 for a 6 GHz operating
    // class (131-135, 137) with BSSID and BSS parameters (length 8, 9 or at
    // least 12); disabled MLD links, invalid BSSIDs and APs that are not
    // colocated are skipped. A BSSID already listed on that channel is not
    // added again. Returns the number added.
    unsigned parse(Bytes ies) {
        const uint8_t *ssid=nullptr;unsigned ssidLength=0;bool haveSsid=false;
        for(size_t pos=0;ies.data && pos+2<=ies.size;) {
            const unsigned id=ies.data[pos],length=ies.data[pos+1];
            if(length>ies.size-pos-2)break;
            if(id==0){haveSsid=true;ssid=ies.data+pos+2;ssidLength=length;break;}
            pos+=2+length;
        }
        if(!haveSsid || ssidLength>32)return 0;
        const uint32_t own=shortSsid(ssid,ssidLength);
        Colocated found[Capacity];unsigned n=0;
        for(size_t pos=0;ies.data && pos+2<=ies.size;) {
            const unsigned id=ies.data[pos],length=ies.data[pos+1];
            if(length>ies.size-pos-2)break;
            const uint8_t *p=ies.data+pos+2,*end=p+length;pos+=2+length;
            if(id!=201)continue;
            while(end-p>=4) {
                const unsigned header=p[0],tbttLength=p[1],opClass=p[2],channel=p[3];p+=4;
                const unsigned entries=((header>>4)&15U)+1;
                if(size_t(entries)*tbttLength>size_t(end-p))return 0;
                const bool sixBand=(opClass>=131 && opClass<=135) || opClass==137;
                const bool shape=tbttLength==8 || tbttLength==9 || tbttLength>=12;
                for(unsigned e=0;e<entries;++e,p+=tbttLength) {
                    if((header&3U) || !sixBand || !shape)continue;
                    Colocated ap;ap.channel=static_cast<uint8_t>(channel);
                    for(unsigned i=0;i<6;++i)ap.bssid[i]=p[1+i];
                    uint8_t params=0;
                    if(tbttLength>9) {
                        ap.shortSsid=u32(p+7);ap.shortValid=true;params=p[11];
                        if(tbttLength>=16 && (u16(p+14)&(1U<<13)))continue;
                        if(tbttLength>=13)ap.psd=static_cast<int8_t>(p[12]);
                    } else {
                        params=p[7];if(tbttLength==9)ap.psd=static_cast<int8_t>(p[8]);
                    }
                    unsigned any=0;for(unsigned i=0;i<6;++i)any|=ap.bssid[i];
                    if(!any || (ap.bssid[0]&1))continue;
                    ap.sameSsid=params&2;ap.multiBss=params&4;ap.transmitted=params&8;
                    ap.colocatedEss=params&16;ap.unsolicited=params&32;
                    if(!(params&64))continue;
                    if(ap.sameSsid) {
                        ap.shortSsid=own;ap.shortValid=true;ap.ssidLength=static_cast<uint8_t>(ssidLength);
                        for(unsigned i=0;i<ssidLength;++i)ap.ssid[i]=ssid[i];
                    }
                    bool duplicate=false;
                    for(unsigned i=0;i<n;++i)if(found[i].channel==ap.channel && same(found[i].bssid,ap.bssid,6))duplicate=true;
                    if(!duplicate && n<Capacity)found[n++]=ap;
                }
            }
            if(p!=end)return 0;
        }
        unsigned added=0;
        for(unsigned i=0;i<n;++i) {
            bool duplicate=false;
            for(unsigned j=0;j<count;++j)if(aps[j].channel==found[i].channel && same(aps[j].bssid,found[i].bssid,6))duplicate=true;
            if(duplicate)continue;
            if(count==Capacity){++dropped;continue;}
            aps[count++]=found[i];++added;
        }
        return added;
    }
};

// cfg80211_find_ssid_match.
inline bool ssidMatch(const Colocated &ap,const BSSupplicantScan &r) {
    for(unsigned i=0;i<r.ssidCount;++i) {
        const auto &s=r.ssids[i];
        if(!s.length){if(ap.multiBss && !ap.transmitted)continue;return true;}
        if(ap.ssidLength && ap.ssidLength==s.length){if(same(ap.ssid,s.data,s.length))return true;}
        else if(ap.shortValid && ap.shortSsid==shortSsid(s.data,s.length))return true;
    }
    return false;
}

// HE 6 GHz Band Capabilities (ext 59): ht::heSixCapability.
inline uint16_t heSixGhzCapability(const ht::Own &o) {return ht::heSixCapability(o);}
// The 6 GHz band segment of the probe request (ieee80211_put_preq_ies_band
// for NL80211_BAND_6GHZ): the 5 GHz rate set (the 6 GHz sband uses it), the
// HE capabilities without a connection limit, (#673) the EHT capabilities
// without one when EHT is ours, the HE 6 GHz capabilities; the HE and EHT
// elements are the 6 GHz sband's.
struct ProbeElements {uint8_t bytes[10+36+sizeof(ht::EhtElement::bytes)+5]={};unsigned length=0;};
inline ProbeElements probeElements(const ht::Own &o,bool minimal=false) {
    ProbeElements e;if(!o.he)return e;
    const uint8_t rates[]={1,8,0x8c,18,0x98,36,0xb0,72,96,108};
    for(auto b:rates)e.bytes[e.length++]=b;
    // ieee80211_put_preq_ies_band stops after the rate IEs for MIN_CONTENT.
    if(minimal)return e;
    const auto he=ht::heCapabilityElement(ht::heOwn(o,ht::Band::Ghz6),160);
    for(unsigned i=0;i<he.length;++i)e.bytes[e.length++]=he.bytes[i];
    if(o.eht) {
        const auto eht=ht::ehtCapabilityElement(o,ht::Band::Ghz6,320);
        for(unsigned i=0;i<eht.length;++i)e.bytes[e.length++]=eht.bytes[i];
    }
    const uint16_t cap=heSixGhzCapability(o);
    const uint8_t six[]={255,3,59,static_cast<uint8_t>(cap),static_cast<uint8_t>(cap>>8)};
    for(auto b:six)e.bytes[e.length++]=b;
    return e;
}

// The 6 GHz part of a split scan. cfg80211_scan_6ghz chooses its channels
// (the request's PSC channels unless a single directed SSID is known to be
// in a colocated ESS, then the channels of matching colocated APs; wpa_supplicant
// leaves NL80211_SCAN_FLAG_COLOCATED_6GHZ set), and iwlwifi turns them into
// the UMAC request (scan_6ghz: channel flags 0 plus PSC_NO_FILTER for a
// wildcard request, short SSIDs and BSSIDs in the probe parameters, per
// channel bitmaps or FORCE_PASSIVE, DONT_TOGGLE_ANT).
constexpr uint32_t ChannelUnsolicited=1U<<24,ChannelPscNoListen=1U<<25,ChannelForcePassive=1U<<26,ChannelBand6=2U<<30;
constexpr uint8_t ChannelPscNoFilter=1U<<6,Flags2DontToggleAntenna=1U<<2;
struct Plan {unsigned requested=0,channels=0,colocated=0,passive=0;bool needPsc=true;};
inline bool build(const BSSupplicantScan &r,const Band &band,const ColocatedList &list,const ht::Own &own,
                  const uint8_t address[6],uint32_t uid,wire::ScanRequest &out,
                  SupplicantScan::Type type=SupplicantScan::Type::Unassociated,Plan *plan=nullptr,bool minimal=false) {
    Plan local;Plan &p=plan?*plan:local;p=Plan();
    if(!SupplicantScan::valid(r) || !address || (address[0]&1) || uid>3 || !band.he)return false;
    unsigned any=0;for(unsigned i=0;i<6;++i)any|=address[i];if(!any)return false;
    // The request's 6 GHz channels: enabled ones, all or those listed.
    bool requested[Count]={};
    for(unsigned i=0;i<Count;++i) {
        if(!band.channels[i].enabled)continue;
        bool selected=!r.frequencyCount;
        for(unsigned j=0;j<r.frequencyCount;++j)if(r.frequencies[j]==frequency(band.channels[i].number))selected=true;
        requested[i]=selected;p.requested+=selected;
    }
    if(!p.requested)return false;
    if(list.count && r.ssidCount==1 && r.ssids[0].length)
        for(unsigned a=0;a<list.count;++a)if(list.aps[a].colocatedEss && ssidMatch(list.aps[a],r)){p.needPsc=false;break;}
    // The 6 GHz request's channel list and colocated-AP parameters.
    uint8_t channels[Count]={};unsigned n=0;
    struct Param {uint8_t index;const Colocated *ap;bool pscNoListen;};
    Param params[ColocatedList::Capacity];unsigned np=0;
    auto add=[&](unsigned channel)->unsigned {
        for(unsigned i=0;i<n;++i)if(channels[i]==channel)return i;
        channels[n]=static_cast<uint8_t>(channel);return n++;
    };
    for(unsigned i=0;i<Count;++i)if(requested[i] && p.needPsc && psc(band.channels[i].number))add(band.channels[i].number);
    for(unsigned a=0;a<list.count;++a) {
        const auto &ap=list.aps[a];const unsigned index=indexOf(ap.channel);
        if(index>=Count || !requested[index])continue;
        if(r.ssidCount && !ssidMatch(ap,r))continue;
        if(!r.ssidCount && ap.multiBss && !ap.transmitted)continue;
        params[np++]={static_cast<uint8_t>(add(ap.channel)),&ap,psc(ap.channel) && !p.needPsc};
    }
    p.colocated=np;
    if(!n)return false;
    SupplicantScan::general(r,uid,type,out);
    out.general.flags2=Flags2DontToggleAntenna;
    out.aps[0]=10;out.aps[1]=2;
    // iwl_mld_scan_fill_6g_chan_list: directed SSIDs first (as short SSIDs
    // with their hidden-SSID probe), then the colocated short SSIDs and BSSIDs.
    unsigned shorts=0,bssids=0;
    for(unsigned j=0;j<r.ssidCount && shorts<8;++j) {
        if(!r.ssids[j].length)continue;
        out.shortSsids[shorts]=shortSsid(r.ssids[j].data,r.ssids[j].length);
        out.ssids[shorts].id=0;out.ssids[shorts].length=r.ssids[j].length;
        for(unsigned k=0;k<r.ssids[j].length;++k)out.ssids[shorts].data[k]=r.ssids[j].data[k];
        ++shorts;
    }
    for(unsigned j=0;j<np;++j) {
        const auto &ap=*params[j].ap;
        if(ap.shortValid) {
            unsigned k=0;for(;k<shorts;++k)if(out.shortSsids[k]==ap.shortSsid)break;
            if(k==shorts && shorts<8)out.shortSsids[shorts++]=ap.shortSsid;
        }
        unsigned k=0;for(;k<bssids;++k)if(same(out.bssids[k],ap.bssid,6))break;
        if(k==bssids && bssids<16){for(unsigned b=0;b<6;++b)out.bssids[bssids][b]=ap.bssid[b];++bssids;}
    }
    out.shortCount=static_cast<uint8_t>(shorts);out.bssidCount=static_cast<uint8_t>(bssids);
    // iwl_mld_scan_cfg_channels_6g. A fragmented scan probes fewer short
    // SSIDs and BSSIDs per channel, so each fragment's dwell stays short.
    const bool fragmented=type==SupplicantScan::Type::Fragmented;
    for(unsigned i=0;i<n;++i) {
        const unsigned channel=channels[i];const bool isPsc=psc(channel);
        // Linux tests the request's parameter count, not this channel's.
        if(!isPsc && !np && r.ssidCount)continue;
        auto &cfg=out.channels[out.count];cfg={};cfg.number=static_cast<uint8_t>(channel);cfg.iterations=1;
        bool unsolicited=false,noListen=false,forcePassive=false,allowPassive=true;int8_t psd=PsdReserved;
        for(unsigned j=0;j<np;++j) {
            if(params[j].index!=i)continue;
            const auto &ap=*params[j].ap;unsolicited|=ap.unsolicited;
            if(ap.psd!=PsdReserved && (psd==PsdReserved || psd<ap.psd))psd=ap.psd;
            noListen|=params[j].pscNoListen;
        }
        unsigned maxShort=2,maxBssid=6;
        if(fragmented){if(isPsc || unsolicited){maxShort=1;maxBssid=3;}}
        else if((!isPsc || noListen) && !unsolicited){maxShort=3;maxBssid=9;}
        uint32_t shortBitmap=0,bssidBitmap=0;unsigned nShort=0,nBssid=0;
        for(unsigned j=0;j<np;++j) {
            if(params[j].index!=i)continue;
            const auto &ap=*params[j].ap;bool found=false;
            for(unsigned k=0;k<shorts && nShort<maxShort;++k) {
                if(ap.unsolicited || out.shortSsids[k]!=ap.shortSsid)continue;
                if(shortBitmap&(1U<<k)){found=true;break;}
                if(3*nShort>nBssid && !out.ssids[k].length)break;
                if(out.ssids[k].length)allowPassive=false;
                shortBitmap|=1U<<k;++nShort;found=true;break;
            }
            if(found)continue;
            for(unsigned k=0;k<bssids;++k) {
                if(!same(out.bssids[k],ap.bssid,6))continue;
                if(bssidBitmap&(1U<<k))break;
                if(nBssid<maxBssid){bssidBitmap|=1U<<k;++nBssid;}else forcePassive=true;
                break;
            }
        }
        uint32_t flags=ChannelBand6;
        if(isPsc && noListen)flags|=ChannelPscNoListen;
        if(unsolicited)flags|=ChannelUnsolicited;
        if((allowPassive && forcePassive) || (!(bssidBitmap|shortBitmap) && !isPsc)){flags|=ChannelForcePassive;++p.passive;}
        else flags|=bssidBitmap|(shortBitmap<<16);
        cfg.flags=flags;cfg.psd=static_cast<uint8_t>(psd);++out.count;
    }
    if(!out.count)return false;
    out.channelFlags=(!r.ssidCount || (r.ssidCount==1 && !r.ssids[0].length))?ChannelPscNoFilter:0;
    const auto elements=probeElements(own,minimal);
    SupplicantScan::probe(out,address,elements.bytes,elements.length);
    p.channels=out.count;
    return true;
}

// One supplicant scan split as cfg80211 splits it: the 2.4/5 GHz part
// first, then (unless it was aborted) the 6 GHz part built from the RNRs the
// first part heard. cfg80211 also reads RNRs from older cached BSSes; the
// kernel here keeps no BSS table, so the list is this scan's.
struct Scan {
    bool pending=false,second=false;ColocatedList colocated;
    uint32_t frames=0,lastChannels=0,lastColocated=0,parts=0,powerMismatch=0;
    // The request asks for 6 GHz: no frequency list (all) or a 6 GHz one.
    static bool wants(const BSSupplicantScan &r,const Band &band) {
        if(!band.enabledCount())return false;
        if(!r.frequencyCount)return true;
        for(unsigned i=0;i<r.frequencyCount;++i)if(band.usable(channelOf(r.frequencies[i])))return true;
        return false;
    }
    void begin(bool sixGhz){pending=sixGhz;second=false;colocated.reset();}
    void end(){pending=second=false;}
};

// The RX descriptor's PHY band (iwl_rx_mpdu_desc mac_phy_band B6-7: PHY_BAND_5
// 0, PHY_BAND_24 1, PHY_BAND_6 2) and channel to a frequency, as
// iwl_mld_fill_rx_status_band_freq does; 0 when unknown.
// #673 scan.c cfg80211_6ghz_power_type_valid with cfg80211_6ghz_power_type
// (include/net/cfg80211.h, v7.3): the AP's regulatory info from the HE
// Operation 6 GHz control (B3-6): LPI, indoor LPI, role not relevant (7)
// and the old indoor SP (4) are LPI, valid on any channel; SP (1) needs AFC
// client support, VLP (2) VLP client support, indoor SP (8) is SP with AFC
// and LPI without; no 6 GHz operation or another value is unset, invalid.
// cfg80211 keeps such a BSS but marks it unusable for a connection
// (NL80211_BSS_CANNOT_USE_6GHZ_PWR_MISMATCH); this channel cannot carry that
// mark to the supplicant, so the frame is not reported.
enum class Power:uint8_t {Lpi,Sp,Vlp,Unset};
// cfg80211_6ghz_power_type: the AP's power type from the 6 GHz Operation
// control (the mapping above); indoor SP is LPI for a client without AFC.
inline Power powerType(uint8_t control,bool noAfcClient) {
    switch((control>>3)&0xfU) {
    case 0:case 3:case 4:case 7:return Power::Lpi;
    case 1:return Power::Sp;
    case 2:return Power::Vlp;
    case 8:return noAfcClient?Power::Lpi:Power::Sp;
    default:return Power::Unset;
    }
}
inline bool powerTypeValid(Bytes ies,const Channel &channel) {
    ht::Elements e;e.parse(ies);
    if(!e.heOp.present || !e.heOp.sixGhz.present)return false;
    switch(powerType(e.heOp.sixGhz.control,channel.noAfcClient)) {
    case Power::Lpi:return true;
    case Power::Sp:return !channel.noAfcClient;
    case Power::Vlp:return !channel.noVlpClient;
    default:return false;
    }
}
inline bool powerTypeValid(Bytes ies,const Band &band,unsigned number) {
    const unsigned i=indexOf(number);return i<Count && powerTypeValid(ies,band.channels[i]);
}
inline unsigned rxFrequency(uint8_t macPhyBand,unsigned channel) {
    switch(macPhyBand>>6) {
    case 1:return channel==14?2484:channel>=1 && channel<14?2407+channel*5:0;
    case 0:return channel>=32 && channel<=196?5000+channel*5:0;
    case 2:return indexOf(channel)<Count?frequency(channel):0;
    default:return 0;
    }
}
inline bool rxSixGhz(uint8_t macPhyBand) {return (macPhyBand>>6)==2;}

// #673 power.c iwl_mld_send_ap_tx_power_constraint_cmd for a station: only
// on a 6 GHz link (sent after its activation), link id 0, AP type from the
// power type mac80211 stored at connection (mlme.c ieee80211_prep_channel:
// cfg80211_6ghz_power_type of the HE 6 GHz Operation; IWL_6GHZ_AP_TYPE_LPI
// 0, SP 1, VLP 2; without one iwl_mld_set_ap_power_type fails and nothing
// is sent), and iwl_mld_tpe_sta_cmd_data: per entry the lower of the local
// and regulatory client values of the default category, EIRP and PSD, from
// the scanned envelope rearranged to the chandef used.
inline bool txPowerConstraints(const ht::Link &link,const Band &band,wire::TxPowerConstraints &cmd) {
    cmd={};const auto &c=link.chandef;const auto &op=link.bss.heOp.sixGhz;
    const unsigned i=indexOf(c.control);
    if(!link.selected || c.band!=ht::Band::Ghz6 || !c.he || i>=Count || !link.bss.heOp.present || !op.present)return false;
    const auto type=powerType(op.control,band.channels[i].noAfcClient);
    if(type==Power::Unset)return false;
    cmd.apType=static_cast<uint16_t>(type);
    const auto tpe=ht::rearrange(link.bss.tpe,ht::sixApChandef(c.control,link.bss,c.eht),c);
    for(unsigned k=0;k<5;++k)cmd.eirp[k]=tpe.local[0].power[k]<tpe.client[0].power[k]?tpe.local[0].power[k]:tpe.client[0].power[k];
    for(unsigned k=0;k<16;++k)cmd.psd[k]=tpe.psdLocal[0].power[k]<tpe.psdClient[0].power[k]?tpe.psdLocal[0].power[k]:tpe.psdClient[0].power[k];
    return true;
}

// #673 6 GHz nodes. net80211 keeps its channels in ic_channels[] indexed by
// IEEE number, and the 6 GHz numbers (1, 5, ... 233) clash with the 2.4/5
// GHz ones. A 6 GHz node's ni_chan points into a parallel table of Count
// entries in Band order instead, so the table a channel pointer lies in is
// its band (mac80211 keeps the band in struct ieee80211_channel). Entries
// carry 5955 + 20 i MHz and the 5 GHz flags (OFDM only, the band's passive
// mark), 0 while the band closes the channel: a node on a channel a new map
// closes sees it at once, as for 2.4/5 GHz.
template<class C> inline void channelTable(const Band &b,C (&table)[Count],uint16_t ofdm,uint16_t passive) {
    for(unsigned i=0;i<Count;++i) {
        auto &c=table[i];c.ic_freq=static_cast<uint16_t>(frequency(channelAt(i)));
        c.ic_flags=b.usable(channelAt(i))?static_cast<uint16_t>(ofdm|(b.channels[i].passive?passive:0)):0;
    }
}
// The 6 GHz channel number of a channel pointer, 0 when it is not in the table.
template<class C> inline unsigned numberOf(const C (&table)[Count],const C *c) {
    for(unsigned i=0;i<Count;++i)if(c==&table[i])return channelAt(i);
    return 0;
}
// The 6 GHz permissions chandef selection reads (indexed by channel number),
// as iwl_nvm_get_regdom_bw_flags builds the rules from an applied map: NVM
// 80/160 MHz bits clear NO_80MHZ/NO_160MHZ, and the response's capability
// allows 80, 160 and 320 MHz (REG_CAPA_V5 bits 4, 3, 16). `flags` is the
// map in UHB order (Regulatory::flags), the 6 GHz entries from NvmFirst;
// before a map the NVM flags (iwl_get_channel_flags) with every capability.
inline void permissions(const Band &b,const uint32_t *flags,unsigned count,uint32_t capabilities,ht::Permission (&six)[234]) {
    for(auto &p:six)p=ht::Permission();
    for(unsigned i=0;i<Count;++i) {
        const unsigned n=channelAt(i);if(!b.usable(n))continue;
        const uint32_t f=flags && NvmFirst+i<count?flags[NvmFirst+i]:0;auto &p=six[n];
        p.enabled=true;p.noVlpClient=b.channels[i].noVlpClient;p.noAfcClient=b.channels[i].noAfcClient;
        p.eighty=(f&ht::ChannelWidth80) && (capabilities&ht::RegulatoryAllow80);
        p.oneSixty=(f&ht::ChannelWidth160) && (capabilities&ht::RegulatoryAllow160);
        p.threeTwenty=(capabilities&ht::RegulatoryAllow320)!=0;
    }
}

// A 6 GHz beacon or probe response (MAC header and body, no FCS) read the
// way net80211's ieee80211_recv_probe_resp fills a node: BSSID (addr3),
// timestamp, beacon interval, capabilities, SSID, Supported and Extended
// Supported Rates (merged up to 15, ieee80211_setup_rates), the TIM's DTIM
// period and the elements after the fixed fields (ni_rsnie_tlv). Malformed
// elements, a group BSSID or an SSID over 32 bytes reject the frame.
struct Beacon {
    static constexpr unsigned MaxRates=15;
    uint8_t bssid[6]={},tstamp[8]={},ssid[32]={},rates[MaxRates]={};
    uint8_t ssidLength=0,rateCount=0,dtimPeriod=0;uint16_t interval=0,capabilities=0;
    Bytes elements={nullptr,0};
    bool parse(Bytes frame,bool mlSix=false) {
        *this=Beacon();const auto *p=frame.data;
        if(!p || frame.size<36 || (p[0]!=0x80 && p[0]!=0x50) || (p[16]&1))return false;
        const uint8_t *supported=nullptr,*extended=nullptr;bool haveSsid=false;const uint8_t *profileIndex=nullptr;
        for(size_t pos=36;pos<frame.size;) {
            if(frame.size-pos<2 || p[pos+1]>frame.size-pos-2)return false;
            const uint8_t id=p[pos],length=p[pos+1];const uint8_t *e=p+pos;
            if(id==0 && !haveSsid){if(length>32)return false;haveSsid=true;ssidLength=length;for(unsigned i=0;i<length;++i)ssid[i]=e[2+i];}
            else if(id==1 && !supported)supported=e;
            else if(id==50 && !extended)extended=e;
            else if(id==5 && length>=2 && !dtimPeriod)dtimPeriod=e[3];
            else if(id==85 && length>=3 && !profileIndex)profileIndex=e;
            pos+=2U+length;
        }
        if(!haveSsid || (!supported && (!mlSix || extended)))return false;
        // ieee80211_get_dtim takes the profile's DTIM over the inherited TIM.
        if(profileIndex)dtimPeriod=profileIndex[3];
        for(unsigned i=0;i<6;++i)bssid[i]=p[16+i];
        for(unsigned i=0;i<8;++i)tstamp[i]=p[24+i];
        interval=u16(p+32);capabilities=u16(p+34);
        // A 6 GHz AP may omit both rate IEs. mac80211's
        // ieee80211_assoc_add_rates then sends the station's band rates;
        // these are the same OFDM rates as the BE201 6 GHz probe request.
        if(!supported) {
            const uint8_t ofdm[]={0x8c,18,0x98,36,0xb0,72,96,108};
            for(auto rate:ofdm)rates[rateCount++]=rate;
        }
        for(unsigned i=0;supported && i<supported[1] && rateCount<MaxRates;++i)rates[rateCount++]=supported[2+i];
        if(extended)for(unsigned i=0;i<extended[1] && rateCount<MaxRates;++i)rates[rateCount++]=extended[2+i];
        elements={p+36,frame.size-36};
        return rateCount!=0;
    }
};

} }
