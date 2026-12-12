// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "ManagementIntegrity.hpp"
namespace bigsurf {
class SupplicantManagement {
    uint8_t frame_[BS_SUPPLICANT_MAX_TX_FRAME]={};size_t length_=0;
    uint64_t cookie_=0;bool pending_=false;
    static bool equal(const uint8_t *a,const uint8_t *b,size_t length) {
        for(size_t i=0;i<length;++i)if(a[i]!=b[i])return false;return true;
    }
public:
    enum class Rx {Ignore,Drop,Unprotected,Accepted};
    static bool robustAction(unsigned category) {
        // Linux ieee80211_is_robust_mgmt_frame exclusions.
        return category!=4 && category!=7 && category!=11 && category!=15 &&
            category!=20 && category!=21 && category!=22 && category!=127;
    }
    void reset(){for(auto &v:frame_)v=0;length_=cookie_=0;pending_=false;}
    bool pending() const{return pending_;}
    bool protectedFrame() const{return frame_[1]&0x40;}
    Bytes frame() const{return {frame_,length_};}
    // Categories: 8 SA Query (PMF only, request/response), 5 Radio
    // Measurement and 10 WNM (802.11k/v). All three are robust: with PMF
    // negotiated they go out CCMP-protected (protectedKey is the installed
    // pairwise key), without it plain, as mac80211 ieee80211_tx_prepare does.
    Error begin(const BSSupplicantManagement &request,const uint8_t *own,const uint8_t *peer,
                uint32_t frequency,uint16_t sequence,bool pmf,bool protectedKey) {
        if(pending_)return Error::Busy;
        const auto *p=request.frame;
        if(!own || !peer || (pmf && !protectedKey) || !request.cookie || request.cookie<=cookie_ ||
           request.frequency!=frequency || request.length<26 || request.length>BS_SUPPLICANT_MAX_TX_FRAME ||
           p[0]!=0xd0 || p[1] || u16(p+2) || u16(p+22) || !equal(p+4,peer,6) || !equal(p+10,own,6) ||
           !equal(p+16,peer,6))return Error::Invalid;
        if(p[24]==8){if(!pmf || request.length!=28 || p[25]>1)return Error::Invalid;}
        else if(p[24]!=5 && p[24]!=10)return Error::Invalid;
        for(size_t i=0;i<request.length;++i)frame_[i]=p[i];frame_[1]=pmf?0x40:0;
        put16(frame_+22,static_cast<uint16_t>((sequence&0xfff)<<4));
        length_=request.length;cookie_=request.cookie;pending_=true;return Error::None;
    }
    bool complete(unsigned reclaimed,uint64_t &cookie) {
        if(!pending_ || reclaimed!=1)return false;pending_=false;cookie=cookie_;return true;
    }
    // Caller validates the selected channel and excludes frames crossing a key
    // fence. Output is a normal header/body with IV or MMIE removed; protection
    // is reported separately, never inferred from a remaining FC bit.
    static Rx receive(Bytes frame,uint32_t status,bool pmf,const uint8_t *own,const uint8_t *peer,
                      CcmpKeys &keys,IntegrityKeys &integrity,uint8_t *out,size_t capacity,
                      size_t &length,bool &verified) {
        length=0;verified=false;
        if(!frame.data || frame.size<24)return Rx::Ignore;
        const auto *p=frame.data;
        if(p[0]!=0xc0 && p[0]!=0xa0 && p[0]!=0xd0)return Rx::Ignore;
        if(!own || !peer || !out || frame.size>4096 || (status&3)!=3 || (p[1]&~0x78U) || (p[22]&15) ||
           !equal(p+10,peer,6) || !equal(p+16,peer,6) || (!(p[4]&1) && !equal(p+4,own,6)))return Rx::Drop;
        const bool protectedFrame=p[1]&0x40,group=p[4]&1;
        size_t offset=24+(protectedFrame?8:0),end=frame.size;
        if(end<offset+2)return Rx::Drop;
        if(p[0]==0xd0 && !robustAction(p[offset]))return Rx::Ignore;
        // Validate output bounds before either verifier commits its replay
        // counter. A rejected buffer must not consume a valid packet number.
        const bool bip=pmf && !protectedFrame && group && end>=44 && p[end-18]==76 && p[end-17]==16;
        const size_t normalized=24+end-offset-(bip?18:0);
        if(normalized<26 || capacity<normalized)return Rx::Drop;
        Rx result=Rx::Accepted;
        if(protectedFrame) {
            if(!pmf || group || !keys.receiveManagement(frame,status,peer,own))return Rx::Drop;
            verified=true;
        } else if(bip) {
            end=integrity.receive(frame,peer);if(!end)return Rx::Drop;verified=true;
        } else {
            if((status&0x700)!=0)return Rx::Drop;
            if(pmf && keys.managementKey()) {
                if(p[0]==0xd0)return Rx::Drop;
                result=Rx::Unprotected;
            }
        }
        if(end<offset+2 || capacity<24+end-offset)return Rx::Drop;
        length=24+end-offset;
        for(unsigned i=0;i<24;++i)out[i]=p[i];out[1]&=~0x40U;
        for(size_t i=offset;i<end;++i)out[24+i-offset]=p[i];
        return result;
    }
};
static_assert(sizeof(BSSupplicantManagement)==4032,"management TX ABI");
}
