// SPDX-License-Identifier: BSD-3-Clause
// HT/VHT station negotiation for one BSS link: element parsing, our own
// capabilities, association request elements, channel width selection and the
// derived STA_CONFIG/LINK_CONFIG/TLC_MNG_CONFIG fields. Pure and host-testable.
//
// References (Linux c03c1a14507dfaf8b856c2608f9ac216021fc222, iwlwifi BSD
// alternative): iwl-nvm-utils.c:39-119 iwl_init_ht_hw_capab, iwl-nvm-parse.c:
// 456-551 iwl_init_vht_hw_capab and 1607-1702 iwl_nvm_get_regdom_bw_flags,
// mld/tlc.c, mld/sta.c:46-100 and 461-600, mld/link.c:172-260, mld/phy.c:
// 100-176, fw/api/{rs,phy-ctxt,mac,mac-cfg,sta,nvm-reg}.h, cfg/rf-fm.c.
// Element layouts: IEEE 802.11-2020 9.4.2.55/56/157/158 and the WMM
// specification, as named in hostap src/common/ieee802_11_defs.h (2.12).
// mac80211 (net/mac80211) is not in the pinned references; the behaviour taken
// from it (mlme.c ieee80211_add_ht_ie/ieee80211_add_vht_ie, element split
// lists, chandef selection and downgrade, ht.c/vht.c capability intersection,
// util.c WMM defaults, the non-STRICT assoc-response fallback to beacon
// elements) is written from knowledge of upstream mac80211 and marked
// "mac80211" below. The #669 160 MHz behaviour cites net/mac80211 and
// net/wireless files of the pinned tree (refs/linux), which now carries them.
#pragma once
#include "Protocol.hpp"
#include "Wire.hpp"
namespace bigsurf { namespace ht {

// HT Capabilities Information (802.11-2020 Figure 9-334).
constexpr uint16_t HtLdpc=1U<<0,HtWidth40=1U<<1,HtSmpsMask=3U<<2,HtSmpsDisabled=3U<<2,HtGreenfield=1U<<4,
    HtSgi20=1U<<5,HtSgi40=1U<<6,HtTxStbc=1U<<7,HtRxStbcMask=3U<<8,HtRxStbc1=1U<<8,HtDelayedBa=1U<<10,
    HtMaxAmsdu=1U<<11,HtDsssCck40=1U<<12;
// A-MPDU parameters: maximum length exponent 0-1, minimum MPDU start spacing
// 2-4 (net80211 IEEE80211_AMPDU_PARAM_SS_4 = 5 << 2 is 4 us).
constexpr uint8_t AmpduFactor64k=3,AmpduSpacing4us=5;
// VHT Capabilities Information (Figure 9-610).
constexpr uint32_t VhtMaxMpduMask=3U,VhtWidthMask=3U<<2,VhtRxLdpc=1U<<4,VhtSgi80=1U<<5,VhtSgi160=1U<<6,
    VhtTxStbc=1U<<7,VhtRxStbcMask=7U<<8,VhtRxStbc1=1U<<8,VhtSuBeamformer=1U<<11,VhtSuBeamformee=1U<<12,
    VhtBeamformeeStsShift=13,VhtMuBeamformer=1U<<19,VhtMuBeamformee=1U<<20,VhtAmpduExpShift=23,
    VhtAmpduExpMask=7U<<23,VhtRxAntennaPattern=1U<<28,VhtTxAntennaPattern=1U<<29;
constexpr uint16_t VhtExtNssBwCapable=1U<<13;
// #669 Supported Channel Width Set B2-B3 (1: 160 MHz, 2: 160 and 80+80) and
// Extended NSS BW Support B30-B31.
constexpr uint32_t VhtWidth160=1U<<2,VhtWidth160And8080=2U<<2,VhtExtNssBwMask=3U<<30;
// fw/api/nvm-reg.h:179-187 NVM_MAC_SKU_FLAGS_*.
constexpr uint32_t SkuBand52=1U<<1,Sku11n=1U<<2,Sku11ac=1U<<3,Sku11ax=1U<<4,SkuMimoDisabled=1U<<5;

struct HtCapability {bool present=false;uint16_t info=0;uint8_t ampdu=0,mcs[16]={};};
struct HtOperation {bool present=false;uint8_t primary=0,param=0;uint16_t mode=0;};
struct VhtCapability {bool present=false;uint32_t info=0;uint16_t rxMcs=0xffff,rxHighest=0,txMcs=0xffff,txHighest=0;};
struct VhtOperation {bool present=false;uint8_t width=0,center0=0,center1=0;};
// #90: what a BSS offers beyond VHT, read for the registry only (nothing
// here is negotiated yet). Element ID Extension 35/36/108/106 (802.11ax-2021
// 9.4.2.248/249, 802.11be 9.4.2.313/311; hostap ieee802_11_defs.h).
// HE PHY B0: channel width set (2.4 GHz 40 B1, 5/6 GHz 40/80 B2, 160 B3,
// 80+80 B4); the <=80 MCS map always follows, 160 and 80+80 maps only with
// their width bit. HE Operation parameters B14 VHT info, B15 co-hosted BSS,
// B17 6 GHz info {primary, control (width B0-1: 20/40/80/160), CCFS0,
// CCFS1, minimum rate}. EHT PHY B1 of octet 0: 320 MHz in 6 GHz. EHT
// Operation B0 information present {control (width B0-2, 4 = 320), CCFS0,
// CCFS1}.
constexpr uint8_t HeWidth40In24=1U<<1,HeWidth80In5=1U<<2,HeWidth160In5=1U<<3,HeWidth8080In5=1U<<4,EhtWidth320In6=1U<<1;
// #670 HE (802.11ax-2021 9.4.2.248) as mac80211 keeps it: MAC 6 octets, PHY
// 11, the MCS/NSS maps PHY B0 selects, then PPE Thresholds when PHY B6.7 is
// set (ieee80211_he_capa_size_ok). ieee80211_he_ppe_size: header NSS_M1
// B0-2, RU index bitmask B3-6, two 3-bit values per NSS and RU, 7 header bits.
inline unsigned hePpeSize(uint8_t header,uint8_t phy6) {
    if(!(phy6&0x80))return 0;
    unsigned ru=0;for(unsigned b=(header>>3)&15U;b;b>>=1)ru+=b&1U;
    return (ru*((header&7U)+1U)*6U+7U+7U)/8U;
}
struct HeCapability {bool present=false;uint8_t widths=0,mac[6]={},phy[11]={},ppe[25]={},ppeLength=0;
    uint16_t rxMcs80=0xffff,txMcs80=0xffff,rxMcs160=0xffff,txMcs160=0xffff,rxMcs8080=0xffff,txMcs8080=0xffff;};
// #673 control is the whole control octet: width B0-1, duplicate beacon
// B2, regulatory info B3-6 (IEEE80211_HE_6GHZ_OPER_CTRL_REG_INFO 0x78).
struct SixGhzOperation {bool present=false;uint8_t primary=0,width=0,center0=0,center1=0,control=0;};
// #673 HE 6 GHz Band Capabilities (ext 59), the le16 capa field.
struct HeSixCapability {bool present=false;uint16_t info=0;};
// params is mac80211's le32 he_oper_params: the three parameter octets and
// the BSS Color Information octet (color B24-29, partial B30, disabled B31);
// basicMcs the Basic HE-MCS And NSS Set.
struct HeOperation {bool present=false;uint32_t params=0;uint16_t basicMcs=0;uint8_t vht[3]={};SixGhzOperation sixGhz;};
constexpr uint32_t HeOpPeDurationMask=7U,HeOpRtsShift=4,HeOpRtsMask=0x3ffU<<4,HeOpVhtInfo=1U<<14,HeOpCoHosted=1U<<15,
    HeOpSixGhz=1U<<17,HeOpColorShift=24,HeOpColorMask=0x3fU<<24,HeOpColorDisabled=1U<<31;
// MU EDCA Parameter Set (ext 38, 9.4.2.251): QoS info, then the AC_BE,
// AC_BK, AC_VI, AC_VO records {ACI/AIFSN, ECWmin/ECWmax, MU EDCA timer}.
// UORA Parameter Set (ext 37): the OCW range octet.
struct MuEdcaAc {uint8_t aifsn=0,ecw=0,timer=0;};
struct MuEdca {bool present=false;uint8_t qosInfo=0;MuEdcaAc ac[4];};
struct Uora {bool present=false;uint8_t range=0;};
// #673 Transmit Power Envelope elements (195), as mac80211 parse.c
// ieee80211_parse_tpe keeps them after ieee80211_valid_tpe_element
// (include/linux/ieee80211.h). Information B0-2 count, B3-5 interpretation
// (0 local EIRP, 1 local EIRP PSD, 2 regulatory client EIRP, 3 regulatory
// client EIRP PSD), B6-7 category (0 default, 1 subordinate, others make
// the element invalid). EIRP: count <= 3 gives count + 1 powers (20, 40,
// 80, 160 MHz) and, with count 3, a fifth (320 MHz) when the element is
// longer. PSD: count <= 4; count 0 is one power for all 16 subchannels,
// otherwise N = 2^(count-1) powers, then an optional extension byte whose
// B0-3 give K more (at most 16 in all). A later element of the same kind
// and category replaces an earlier one; entries never given stay 127 (no
// constraint, ieee80211_clear_tpe).
struct Tpe {
    static constexpr int8_t NoLimit=127;
    struct Eirp {bool valid=false;uint8_t count=0;int8_t power[5]={NoLimit,NoLimit,NoLimit,NoLimit,NoLimit};};
    struct Psd {bool valid=false;uint8_t count=0,n=0;
        int8_t power[16]={NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,
                          NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,NoLimit,NoLimit};};
    Eirp local[2],client[2];Psd psdLocal[2],psdClient[2];
    static bool validElement(const uint8_t *p,unsigned length) {
        if(length<1)return false;
        const unsigned count=p[0]&7U,interpret=(p[0]>>3)&7U,category=p[0]>>6;
        if(category>1)return false;
        unsigned needed=1;
        if(interpret==0 || interpret==2){if(count>3)return false;needed+=count+1;return length>=needed;}
        if(interpret==1 || interpret==3) {
            if(count>4)return false;
            const unsigned n=count?1U<<(count-1):1U;needed+=n;if(length<needed)return false;
            if(length>needed){needed+=1U+(p[needed]&0xfU);if(length<needed)return false;}
            return true;
        }
        return false;
    }
    void element(const uint8_t *p,unsigned length) {
        if(!validElement(p,length))return;
        const unsigned count=p[0]&7U,interpret=(p[0]>>3)&7U,category=p[0]>>6;const uint8_t *v=p+1;
        if(interpret==0 || interpret==2) {
            auto &e=interpret==0?local[category]:client[category];e.valid=true;
            for(unsigned i=0;i<=count;++i)e.power[i]=static_cast<int8_t>(v[i]);
            e.count=static_cast<uint8_t>(count+1);
            if(count==3 && length>1U+count+1U){e.power[4]=static_cast<int8_t>(v[4]);e.count=5;}
            return;
        }
        auto &d=interpret==1?psdLocal[category]:psdClient[category];d.valid=true;
        if(!count){for(auto &x:d.power)x=static_cast<int8_t>(v[0]);d.count=16;return;}
        const unsigned n=1U<<(count-1);
        for(unsigned i=0;i<n;++i)d.power[i]=static_cast<int8_t>(v[i]);
        d.count=static_cast<uint8_t>(n);d.n=static_cast<uint8_t>(n);
        if(length>1U+n) {
            unsigned k=v[n]&0xfU;if(k>16U-n)k=16U-n;
            for(unsigned i=0;i<k;++i)d.power[n+i]=static_cast<int8_t>(v[n+1+i]);
            d.count=static_cast<uint8_t>(d.count+k);
        }
    }
};
// #671 EHT Capabilities (802.11be 9.4.2.313) as mac80211 keeps them
// (ieee80211_eht_capa_size_ok, eht.c ieee80211_eht_cap_ie_to_sta_eht_cap):
// MAC 2 octets, PHY 9, the Supported EHT-MCS And NSS Set whose size the HE
// PHY B0 width set of the same frame selects (ieee80211_eht_mcs_nss_size:
// 3 octets each for <=80, 160 and, with EHT PHY B0.1, 320 MHz; 3 from an AP
// and 4 from a 20 MHz-only non-AP STA when no width bit is set), then EHT
// PPE Thresholds with PHY B5.3. mcs is the 9-octet ieee80211_eht_mcs_nss_supp
// (bw._80, bw._160, bw._320; each octet RX NSS B0-3, TX NSS B4-7 for MCS
// 0-9, 10-11, 12-13), zero past what the element carried.
constexpr uint8_t EhtPhy0Ru242=0x04,EhtPhy5PpePresent=0x08,EhtPhy5ExtraLtf=0x40;
inline unsigned ehtMcsNssSize(uint8_t hePhy0,uint8_t ehtPhy0,bool fromAp) {
    if(hePhy0&HeWidth40In24)return 3;
    unsigned n=0;
    if(hePhy0&HeWidth80In5)n+=3;
    if(hePhy0&HeWidth160In5)n+=3;
    if(ehtPhy0&EhtWidth320In6)n+=3;
    return n?n:fromAp?3:4;
}
// ieee80211_eht_ppe_size: NSS B0-3 and RU index bitmask B4-8 of the 16-bit
// header, two 3-bit values per NSS and RU, 9 header bits.
inline unsigned ehtPpeSize(uint16_t header,uint8_t phy5) {
    if(!(phy5&EhtPhy5PpePresent))return 0;
    unsigned ru=0;for(unsigned b=(header>>4)&0x1fU;b;b>>=1)ru+=b&1U;
    return (ru*((header&0xfU)+1U)*6U+9U+7U)/8U;
}
struct EhtCapability {bool present=false;uint8_t mac[2]={},phy[9]={},mcs[9]={},mcsLength=0,ppe[32]={},ppeLength=0;};
// EHT Operation (9.4.2.311, ieee80211_eht_oper_size_ok): parameters (B0
// information present, B1 disabled subchannel bitmap present), the Basic
// EHT-MCS And NSS Set (4 octets, MCS 0-7, 8-9, 10-11, 12-13), then with B0
// {control (width B0-2: 20/40/80/160/320), CCFS0, CCFS1} and with B1 the
// disabled subchannel bitmap (ieee80211_eht_oper_dis_subchan_bitmap).
struct EhtOperation {bool present=false,info=false;uint8_t params=0,basic[4]={},width=0,center0=0,center1=0;uint16_t punctured=0;};
// One WMM AC parameter record, indexed by ACI (0 BE, 1 BK, 2 VI, 3 VO).
struct WmmAc {uint8_t aifsn=0,ecwMin=0,ecwMax=0;bool acm=false;uint16_t txop=0;};
struct Wmm {bool present=false,parameter=false;uint8_t qosInfo=0,seen=0;WmmAc ac[4];};
struct Elements {
    HtCapability htCap;HtOperation htOp;VhtCapability vhtCap;VhtOperation vhtOp;Wmm wmm;
    HeCapability heCap;HeOperation heOp;EhtCapability ehtCap;EhtOperation ehtOp;MuEdca muEdca;Uora uora;HeSixCapability heSixCap;
    Tpe tpe;
    bool erpPresent=false;uint8_t erp=0;
    // Tolerant TLV walk: a truncated trailing element ends the list (net80211
    // saves one byte past the probe-response body). The first instance of an
    // element wins. Undersized elements are ignored, as mac80211's parser does.
    void extension(unsigned ext,const uint8_t *p,unsigned length) {
        if(ext==35 && length>=21 && !heCap.present) {
            unsigned need=21+((p[6]&HeWidth160In5)?4:0)+((p[6]&HeWidth8080In5)?4:0);
            if(length<need)return;
            unsigned ppe=0;
            if(p[12]&0x80){if(length<need+1)return;ppe=hePpeSize(p[need],p[12]);}
            if(length<need+ppe || ppe>sizeof(heCap.ppe))return;
            heCap.present=true;heCap.widths=p[6];
            for(unsigned i=0;i<6;++i)heCap.mac[i]=p[i];
            for(unsigned i=0;i<11;++i)heCap.phy[i]=p[6+i];
            heCap.rxMcs80=u16(p+17);heCap.txMcs80=u16(p+19);unsigned at=21;
            if(p[6]&HeWidth160In5){heCap.rxMcs160=u16(p+at);heCap.txMcs160=u16(p+at+2);at+=4;}
            if(p[6]&HeWidth8080In5){heCap.rxMcs8080=u16(p+at);heCap.txMcs8080=u16(p+at+2);at+=4;}
            heCap.ppeLength=static_cast<uint8_t>(ppe);for(unsigned i=0;i<ppe;++i)heCap.ppe[i]=p[at+i];
        } else if(ext==36 && length>=6 && !heOp.present) {
            const uint32_t params=u32(p);
            const unsigned six=6+((params&HeOpVhtInfo)?3:0)+((params&HeOpCoHosted)?1:0);
            if(((params&HeOpVhtInfo) && length<9) || ((params&HeOpSixGhz) && length<six+5))return;
            heOp.present=true;heOp.params=params;heOp.basicMcs=u16(p+4);
            if(params&HeOpVhtInfo)for(unsigned i=0;i<3;++i)heOp.vht[i]=p[6+i];
            if(params&HeOpSixGhz) {
                auto &s=heOp.sixGhz;s.present=true;s.primary=p[six];s.width=p[six+1]&3;s.control=p[six+1];s.center0=p[six+2];s.center1=p[six+3];
            }
        } else if(ext==38 && length>=13 && !muEdca.present) {
            muEdca.present=true;muEdca.qosInfo=p[0];
            for(unsigned a=0;a<4;++a){muEdca.ac[a].aifsn=p[1+a*3];muEdca.ac[a].ecw=p[2+a*3];muEdca.ac[a].timer=p[3+a*3];}
        } else if(ext==37 && length>=1 && !uora.present){uora.present=true;uora.range=p[0];}
        else if(ext==59 && length>=2 && !heSixCap.present){heSixCap.present=true;heSixCap.info=u16(p);}
        else if(ext==108 && length>=11 && !ehtCap.present) {
            // parse.c: only after a valid HE Capabilities element, from an AP.
            if(!heCap.present)return;
            const unsigned mcs=ehtMcsNssSize(heCap.widths,p[2],true);unsigned ppe=0;
            if(length<11+mcs)return;
            if(p[7]&EhtPhy5PpePresent) {
                if(length<11+mcs+2)return;
                ppe=ehtPpeSize(u16(p+11+mcs),p[7]);
                if(ppe>sizeof(ehtCap.ppe) || length<11+mcs+ppe)return;
            }
            ehtCap.present=true;
            for(unsigned i=0;i<2;++i)ehtCap.mac[i]=p[i];
            for(unsigned i=0;i<9;++i)ehtCap.phy[i]=p[2+i];
            ehtCap.mcsLength=static_cast<uint8_t>(mcs);for(unsigned i=0;i<mcs && i<9;++i)ehtCap.mcs[i]=p[11+i];
            ehtCap.ppeLength=static_cast<uint8_t>(ppe);for(unsigned i=0;i<ppe;++i)ehtCap.ppe[i]=p[11+mcs+i];
        } else if(ext==106 && length>=5 && !ehtOp.present) {
            const bool info=p[0]&1,bitmap=info && (p[0]&2);
            if(length<5U+(info?3U:0U)+(bitmap?2U:0U))return;
            ehtOp.present=true;ehtOp.info=info;ehtOp.params=p[0];
            for(unsigned i=0;i<4;++i)ehtOp.basic[i]=p[1+i];
            if(info){ehtOp.width=p[5]&7;ehtOp.center0=p[6];ehtOp.center1=p[7];}
            if(bitmap)ehtOp.punctured=u16(p+8);
        }
    }
    void parse(Bytes ies) {
        *this=Elements();
        for(size_t pos=0;ies.data && pos+2<=ies.size;) {
            const unsigned id=ies.data[pos],length=ies.data[pos+1];const auto *p=ies.data+pos+2;
            if(length>ies.size-pos-2)break;
            pos+=2+length;
            if(id==45 && length>=26 && !htCap.present) {
                htCap.present=true;htCap.info=u16(p);htCap.ampdu=p[2];
                for(unsigned i=0;i<16;++i)htCap.mcs[i]=p[3+i];
            } else if(id==61 && length>=22 && !htOp.present) {
                htOp.present=true;htOp.primary=p[0];htOp.param=p[1];htOp.mode=u16(p+2);
            } else if(id==191 && length>=12 && !vhtCap.present) {
                vhtCap.present=true;vhtCap.info=u32(p);vhtCap.rxMcs=u16(p+4);vhtCap.rxHighest=u16(p+6);
                vhtCap.txMcs=u16(p+8);vhtCap.txHighest=u16(p+10);
            } else if(id==192 && length>=5 && !vhtOp.present) {
                vhtOp.present=true;vhtOp.width=p[0];vhtOp.center0=p[1];vhtOp.center1=p[2];
            } else if(id==42 && length>=1 && !erpPresent) {erpPresent=true;erp=p[0];}
            else if(id==195)tpe.element(p,length);
            else if(id==255 && length>=1)extension(p[0],p+1,length-1);
            else if(id==221 && length>=7 && p[0]==0 && p[1]==0x50 && p[2]==0xf2 && p[3]==2 && p[5]==1 && !wmm.present) {
                // WMM Information (subtype 0, 7 bytes) or Parameter (1, 24 bytes).
                if(p[4]==0 && length==7){wmm.present=true;wmm.qosInfo=p[6];}
                else if(p[4]==1 && length==24) {
                    wmm.present=wmm.parameter=true;wmm.qosInfo=p[6];
                    for(unsigned r=0;r<4;++r) {
                        const auto *record=p+8+r*4;const unsigned aci=(record[0]>>5)&3;
                        auto &ac=wmm.ac[aci];ac.aifsn=record[0]&15;ac.acm=(record[0]>>4)&1;
                        ac.ecwMin=record[1]&15;ac.ecwMax=record[1]>>4;ac.txop=u16(record+2);
                        wmm.seen|=static_cast<uint8_t>(1U<<aci);
                    }
                }
            }
        }
    }
};

// Our BZ/FM capabilities, as Linux builds them for this device: cfg/rf-fm.c
// ht_params {stbc, ldpc, ht40 in 2.4 and 5 GHz}, vht_mu_mimo_supported, chains
// from the NVM antenna masks, 11n/11ac/MIMO from the NVM MAC SKU flags.
// Deliberate limits for this pass:
// - 4 KiB receive buffers (MldTransport): Linux with the default amsdu_size
//   on multi-queue RX advertises HT MAX_AMSDU and VHT max MPDU 11454, relying
//   on hardware A-MSDU de-aggregation. Here HT MAX_AMSDU is withheld (3839)
//   and VHT max MPDU is 3895, the value Linux uses with amsdu_size=4K.
// - 160 MHz (vht160_supported) is not advertised; widths are 20/40/80 only.
// - HE follows the NVM 11ax SKU bit (#670). EHT (#671) comes with HE: the FM
//   RF config sets eht_supported, so sku_cap_11be_enable is always true
//   (iwl-nvm-parse.c:2196) and the EHT iftype data lives beside the HE one.
//   MLO is never advertised.
// ehtReduced is trans->reduced_cap_sku (fw/pnvm.c: PNVM SKU id B25 on an FM
// RF) and ehtStepUrm trans->step_urm (CNVI_PMU_STEP_FLOW_BZ B2).
struct Own {
    bool ht=false,vht=false;
    uint16_t htInfo=0;uint8_t ampdu=0,mcs[16]={};
    uint32_t vhtInfo=0;uint16_t vhtRxMcs=0xffff,vhtTxMcs=0xffff,vhtTxHighest=0;
    uint8_t txAntennas=1,rxAntennas=1;unsigned txChains=1,rxChains=1;
    bool he=false,eht=false,ehtReduced=false,ehtStepUrm=false;
};
inline unsigned antennaCount(uint32_t mask) {return (mask&1)+((mask>>1)&1);}
// #669 iwl-nvm-parse.c:391-404 iwl_init_channel_map: vht160_supported when
// any NVM channel the band SKU keeps has NVM_CHANNEL_160MHZ (B11); 5 GHz
// entries (NVM index 14-50) count only with the 5.2 GHz band SKU bit.
inline bool vht160Supported(const uint32_t *flags,unsigned count,uint32_t sku) {
    for(unsigned i=0;flags && i<count;++i) {
        if(i>=14 && i<51 && !(sku&SkuBand52))continue;
        if(flags[i]&(1U<<11))return true;
    }
    return false;
}
inline Own own(uint32_t txMask,uint32_t rxMask,uint32_t sku,bool vht160=false) {
    Own o;o.txAntennas=static_cast<uint8_t>(txMask&3);o.rxAntennas=static_cast<uint8_t>(rxMask&3);
    o.txChains=antennaCount(o.txAntennas);o.rxChains=antennaCount(o.rxAntennas);
    if(!o.txChains)o.txChains=1;
    if(!o.rxChains)o.rxChains=1;
    // iwl_init_ht_hw_capab (iwl-nvm-utils.c:54-60): no HT without the SKU bit.
    if(!(sku&Sku11n))return o;
    o.ht=true;
    // iwl-nvm-parse.c: HE iftype data only with NVM_MAC_SKU_FLAGS_802_11AX_ENABLED
    // (sku_cap_11ax_enable); mac80211 needs HT for HE on 2.4/5 GHz.
    o.he=(sku&Sku11ax)!=0;o.eht=o.he;
    const unsigned htRx=(sku&SkuMimoDisabled)?1:o.rxChains; // :62-63
    // :66-104 DSSSCCK40, RX STBC 1, TX STBC with >1 TX chain, LDPC, SGI20,
    // and 20/40 + SGI40 on both bands; A-MPDU 64K, density 4 us.
    o.htInfo=HtDsssCck40|HtRxStbc1|HtLdpc|HtSgi20|HtWidth40|HtSgi40|(o.txChains>1?HtTxStbc:0);
    o.ampdu=static_cast<uint8_t>(AmpduFactor64k|(AmpduSpacing4us<<2));
    o.mcs[0]=0xff;o.mcs[1]=htRx>=2?0xff:0;
    put16(o.mcs+10,static_cast<uint16_t>(150*htRx)); // MAX_BIT_RATE_40_MHZ per chain
    o.mcs[12]=1; // IEEE80211_HT_MCS_TX_DEFINED (:112-117)
    if(o.txChains!=htRx)o.mcs[12]|=static_cast<uint8_t>(2|((o.txChains-1)<<2));
    // iwl_init_vht_hw_capab only when the SKU enables 11ac.
    if(!(sku&Sku11ac))return o;
    o.vht=true;
    const bool mimo=!(sku&SkuMimoDisabled);
    const unsigned vhtTx=mimo?o.txChains:1,vhtRx=mimo?o.rxChains:1; // :487-490
    // :467-495 SGI80, RX STBC 1, SU beamformee with 4 STS, A-MPDU exponent 7,
    // MU beamformee, RX LDPC, TX STBC (or TX antenna pattern); MCS 0-9 for one
    // or two streams (:531-548).
    o.vhtInfo=VhtSgi80|VhtRxStbc1|VhtSuBeamformee|(3U<<VhtBeamformeeStsShift)|(7U<<VhtAmpduExpShift)|
        VhtMuBeamformee|VhtRxLdpc|(vhtTx>1?VhtTxStbc:VhtTxAntennaPattern);
    o.vhtRxMcs=0xfffa;
    if(vhtRx==1){o.vhtInfo|=VhtRxAntennaPattern;o.vhtRxMcs|=3U<<2;}
    o.vhtTxMcs=o.vhtRxMcs;o.vhtTxHighest=VhtExtNssBwCapable;
    // :477-479 160 MHz and SGI 160 with vht160_supported.
    if(vht160)o.vhtInfo|=VhtWidth160|VhtSgi160;
    return o;
}


// The station's HE capabilities for one band, as iwlwifi installs them in the
// sband (iwl-nvm-parse.c iwl_iftype_cap[] station entry, then
// iwl_nvm_fixup_sband_iftd for this device: FM RF, BZ family >= AX210, STBC
// in ht_params, no bw_limit, not 22000, not HR): MAC B0 HTC-HE; B1 16 us
// trigger padding, 8 multi-TID RX; B2 32-bit BA bitmap; B3 OMI, RX control
// to multi-BSS, A-MPDU exponent extension 1 (5 GHz) or 3 (2.4 GHz); B4
// A-MSDU in A-MPDU, multi-TID TX B39; B5 B40/B41, UL 2x996 RU, dynamic SMPS,
// HT/VHT trigger RX. PHY B0 40 MHz in 2.4 GHz, or 40/80 and 160 in 5 GHz; B1
// preamble puncturing RX, class A, LDPC; B2 NDP 4x LTF 3.2 us, STBC RX <=80,
// UL full MU-MIMO; B3 DCM BPSK TX/RX 1 SS; B4 SU beamformee, 8 STS; B6
// triggered SU/MU feedback, PPE thresholds; B7 power boost, 4x LTF 0.8 us;
// B8 ER SU 4x LTF 0.8 us, 20-in-40/160, 80-in-160, DCM RU 242; B9 full-BW SU
// via MU (both SIG-B), 1024-QAM below 242-tone RU, nominal padding reserved;
// B10 MU M1RU max LTF. Both chains (tx&rx == AB): STBC TX <=80, 2 sounding
// dimensions, max Nc 2; otherwise max Nc 1 and the second stream not
// supported. MCS 0-11 per stream; PPE thresholds {0x61,0x1c,0xc7,0x71}.
// #671: on 6 GHz with EHT the A-MPDU exponent extension is 2 (B3 0x10).
enum class Band:uint8_t {Ghz24,Ghz5,Ghz6};
struct HeOwn {uint8_t mac[6]={},phy[11]={};uint16_t rx80=0xffff,tx80=0xffff,rx160=0xffff,tx160=0xffff;
    uint8_t ppe[4]={0x61,0x1c,0xc7,0x71};};
inline HeOwn heOwn(const Own &o,Band band) {
    HeOwn h;const bool twoGhz=band==Band::Ghz24;
    const uint8_t extension=twoGhz?0x18:band==Band::Ghz6 && o.eht?0x10:0x08;
    const uint8_t mac[6]={0x01,0x78,0x20,static_cast<uint8_t>(0x82|extension),0xc0,0xab};
    const uint8_t phy[11]={static_cast<uint8_t>(twoGhz?HeWidth40In24:HeWidth80In5|HeWidth160In5),0x3f,0x4a,0x09,0xfd,0x00,0x8c,0x06,0x0f,0xfc,0x01};
    for(unsigned i=0;i<6;++i)h.mac[i]=mac[i];
    for(unsigned i=0;i<11;++i)h.phy[i]=phy[i];
    const bool both=(o.txAntennas&o.rxAntennas)==3;
    if(both){h.phy[2]|=0x04;h.phy[5]|=0x09;h.phy[7]|=0x10;}else h.phy[7]|=0x08;
    h.rx80=h.tx80=h.rx160=h.tx160=both?0xfffa:0xfffe;
    return h;
}
inline HeOwn heOwn(const Own &o,bool twoGhz) {return heOwn(o,twoGhz?Band::Ghz24:Band::Ghz5);}

// #671 the station's EHT capabilities for one band (iwl-nvm-parse.c
// iwl_iftype_cap[] station entry, then iwl_nvm_fixup_sband_iftd for this
// device: integrated, so not slow PCIe; no bw_limit): MAC B0 OM control; PHY
// B0 242-tone RU >20 MHz, NDP 4x LTF 3.2 us, SU beamformee, beamformee SS
// <=80 B0.7; B1 beamformee SS <=80 and 160 (and 320 on 6 GHz with B0.1, both
// unless reduced_cap_sku); B3 triggered SU feedback; B4 EHT MU PPDU 4x LTF
// 0.8 us; B5 common nominal padding 16 us, TX/RX <242-tone RU, extra EHT
// LTF; B8 1024/4096-QAM in wider-bandwidth DL OFDMA. Both chains: sounding
// dimensions 0x49 and max Nc 1 (B4 0x10), 2 streams for every MCS group and
// width (0x22); otherwise one (0x11). step_urm drops 320 MHz MCS 10-13;
// reduced_cap_sku drops 320 MHz and MCS 12-13 at 80/160.
// Deliberate limit: on 2.4 GHz Linux sets MAX_MPDU_LEN 11454 in MAC B0.6-7;
// with the 4 KiB receive buffers (Own) it stays 0 (3895), as VHT does.
struct EhtOwn {uint8_t mac[2]={},phy[9]={},mcs[9]={};uint8_t ppe[3]={0xc1,0x0e,0xe0};};
inline EhtOwn ehtOwn(const Own &o,Band band) {
    EhtOwn e;e.mac[0]=0x02;
    e.phy[0]=0x04|0x08|0x40|0x80;e.phy[1]=0x03|0x1c;e.phy[3]=0x20;e.phy[4]=0x08;e.phy[5]=0x20|0x02|0x04|0x40;e.phy[8]=0x03;
    if(band==Band::Ghz6 && !o.ehtReduced){e.phy[0]|=EhtWidth320In6;e.phy[1]|=0xe0;}
    const bool both=(o.txAntennas&o.rxAntennas)==3;
    if(both){e.phy[2]|=0x49;e.phy[4]|=0x10;for(auto &m:e.mcs)m=0x22;}
    else for(auto &m:e.mcs)m=0x11;
    if(o.ehtStepUrm)e.mcs[7]=e.mcs[8]=0;
    if(o.ehtReduced){e.mcs[6]=e.mcs[7]=e.mcs[8]=0;e.phy[2]&=static_cast<uint8_t>(~0xc0);e.mcs[2]=e.mcs[5]=0;e.phy[8]&=static_cast<uint8_t>(~0x02);}
    return e;
}
// mac80211 ieee80211_put_eht_cap for the connection limit (MHz): MCS 15 and
// beamformee/sounding fields of the widths above the limit cleared, 320 MHz
// cleared below 320, 242-tone RU >20 MHz cleared at 20; the MCS/NSS octets
// the adjusted HE width set and EHT PHY B0 now select (a non-AP STA reduced
// to 20 MHz writes the 20 MHz-only form from the <=80 octets); no PPE
// thresholds (PHY B5.3 clear).
struct EhtElement {uint8_t bytes[3+2+9+9]={};uint8_t length=0;};
inline uint8_t adjustedHePhy0(const HeOwn &h,unsigned limit) {
    uint8_t phy0=h.phy[0];
    if(limit<40)phy0&=static_cast<uint8_t>(~(HeWidth80In5|HeWidth40In24));
    if(limit<160)phy0&=static_cast<uint8_t>(~(HeWidth160In5|HeWidth8080In5));
    return phy0;
}
inline EhtElement ehtCapabilityElement(const Own &o,Band band,unsigned limit) {
    EhtElement e;const auto he=heOwn(o,band);const auto eht=ehtOwn(o,band);
    const unsigned original=ehtMcsNssSize(he.phy[0],eht.phy[0],false);
    uint8_t phy[9];for(unsigned i=0;i<9;++i)phy[i]=eht.phy[i];
    if(limit<80)phy[6]&=static_cast<uint8_t>(~0x08);
    if(limit<160){phy[1]&=static_cast<uint8_t>(~0x1c);phy[2]&=static_cast<uint8_t>(~0x38);phy[6]&=static_cast<uint8_t>(~0x30);}
    if(limit<320){phy[0]&=static_cast<uint8_t>(~EhtWidth320In6);phy[1]&=static_cast<uint8_t>(~0xe0);phy[2]&=static_cast<uint8_t>(~0xc0);phy[6]&=static_cast<uint8_t>(~0x40);}
    if(limit<=20)phy[0]&=static_cast<uint8_t>(~EhtPhy0Ru242);
    const unsigned mcs=ehtMcsNssSize(adjustedHePhy0(he,limit),phy[0],false);
    unsigned n=0;auto *b=e.bytes;b[n++]=255;b[n++]=0;b[n++]=108;
    b[n++]=eht.mac[0];b[n++]=eht.mac[1];for(unsigned i=0;i<9;++i)b[n++]=phy[i];
    if(mcs==4 && original!=4){b[n++]=eht.mcs[0];b[n++]=eht.mcs[0];b[n++]=eht.mcs[1];b[n++]=eht.mcs[2];}
    else for(unsigned i=0;i<mcs;++i)b[n++]=eht.mcs[i];
    b[1]=static_cast<uint8_t>(n-2);e.length=static_cast<uint8_t>(n);
    return e;
}
// mlme.c ieee80211_get_eht_cap_mcs_nss / ieee80211_verify_sta_eht_mcs_support:
// every <MCS group, NSS> of the AP's Basic EHT-MCS And NSS Set within our
// band capabilities at <=80, 160 (with HE 160) and 320 (with EHT 320).
inline bool ehtBasicWithin(const uint8_t (&basic)[4],const Own &o,Band band) {
    const auto he=heOwn(o,band);const auto eht=ehtOwn(o,band);
    const bool only20=!(he.phy[0]&0xfe); // IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_MASK_ALL
    for(unsigned i=0;i<4;++i) {
        const unsigned rx=basic[i]&0xfU,tx=basic[i]>>4;
        for(unsigned bw=0;bw<3;++bw) {
            uint8_t have;
            if(only20)have=eht.mcs[i];
            else {
                const unsigned idx=i?i-1:0;
                if(bw==1 && !(he.phy[0]&(HeWidth160In5|HeWidth8080In5)))have=0xff;
                else if(bw==2 && !(eht.phy[0]&EhtWidth320In6))have=0xff;
                else have=eht.mcs[bw*3+idx];
            }
            if(rx>(have&0xfU) || tx>(have>>4U))return false;
        }
    }
    return true;
}
// mac80211 ieee80211_put_he_cap with ieee80211_get_adjusted_he_cap for the
// connection's bandwidth limit (MHz): DCM max RU capped to the limit, 40 MHz
// bits and >16 SIG-B symbols cleared below 40, 160/80+80, >80 MHz sounding
// dimensions and STBC cleared below 160; the MCS maps the adjusted width set
// names, then the PPE thresholds.
struct HeElement {uint8_t bytes[2+1+6+11+12+4]={};uint8_t length=0;};
// HE 6 GHz Band Capabilities (ext 59) as iwl_init_he_6ghz_capa derives them
// from the 5 GHz HT/VHT capabilities, with SM power save disabled
// (ieee80211_put_he_6ghz_cap, IEEE80211_SMPS_OFF): minimum MPDU start
// spacing B0-2, maximum A-MPDU length exponent B3-5, maximum MPDU length
// B6-7, SM power save B9-10, RX antenna pattern consistency B12, TX B13.
inline uint16_t heSixCapability(const Own &o) {
    uint16_t c=static_cast<uint16_t>((o.ampdu>>2)&7U);
    c|=static_cast<uint16_t>(((o.vhtInfo>>23)&7U)<<3);
    c|=static_cast<uint16_t>((o.vhtInfo&VhtMaxMpduMask)<<6);
    c|=3U<<9;
    if(o.vhtInfo&VhtRxAntennaPattern)c|=1U<<12;
    if(o.vhtInfo&VhtTxAntennaPattern)c|=1U<<13;
    return c;
}
inline HeElement heCapabilityElement(const HeOwn &h,unsigned limit) {
    HeElement e;uint8_t mac[6],phy[11];
    for(unsigned i=0;i<6;++i)mac[i]=h.mac[i];
    for(unsigned i=0;i<11;++i)phy[i]=h.phy[i];
    const uint8_t ruLimit=limit<=20?0x00:limit<=40?0x40:limit<=80?0x80:0xc0;
    const uint8_t ru=static_cast<uint8_t>(phy[8]&0xc0);phy[8]=static_cast<uint8_t>((phy[8]&~0xc0)|(ru<ruLimit?ru:ruLimit));
    if(limit<40){phy[0]&=static_cast<uint8_t>(~(HeWidth80In5|HeWidth40In24));phy[9]&=static_cast<uint8_t>(~0x01);}
    if(limit<160){phy[0]&=static_cast<uint8_t>(~(HeWidth160In5|HeWidth8080In5));phy[5]&=static_cast<uint8_t>(~0x38);phy[7]&=static_cast<uint8_t>(~0xc0);}
    unsigned n=0;auto *b=e.bytes;b[n++]=255;b[n++]=0;b[n++]=35;
    for(unsigned i=0;i<6;++i)b[n++]=mac[i];
    for(unsigned i=0;i<11;++i)b[n++]=phy[i];
    put16(b+n,h.rx80);put16(b+n+2,h.tx80);n+=4;
    if(phy[0]&HeWidth160In5){put16(b+n,h.rx160);put16(b+n+2,h.tx160);n+=4;}
    const unsigned ppe=hePpeSize(h.ppe[0],h.phy[6]);
    for(unsigned i=0;i<ppe;++i)b[n++]=h.ppe[i];
    b[1]=static_cast<uint8_t>(n-2);e.length=static_cast<uint8_t>(n);
    return e;
}
// <HE-MCS, NSS> tuples of a Basic HE-MCS And NSS Set all within an rx and a
// tx map (mlme.c ieee80211_verify_peer_he_mcs_support / _sta_).
inline bool heBasicWithin(uint16_t basic,uint16_t rx,uint16_t tx) {
    for(unsigned n=0;n<8;++n) {
        const unsigned need=(basic>>(2*n))&3U;if(need==3)continue;
        const unsigned r=(rx>>(2*n))&3U,t=(tx>>(2*n))&3U;
        if(r==3 || t==3 || r<need || t<need)return false;
    }
    return true;
}

// Regulatory width permission for one channel from the applied MCC map, as
// Linux iwl_nvm_get_regdom_bw_flags (iwl-nvm-parse.c:1607-1702) builds the
// regdomain under LAR: NVM_CHANNEL_40MHZ (bit 9) allows HT40+ up to channel 9
// and HT40- from channel 5 on 2.4 GHz; on 5 GHz the even/odd NVM index selects
// HT40+ / HT40-; NVM_CHANNEL_80MHZ (bit 10) clears NO_80MHZ. MCC response v8+
// (REG_CAPA_V4_RESP_VER) always allows 40 MHz and allows 80 MHz on 5 GHz only
// with REG_CAPA_V5_80MHZ_ALLOWED (bit 4) (:1677-1683, :1715-1717). #669:
// NVM_CHANNEL_160MHZ (bit 11) clears NO_160MHZ (:1632-1633), and on 5 GHz
// only with REG_CAPA_V5_160MHZ_ALLOWED (bit 3) (:1684-1685, :1718).
constexpr uint32_t ChannelWidth40=1U<<9,ChannelWidth80=1U<<10,ChannelWidth160=1U<<11,
    RegulatoryAllow160=1U<<3,RegulatoryAllow80=1U<<4;
// threeTwenty (#671): not NO_320MHZ, 6 GHz only. noVlpClient/noAfcClient
// (#673): NL80211_RRF_NO_6GHZ_VLP_CLIENT / _AFC_CLIENT on a 6 GHz channel.
struct Permission {bool enabled=false,plus=false,minus=false,eighty=false,oneSixty=false,threeTwenty=false,
    noVlpClient=true,noAfcClient=true;};
inline Permission permission(unsigned number,unsigned index,uint32_t flags,bool enabled,uint32_t capabilities) {
    Permission p;p.enabled=enabled;if(!enabled)return p;
    if(flags&ChannelWidth40) {
        if(number<=14){p.plus=number<=9;p.minus=number>=5;}
        else if(index>=14 && (index-14)%2==0)p.plus=true;
        else if(index>=14)p.minus=true;
    }
    p.eighty=number>14 && (flags&ChannelWidth80) && (capabilities&RegulatoryAllow80);
    p.oneSixty=number>14 && (flags&ChannelWidth160) && (capabilities&RegulatoryAllow160);
    return p;
}
// The applied MCC channel map, NVM order (MccPolicy.hpp), retained for width
// decisions until the next applied profile replaces it: 51 2.4/5 GHz
// entries, then the 59 6 GHz ones of a UHB map.
// #671 puncturing (mld/mcc.c:139-165 with iwl_get_reg_capa): a v10 response
// allows it with REG_CAPA_V6_EHT_PUNCTURING_ENABLED (B18); before v10 an FM
// RF follows the BIOS, and without the UEFI/ACPI puncturing method (this
// DSDT has none) iwl_puncturing_is_allowed_in_bios refuses only US and CA.
// Before any map mac80211's DISALLOW_PUNCTURING is clear.
constexpr uint32_t RegulatoryPuncturing=1U<<18;
struct Regulatory {
    static constexpr unsigned Count=110;
    bool valid=false;uint32_t capabilities=0,flags[Count]={};uint16_t mcc=0;uint8_t version=0;
    void apply(const uint32_t *channelFlags,unsigned count,uint32_t regulatoryCapabilities,uint16_t country=0,uint8_t responseVersion=10) {
        for(unsigned i=0;i<Count;++i)flags[i]=channelFlags && i<count?channelFlags[i]:0;
        capabilities=regulatoryCapabilities;mcc=country;version=responseVersion;valid=true;
    }
    bool puncturing() const {
        if(!valid)return true;
        if(version>=10)return (capabilities&RegulatoryPuncturing)!=0;
        return mcc!=0x5553 && mcc!=0x4341; // IWL_MCC_US, IWL_MCC_CANADA
    }
    void reset() {*this=Regulatory();}
};

// #90 regulatory answer for the wider modes, a readout only. MCC_UPDATE
// response v8+ capability bits (iwl-nvm-parse.c:iwl_get_reg_capa,
// REG_CAPA_V5_*): 160 MHz B3, 320 MHz B16, 11be disabled B8, 11ax disabled
// B13. Channel map: the UHB list (iwl_uhb_nvm_channels) is 51 2.4/5 GHz
// entries then 59 6 GHz channels 1..233; NVM_CHANNEL_VALID B0, ACTIVE B3
// (otherwise passive scan only), 160MHZ B11, VLP B13, AFC B14
// (iwl-nvm-parse.h:91-108). A 160 MHz-capable 5 GHz channel is counted once
// per channel.
constexpr uint32_t RegulatoryNo11be=1U<<8,RegulatoryNo11ax=1U<<13,RegulatoryAllow320=1U<<16;
constexpr uint32_t ChannelValid=1U<<0,ChannelActive=1U<<3,ChannelVlp=1U<<13,ChannelAfc=1U<<14;
constexpr unsigned SixGhzFirst=51,SixGhzCount=59;
struct WideReport {
    bool allow160=false,allow320=false,no11ax=false,no11be=false;
    uint8_t channels160=0,sixValid=0,sixActive=0,sixVlp=0,sixAfc=0;
};
inline WideReport wideReport(const uint32_t *flags,unsigned count,uint32_t capabilities) {
    WideReport r;r.allow160=capabilities&RegulatoryAllow160;r.allow320=capabilities&RegulatoryAllow320;
    r.no11ax=capabilities&RegulatoryNo11ax;r.no11be=capabilities&RegulatoryNo11be;
    for(unsigned i=14;flags && i<SixGhzFirst && i<count;++i)
        if((flags[i]&ChannelValid) && (flags[i]&ChannelWidth160))++r.channels160;
    for(unsigned i=SixGhzFirst;flags && i<SixGhzFirst+SixGhzCount && i<count;++i) {
        if(!(flags[i]&ChannelValid))continue;
        ++r.sixValid;if(flags[i]&ChannelActive)++r.sixActive;
        if(flags[i]&ChannelVlp)++r.sixVlp;if(flags[i]&ChannelAfc)++r.sixAfc;
    }
    return r;
}

enum class Mode:uint8_t {Legacy,Ht,Vht};
// Channel definition in channel numbers: control channel, width and the
// center channel of the whole width (equal to control at 20 MHz).
struct Chandef {
    Mode mode=Mode::Legacy;uint16_t width=20;uint8_t control=0,center=0;
    // #670: HE connection (mac80211 IEEE80211_CONN_MODE_HE) and the
    // connection bandwidth limit in MHz (conn->bw_limit) its HE element uses.
    bool he=false;uint16_t limit=20;
    // #671: the band (6 GHz channel numbers overlap the 2.4/5 GHz ones), an
    // EHT connection (IEEE80211_CONN_MODE_EHT) and chandef->punctured, the
    // disabled 20 MHz subchannels with bit 0 the lowest.
    Band band=Band::Ghz24;bool eht=false;uint16_t punctured=0;
    // fw/api/phy-ctxt.h:16-20 IWL_PHY_CHANNEL_MODE20/40/80/160/320.
    uint8_t phyWidth() const {return width==320?4:width==160?3:width==80?2:width==40?1:0;}
    // The lowest 20 MHz subchannel of the width, in channel numbers.
    unsigned first() const {return unsigned(center)-(width/2U-10U)/5U;}
    // mld/phy.c:100-125 _iwl_mld_get_fw_ctrl_pos on MHz offsets (5 MHz per channel).
    uint8_t controlPosition() const {
        const int offset=(int(control)-int(center))*5;if(!offset)return 0;
        const unsigned absolute=static_cast<unsigned>(offset<0?-offset:offset);
        unsigned value=(absolute-10)/20;value=(value&3)|((value&4)<<1);
        return static_cast<uint8_t>(value|(offset>0?4:0));
    }
};
inline Chandef legacy(unsigned control,Band band) {Chandef c;c.control=c.center=static_cast<uint8_t>(control);c.band=band;return c;}
inline Chandef legacy(unsigned control) {return legacy(control,control<=14?Band::Ghz24:Band::Ghz5);}
// #673 PHY_CONTEXT ci.band (iwl_mld_nl80211_band_to_fw).
inline uint8_t phyBand(Band b) {return b==Band::Ghz6?wire::PhyBand6:b==Band::Ghz24?wire::PhyBand24:wire::PhyBand5;}
inline bool sameChandef(const Chandef &a,const Chandef &b) {
    return a.mode==b.mode && a.width==b.width && a.control==b.control && a.center==b.center && a.band==b.band &&
        a.punctured==b.punctured;
}
// #671 cfg80211_chandef_primary: halve towards the control channel until
// the width is reached, keeping the punctured bits of the kept half.
inline Chandef primary(Chandef c,uint16_t width) {
    while(c.width>width) {
        const unsigned drop=c.width/40U,quarter=c.width/20U;
        if(c.control>c.center){c.center=static_cast<uint8_t>(c.center+quarter);c.punctured=static_cast<uint16_t>(c.punctured>>drop);}
        else {c.center=static_cast<uint8_t>(c.center-quarter);c.punctured=static_cast<uint16_t>(c.punctured&((1U<<drop)-1U));}
        c.width=static_cast<uint16_t>(c.width/2);
    }
    return c;
}
// net/wireless/chan.c valid_puncturing_bitmap: none below 80 MHz; the
// primary 20 MHz never punctured; only the listed patterns per width.
inline bool validPuncturing(const Chandef &c) {
    static const uint16_t p80[]={0x8,0x4,0x2,0x1};
    static const uint16_t p160[]={0x80,0x40,0x20,0x10,0x8,0x4,0x2,0x1,0xc0,0x30,0xc,0x3};
    static const uint16_t p320[]={0xc000,0x3000,0xc00,0x300,0xc0,0x30,0xc,0x3,0xf000,0xf00,0xf0,0xf,0xfc00,0xf300,
        0xf0c0,0xf030,0xf00c,0xf003,0xc00f,0x300f,0xc0f,0x30f,0xcf,0x3f};
    const uint16_t *list=c.width==80?p80:c.width==160?p160:c.width==320?p320:nullptr;
    const unsigned n=c.width==80?4:c.width==160?12:c.width==320?24:0;
    if(!list)return c.punctured==0;
    if(!c.punctured)return true;
    if(c.control<c.first() || (c.punctured>>((c.control-c.first())/4U))&1U)return false;
    for(unsigned i=0;i<n;++i)if(list[i]==c.punctured)return true;
    return false;
}
// cfg80211_chandef_valid for these widths: the control channel at an
// allowed offset inside the block (cfg80211_chandef_valid_control_freq),
// on 6 GHz the block aligned and inside the band (cfg80211_valid_center_freq,
// 320 MHz on a 160 MHz step), and a valid puncturing bitmap.
inline bool valid(const Chandef &c) {
    if(c.width!=20 && c.width!=40 && c.width!=80 && c.width!=160 && c.width!=320)return false;
    const int offset=(int(c.control)-int(c.center))*5;const unsigned off=unsigned(offset<0?-offset:offset);
    if(c.width==20){if(off)return false;}
    else if(off<10 || off>c.width/2U-10U || (off-10U)%20U)return false;
    if(c.band==Band::Ghz6 && c.width>20) {
        const unsigned cf=5950U+5U*c.center,half=c.width/2U,step=c.width==320?160U:c.width;
        if(cf<5945U+half || cf+half>7225U || (cf-half-5945U)%step)return false;
    }
    return validPuncturing(c);
}
// cfg80211_chandef_compatible: identical, or the narrower one is the wider
// one's primary 40/80/160 MHz with the same puncturing there.
inline bool compatible(Chandef a,Chandef b) {
    if(a.band!=b.band || a.control!=b.control)return false;
    if(a.width==b.width)return a.center==b.center && a.punctured==b.punctured;
    if(a.width>b.width){const Chandef t=a;a=b;b=t;}
    if(a.width<=20)return true;
    for(uint16_t w=40;w<=160;w=static_cast<uint16_t>(w*2)) {
        const auto pa=primary(a,w),pb=primary(b,w);
        if(pa.center!=pb.center || pa.punctured!=pb.punctured)return false;
        if(a.width==w)return true;
    }
    return false;
}
// 5 GHz 80 MHz channelization (802.11-2020 Annex E): center of the block
// holding a 20 MHz channel, or 0.
inline unsigned eightyCenter(unsigned channel) {
    static const uint8_t centers[]={42,58,106,122,138,155,171};
    for(auto c:centers)if(channel>=c-6U && channel<=c+6U && ((channel-(c-6U))%4)==0)return c;
    return 0;
}
// #669 5 GHz 160 MHz channelization: 36-64 (50), 100-128 (114), 149-177 (163).
inline unsigned oneSixtyCenter(unsigned channel) {
    static const uint8_t centers[]={50,114,163};
    for(auto c:centers)if(channel>=c-14U && channel<=c+14U && ((channel-(c-14U))%4)==0)return c;
    return 0;
}
// cfg80211_chandef_usable for the widths used here: every 20 MHz subchannel
// enabled; 40 MHz checks HT40+/- on the control channel; 80 MHz needs no
// NO_80MHZ on every subchannel; 160 MHz (#669, net/wireless/chan.c:1541-1553)
// needs no NO_160MHZ on every subchannel (our own VHT 160 capability is
// checked by select()).
// #671: punctured subchannels are skipped (for_each_subchan), a punctured
// chandef needs puncturing allowed (mlme.c ieee80211_chandef_usable,
// DISALLOW_PUNCTURING), 320 MHz exists only on 6 GHz with our EHT 320 and
// no NO_320MHZ. On 6 GHz (`six`, indexed by 6 GHz channel number) widths up
// to 40 MHz need only enabled subchannels and the HT40 flags do not apply.
inline bool usable(const Chandef &c,const Permission *table,const Permission *six=nullptr,bool puncturing=true) {
    if(c.punctured && !puncturing)return false;
    if(!validPuncturing(c))return false;
    if(c.band==Band::Ghz6) {
        if(!six || !c.control || c.control>233 || !valid(c))return false;
        for(unsigned k=0;k<c.width/20U;++k) {
            if((c.punctured>>k)&1U)continue;
            const unsigned n=c.first()+4U*k;if(n<1 || n>233)return false;
            const auto &p=six[n];
            if(!p.enabled || (c.width==80 && !p.eighty) || (c.width==160 && !p.oneSixty) || (c.width==320 && !p.threeTwenty))return false;
        }
        return true;
    }
    if(!table || !c.control || c.control>196 || !table[c.control].enabled)return false;
    if(c.width==20)return c.center==c.control;
    if(c.width==40) {
        if(c.center!=c.control+2 && c.center+2!=c.control)return false;
        const unsigned secondary=c.center>c.control?c.control+4U:c.control-4U;
        if(secondary<1 || secondary>196 || !table[secondary].enabled)return false;
        if(c.control<=14 && secondary>13)return false;
        return c.center>c.control?table[c.control].plus:table[c.control].minus;
    }
    if(c.width==80) {
        if(c.control<=14 || eightyCenter(c.control)!=c.center)return false;
        for(unsigned k=0;k<4;++k) {
            if((c.punctured>>k)&1U)continue;
            const unsigned n=c.first()+4U*k;if(!table[n].enabled || !table[n].eighty)return false;
        }
        return true;
    }
    if(c.width==160) {
        if(c.control<=14 || oneSixtyCenter(c.control)!=c.center)return false;
        for(unsigned k=0;k<8;++k) {
            if((c.punctured>>k)&1U)continue;
            const unsigned n=c.first()+4U*k;if(!table[n].enabled || !table[n].oneSixty)return false;
        }
        return true;
    }
    return false;
}
// mac80211 ieee80211_chandef_downgrade for 160 -> 80 -> 40 -> 20: the primary
// 80 MHz half of 160 (#669) and the primary 40
// MHz half keeps the control channel. Narrowing 40 MHz to 20 MHz also leaves
// VHT for HT, as mac80211 does when it downgrades a VHT connection to 20 MHz.
// An HE connection stays HE (util.c ieee80211_chandef_downgrade only moves
// IEEE80211_CONN_MODE_VHT to HT) and the limit follows the new width.
// #671 (util.c:3778-3861): 320 -> 160 as well, each step through
// cfg80211_chandef_primary so the punctured bits follow the kept half, and
// a step whose puncturing is no longer valid (in the primary 40 MHz once at
// 40 MHz) downgrades again. 80 -> 40 also leaves a VHT connection for HT, as
// util.c does for both 80 -> 40 and 40 -> 20.
inline Chandef downgrade(Chandef c) {
    for(;;) {
        if(c.width==320){c=primary(c,160);c.limit=160;}
        else if(c.width==160){c=primary(c,80);c.limit=80;}
        else if(c.width==80){c=primary(c,40);c.limit=40;if(c.mode==Mode::Vht && !c.he)c.mode=Mode::Ht;}
        else {c.width=20;c.center=c.control;c.limit=20;c.punctured=0;if(c.mode==Mode::Vht && !c.he)c.mode=Mode::Ht;}
        if(c.punctured && !validPuncturing(c))continue;
        return c;
    }
}
// mac80211 ieee80211_determine_ap_chan + downgrade-until-usable, limited to
// our SKU (160 MHz only with our VHT 160 capability, #669). HT requires WMM (mac80211 disables HT/VHT
// for a BSS without WMM), an HT Capabilities and HT Operation element and an
// HT primary channel equal to the BSS channel. VHT needs both VHT elements on
// 5 GHz, a valid VHT operation and a chandef compatible with HT; otherwise HT
// is kept. HT secondary offset 2 (reserved) is treated as 20 MHz HT.
// HE (#670, mlme.c ieee80211_determine_our_sta_mode/_determine_ap_chan/
// _determine_chan_mode): our 11ax SKU (and VHT on 5 GHz), the AP's HE
// Capabilities and HE Operation; on 5 GHz only after the VHT step succeeded,
// from the HE Operation's VHT information when it carries one (invalid: VHT
// without HE); on 2.4 GHz over the HT chandef. After the regulatory
// downgrade, no11ax (MCC REG_CAPA_V5_11AX_DISABLED = NL80211_RRF_NO_HE on
// every channel), the AP's <=80 maps without MCS for 1 SS, or a Basic
// HE-MCS And NSS Set either side cannot meet leave the VHT/HT connection.
// The connection limit: 40 MHz from our HT caps, 160 on 5 GHz from VHT with
// 160 or 80 without (mlme.c:6614-6625, min'd with the AP mode: HT 40), lowered
// by each downgrade.
// #669 VHT operation to chandef as util.c:3131-3254 ieee80211_chandef_vht_oper
// with the AP's VHT capabilities (data->vht_cap_info, 0 without the element):
// the second center comes from CCFS1 or the HT operation's CCFS2 (operation
// mode B5-B12) by the AP's Supported Channel Width Set and Extended NSS BW
// Support (802.11-2020 Table 9-272); a VHT80 operation whose second center is
// 8 channels away is 160 MHz when we support 160; the deprecated 160 encoding
// (width 2) is 160 MHz around CCFS0; 80+80 (never ours) keeps the primary 80.
// #671 EHT (mlme.c ieee80211_determine_ap_chan/_determine_chan_mode): our
// EHT and an HE connection, the AP's EHT Capabilities and EHT Operation;
// EHT Operation information replaces the chandef when it is valid (with its
// disabled subchannel bitmap) and compatible with the HT/VHT/HE one,
// otherwise the connection stays HE. After the regulatory downgrade, the
// MCC 11be-disabled bit (NO_EHT everywhere), a Basic EHT-MCS And NSS Set we
// cannot meet, or a 40 MHz limit outside 2.4 GHz leave EHT, and mac80211
// then determines the connection again without EHT ("goto again").
// #673 sixGhz: the BSS is on 6 GHz (control is a 6 GHz channel number,
// `six` its permission table); sixAvailable: some 6 GHz channel is enabled,
// sixAfc: none of them carries NO_6GHZ_AFC_CLIENT (ieee80211_put_reg_conn).
struct Policy {const Permission *six=nullptr;bool no11ax=false,no11be=false,puncturing=true,
    sixGhz=false,sixAvailable=false,sixAfc=false;};
inline Chandef select(unsigned control,const Elements &bss,const Permission *table,const Own &o,const Policy &policy,bool allowEht=true);
inline Chandef select(unsigned control,const Elements &bss,const Permission *table,const Own &o,bool no11ax=false) {
    Policy policy;policy.no11ax=no11ax;return select(control,bss,table,o,policy);
}
// #673 a 6 GHz BSS (mlme.c ieee80211_determine_ap_chan 6 GHz case,
// util.c ieee80211_chandef_he_6ghz_oper, ieee80211_determine_our_sta_mode
// 6 GHz limits): our HE and the AP's HE Capabilities, HE 6 GHz Band
// Capabilities and HE Operation with 6 GHz Operation Information, else the
// connection is refused (mlme.c "Rejecting non-HE 6/7 GHz connection"; the
// chandef stays without HE). The chandef comes from the EHT Operation
// Information when EHT is used and present, else from the 6 GHz Operation
// Information (160 MHz with CCFS1 eight channels from CCFS0, CCFS1 without
// that 80+80, which iwlwifi does not support and which downgrades to its
// first 80 MHz). The 6 GHz primary must be the scanned channel: the station
// is on the channel its scan saw. Bandwidth limit 80 MHz without our HE 160,
// 320 MHz with our EHT 320, 160 MHz for HE; then downgraded until usable
// and within the limit. A failed HE basic MCS check refuses the
// connection (the mode drops below HE, which 6 GHz rejects); EHT failures
// rerun without EHT as on the other bands. Mode::Ht marks a chandef that is
// not 20_NOHT; no HT or VHT element is sent on 6 GHz.
// The AP's 6 GHz chandef before our limits (ieee80211_determine_ap_chan):
// from the EHT Operation Information for an EHT connection, else from the
// HE 6 GHz Operation Information.
inline Chandef sixApChandef(unsigned control,const Elements &bss,bool eht) {
    const auto &s=bss.heOp.sixGhz;
    Chandef c=legacy(control,Band::Ghz6);c.mode=Mode::Ht;c.he=true;
    if(eht && bss.ehtOp.info) {
        static const uint16_t widths[5]={20,40,80,160,320};const unsigned w=bss.ehtOp.width;
        c.center=bss.ehtOp.center0;if(w<5){c.width=widths[w];if(w>=3)c.center=bss.ehtOp.center1;}
        c.punctured=bss.ehtOp.punctured;
    } else {
        static const uint16_t widths[4]={20,40,80,80};
        c.width=widths[s.width];c.center=s.center0;
        if(s.width==3 && s.center1 && (s.center1>s.center0?s.center1-s.center0:s.center0-s.center1)==8){c.width=160;c.center=s.center1;}
    }
    return c;
}
inline Chandef selectSix(unsigned control,const Elements &bss,const Own &o,const Policy &policy,bool allowEht) {
    const Chandef refused=legacy(control,Band::Ghz6);
    const auto &s=bss.heOp.sixGhz;
    if(!o.he || policy.no11ax || !bss.heCap.present || !bss.heSixCap.present || !bss.heOp.present || !s.present ||
       s.primary!=control)return refused;
    bool eht=allowEht && o.eht && bss.ehtCap.present && bss.ehtOp.present;
    Chandef c=sixApChandef(control,bss,eht);
    if(!valid(c))return refused;
    const auto ownHe=heOwn(o,Band::Ghz6);
    uint16_t limit=(ownHe.phy[0]&HeWidth160In5)?160:80;
    if(eht && (ehtOwn(o,Band::Ghz6).phy[0]&EhtWidth320In6))limit=320;
    c.limit=limit;c.eht=eht;
    while((c.width>c.limit || !usable(c,nullptr,policy.six,policy.puncturing)) && c.width>20){const uint16_t l=c.limit;c=downgrade(c);if(l<c.limit)c.limit=l;}
    if(!usable(c,nullptr,policy.six,policy.puncturing))return refused;
    const auto &ap=bss.heCap;const uint16_t basic=bss.heOp.basicMcs;
    if((ap.rxMcs80&3)==3 || (ap.txMcs80&3)==3 || (basic && !heBasicWithin(basic,ap.rxMcs80,ap.txMcs80)) ||
       (basic && !heBasicWithin(basic,ownHe.rx80,ownHe.tx80) && !heBasicWithin(basic,ownHe.rx160,ownHe.tx160)))return refused;
    if(c.eht && (policy.no11be || !ehtBasicWithin(bss.ehtOp.basic,o,Band::Ghz6) || c.limit==40))
        return selectSix(control,bss,o,policy,false);
    return c;
}
// #673 mlme.c ieee80211_rearrange_tpe: the AP's envelope (in the AP
// chandef's subchannel order, its first N PSD values the HE primary block)
// put in the order of the chandef used, with
// ieee80211_calc_chandef_subchan_offset (the subchannels below the primary
// block of n, found by halving towards the control channel) and
// ieee80211_chandef_num_subchans/num_widths (20 MHz: 1, 40: 2, 80: 4/3,
// 160: 8/4, 320: 16/5). PSD counts and EIRP counts are limited to the used
// width; the EIRP values themselves are kept.
inline unsigned subchannelOffset(const Chandef &ap,unsigned n) {
    const unsigned have=ap.width/20U;if(n>=have || !n)return 0;
    return (primary(ap,static_cast<uint16_t>(n*20U)).first()-ap.first())/4U;
}
inline void rearrange(Tpe::Psd &psd,const Chandef &ap,const Chandef &used) {
    const unsigned needed=used.width/20U,have=ap.width/20U;
    if(!psd.valid)return;
    if(psd.n) {
        int8_t tmp[16];for(auto &t:tmp)t=Tpe::NoLimit;
        unsigned offset=subchannelOffset(ap,psd.n);
        for(unsigned i=0;i<have && i<16;++i)
            tmp[i]=i<offset?psd.power[i+psd.n<16?i+psd.n:15]:i<offset+psd.n?psd.power[i-offset]:psd.power[i];
        for(auto &x:psd.power)x=Tpe::NoLimit;
        offset=subchannelOffset(ap,needed);
        for(unsigned i=0;i<needed && offset+i<16;++i)psd.power[i]=tmp[offset+i];
    }
    if(needed<psd.count)psd.count=static_cast<uint8_t>(needed);
}
inline Tpe rearrange(Tpe tpe,const Chandef &ap,const Chandef &used) {
    if(!ap.width || !used.width)return Tpe();
    const uint8_t widths=used.width>=320?5:used.width>=160?4:used.width>=80?3:used.width>=40?2:1;
    for(unsigned i=0;i<2;++i) {
        rearrange(tpe.psdLocal[i],ap,used);rearrange(tpe.psdClient[i],ap,used);
        if(widths<tpe.local[i].count)tpe.local[i].count=widths;
        if(widths<tpe.client[i].count)tpe.client[i].count=widths;
    }
    return tpe;
}
inline Chandef select(unsigned control,const Elements &bss,const Permission *table,const Own &o,const Policy &policy,bool allowEht) {
    if(policy.sixGhz)return selectSix(control,bss,o,policy,allowEht);
    const bool no11ax=policy.no11ax;
    Chandef c=legacy(control);
    if(!o.ht || !bss.wmm.present || !bss.htCap.present || !bss.htOp.present || bss.htOp.primary!=control)return c;
    c.mode=Mode::Ht;c.limit=40;
    const unsigned offset=bss.htOp.param&3;
    if(offset==1){c.width=40;c.center=static_cast<uint8_t>(control+2);}
    else if(offset==3 && control>2){c.width=40;c.center=static_cast<uint8_t>(control-2);}
    const bool fiveGhz=control>14;
    bool he=o.he && (!fiveGhz || o.vht) && bss.heCap.present && bss.heOp.present;
    const bool own160=(o.vhtInfo&(VhtWidthMask|VhtExtNssBwMask))!=0;
    auto vht=[&](const VhtOperation &op) {
        Chandef v=c;bool valid=true;
        const uint32_t ap=bss.vhtCap.present?bss.vhtCap.info:0;
        const unsigned supported=(ap>>2)&3,ext=(ap>>30)&3,ccfs2=(bss.htOp.mode>>5)&0xffU;
        bool support160=own160;unsigned ccf1=0;
        switch((supported<<4)|ext) {
        case 0x01:case 0x02:case 0x03:ccf1=ccfs2;break;
        case 0x10:case 0x13:case 0x20:case 0x23:ccf1=op.center1;break;
        case 0x11:case 0x12:ccf1=op.center1?op.center1:ccfs2;break;
        default:support160=false;break;
        }
        if(op.width==1) {
            const unsigned diff=ccf1>op.center0?ccf1-op.center0:op.center0-ccf1;
            v.width=80;v.center=op.center0;
            if(ccf1 && diff==8 && support160){v.width=160;v.center=static_cast<uint8_t>(ccf1);}
        } else if(op.width==2){v.width=160;v.center=op.center0;}
        else if(op.width==3){v.width=80;v.center=op.center0;}
        else if(op.width>3)valid=false;
        // cfg80211_chandef_valid: the control channel inside the block.
        if(valid && v.width==160)valid=oneSixtyCenter(control) && oneSixtyCenter(control)==v.center;
        else if(valid && v.width==80)valid=eightyCenter(control) && eightyCenter(control)==v.center;
        // cfg80211_chandef_compatible: HT20 or the matching HT40 half.
        if(valid && v.width>40 && c.width==40) {
            Chandef half=v;while(half.width>40)half=downgrade(half);
            if(half.center!=c.center)valid=false;
        }
        if(valid) {
            c=v;c.mode=Mode::Vht;c.limit=own160?160:80;
            // cfg80211_chandef_usable refuses 160 MHz without our capability.
            if(c.width==160 && !own160)c=downgrade(c);
        }
        return valid;
    };
    if(o.vht && fiveGhz) {
        bool done=false;
        if(he && (bss.heOp.params&HeOpVhtInfo)) {
            VhtOperation op;op.present=true;op.width=bss.heOp.vht[0];op.center0=bss.heOp.vht[1];op.center1=bss.heOp.vht[2];
            done=vht(op);if(!done)he=false; // "HE AP VHT information is invalid, disabling HE"
        }
        if(!done && bss.vhtCap.present && bss.vhtOp.present)done=vht(bss.vhtOp);
        if(!done)he=false;
    }
    c.he=he;
    bool eht=allowEht && he && o.eht && bss.ehtCap.present && bss.ehtOp.present;
    if(eht && bss.ehtOp.info) {
        // util.c ieee80211_chandef_eht_oper: CCFS1 is the center at 160/320
        // MHz; a reserved width keeps the width and takes CCFS0.
        static const uint16_t widths[5]={20,40,80,160,320};
        Chandef e=c;const unsigned w=bss.ehtOp.width;e.center=bss.ehtOp.center0;
        if(w<5){e.width=widths[w];if(w>=3)e.center=bss.ehtOp.center1;}
        e.punctured=bss.ehtOp.punctured;
        if(!valid(e) || !compatible(c,e))eht=false;else c=e;
    }
    c.eht=eht;
    while(!usable(c,table,policy.six,policy.puncturing) && c.width>20)c=downgrade(c);
    if(c.he && no11ax)c.he=false;
    if(c.he) {
        const auto &ap=bss.heCap;const uint16_t basic=bss.heOp.basicMcs;
        const auto ours=heOwn(o,c.band);
        const bool peer=(ap.rxMcs80&3)!=3 && (ap.txMcs80&3)!=3 && (!basic || heBasicWithin(basic,ap.rxMcs80,ap.txMcs80));
        const bool station=!basic || heBasicWithin(basic,ours.rx80,ours.tx80) || heBasicWithin(basic,ours.rx160,ours.tx160);
        if(!peer || !station)c.he=false;
    }
    if(c.eht && (!c.he || policy.no11be || !ehtBasicWithin(bss.ehtOp.basic,o,c.band) || (c.band!=Band::Ghz24 && c.limit==40)))
        return select(control,bss,table,o,policy,false);
    return c;
}

// HT Capabilities element for the association request (mac80211 mlme.c
// ieee80211_add_ht_ie + util.c ieee80211_ie_build_ht_cap): 20/40 and SGI40
// cleared below 40 MHz, SM power save "disabled" (SMPS off), no extended,
// beamforming or antenna-selection capabilities.
inline void htCapabilityElement(uint8_t (&out)[28],const Own &o,const Chandef &c) {
    for(auto &b:out)b=0;
    out[0]=45;out[1]=26;
    uint16_t info=o.htInfo;
    if(c.width<40)info&=static_cast<uint16_t>(~(HtWidth40|HtSgi40));
    info=static_cast<uint16_t>((info&~HtSmpsMask)|HtSmpsDisabled);
    put16(out+2,info);out[4]=o.ampdu;for(unsigned i=0;i<16;++i)out[5+i]=o.mcs[i];
}
// VHT Capabilities element (mac80211 ieee80211_add_vht_ie): beamformee
// capabilities only towards a beamformer AP; 160 MHz and SGI 160 cleared for
// a connection limited to 80 MHz or less (mlme.c:1909-1912, #669).
inline void vhtCapabilityElement(uint8_t (&out)[14],const Own &o,const VhtCapability &ap,unsigned limit) {
    for(auto &b:out)b=0;
    out[0]=191;out[1]=12;
    uint32_t info=o.vhtInfo;
    if(limit<=80)info&=~(VhtWidthMask|VhtSgi160);
    if(!(ap.info&VhtSuBeamformer))info&=~(VhtSuBeamformee|VhtMuBeamformee);
    else if(!(ap.info&VhtMuBeamformer))info&=~VhtMuBeamformee;
    put32(out+2,info);put16(out+6,o.vhtRxMcs);put16(out+8,0);put16(out+10,o.vhtTxMcs);put16(out+12,o.vhtTxHighest);
}
// WMM Information element with QoS info 0 (Linux mld leaves U-APSD disabled
// for BSS stations): mac80211 ieee80211_add_wmm_info_ie, sent whenever the
// BSS advertises WMM, also on a legacy-rate association.
inline void wmmInformationElement(uint8_t (&out)[9]) {
    const uint8_t e[9]={221,7,0,0x50,0xf2,2,0,1,0};for(unsigned i=0;i<9;++i)out[i]=e[i];
}
// The elements this station adds to its association request.
// #673 the Non-AP STA Regulatory Connectivity element (ext 137,
// util.c ieee80211_put_reg_conn): LPI valid and set, SP valid, SP set when
// no enabled 6 GHz channel has NO_6GHZ_AFC_CLIENT; only while some 6 GHz
// channel is enabled.
constexpr uint8_t RegConnLpiValid=1U<<0,RegConnLpiValue=1U<<1,RegConnSpValid=1U<<2,RegConnSpValue=1U<<3;
struct RequestElements {
    uint8_t ht[28]={},vht[14]={},wmm[9]={},six[5]={},regConn[4]={};
    bool haveHt=false,haveVht=false,haveWmm=false,haveSix=false,haveRegConn=false;HeElement he;EhtElement eht;
    void build(const Own &o,const Elements &bss,const Chandef &c,const Policy &policy=Policy()) {
        *this=RequestElements();
        haveWmm=bss.wmm.present;if(haveWmm)wmmInformationElement(wmm);
        // #673 no HT or VHT Capabilities on 6 GHz.
        haveHt=c.mode!=Mode::Legacy && c.band!=Band::Ghz6;if(haveHt)htCapabilityElement(ht,o,c);
        haveVht=c.mode==Mode::Vht && c.band!=Band::Ghz6;if(haveVht)vhtCapabilityElement(vht,o,bss.vhtCap,c.limit);
        // mlme.c ieee80211_add_link_elems: HE Capabilities for conn.mode >= HE,
        // then on 6 GHz (#673) the HE 6 GHz Band Capabilities, the regulatory
        // connectivity element, EHT Capabilities (#671) for conn.mode >= EHT.
        if(c.he)he=heCapabilityElement(heOwn(o,c.band),c.limit);
        haveSix=c.he && c.band==Band::Ghz6;
        if(haveSix){const uint16_t v=heSixCapability(o);six[0]=255;six[1]=3;six[2]=59;six[3]=static_cast<uint8_t>(v);six[4]=static_cast<uint8_t>(v>>8);}
        haveRegConn=policy.sixAvailable;
        if(haveRegConn){regConn[0]=255;regConn[1]=2;regConn[2]=137;
            regConn[3]=RegConnLpiValid|RegConnLpiValue|RegConnSpValid|(policy.sixAfc?RegConnSpValue:0);}
        if(c.eht)eht=ehtCapabilityElement(o,c.band,c.limit);
    }
    Bytes sixBytes() const {return {haveSix?six:nullptr,haveSix?sizeof(six):0};}
    Bytes regConnBytes() const {return {haveRegConn?regConn:nullptr,haveRegConn?sizeof(regConn):0};}
    Bytes htBytes() const {return {haveHt?ht:nullptr,haveHt?sizeof(ht):0};}
    Bytes vhtBytes() const {return {haveVht?vht:nullptr,haveVht?sizeof(vht):0};}
    Bytes heBytes() const {return {he.length?he.bytes:nullptr,he.length};}
    Bytes ehtBytes() const {return {eht.length?eht.bytes:nullptr,eht.length};}
    Bytes wmmBytes() const {return {haveWmm?wmm:nullptr,haveWmm?sizeof(wmm):0};}
};
// mac80211 ieee80211_add_link_elems ieee80211_ie_split lists: SSID, rates,
// extended rates, power capability, supported channels, RSN, QoS capability,
// RM enabled, mobility domain, FTE, RIC and supported operating classes
// precede HT capabilities; 20/40 coexistence, extended capabilities, QoS
// traffic capability, TIM broadcast request and interworking precede VHT
// capabilities. Remaining non-vendor elements precede WMM, vendor elements follow.
inline bool beforeHt(unsigned id) {
    return id==0 || id==1 || id==50 || id==33 || id==36 || id==48 || id==46 || id==70 || id==54 ||
        id==55 || id==57 || id==59;
}
inline bool beforeVht(unsigned id) {return id==72 || id==127 || id==89 || id==94 || id==107;}

// Peer (AP) link station after association, mac80211 ht.c
// ieee80211_ht_cap_ie_to_sta_ht_cap and vht.c ieee80211_vht_cap_ie_to_sta_vht_cap
// intersections; sta_info.c ieee80211_sta_set_rx_nss.
enum class Smps:uint8_t {Off,Static,Dynamic};
struct Peer {
    bool ht=false,vht=false,wme=false;
    uint16_t htInfo=0;uint8_t ampduFactor=0,ampduDensity=0,rxMask[2]={};
    uint32_t vhtInfo=0;uint16_t vhtRxMcs=0xffff,vhtTxMcs=0xffff;
    uint8_t rxNss=1;uint16_t bandwidth=20;Smps smps=Smps::Off;uint16_t maxAmsdu=3839;
    // #670 HE link station (he.c _ieee80211_he_cap_ie_to_sta_he_cap): the
    // AP's MAC/PHY capabilities and PPE thresholds, MCS maps intersected with
    // ours; uora is the response's UORA element (bss_conf->uora_exists).
    bool he=false,uora=false;uint8_t heMac[6]={},hePhy[11]={},hePpe[25]={},hePpeLength=0;
    uint16_t heRxMcs80=0xffff,heTxMcs80=0xffff,heRxMcs160=0xffff,heTxMcs160=0xffff;
    // #671 EHT link station (eht.c ieee80211_eht_cap_ie_to_sta_eht_cap): the
    // AP's EHT capabilities as received, MCS/NSS octets zero past the element.
    bool eht=false;uint8_t ehtMac[2]={},ehtPhy[9]={},ehtMcs[9]={},ehtPpe[32]={},ehtPpeLength=0;
    // #673 a 6 GHz peer and its HE 6 GHz Band Capabilities (0 when absent).
    bool six=false;uint16_t heSixCap=0;
    // mac80211 agg-tx/agg-rx: block ack needs HT or HE (6 GHz has no HT).
    bool aggregation() const {return ht || he;}
};
// ieee80211_he_mcs_intersection: the peer's TX limited by our RX, its RX by our TX.
inline void heIntersect(uint16_t ownRx,uint16_t &peerRx,uint16_t ownTx,uint16_t &peerTx) {
    uint16_t rx=0,tx=0;
    for(unsigned i=0;i<8;++i) {
        const unsigned oRx=(ownRx>>(2*i))&3U,oTx=(ownTx>>(2*i))&3U;unsigned pRx=(peerRx>>(2*i))&3U,pTx=(peerTx>>(2*i))&3U;
        if(pTx!=3)pTx=oRx==3?3:(oRx<pTx?oRx:pTx);
        if(pRx!=3)pRx=oTx==3?3:(oTx<pRx?oTx:pRx);
        rx=static_cast<uint16_t>(rx|(pRx<<(2*i)));tx=static_cast<uint16_t>(tx|(pTx<<(2*i)));
    }
    peerRx=rx;peerTx=tx;
}
inline unsigned heMapNss(uint16_t map) {for(unsigned i=8;i>0;--i)if(((map>>(2*(i-1)))&3U)!=3)return i;return 0;}
// mac80211 (non-STRICT) recovers HT and VHT elements missing from the
// association response from the beacon/probe response; ERP comes from the
// BSS. WMM parameters are taken only from the response (sta->wme).
inline Elements effective(const Elements &response,const Elements &bss,Mode mode) {
    Elements e=response;
    if(mode!=Mode::Legacy && (!e.htCap.present || !e.htOp.present)){e.htCap=bss.htCap;e.htOp=bss.htOp;}
    if(mode==Mode::Vht && (!e.vhtCap.present || !e.vhtOp.present)){e.vhtCap=bss.vhtCap;e.vhtOp=bss.vhtOp;}
    e.erpPresent=bss.erpPresent;e.erp=bss.erp;
    return e;
}
// HE from the association response only (mlme.c ieee80211_assoc_config_link
// recovers WMM/HT/VHT from the beacon, never HE): conn mode HE, HE
// Operation and HE Capabilities present, else he_support false.
// #671 EHT (mlme.c ieee80211_assoc_config_link) from the response's EHT
// Operation and EHT Capabilities on an EHT connection, after HE.
inline Peer peer(const Own &o,const Elements &response,Mode mode,bool wmmRequested,bool heMode=false,bool twoGhz=false,
                 bool ehtMode=false,bool sixGhz=false) {
    Peer p;p.wme=wmmRequested && response.wmm.parameter;
    const bool he=heMode && o.he && response.heCap.present && response.heOp.present;
    unsigned nss=0;
    // #673 on 6 GHz there is no HT or VHT: HE alone, with the response's HE
    // 6 GHz Band Capabilities (he.c ieee80211_update_from_he_6ghz_capa:
    // maximum MPDU length; mld/sta.c:66-75 A-MPDU density and size).
    if(sixGhz) {
        if(!he)return p;
        p.six=true;p.heSixCap=response.heSixCap.present?response.heSixCap.info:0;
        const unsigned mpdu=(p.heSixCap>>6)&3U;p.maxAmsdu=mpdu==2?11454:mpdu==1?7991:3895;
        p.ampduDensity=p.heSixCap&7U;p.ampduFactor=(p.heSixCap>>3)&7U;
    } else {
    if(mode==Mode::Legacy || !response.htCap.present)return p;
    p.ht=true;
    const uint16_t symmetric=HtLdpc|HtWidth40|HtGreenfield|HtSgi20|HtSgi40|HtDsssCck40;
    uint16_t info=static_cast<uint16_t>(response.htCap.info&(o.htInfo|~symmetric));
    if(!(o.htInfo&HtTxStbc))info&=static_cast<uint16_t>(~HtRxStbcMask);
    if(!(o.htInfo&HtRxStbcMask))info&=static_cast<uint16_t>(~HtTxStbc);
    p.htInfo=info;p.ampduFactor=response.htCap.ampdu&3;p.ampduDensity=(response.htCap.ampdu>>2)&7;
    // Peer RX mask intersected with our RX mask for our TX streams (tx_params).
    const unsigned streams=(o.mcs[12]&2)?((o.mcs[12]>>2)&3)+1:4;
    for(unsigned i=0;i<2 && i<streams;++i)p.rxMask[i]=static_cast<uint8_t>(o.mcs[i]&response.htCap.mcs[i]);
    const unsigned smps=(response.htCap.info&HtSmpsMask)>>2;
    p.smps=smps==0?Smps::Static:smps==1?Smps::Dynamic:Smps::Off;
    p.bandwidth=(info&HtWidth40)?40:20;
    p.maxAmsdu=(response.htCap.info&HtMaxAmsdu)?7935:3839;
    const unsigned htNss=(p.rxMask[0]?1:0)+(p.rxMask[1]?1:0);
    unsigned vhtNss=0;
    if(mode==Mode::Vht && response.vhtCap.present) {
        p.vht=true;
        const uint32_t ap=response.vhtCap.info;
        uint32_t cap=ap&(VhtMaxMpduMask|VhtAmpduExpMask|VhtRxLdpc);
        // #669 vht.c:192-204 the AP's 160 MHz bit only with ours (we never
        // have 160+80+80); :238-243 Extended NSS BW Support copied as-is
        // (iwlwifi sets SUPPORTS_VHT_EXT_NSS_BW, mld/mac80211.c:255).
        if((o.vhtInfo&VhtWidthMask)==VhtWidth160)cap|=ap&VhtWidth160;
        cap|=ap&VhtExtNssBwMask;
        cap|=ap&o.vhtInfo&(VhtSgi80|VhtSgi160);
        if(o.vhtInfo&VhtTxStbc)cap|=ap&VhtRxStbcMask;
        if(o.vhtInfo&VhtRxStbcMask)cap|=ap&VhtTxStbc;
        p.vhtInfo=cap;
        uint16_t map=0;
        for(unsigned i=0;i<8;++i) {
            unsigned peerRx=(response.vhtCap.rxMcs>>(2*i))&3;const unsigned ownTx=(o.vhtTxMcs>>(2*i))&3;
            if(peerRx!=3)peerRx=ownTx==3?3:(ownTx<peerRx?ownTx:peerRx);
            map=static_cast<uint16_t>(map|(peerRx<<(2*i)));
            if(peerRx!=3)vhtNss=i+1;
        }
        p.vhtRxMcs=map;
        // vht.c "but also restrict MCSes": the AP's TX map against our RX map.
        uint16_t tx=0;
        for(unsigned i=0;i<8;++i) {
            unsigned peerTx=(response.vhtCap.txMcs>>(2*i))&3;const unsigned ownRx=(o.vhtRxMcs>>(2*i))&3;
            if(peerTx!=3)peerTx=ownRx==3?3:(ownRx<peerTx?ownRx:peerTx);
            tx=static_cast<uint16_t>(tx|(peerTx<<(2*i)));
        }
        p.vhtTxMcs=tx;
        // sta_info.c:3714-3729 ieee80211_sta_cap_rx_bw: 160 from the width
        // set or any Extended NSS BW Support, else 80.
        const unsigned width=(cap&VhtWidthMask)>>2;
        p.bandwidth=(width==1 || width==2 || (cap&VhtExtNssBwMask))?160:80;
        const unsigned mpdu=ap&VhtMaxMpduMask;p.maxAmsdu=mpdu==2?11454:mpdu==1?7991:3895;
    } else if((p.htInfo&HtMaxAmsdu) && !he) {
        // mld/sta.c:702-718 iwl_mld_set_max_amsdu_len: HT-only peers are
        // capped to IEEE80211_MAX_MPDU_LEN_HT_BA (4095) instead of 7935
        // (an HE peer keeps mac80211's value).
        p.maxAmsdu=4095;
    }
    nss=htNss>vhtNss?htNss:vhtNss;
    }
    if(he) {
        const auto &ap=response.heCap;const auto ours=heOwn(o,twoGhz?Band::Ghz24:sixGhz?Band::Ghz6:Band::Ghz5);
        p.he=true;p.uora=response.uora.present;
        for(unsigned i=0;i<6;++i)p.heMac[i]=ap.mac[i];
        for(unsigned i=0;i<11;++i)p.hePhy[i]=ap.phy[i];
        p.hePpeLength=ap.ppeLength;for(unsigned i=0;i<ap.ppeLength;++i)p.hePpe[i]=ap.ppe[i];
        p.heRxMcs80=ap.rxMcs80;p.heTxMcs80=ap.txMcs80;heIntersect(ours.rx80,p.heRxMcs80,ours.tx80,p.heTxMcs80);
        // 160 MHz maps intersected when both sides have the width, disabled
        // when only the AP has it; an AP without the width leaves them as
        // the zeroed link-station copy has them (0: MCS 0-7 on 8 streams,
        // which TLC column 1 then carries); 80+80 is never ours.
        if((ap.phy[0]&HeWidth160In5) && (ours.phy[0]&HeWidth160In5)) {
            p.heRxMcs160=ap.rxMcs160;p.heTxMcs160=ap.txMcs160;heIntersect(ours.rx160,p.heRxMcs160,ours.tx160,p.heTxMcs160);
        } else if(ap.phy[0]&HeWidth160In5)p.hePhy[0]&=static_cast<uint8_t>(~HeWidth160In5);
        else p.heRxMcs160=p.heTxMcs160=0;
        p.hePhy[0]&=static_cast<uint8_t>(~HeWidth8080In5);
        // sta_info.c ieee80211_sta_set_rx_nss and ieee80211_sta_bw_capability.
        unsigned heNss=heMapNss(p.heRxMcs80);
        if(p.hePhy[0]&HeWidth160In5){const unsigned n160=heMapNss(p.heRxMcs160);if(n160<heNss)heNss=n160;}
        if(heNss>nss)nss=heNss;
        if(twoGhz)p.bandwidth=(p.hePhy[0]&HeWidth40In24)?40:20;
        else p.bandwidth=(p.hePhy[0]&HeWidth160In5)?160:(p.hePhy[0]&HeWidth80In5)?80:20;
        if(ehtMode && o.eht && response.ehtCap.present && response.ehtOp.present) {
            const auto &e=response.ehtCap;p.eht=true;
            for(unsigned i=0;i<2;++i)p.ehtMac[i]=e.mac[i];
            for(unsigned i=0;i<9;++i){p.ehtPhy[i]=e.phy[i];p.ehtMcs[i]=e.mcs[i];}
            p.ehtPpeLength=e.ppeLength;for(unsigned i=0;i<e.ppeLength;++i)p.ehtPpe[i]=e.ppe[i];
            // eht.c: on 2.4 GHz the A-MSDU limit is the EHT MAC B0.6-7 MPDU length.
            if(twoGhz){const unsigned m=(e.mac[0]>>6)&3U;p.maxAmsdu=m==2?11454:m==1?7991:3895;}
            // sta_info.c ieee80211_sta_set_rx_nss: the largest EHT RX NSS of
            // any width and MCS group; ieee80211_sta_bw_capability: 320 MHz
            // with EHT PHY B0.1 on 6 GHz.
            for(auto m:p.ehtMcs)if((m&0xfU)>nss)nss=m&0xfU;
            if(sixGhz && (e.phy[0]&EhtWidth320In6))p.bandwidth=320;
        }
    }
    p.rxNss=static_cast<uint8_t>(nss?nss:1);
    return p;
}

// mld/sta.c:122-357 iwl_mld_fill_pkt_ext for an HE (non-EHT) peer: every
// entry IWL_HE_PKT_EXT_NONE (7); with PPE thresholds (PHY B6.7) each of the
// first MAX_HE_SUPP_NSS (2) streams takes {PPET8, PPET16} for each RU index
// bit 0..4 that is set (no 11ax inheritance), read as 3-bit LSB-first values
// after the 7 header bits; otherwise the PHY B9 nominal packet padding: 0 us
// none, 8 us {BPSK, none}, 16 us {none, BPSK}, reserved untouched.
// #671 an EHT peer (the EHT branch of iwl_mld_fill_pkt_ext): EHT PPE
// thresholds (PHY B5.3; 9 header bits, and the RU bitmap read as Linux's
// u16_get_bits(*ppe, 0x1f0) on the first octet does, header bits 4-7), each
// width without its bit inheriting the previous one; else the HE thresholds
// with inheritance, then for MCS 12-13 4096-QAM where the common nominal
// padding (B5.4-5) exceeds them (iwl_mld_get_optimal_ppe_info); else the
// common nominal padding: 0 us none, 8 us {BPSK, none}, 16/20 us {none, BPSK}.
inline void parsePpe(uint8_t (&pe)[2][5][2],const uint8_t *ppe,unsigned length,unsigned nss,unsigned ru,unsigned pos,bool inheritance) {
    auto value=[&](unsigned bit) {
        const unsigned byte=bit/8,shift=bit%8;
        unsigned v=byte<length?ppe[byte]>>shift:0;
        if(shift>5 && byte+1<length)v|=unsigned(ppe[byte+1])<<(8-shift);
        return static_cast<uint8_t>(v&7U);
    };
    if(nss>2)nss=2;
    for(unsigned i=0;i<nss;++i) {
        uint8_t low=7,high=7;
        for(unsigned bw=0;bw<5;++bw) {
            if(!((ru>>bw)&1U)){if(!inheritance)continue;}
            else {high=value(pos);pos+=3;low=value(pos);pos+=3;}
            pe[i][bw][0]=low;pe[i][bw][1]=high;
        }
    }
}
inline void packetExtension(uint8_t (&pe)[2][5][2],const Peer &p) {
    for(auto &n:pe)for(auto &b:n)b[0]=b[1]=7;
    if(!p.he)return;
    if(p.eht) {
        const unsigned nominal=(p.ehtPhy[5]>>4)&3U;
        if(p.ehtPhy[5]&EhtPhy5PpePresent) {
            parsePpe(pe,p.ehtPpe,p.ehtPpeLength,(p.ehtPpe[0]&0xfU)+1U,(p.ehtPpe[0]>>4)&0xfU,9,true);
        } else if(p.hePhy[6]&0x80) {
            parsePpe(pe,p.hePpe,p.hePpeLength,(p.hePpe[0]&7U)+1U,(p.hePpe[0]>>3)&15U,7,true);
            for(auto &n:pe)for(auto &b:n) {
                if(nominal>1 && b[1]==7)b[1]=6;
                else if(nominal==1 && b[0]==7 && b[1]==7)b[0]=6;
            }
        } else {
            const uint8_t low=nominal==1?0:7,high=nominal>=2?0:7;
            for(auto &n:pe)for(auto &b:n){b[0]=low;b[1]=high;}
        }
        return;
    }
    if(p.hePhy[6]&0x80) {
        const uint8_t *ppe=p.hePpe;unsigned nss=(ppe[0]&7U)+1U;if(nss>2)nss=2;
        const unsigned ru=(ppe[0]>>3)&15U;unsigned pos=7;
        auto value=[&](unsigned bit) {
            const unsigned byte=bit/8,shift=bit%8;
            unsigned v=ppe[byte]>>shift;
            if(shift>5 && byte+1<p.hePpeLength)v|=unsigned(ppe[byte+1])<<(8-shift);
            return static_cast<uint8_t>(v&7U);
        };
        for(unsigned i=0;i<nss;++i)for(unsigned bw=0;bw<5;++bw) {
            if(!((ru>>bw)&1U))continue;
            const uint8_t high=value(pos);pos+=3;const uint8_t low=value(pos);pos+=3;
            pe[i][bw][0]=low;pe[i][bw][1]=high;
        }
        return;
    }
    const unsigned nominal=(p.hePhy[9]>>6)&3U;if(nominal==3)return;
    const uint8_t low=nominal==1?0:7,high=nominal==2?0:7;
    for(auto &n:pe)for(auto &b:n){b[0]=low;b[1]=high;}
}
// mld/sta.c:359-389 iwl_mld_get_htc_flags (fw/api/mac.h IWL_HE_HTC_*): HTC-HE
// B0, link adaptation as Linux computes it ((MAC2 B0 << 1) + (MAC1 & 0x80):
// 2 unsolicited, 3 both, so a set MAC1 bit selects neither), BSR B4, OMI B5,
// BQR B6.
inline uint32_t htcFlags(const uint8_t (&mac)[6]) {
    uint32_t f=0;
    if(mac[0]&0x01)f|=1;
    if((mac[1]&0x80) || (mac[2]&0x01)) {
        const unsigned adaptation=((mac[2]&0x01U)<<1)+(mac[1]&0x80U);
        if(adaptation==2)f|=2U<<1;else if(adaptation==3)f|=3U<<1;
    }
    if(mac[2]&0x08)f|=1U<<4;
    if(mac[3]&0x02)f|=1U<<5;
    if(mac[4]&0x04)f|=1U<<6;
    return f;
}
// STA_CONFIG v3 negotiated fields (mld/sta.c:510-552 iwl_mld_add_modify_sta_cmd
// and :46-100 iwl_mld_fill_ampdu_size_and_dens; fw/api/sta.h STA_FLG_MAX_AGG_SIZE_4M = 9).
inline void stationFields(wire::StationConfiguration &cmd,const Peer &p) {
    cmd.mimo=p.rxNss>=2?1:0;cmd.mimoProtection=0;
    if(p.smps==Smps::Static)cmd.mimo=0;
    if(p.smps==Smps::Dynamic)cmd.mimoProtection=1;
    uint32_t size=0,density=0;
    if(p.ht || p.six){size=p.ampduFactor;density=p.ampduDensity;}
    if(p.vht)size=(p.vhtInfo&VhtAmpduExpMask)>>VhtAmpduExpShift;
    // :86-93 the HE Maximum A-MPDU Length Exponent Extension adds on, and
    // (#671, :95-98) the EHT one (MAC B1.0).
    if(p.he)size+=(p.heMac[3]>>3)&3U;
    if(p.eht)size+=p.ehtMac[1]&1U;
    cmd.ampduSize=size<9?size:9;cmd.ampduSpacing=density;
    if(p.wme){cmd.spLength=128;cmd.uapsd=0;}
    if(p.he) {
        // :538-552: UORA random allocation, PPE thresholds, HTC flags, ACK-enabled.
        cmd.randomAllocation=p.uora?1:0;
        packetExtension(cmd.packetExtension,p);
        cmd.htc=htcFlags(p.heMac);
        cmd.ackEnabled=(p.heMac[2]&0x80)?1:0;
    }
}

// #669 net/wireless/util.c:2899-2975 ieee80211_get_vht_max_nss at 160 MHz
// for MCS 0 with ext_nss_bw_capable, on the link station's capabilities and
// MCS maps as tlc.c builds them (the check reads EXT_NSS_BW_CAPABLE, B13, in
// the TX MCS map as Linux does): half the streams for width set 0 with
// Extended NSS BW 1/2, three quarters with 3, double for width set 1 with 3;
// none for width set 3 or for width set 2 with Extended NSS BW 1/2.
inline unsigned vhtMaxNss160(const Peer &p,unsigned nss) {
    if(p.vhtRxMcs==0xffff)return 0;
    if(!(p.vhtTxMcs&VhtExtNssBwCapable))return nss;
    const unsigned ext=(p.vhtInfo&VhtExtNssBwMask)>>30,width=(p.vhtInfo&VhtWidthMask)>>2;
    if(width==3 || (width==2 && (ext==1 || ext==2)))return 0;
    if(width==0 && (ext==1 || ext==2))return nss/2;
    if(width==0 && ext==3)return 3*nss/4;
    if(width==1 && ext==3)return 2*nss;
    return nss;
}
// TLC_MNG_CONFIG_CMD v6 (mld/tlc.c:470-517 iwl_mld_send_tlc_cmd). Until the
// station is authorized the maximum width is 20 MHz (:476-478); firmware TLC
// then owns every data rate (no fixed rate in TX_CMD).
inline wire::RateConfiguration rates(const Peer &p,uint16_t legacyRates,const Chandef &c,bool authorized,
                                     const Own &o,uint16_t preassociationMpdu=3839,uint32_t stationMask=1,uint8_t phyId=0) {
    wire::RateConfiguration cmd={};cmd.stationMask=stationMask;cmd.phy=phyId;
    const unsigned bandwidth=c.width<p.bandwidth?c.width:p.bandwidth;
    // :18-33 iwl_mld_fw_bw_from_sta_bw: IWL_TLC_MNG_CH_WIDTH_20/40/80/160/320MHZ.
    const uint8_t fwWidth=bandwidth==320?4:bandwidth==160?3:bandwidth==80?2:bandwidth==40?1:0;
    cmd.width=authorized?fwWidth:0;
    cmd.chains=static_cast<uint8_t>((o.txAntennas&1?1:0)|(o.txAntennas&2?2:0)); // :126-137
    cmd.legacyRates=legacyRates;cmd.maxMpdu=p.aggregation()?p.maxAmsdu:preassociationMpdu;
    // :68-79 STBC needs two TX antennas and peer RX STBC (HE: PHY B2 STBC RX
    // <=80 MHz); :82-92 LDPC, also from the HE PHY B1 LDPC bit (ours has it);
    // :95-99 DCM for 1 SS when the peer receives and we transmit DCM.
    const bool heStbc=p.he && (p.hePhy[2]&0x08);
    if(o.txChains>1 && (heStbc || (p.vht && (p.vhtInfo&VhtRxStbcMask)) || (p.ht && (p.htInfo&HtRxStbcMask))))cmd.flags|=1;
    if((p.ht && (p.htInfo&HtLdpc)) || (p.vht && (p.vhtInfo&VhtRxLdpc)) || (p.he && (p.hePhy[1]&0x20)))cmd.flags|=2;
    if(p.he && (p.hePhy[3]&0x18))cmd.flags|=8;
    // :108-115 #671 extra EHT LTF when both sides support it (EHT PHY B5.6).
    if(p.eht && (ehtOwn(o,c.band).phy[5]&EhtPhy5ExtraLtf) && (p.ehtPhy[5]&EhtPhy5ExtraLtf))cmd.flags|=1U<<6;
    // :139-160 SGI per width; none for an HE association.
    if(!p.he) {
        if(p.ht && (p.htInfo&HtSgi20))cmd.sgi|=1;
        if(p.ht && (p.htInfo&HtSgi40))cmd.sgi|=2;
        if(p.vht && (p.vhtInfo&VhtSgi80))cmd.sgi|=4;
        if(p.vht && (p.vhtInfo&VhtSgi160))cmd.sgi|=8;
    }
    if(p.eht) {
        // #671 :334-416 iwl_mld_fill_eht_rates for a station: the 20/40/80
        // MHz column from both sides' <=80 octets (MCS 0-7 and 8-9 from the
        // 0-9 octet), 160 and 320 MHz columns only while the TLC width
        // reaches them, each MCS group for min(peer RX NSS, our TX NSS)
        // streams; the second stream cleared under static SMPS or one RX NSS.
        cmd.mode=4;
        const auto ours=ehtOwn(o,c.band);
        auto nssOf=[](uint8_t peer,uint8_t own){const unsigned rx=peer&0xfU,tx=own>>4;return rx<tx?rx:tx;};
        auto set=[&](unsigned bw,unsigned nss,uint32_t mask){if(nss>=2)cmd.htRates[1][bw]|=mask;if(nss>=1)cmd.htRates[0][bw]|=mask;};
        set(0,nssOf(p.ehtMcs[0],ours.mcs[0]),0xffU);set(0,nssOf(p.ehtMcs[0],ours.mcs[0]),0x300U);
        set(0,nssOf(p.ehtMcs[1],ours.mcs[1]),0xc00U);set(0,nssOf(p.ehtMcs[2],ours.mcs[2]),0x3000U);
        for(unsigned bw=1;bw<=2;++bw) {
            if(cmd.width<bw+2)break;
            set(bw,nssOf(p.ehtMcs[bw*3],ours.mcs[bw*3]),0x3ffU);
            set(bw,nssOf(p.ehtMcs[bw*3+1],ours.mcs[bw*3+1]),0xc00U);
            set(bw,nssOf(p.ehtMcs[bw*3+2],ours.mcs[bw*3+2]),0x3000U);
        }
        if(p.smps==Smps::Static || p.rxNss<2)for(auto &r:cmd.htRates[1])r=0;
    } else if(p.he) {
        // :228-289 iwl_mld_fill_he_rates: per stream the peer RX map against
        // our TX map, <=80 MHz in column 0 and 160 MHz in column 1.
        cmd.mode=3;
        const auto ours=heOwn(o,c.band);
        const unsigned nss=p.smps==Smps::Static?1:p.rxNss;
        auto fw=[](unsigned m)->uint32_t{return m==0?0xffU:m==1?0x3ffU:m==2?0xfffU:0;};
        auto pick=[](uint16_t rx,uint16_t tx,unsigned i) {
            unsigned r=(rx>>(2*i))&3U;const unsigned t=(tx>>(2*i))&3U;
            if(r==3 || t==3)return 3U;
            return r>t?t:r;
        };
        for(unsigned i=0;i<nss && i<2;++i) {
            cmd.htRates[i][0]=fw(pick(p.heRxMcs80,ours.tx80,i));
            cmd.htRates[i][1]=fw(pick(p.heRxMcs160,ours.tx160,i));
        }
    } else if(p.vht) {
        // :186-225 iwl_mld_fill_vht_rates.
        cmd.mode=2;
        const unsigned nss=p.smps==Smps::Static?1:p.rxNss;
        for(unsigned i=0;i<nss && i<2;++i) {
            const unsigned map=(p.vhtRxMcs>>(2*i))&3;if(map==3)continue;
            uint32_t supported=(1U<<(7+map+1))-1;
            if(bandwidth==20)supported&=~(1U<<9);
            cmd.htRates[i][0]=supported;
            // #669 :213-224 the 160 MHz column when
            // ieee80211_get_vht_max_nss(160 MHz, MCS 0) allows this stream.
            if(bandwidth==160 && vhtMaxNss160(p,i+1)>=i+1)cmd.htRates[i][1]=supported;
        }
    } else if(p.ht) {
        // :454-466 HT: rx_mask[0], rx_mask[1] unless static SMPS.
        cmd.mode=1;cmd.htRates[0][0]=p.rxMask[0];
        cmd.htRates[1][0]=p.smps==Smps::Static?0:p.rxMask[1];
    }
    return cmd;
}

// LINK_CONFIG QoS, flags and protection (mld/link.c:172-246
// iwl_mld_fill_protection_flags and iwl_mld_fill_qos_params). fw AC order
// BK,BE,VI,VO with fifo BIT(fw AC) on BZ; WMM ACI order BE,BK,VI,VO;
// edca_txop = txop * 32.
struct LinkQos {wire::Qos ac[4]={};uint32_t flags=0,protection=0;};
inline void defaultQos(LinkQos &q,bool qos) {
    // mac80211 util.c ieee80211_set_wmm_default, aCWmin 15/aCWmax 1023.
    for(unsigned fw=0;fw<4;++fw){q.ac[fw]={15,1023,2,static_cast<uint8_t>(1U<<fw),0};}
    if(qos) {
        q.ac[0]={15,1023,7,1,0};q.ac[1]={15,1023,3,2,0};
        q.ac[2]={7,15,2,4,static_cast<uint16_t>(94*32)};q.ac[3]={3,7,2,8,static_cast<uint16_t>(47*32)};
    }
}
// mac80211 ieee80211_sta_wmm_params: every AC present, cw_min nonzero and
// not above cw_max, else defaults with QoS still enabled.
inline bool wmmValid(const Wmm &w) {
    if(!w.parameter || w.seen!=15)return false;
    for(const auto &ac:w.ac)if(!ac.ecwMin || ac.ecwMin>ac.ecwMax)return false;
    return true;
}
// mac80211 ieee80211_handle_bss_capability: ERP Use_Protection (bit 1) sets
// use_cts_prot; on 2.4 GHz Barker_Preamble_Mode (bit 2) forbids short
// preamble, otherwise the capability bit decides; 5 GHz always uses short slot.
inline bool ctsProtection(const Elements &e) {return e.erpPresent && (e.erp&2);}
inline bool shortPreamble(const Elements &e,uint16_t capabilities) {
    return e.erpPresent?!(e.erp&4):(capabilities&0x20)!=0;
}
inline bool shortSlot(uint16_t capabilities,unsigned control) {return control>14 || (capabilities&0x400);}
inline LinkQos linkQos(const Peer &p,const Elements &response,const Chandef &c,bool useCtsProtection) {
    LinkQos q;defaultQos(q,false);
    if(p.wme) {
        if(wmmValid(response.wmm)) {
            static const uint8_t fwIndex[4]={1,0,2,3}; // ACI BE,BK,VI,VO
            for(unsigned aci=0;aci<4;++aci) {
                const auto &ac=response.wmm.ac[aci];auto &f=q.ac[fwIndex[aci]];
                f.cwMin=static_cast<uint16_t>((1U<<ac.ecwMin)-1);f.cwMax=static_cast<uint16_t>((1U<<ac.ecwMax)-1);
                f.aifs=ac.aifsn;f.txop=static_cast<uint16_t>(ac.txop*32);
            }
        } else defaultQos(q,true); // mac80211: "still enable QoS"
        q.flags|=1; // MAC_QOS_FLG_UPDATE_EDCA
    }
    if(c.mode!=Mode::Legacy)q.flags|=2; // MAC_QOS_FLG_TGN (chandef is not 20_NOHT)
    if(useCtsProtection)q.protection|=1; // LINK_PROT_FLG_TGG_PROTECT
    if(c.mode!=Mode::Legacy && response.htOp.present) {
        const unsigned mode=response.htOp.mode&3;
        if(mode==1 || mode==3 || (mode==2 && c.width>20))q.protection|=2|4; // HT_PROT | FAT_PROT
    }
    return q;
}

// LINK_CONFIG HE parameters for an associated HE link (mld/link.c:325-388
// iwl_mld_change_link_in_fw past the he_support check; mac80211
// ieee80211_assoc_config_link from the response's HE Operation): BSS color
// and LINK_FLG_BSS_COLOR_DIS (B0), default PE duration, TXOP duration RTS
// threshold, UORA OCW range, UL MU data disable from the AP's MAC B5.4, and
// the MU EDCA records per fw AC with LINK_FLG_MU_EDCA_CW (B1) only when
// mac80211 applied the WMM parameters (iwl_mld_fill_mu_edca needs mu_edca on
// every AC): cw min/max as the ECW exponents, AIFSN, timer.
struct LinkHe {
    bool enabled=false;uint8_t color=0,peDuration=0,ecwMin=0,ecwMax=0,ulMuDisable=0;uint16_t rtsThreshold=0;
    uint16_t backoff[4][4]={};uint32_t flags=0;
};
inline LinkHe linkHe(const Peer &p,const Elements &response) {
    LinkHe h;if(!p.he)return h;
    const uint32_t params=response.heOp.params;
    h.enabled=true;h.color=static_cast<uint8_t>((params&HeOpColorMask)>>HeOpColorShift);
    if(params&HeOpColorDisabled)h.flags|=1;
    h.peDuration=static_cast<uint8_t>(params&HeOpPeDurationMask);
    h.rtsThreshold=static_cast<uint16_t>((params&HeOpRtsMask)>>HeOpRtsShift);
    if(p.uora){h.ecwMin=response.uora.range&7;h.ecwMax=(response.uora.range>>3)&7;}
    h.ulMuDisable=(p.heMac[5]&0x10)?1:0;
    if(p.wme && wmmValid(response.wmm) && response.muEdca.present) {
        static const uint8_t fwIndex[4]={1,0,2,3}; // records BE,BK,VI,VO
        for(unsigned r=0;r<4;++r) {
            const auto &a=response.muEdca.ac[r];auto *b=h.backoff[fwIndex[r]];
            b[0]=a.ecw&15;b[1]=a.ecw>>4;b[2]=a.aifsn&15;b[3]=a.timer;
        }
        h.flags|=2;
    }
    return h;
}

// TLC_MNG_UPDATE_NOTIF v4 (fw/api/rs.h iwl_tlc_update_notif): sta_id,
// reserved[3], flags (BIT(0) rate, BIT(1) A-MSDU), rate_n_flags, amsdu_size,
// amsdu_enabled.
struct TlcUpdate {
    uint8_t station=0;uint32_t flags=0,rate=0,amsduSize=0,amsduEnabled=0;
    bool parse(Bytes b,uint8_t version) {
        if(version!=4 || !b.data || b.size<20)return false;
        station=b.data[0];flags=u32(b.data+4);rate=u32(b.data+8);amsduSize=u32(b.data+12);amsduEnabled=u32(b.data+16);
        return true;
    }
};
// rate_n_flags v3 (fw/api/rs.h:600-720), as mld/rx.c:1396-1490
// iwl_mld_set_rx_rate decodes it: format bits 8-10, width 11-13, LDPC 16,
// STBC 17, GI bit 20; HT MCS index counts streams (RATE_HT_MCS_INDEX); VHT
// MCS bits 0-4 with NSS==2 at bit 5; legacy rate index bits 0-2.
// HE (format 4, #670, mld/rx.c:694-730 and 1468-1472): MCS bits 0-4, NSS
// bit 5, DCM bit 18, GI/LTF bits 20-22 and type bits 23-24 (SU, extended
// range SU, MU, trigger based) give the guard interval in 0.1 us; 802.11ax
// 27.5: 12.8 us symbols plus GI, 234/468/980/1960 data subcarriers (102 for
// an extended range SU 106-tone PPDU, bit 26), MCS 10/11 1024-QAM, DCM halves.
// EHT (format 5, #671, mld/rx.c iwl_mld_rx_eht): width 4 is 320 MHz; GI/LTF
// 0 is 0.8 us (1.6 trigger based), 1 1.6, 2 0.8 (3.2 trigger based), 3 3.2;
// 3920 data subcarriers at 320 MHz, MCS 12/13 4096-QAM. MCS 14 (EHT DUP)
// and 15 (BPSK-DCM) report no rate.
struct RateInfo {uint8_t format=0,mcs=0,nss=1,gi=0,heType=0;uint16_t width=20;bool sgi=false,ldpc=false,stbc=false,dcm=false;uint32_t kbps=0;};
inline uint8_t ehtGuard(unsigned field,unsigned type) {
    if(field==0)return type==3?16:8;
    if(field==1)return 16;
    if(field==2)return type==3?32:8;
    return 32;
}
inline uint8_t heGuard(unsigned field,unsigned type) {
    if(type==3)return field<=1?16:32;
    if(field<=1 || field==4)return 8;
    return field==2?16:32;
}
inline RateInfo rateInfo(uint32_t rate) {
    RateInfo r;r.format=(rate>>8)&7;
    static const uint16_t widths[5]={20,40,80,160,320};const unsigned w=(rate>>11)&7;r.width=w<5?widths[w]:0;
    if(r.format==0 || r.format==1) {
        // Legacy: bandwidth reported as 20 MHz (DUP may claim wider).
        static const uint16_t cck[4]={1000,2000,5500,11000},ofdm[8]={6000,9000,12000,18000,24000,36000,48000,54000};
        r.width=20;r.mcs=rate&7;
        r.kbps=r.format==0?(r.mcs<4?cck[r.mcs]:0):ofdm[r.mcs];
        return r;
    }
    r.nss=(rate&0x20)?2:1;r.sgi=(rate>>20)&1;r.ldpc=(rate>>16)&1;r.stbc=(rate>>17)&1;
    r.mcs=static_cast<uint8_t>(r.format==2?(((rate&0x20)>>2)|(rate&7)):(rate&0x1f));
    static const uint8_t bits6[14]={3,6,9,12,18,24,27,30,36,40,45,50,54,60};
    if(r.format==5) {
        r.heType=static_cast<uint8_t>((rate>>23)&3);r.gi=ehtGuard((rate>>20)&7,r.heType);
        const unsigned subcarriers=r.width==320?3920:r.width==160?1960:r.width==80?980:r.width==40?468:r.width==20?234:0;
        if(r.mcs>13 || !subcarriers)return r;
        r.kbps=static_cast<uint32_t>(uint64_t(r.nss)*subcarriers*bits6[r.mcs]*10000ULL/(6ULL*(128U+r.gi)));
        return r;
    }
    if(r.format==4) {
        r.heType=static_cast<uint8_t>((rate>>23)&3);r.gi=heGuard((rate>>20)&7,r.heType);r.dcm=(rate>>18)&1;
        unsigned subcarriers=r.width==160?1960:r.width==80?980:r.width==40?468:r.width==20?234:0;
        if(r.heType==1 && (rate&(1U<<26)))subcarriers=102;
        if(r.mcs>11 || !subcarriers)return r;
        uint64_t kbps=uint64_t(r.nss)*subcarriers*bits6[r.mcs]*10000ULL/(6ULL*(128U+r.gi));
        if(r.dcm)kbps/=2;
        r.kbps=static_cast<uint32_t>(kbps);return r;
    }
    if(r.format!=2 && r.format!=3)return r; // UHR and later are never negotiated here.
    // 802.11-2020 Tables 19-27..19-38 and 21-30..21-55: data subcarriers per
    // width, coded bits per subcarrier (x6 to stay integral), 4.0/3.6 us symbols.
    const unsigned base=r.format==2?(r.mcs&7):r.mcs;
    const unsigned subcarriers=r.width==160?468:r.width==80?234:r.width==40?108:r.width==20?52:0;
    if(base>9 || !subcarriers)return r;
    r.kbps=static_cast<uint32_t>(uint64_t(r.nss)*subcarriers*bits6[base]*1000000ULL/(6ULL*(r.sgi?3600:4000)));
    return r;
}

// Per-association negotiation state owned by ItlMld. Selected at the first
// authentication from the scanned BSS elements, completed at association,
// erased with every stopped epoch.
struct Link {
    Elements bss,response;Chandef chandef;RequestElements request;Peer peer;LinkQos qos;LinkHe he;
    bool selected=false,associated=false,ctsProtection=false,authorizedRates=false;
    // Last rate_n_flags received from the AP and reported by firmware TLC,
    // and what was last published as registry properties.
    uint32_t rxRate=0,txRate=0,publishedRx=0,publishedTx=0;
    void reset() {*this=Link();}
    // Chandef for a PHY on the given control channel: the negotiated one,
    // or legacy 20 MHz for a path that never selected a BSS here.
    Chandef phy(unsigned control) const {return selected && chandef.control==control?chandef:legacy(control);}
    // #673 the same on a band: 6 GHz channel numbers overlap 2.4/5 GHz ones.
    Chandef phy(unsigned control,Band band) const {
        return selected && chandef.control==control && chandef.band==band?chandef:legacy(control,band);
    }
    // mlme.c ieee80211_determine_chan_mode: "Rejecting non-HE 6/7 GHz connection".
    bool refused() const {return selected && chandef.band==Band::Ghz6 && !chandef.he;}
    void select(const Own &o,Bytes elements,unsigned control,const Permission *table,bool no11ax=false) {
        Policy policy;policy.no11ax=no11ax;select(o,elements,control,table,policy);
    }
    void select(const Own &o,Bytes elements,unsigned control,const Permission *table,const Policy &policy) {
        reset();bss.parse(elements);chandef=ht::select(control,bss,table,o,policy);request.build(o,bss,chandef,policy);selected=true;
    }
    void associate(const Own &o,Bytes responseElements) {
        Elements parsed;parsed.parse(responseElements);
        response=effective(parsed,bss,chandef.mode);
        peer=ht::peer(o,response,chandef.mode,request.haveWmm,chandef.he,chandef.band==Band::Ghz24,chandef.eht,
            chandef.band==Band::Ghz6);
        ctsProtection=ht::ctsProtection(response);
        qos=linkQos(peer,response,chandef,ctsProtection);
        he=linkHe(peer,response);
        associated=true;authorizedRates=false;
    }
    bool qosData() const {return associated && peer.wme;}
};
} }
