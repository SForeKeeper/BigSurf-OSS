// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "Protocol.hpp"
namespace bigsurf {
// Production authentication exchange state, serialized by the controller gate.
// One device-owned management frame at a time. Userspace retains a bounded
// queue and waits for its cookie's actual TX completion before sending another.
class SupplicantAuth {
    BSSupplicantAuth request_={};
    uint64_t lastCookie_=0;
    uint16_t sequence_=0;
    bool selected_=false,ready_=false,pending_=false,transmitted_=false;
    static bool same(const uint8_t *a,const uint8_t *b,size_t length) {
        for(size_t i=0;i<length;++i)if(a[i]!=b[i])return false;return true;
    }
public:
    // #673 a 6 GHz channel centre (5955 + 20 n up to 7115 MHz) as SupplicantScan::sixGhzFrequency.
    static bool sixGhz(uint32_t f) {return f>=5955 && f<=7115 && (f-5950)%20==5;}
    static bool valid(const BSSupplicantAuth &request,const uint8_t *address) {
        if(!address || !request.cookie || request.reserved || request.ssidLength>32 ||
           !request.ssidLength || request.frequency<2412 || (request.frequency>5905 && !sixGhz(request.frequency)) ||
           request.length<30 || request.length>BS_SUPPLICANT_MAX_TX_FRAME || (request.bssid[0]&1))return false;
        unsigned any=0;for(unsigned i=0;i<6;++i)any|=request.bssid[i];if(!any)return false;
        const auto *frame=request.frame;
        if(frame[0]!=0xb0 || frame[1] || u16(frame+2) || u16(frame+22) ||
           !same(frame+4,request.bssid,6) || !same(frame+10,address,6) || !same(frame+16,request.bssid,6))return false;
        const unsigned algorithm=u16(frame+24),transaction=u16(frame+26),status=u16(frame+28);
        // Open System and FT (802.11r over the air) send one request each;
        // the FT elements (MDE, FTE, RSNE with PMKR0Name) are upstream's.
        if(algorithm==0 || algorithm==2)return transaction==1 && status==0;
        // SAE contents, including H2E/PK status and anti-clogging token, belong
        // to the vetted userspace supplicant. Never implement SAE in the kernel.
        return algorithm==3 && (transaction==1 || transaction==2);
    }
    void reset() {request_={};lastCookie_=0;sequence_=0;selected_=ready_=pending_=transmitted_=false;}
    bool selected() const {return selected_;}
    bool pending() const {return pending_;}
    bool transmitted() const {return transmitted_;}
    bool ready() const {return ready_;}
    const BSSupplicantAuth &request() const {return request_;}
    Error stage(const BSSupplicantAuth &request,const uint8_t *address) {
        if(!valid(request,address) || request.cookie<=lastCookie_)return Error::Invalid;
        if(pending_)return Error::Busy;
        if(selected_ && (request.frequency!=request_.frequency ||
           !same(request.bssid,request_.bssid,6) || request.ssidLength!=request_.ssidLength ||
           !same(request.ssid,request_.ssid,request.ssidLength)))return Error::Busy;
        request_=request;lastCookie_=request.cookie;selected_=pending_=true;transmitted_=false;
        return Error::None;
    }
    void protectedSessionStarted() {ready_=true;}
    Error reserveManagement(uint64_t cookie,uint16_t &sequence) {
        if(!selected_ || !ready_)return Error::NotReady;
        if(pending_)return Error::Busy;
        if(!cookie || cookie<=lastCookie_)return Error::Invalid;
        lastCookie_=cookie;sequence=static_cast<uint16_t>((sequence_++&0xfff)<<4);return Error::None;
    }
    Bytes transmitFrame() {
        if(!ready_ || !pending_ || transmitted_)return {};
        put16(request_.frame+22,static_cast<uint16_t>((sequence_++&0xfff)<<4));
        transmitted_=true;return {request_.frame,request_.length};
    }
    bool complete(unsigned reclaimed,uint64_t &cookie) {
        if(!pending_ || !transmitted_ || reclaimed!=1)return false;
        cookie=request_.cookie;pending_=transmitted_=false;return true;
    }
    bool accepts(Bytes frame,uint32_t frequency,const uint8_t *address) const {
        if(!selected_ || !ready_ || !frame.data || !address || frame.size<30 ||
           frame.size>BS_SUPPLICANT_MAX_FRAME || frequency!=request_.frequency)return false;
        const auto *p=frame.data;
        // itlwm/OpenBSD ieee80211_input: Retry, Power Management and More
        // Data do not change a management header's layout. Keep rejecting DS,
        // fragmentation, Protected and Order until their paths are supported.
        if(p[0]!=0xb0 || (p[1]&~0x38U) || (u16(p+22)&15) ||
           !same(p+4,address,6) || !same(p+10,request_.bssid,6) || !same(p+16,request_.bssid,6) ||
           u16(p+24)!=u16(request_.frame+24))return false;
        return u16(p+24)==0 || u16(p+24)==2?u16(p+26)==2:(u16(p+26)==1 || u16(p+26)==2);
    }
};
static_assert(offsetof(BSSupplicantAuth,frame)==72,"auth request frame ABI");
static_assert(sizeof(BSSupplicantAuth)==4072,"auth request ABI");
}
