// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "Protocol.hpp"
namespace bigsurf {
enum class BeaconLoss {Malformed,Unrelated,Connected,LowSignal,Lost};
// iwl_mld_handle_missed_beacon_notif applies the long threshold to the
// reporting firmware link first. Recent data keeps that connection alive.
inline BeaconLoss missedBeacons(Bytes bytes,uint32_t link) {
    if(!bytes.data || bytes.size<20)return BeaconLoss::Malformed;
    if(u32(bytes.data)!=link)return BeaconLoss::Unrelated;
    const auto sinceRx=u32(bytes.data+4),consecutive=u32(bytes.data+8);
    if(consecutive>=19)return sinceRx>=6?BeaconLoss::Lost:BeaconLoss::Connected;
    return sinceRx>8?BeaconLoss::LowSignal:BeaconLoss::Connected;
}
// Current negotiated profile has no PMF. Accept only complete, plaintext,
// unfragmented management frames from the selected AP on its selected channel.
// Protected management frames require the future IGTK/PTK verification path.
inline bool peerDisconnect(Bytes frame,uint32_t frequency,uint32_t selectedFrequency,
                           const uint8_t *own,const uint8_t *peer,BSSupplicantDisconnected &out) {
    if(!frame.data || frame.size<26 || frame.size>BS_SUPPLICANT_MAX_FRAME ||
       !own || !peer || frequency!=selectedFrequency ||
       (frame.data[0]!=0xc0 && frame.data[0]!=0xa0) || (frame.data[1]&~0x38U) ||
       (u16(frame.data+22)&15) || !u16(frame.data+24))return false;
    bool broadcast=true,ours=true;
    for(unsigned i=0;i<6;++i) {
        if(frame.data[4+i]!=255)broadcast=false;
        if(frame.data[4+i]!=own[i])ours=false;
        if(frame.data[10+i]!=peer[i] || frame.data[16+i]!=peer[i])return false;
    }
    if(!broadcast && !ours)return false;
    // Any trailing information elements must be complete.
    for(size_t pos=26;pos<frame.size;) {
        if(frame.size-pos<2 || frame.data[pos+1]>frame.size-pos-2)return false;
        pos+=2+frame.data[pos+1];
    }
    out={};out.reason=u16(frame.data+24);out.source=frame.data[0]==0xc0?0:1;
    for(unsigned i=0;i<6;++i)out.peer[i]=peer[i];return true;
}
// Local deauthentication for the currently supported non-PMF profile. The
// runtime closes the port, waits for submitted traffic, sends this frame when
// a protected firmware session/association exists, then stops the radio epoch.
class SupplicantDisconnect {
    uint8_t frame_[26]={};bool pending_=false;
public:
    static bool valid(const BSSupplicantDeauthenticate &request) {
        unsigned any=0;for(auto v:request.peer)any|=v;
        return any && !(request.peer[0]&1) && request.reason && request.reason<=65535 &&
            !(request.flags&~BS_SUPPLICANT_DEAUTH_ROAM) && !request.reserved2[0] && !request.reserved2[1];
    }
    bool begin(const BSSupplicantDeauthenticate &request,const uint8_t *own,const uint8_t *peer,uint16_t sequence,bool protectedFrame=false) {
        if(!valid(request) || !own || !peer || pending_)return false;
        for(unsigned i=0;i<6;++i)if(request.peer[i]!=peer[i])return false;
        for(auto &v:frame_)v=0;
        frame_[0]=0xc0;frame_[1]=protectedFrame?0x40:0;for(unsigned i=0;i<6;++i){frame_[4+i]=peer[i];frame_[10+i]=own[i];frame_[16+i]=peer[i];}
        put16(frame_+22,static_cast<uint16_t>((sequence&0xfff)<<4));put16(frame_+24,static_cast<uint16_t>(request.reason));
        pending_=true;return true;
    }
    Bytes frame() const {return {frame_,sizeof(frame_)};}
    bool pending() const {return pending_;}
    bool complete(unsigned reclaimed) {if(!pending_ || reclaimed!=1)return false;pending_=false;return true;}
    void reset() {pending_=false;for(auto &v:frame_)v=0;}
};
static_assert(sizeof(BSSupplicantDeauthenticate)==32,"deauthentication ABI");
static_assert(sizeof(BSSupplicantDisconnected)==24,"peer disconnect event ABI");
}
