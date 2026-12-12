// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "Protocol.hpp"
namespace bigsurf {
// Station association under external SME ownership. Firmware commit is the
// substituted boundary in host tests; the production caller supplies real
// station/TLC/MAC/link commands. This class never authorizes the data port.
class SupplicantAssociation {
public:
    // elements: the response's information elements, valid during commit.
    struct Negotiated {uint16_t aid,capabilities;uint8_t rates[12],rateCount;Bytes elements;};
    using Commit=Error (*)(void *,const Negotiated &);
    enum class Response {Ignore,Malformed,Rejected,Associated,FirmwareFailure};
private:
    BSSupplicantAssociate request_={};
    // Header 28 + current AP 6, SSID 34, rates 18, supplicant IEs 2048, HT 28, VHT 14, HE 36, WMM 9.
    uint8_t frame_[BS_SUPPLICANT_MAX_TX_FRAME]={},offered_[12]={};size_t length_=0;unsigned offeredCount_=0;
    bool mlSix_=false,active_=false,txPending_=false,waiting_=false,associated_=false;
    size_t elements_=28; // first element: 28, or 34 after a reassociation's Current AP
    static bool equal(const uint8_t *a,const uint8_t *b,size_t size) {
        for(size_t i=0;i<size;++i)if(a[i]!=b[i])return false;return true;
    }
    // mac80211 ieee80211_add_link_elems ieee80211_ie_split lists (mlme.c):
    // supplicant elements that precede HT capabilities, then those between HT
    // and VHT capabilities. Non-vendor elements precede WMM.
    static bool beforeHt(unsigned id) {
        return id==0 || id==1 || id==50 || id==33 || id==36 || id==48 || id==46 || id==70 || id==54 ||
            id==55 || id==57 || id==59;
    }
    static bool beforeVht(unsigned id) {return id==72 || id==127 || id==89 || id==94 || id==107;}
    static bool element(Bytes e,unsigned id,size_t size) {return !e.data || (e.size==size && e.data[0]==id && e.data[1]==size-2);}
    static bool suite(const uint8_t *p,unsigned type) {return p[0]==0 && p[1]==15 && p[2]==172 && p[3]==type;}
public:
    // AKM suite types (IEEE 802.11-2020 Table 9-151) this profile performs.
    static bool fastTransition(unsigned akm) {return akm==3 || akm==4 || akm==9;}
private:
    // Returns the selected AKM suite type, 0 when the element is refused.
    static unsigned rsn(Bytes bytes,bool pmf) {
        // One selected CCMP-128 pairwise/group suite and PSK or 802.1X AKM,
        // their FT variants (3 FT-802.1X, 4 FT-PSK) and, with PMF, 5 802.1X-
        // SHA256, 6 PSK-SHA256, 8 SAE and 9 FT-SAE. PMF selects BIP-CMAC-128;
        // other group management ciphers need their own key and packet paths.
        if(bytes.size<18 || u16(bytes.data)!=1 || !suite(bytes.data+2,4) ||
           u16(bytes.data+6)!=1 || !suite(bytes.data+8,4) || u16(bytes.data+12)!=1)return 0;
        const unsigned akm=bytes.data[17];
        if(bytes.data[14] || bytes.data[15]!=15 || bytes.data[16]!=172 ||
           !(akm==1 || akm==2 || akm==3 || akm==4 || (pmf && (akm==5 || akm==6 || akm==8 || akm==9))))return 0;
        size_t pos=18;
        if(pos==bytes.size)return pmf?0:akm;
        // A station may advertise MFPC even when the selected AP does not
        // negotiate PMF. MFPR still requires the protected runtime profile.
        if(bytes.size-pos<2 || (u16(bytes.data+pos)&~(pmf?0x00fdU:0x00bdU)) ||
           (pmf && !(u16(bytes.data+pos)&0x80)))return 0;
        const bool capable=(u16(bytes.data+pos)&0x80)!=0;
        pos+=2;if(pos==bytes.size)return akm;
        if(bytes.size-pos<2)return 0;
        const size_t count=u16(bytes.data+pos);pos+=2;
        if(count>(bytes.size-pos)/16)return 0;pos+=count*16;
        return pos==bytes.size || ((pmf || capable) && bytes.size-pos==4 && suite(bytes.data+pos,6))?akm:0;
    }
public:
    static void basicRates(Bytes rates,uint32_t &cck,uint32_t &ofdm) {
        // Linux mld/link.c: add mandatory response rates below the lowest
        // basic rate in each modulation class, rather than enabling every rate.
        const uint8_t legacy[]={2,4,11,22,12,18,24,36,48,72,96,108};
        unsigned lowCck=4,lowOfdm=8;cck=ofdm=0;
        for(size_t r=0;rates.data && r<rates.size;++r)if(rates.data[r]&128)
            for(unsigned i=0;i<12;++i)if((rates.data[r]&127)==legacy[i]) {
                if(i<4){cck|=1U<<i;if(i<lowCck)lowCck=i;}
                else {ofdm|=1U<<(i-4);if(i-4<lowOfdm)lowOfdm=i-4;}
            }
        for(unsigned i=0;i<lowCck;++i)cck|=1U<<i;
        cck|=1;ofdm|=1;if(lowOfdm>2)ofdm|=1U<<2;if(lowOfdm>4)ofdm|=1U<<4;
    }
    static bool sixGhz(uint32_t f) {return f>=5955 && f<=7115 && (f-5950)%20==5;}
    static bool valid(const BSSupplicantAssociate &request) {
        if(!request.cookie || (request.flags&~BS_SUPPLICANT_ASSOC_REASSOCIATE) || request.reserved2 || !request.ssidLength || request.ssidLength>32 ||
           !request.listenInterval || request.listenInterval>1000 || request.frequency<2412 ||
           (request.frequency>5905 && !sixGhz(request.frequency)) ||
           request.security>BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF || request.ieLength>BS_SUPPLICANT_MAX_ASSOC_IES ||
           (request.bssid[0]&1))return false;
        unsigned any=0;for(unsigned i=0;i<6;++i)any|=request.bssid[i];if(!any)return false;
        unsigned rsnCount=0,akm=0,mde=0,fte=0,rrm=0,operatingClasses=0;
        for(size_t pos=0;pos<request.ieLength;) {
            if(request.ieLength-pos<2)return false;
            const unsigned id=request.ies[pos],length=request.ies[pos+1];pos+=2;
            if(length>request.ieLength-pos)return false;
            // SSID/rates are built from the selected peer. Do not advertise
            // HT/VHT/HE/EHT, WMM, WPA1 or WPS that this profile cannot perform.
            if(id==48) {
                if(++rsnCount>1)return false;
                akm=rsn({request.ies+pos,length},request.security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF);
                if(!akm)return false;
            }
            // RM Enabled Capabilities (wpa_supplicant sme_auth_handle_rrm),
            // Mobility Domain and Fast BSS Transition (802.11r).
            else if(id==70){if(++rrm>1 || length!=5)return false;}
            else if(id==54){if(++mde>1 || length!=3)return false;}
            else if(id==55){if(++fte>1 || length<82)return false;}
            // hostap adds Supported Operating Classes once hw.modes exists.
            // mac80211 preserves it before HT; current class plus a class list.
            else if(id==59){if(++operatingClasses>1 || length<2)return false;}
            else if(id!=127 && id!=244)return false; // Extended capabilities / RSNXE.
            pos+=length;
        }
        // An FT AKM always carries the MDE; the FTE belongs to the
        // reassociation of an FT transition (IEEE 802.11-2020 13.8).
        if(fastTransition(akm)?!mde:(mde || fte))return false;
        if(fte && !(request.flags&BS_SUPPLICANT_ASSOC_REASSOCIATE))return false;
        return request.security?rsnCount==1:rsnCount==0;
    }
    static bool radioMeasurement(const BSSupplicantAssociate &request) {
        for(size_t pos=0;pos+2<=request.ieLength;pos+=2U+request.ies[pos+1])if(request.ies[pos]==70)return true;
        return false;
    }
    void reset(){request_={};length_=offeredCount_=0;elements_=28;active_=txPending_=waiting_=associated_=false;}
    bool active() const {return active_;}
    bool txPending() const {return txPending_;}
    bool associated() const {return associated_;}
    const BSSupplicantAssociate &request() const {return request_;}
    Bytes frame() const {return {frame_,length_};}
    // The request's elements, as upstream receives them in assoc_info.req_ies.
    Bytes elements() const {return {frame_+elements_,length_>elements_?length_-elements_:0};}
    bool reassociation() const {return elements_==34;}
    // ht/vht/wmm: complete HT Capabilities (28), VHT Capabilities (14) and
    // WMM Information (9) elements this station adds, or empty.
    // currentAp: the BSS a REASSOCIATE request names (mac80211 prev_ap_addr).
    Error begin(const BSSupplicantAssociate &request,const BSSupplicantAuth &peer,const uint8_t *address,
                Bytes rates,uint16_t apCapabilities,uint16_t sequence,Bytes ht={nullptr,0},Bytes vht={nullptr,0},Bytes wmm={nullptr,0},
                const uint8_t *currentAp=nullptr,Bytes he={nullptr,0},Bytes eht={nullptr,0},Bytes six={nullptr,0},Bytes regConn={nullptr,0},Bytes ml={nullptr,0}) {
        // A rejected attempt may still await its own TX completion.
        if(active_ || txPending_)return Error::Busy;
        if(!element(ht,45,28) || !element(vht,191,14) || !element(wmm,221,9) || (vht.data && !ht.data))return Error::Invalid;
        // he: a complete HE Capabilities element (255, length, 35) with at most
        // three MCS map pairs and our 4-octet PPE thresholds, only with HT
        // (#673: on 6 GHz without HT or VHT, and then required, with the
        // HE 6 GHz Band Capabilities `six` (255, 3, 59)). regConn: the
        // regulatory connectivity element (255, 2, 137) on any band.
        const bool onSix=sixGhz(request.frequency);
        if(onSix && (ht.data || vht.data || !he.data || !six.data))return Error::Invalid;
        if(six.data && (!onSix || six.size!=5 || six.data[0]!=255 || six.data[1]!=3 || six.data[2]!=59))return Error::Invalid;
        if(regConn.data && (regConn.size!=4 || regConn.data[0]!=255 || regConn.data[1]!=2 || regConn.data[2]!=137))return Error::Invalid;
        if(he.data && ((!ht.data && !onSix) || he.size<3+6+11+4 || he.size>3+6+11+12+4 || he.data[0]!=255 || he.data[1]!=he.size-2 || he.data[2]!=35))
            return Error::Invalid;
        // #671 eht: a complete EHT Capabilities element (255, length, 108):
        // MAC 2, PHY 9 and one to three MCS/NSS triples or the 4-octet
        // 20 MHz-only set, no PPE thresholds; only with HE.
        if(eht.data && (!he.data || eht.size<3+2+9+3 || eht.size>3+2+9+9 || eht.data[0]!=255 || eht.data[1]!=eht.size-2 || eht.data[2]!=108))
            return Error::Invalid;
        if(!valid(request) || !address || !rates.data || !rates.size || rates.size>12 ||
           request.frequency!=peer.frequency || request.ssidLength!=peer.ssidLength ||
           !equal(request.bssid,peer.bssid,6) || !equal(request.ssid,peer.ssid,request.ssidLength) ||
           bool(request.flags&BS_SUPPLICANT_ASSOC_REASSOCIATE)!=bool(currentAp) ||
           (currentAp && equal(currentAp,request.bssid,6)))return Error::Invalid;
        for(size_t i=0;i<rates.size;++i) {
            if(!(rates.data[i]&127))return Error::Invalid;
            for(size_t j=0;j<i;++j)if((rates.data[i]&127)==(rates.data[j]&127))return Error::Invalid;
        }
        const size_t maximum=(currentAp?34U:28U)+2+request.ssidLength+(rates.size>8?4U:2U)+rates.size+request.ieLength+
            ht.size+vht.size+wmm.size+he.size+eht.size+six.size+regConn.size;
        if(maximum>sizeof(frame_) || ml.size>sizeof(frame_)-maximum)return Error::Invalid;
        request_=request;for(unsigned i=0;i<sizeof(frame_);++i)frame_[i]=0;
        for(unsigned i=0;i<rates.size;++i)offered_[i]=rates.data[i];offeredCount_=static_cast<unsigned>(rates.size);
        for(unsigned i=0;i<6;++i){frame_[4+i]=request.bssid[i];frame_[10+i]=address[i];frame_[16+i]=request.bssid[i];}
        put16(frame_+22,sequence);
        // mac80211 ieee80211_add_link_elems: Radio Measurement capability
        // when the SME uses RRM (ASSOC_REQ_USE_RRM, the RM Enabled element).
        const uint16_t capabilities=1|(apCapabilities&(0x20|0x400))|(request.security?0x10:0)|
            (radioMeasurement(request) && (apCapabilities&0x1000)?0x1000:0);
        put16(frame_+24,capabilities);put16(frame_+26,request.listenInterval);
        size_t pos=28;
        if(currentAp){frame_[0]=0x20;for(unsigned i=0;i<6;++i)frame_[pos++]=currentAp[i];}
        elements_=pos;frame_[pos++]=0;frame_[pos++]=request.ssidLength;
        for(unsigned i=0;i<request.ssidLength;++i)frame_[pos++]=request.ssid[i];
        frame_[pos++]=1;frame_[pos++]=static_cast<uint8_t>(rates.size>8?8:rates.size);
        for(unsigned i=0;i<rates.size && i<8;++i)frame_[pos++]=rates.data[i];
        if(rates.size>8){frame_[pos++]=50;frame_[pos++]=static_cast<uint8_t>(rates.size-8);
            for(unsigned i=8;i<rates.size;++i)frame_[pos++]=rates.data[i];}
        // Supplicant elements keep their order; ours go in at the split points.
        size_t ie=0;
        auto copy=[&](bool (*until)(unsigned)) {
            while(ie<request.ieLength && (!until || until(request.ies[ie])) && (until || request.ies[ie]!=221)) {
                const size_t length=2U+request.ies[ie+1];
                for(size_t i=0;i<length;++i)frame_[pos++]=request.ies[ie+i];
                ie+=length;
            }
        };
        auto insert=[&](Bytes e){for(size_t i=0;e.data && i<e.size;++i)frame_[pos++]=e.data[i];};
        // mac80211 ieee80211_add_before_he_elems lists only elements this
        // supplicant never passes (OMN, FCG, FILS), so HE follows VHT; the
        // before-regulatory-connectivity split (DH parameter, known STA
        // identification) is likewise empty, so the HE 6 GHz Band Capabilities
        // and regulatory connectivity element (#673) and EHT (#671) follow HE.
        copy(beforeHt);insert(ht);copy(beforeVht);insert(vht);insert(he);insert(six);insert(regConn);insert(ml);insert(eht);copy(nullptr);insert(wmm);
        while(ie<request.ieLength)frame_[pos++]=request.ies[ie++];
        mlSix_=onSix && ml.size;
        length_=pos;active_=txPending_=waiting_=true;return Error::None;
    }
    bool complete(unsigned count,uint64_t &cookie) {
        if(!txPending_ || count!=1)return false;txPending_=false;cookie=request_.cookie;return true;
    }
    Response response(Bytes frame,uint32_t frequency,const uint8_t *address,void *context,Commit commit, bool (*validate)(void *,const Negotiated &)=nullptr) {
        if(!active_ || !waiting_ || !address || !frame.data || frame.size<24 || frequency!=request_.frequency)return Response::Ignore;
        const auto *p=frame.data;
        // Match ieee80211_input's management flag handling: buffered/retried
        // responses may carry More Data/Power Management. These are not DS,
        // fragmentation, Protected or HT Control header extensions.
        if(p[0]!=(reassociation()?0x30:0x10) || (p[1]&~0x38U) || (u16(p+22)&15) || !equal(p+4,address,6) ||
           !equal(p+10,request_.bssid,6) || !equal(p+16,request_.bssid,6))return Response::Ignore;
        if(frame.size<30 || frame.size>BS_SUPPLICANT_MAX_FRAME)return Response::Malformed;
        const unsigned status=u16(p+26);Negotiated selected={};
        selected.capabilities=u16(p+24);selected.aid=u16(p+28)&0x3fff;
        bool supportedRates=false,extendedRates=false;
        for(size_t pos=30;pos<frame.size;) {
            if(frame.size-pos<2)return Response::Malformed;
            const unsigned id=p[pos],length=p[pos+1];pos+=2;
            if(length>frame.size-pos)return Response::Malformed;
            if(status==0 && (id==1 || id==50)) {
                if(!length || (id==1 && (supportedRates || length>8)) || (id==50 && extendedRates))return Response::Malformed;
                if(id==1)supportedRates=true;else extendedRates=true;
                for(unsigned i=0;i<length;++i) {
                    bool supported=false;for(unsigned j=0;j<offeredCount_;++j)if((p[pos+i]&127)==(offered_[j]&127))supported=true;
                    // IEEE 802.11-2020 9.4.2.3: a BSS membership selector (122 HE
                    // PHY, 123 SAE H2E only, 124 EPD, 125 GLK, 126 VHT PHY, 127 HT PHY)
                    // is encoded as a basic "rate" but is not a rate. Skip it.
                    if((p[pos+i]&128) && (p[pos+i]&127)>=122)continue;
                    if(!supported){if(p[pos+i]&128)return Response::Malformed;continue;}
                    if(selected.rateCount==12)return Response::Malformed;
                    for(unsigned j=0;j<selected.rateCount;++j)if((selected.rates[j]&127)==(p[pos+i]&127))return Response::Malformed;
                    selected.rates[selected.rateCount++]=p[pos+i];
                }
            }
            pos+=length;
        }
        // A rejected request ends this association attempt. Linux mac80211 lets
        // the SME send a new one on the same authentication, e.g. after status 30
        // (temporarily rejected while the AP runs SA Query on a protected
        // association) with a comeback time.
        if(status){waiting_=active_=false;return Response::Rejected;}
        // AID is the low 14 bits. Match net80211's tolerance for APs that
        // omit the reserved high bits; firmware receives only the actual AID.
        if(mlSix_ && !supportedRates && !extendedRates) {
            selected.rateCount=static_cast<uint8_t>(offeredCount_);
            for(unsigned i=0;i<offeredCount_;++i)selected.rates[i]=offered_[i];
            supportedRates=true;
        }
        if(!supportedRates || !selected.rateCount ||
           !selected.aid || selected.aid>2007 || (selected.capabilities&3)!=1 ||
           bool(selected.capabilities&16)!=bool(request_.security))return Response::Malformed;
        selected.elements={p+30,frame.size-30};
        if(validate && !validate(context,selected))return Response::Malformed;
        waiting_=false;
        if(!commit || commit(context,selected)!=Error::None)return Response::FirmwareFailure;
        associated_=true;return Response::Associated;
    }
};
static_assert(offsetof(BSSupplicantAssociate,ies)==80,"association IE ABI");
static_assert(sizeof(BSSupplicantAssociate)==2128,"association request ABI");
}
