// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "CcmpKeys.hpp"
namespace bigsurf {
// One nonaggregated control-port frame in flight. The runtime waits for its
// completion before returning to userspace, preserving EAPOL/key ordering.
class SupplicantEapol {
    uint8_t frame_[4000]={};
    size_t length_=0;
    uint64_t cookie_=0;
    bool pending_=false;
    static bool equal(const uint8_t *a,const uint8_t *b) {
        for(unsigned i=0;i<6;++i)if(a[i]!=b[i])return false;return true;
    }
    static bool unicast(const uint8_t *p) {
        unsigned any=0;for(unsigned i=0;i<6;++i)any|=p[i];return any && !(p[0]&1);
    }
    static bool pae(const uint8_t *p) {
        const uint8_t group[]={1,0x80,0xc2,0,0,3};return equal(p,group);
    }
public:
    static bool payload(Bytes bytes) {
        // Versions and packet types are the supplicant's decision. Bound and
        // trim by the 802.1X length, never by untrusted Ethernet padding.
        return bytes.data && bytes.size>=4 && bytes.size<=BS_SUPPLICANT_MAX_EAPOL &&
            4U+(unsigned(bytes.data[2])<<8)+bytes.data[3]==bytes.size;
    }
    void reset() {for(auto &byte:frame_)byte=0;length_=0;cookie_=0;pending_=false;}
    bool pending() const {return pending_;}
    Bytes frame() const {return {frame_,length_};}
    Error begin(const BSSupplicantEapol &request,const uint8_t *own,const uint8_t *peer,
                uint16_t sequence,bool pairwiseKey) {
        if(pending_)return Error::Busy;
        if(!own || !peer || !unicast(own) || !unicast(peer) || request.noEncrypt>1 ||
           request.reserved[0] || request.reserved[1] || !request.cookie || request.cookie<=cookie_ ||
           (!unicast(request.destination) && !pae(request.destination)) ||
           !payload({request.data,request.length}))return Error::Invalid;
        if(!request.noEncrypt && !pairwiseKey)return Error::NotReady;
        for(auto &byte:frame_)byte=0;
        frame_[0]=8;frame_[1]=request.noEncrypt?1:0x41; // To DS, optional Protected.
        for(unsigned i=0;i<6;++i){frame_[4+i]=peer[i];frame_[10+i]=own[i];frame_[16+i]=request.destination[i];}
        put16(frame_+22,static_cast<uint16_t>((sequence&0xfff)<<4));
        const uint8_t snap[]={0xaa,0xaa,3,0,0,0,0x88,0x8e};
        for(unsigned i=0;i<8;++i)frame_[24+i]=snap[i];
        for(unsigned i=0;i<request.length;++i)frame_[32+i]=request.data[i];
        length_=32+request.length;cookie_=request.cookie;pending_=true;return Error::None;
    }
    bool complete(unsigned reclaimed,uint64_t &cookie) {
        if(!pending_ || reclaimed!=1)return false;
        pending_=false;cookie=cookie_;return true;
    }
    // Production barrier with only scheduling/transport boundaries supplied by
    // the runtime. No mutation after a failed barrier is allowed in this epoch.
    template<class Pump,class Healthy,class Pause>
    Error wait(Pump pump,Healthy healthy,Pause pause,unsigned budget=1000) {
        for(unsigned i=0;i<budget;++i) {
            if(!pump() || !healthy())return Error::NotReady;
            if(!pending_)return Error::None;
            pause();
        }
        return Error::Timeout;
    }
    // Returns an envelope copied into the privileged event queue. Protected
    // frames must pass the same production CCMP key/MIC/PN checks as data.
    static size_t receive(Bytes frame,uint32_t status,const uint8_t *own,const uint8_t *peer,
                          CcmpKeys &keys,uint8_t *output,size_t capacity,bool &encrypted) {
        encrypted=false;
        if(!frame.data || !own || !peer || !output || frame.size<36 || keys.faulted())return 0;
        const auto *p=frame.data;
        if((p[0]!=8 && p[0]!=0x88) || (p[1]&0x87)!=2 || (p[22]&15) ||
           !equal(p+10,peer) || (!equal(p+4,own) && !pae(p+4)) || !unicast(p+16))return 0;
        const unsigned header=p[0]==0x88?26:24;
        if(header==26 && (p[24]&0x80))return 0; // No A-MSDU bypass.
        const bool protectedFrame=p[1]&0x40;
        const unsigned offset=header+(protectedFrame?8:0);
        if(frame.size<offset+12)return 0;
        const uint8_t snap[]={0xaa,0xaa,3,0,0,0,0x88,0x8e};
        for(unsigned i=0;i<8;++i)if(p[offset+i]!=snap[i])return 0;
        const auto *eapol=p+offset+8;
        const size_t length=4U+(unsigned(eapol[2])<<8)+eapol[3];
        if(length>frame.size-offset-8 || !payload({eapol,length}) || capacity<8+length)return 0;
        if(protectedFrame) {
            if(!keys.receive(frame,status,peer,own))return 0;
        } else if((status&0x703)!=3)return 0;
        for(unsigned i=0;i<6;++i)output[i]=p[16+i];output[6]=output[7]=0;
        for(size_t i=0;i<length;++i)output[8+i]=eapol[i];
        encrypted=protectedFrame;return 8+length;
    }
};
static_assert(sizeof(BSSupplicantEapol)==4008,"EAPOL request ABI");
static_assert(sizeof(BSSupplicantEapolRx)==8,"EAPOL receive prefix ABI");
}
