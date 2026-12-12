// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantSecurity.hpp"
namespace bigsurf {
// Single-link data adaptation, independent of the kernel supplicant. Non-QoS
// or QoS (one TID) data; no fragments, native LLC-length frames or
// four-address mode. Duplicate detection runs at RX ingress, before block-ack
// reordering (BlockAck.hpp DuplicateFilter, as Linux iwl_mld_is_dup), so the
// replay check here is the CCMP PN only, applied in delivery order.
class SupplicantData {
public:
    // Why the last frame was refused (registry RX drop counters).
    enum class Drop:uint8_t {None,Header,Port,Address,Protection,Length,Snap,Capacity,Crypto,Amsdu,Count};
    Drop lastDrop=Drop::None;
private:
    static bool same(const uint8_t *a,const uint8_t *b) {
        for(unsigned i=0;i<6;++i)if(a[i]!=b[i])return false;return true;
    }
    static bool snapType(const uint8_t *snap,unsigned &type) {
        type=(unsigned(snap[6])<<8)|snap[7];
        return snap[0]==0xaa && snap[1]==0xaa && snap[2]==3 && !snap[3] && !snap[4] &&
            (!snap[5] || snap[5]==0xf8) && type>=0x600 && type!=0x888e &&
            (snap[5] || (type!=0x80f3 && type!=0x8137));
    }
    // Shared header and port validation. Returns the payload offset (after
    // the 802.11 header and any CCMP header), or 0 to drop. No replay counter
    // moves here: callers validate the payload and output bounds first.
    static unsigned validate(Bytes frame,const uint8_t *own,const uint8_t *peer,
                             const SupplicantSecurity &security,const CcmpKeys &keys,bool amsdu,Drop &why) {
        if(!frame.data || !own || !peer || frame.size<32){why=Drop::Length;return 0;}
        if(!security.authorized(keys)){why=Drop::Port;return 0;}
        const auto *p=frame.data;
        if((p[0]!=8 && p[0]!=0x88) || (p[1]&0x87)!=2 || (p[22]&15)){why=Drop::Header;return 0;}
        if(!same(p+10,peer) || (!(p[4]&1) && !same(p+4,own)) || (p[16]&1)){why=Drop::Address;return 0;}
        if(!amsdu){unsigned source=0;for(unsigned i=0;i<6;++i)source|=p[16+i];if(!source){why=Drop::Address;return 0;}}
        const unsigned header=p[0]==0x88?26:24;
        if((header==26 && bool(p[24]&0x80))!=amsdu){why=Drop::Amsdu;return 0;}
        const bool protectedFrame=p[1]&0x40;
        if(protectedFrame!=security.secured()){why=Drop::Protection;return 0;}
        const unsigned offset=header+(protectedFrame?8:0);
        if(frame.size<offset+8 || frame.size>4000){why=Drop::Length;return 0;}
        return offset;
    }
    // Firmware decryption status and the CCMP PN, committed last.
    static bool verified(Bytes frame,uint32_t status,const uint8_t *own,const uint8_t *peer,CcmpKeys &keys,bool samePn,bool amsdu) {
        if(frame.data[1]&0x40)return keys.receive(frame,status,peer,own,samePn,amsdu);
        return (status&0x703)==3;
    }
public:
    void reset() {}
    // tid < 0: non-QoS data (sequence from the shared non-QoS space); else a
    // QoS Data frame on that TID with normal ack policy and no A-MSDU
    // (mac80211 ieee80211_set_qos_hdr). The caller owns the per-TID sequence.
    static size_t transmit(Bytes ethernet,const uint8_t *own,const uint8_t *peer,uint16_t sequence,
                           const SupplicantSecurity &security,const CcmpKeys &keys,uint8_t *output,size_t capacity,int tid=-1) {
        const size_t header=tid>=0?26:24;
        if(!ethernet.data || !own || !peer || !output || !security.authorized(keys) || tid>7 ||
           ethernet.size<14 || ethernet.size+header-6>4000 || capacity<ethernet.size+header-6 || !same(ethernet.data+6,own))return 0;
        const auto *p=ethernet.data;const unsigned type=(unsigned(p[12])<<8)|p[13];
        if(type<0x600 || type==0x888e)return 0; // EAPOL belongs exclusively to private IPC.
        for(unsigned i=0;i<header+8;++i)output[i]=0;
        output[0]=tid>=0?0x88:8;output[1]=security.secured()?0x41:1;
        for(unsigned i=0;i<6;++i){output[4+i]=peer[i];output[10+i]=own[i];output[16+i]=p[i];}
        put16(output+22,static_cast<uint16_t>((sequence&0xfff)<<4));
        if(tid>=0)output[24]=static_cast<uint8_t>(tid);
        auto *snap=output+header;
        snap[0]=snap[1]=0xaa;snap[2]=3;
        if(type==0x80f3 || type==0x8137)snap[5]=0xf8; // bridge-tunnel SNAP exceptions.
        snap[6]=p[12];snap[7]=p[13];
        for(size_t i=14;i<ethernet.size;++i)output[header+8+i-14]=p[i];
        return ethernet.size+header-6;
    }
    // One MSDU: a plain MPDU, or one hardware de-aggregated A-MSDU subframe
    // whose A-MSDU Present bit the caller already cleared (Linux mvm
    // rxmq.c:2351-2361). samePn: a later subframe of the same A-MSDU, which
    // may repeat the PN (RX_FLAG_ALLOW_SAME_PN).
    size_t receive(Bytes frame,uint32_t status,const uint8_t *own,const uint8_t *peer,
                   const SupplicantSecurity &security,CcmpKeys &keys,uint8_t *output,size_t capacity,bool samePn=false) {
        lastDrop=Drop::None;
        if(!output){lastDrop=Drop::Capacity;return 0;}
        const unsigned offset=validate(frame,own,peer,security,keys,false,lastDrop);
        if(!offset)return 0;
        const auto *p=frame.data;const auto *snap=p+offset;unsigned type=0;
        if(!snapType(snap,type)){lastDrop=Drop::Snap;return 0;}
        const size_t length=frame.size-offset-8+14;if(capacity<length){lastDrop=Drop::Capacity;return 0;}
        if(!verified(frame,status,own,peer,keys,samePn,false)){lastDrop=Drop::Crypto;return 0;}
        for(unsigned i=0;i<6;++i){output[i]=p[4+i];output[6+i]=p[16+i];}
        output[12]=snap[6];output[13]=snap[7];
        for(size_t i=0;i<length-14;++i)output[14+i]=snap[8+i];
        return length;
    }
    // A complete A-MSDU the hardware did not de-aggregate (A-MSDU Present
    // set, no descriptor A-MSDU flag): mac80211 ieee80211_amsdu_to_8023s.
    // Subframes are DA(6) SA(6) length(2, big endian) + MSDU, padded to 4
    // bytes except the last. Only unicast A-MSDUs whose every subframe is
    // addressed to us are accepted, which also rejects a plain MPDU with a
    // forged A-MSDU bit (its LLC header can never equal our address). emit
    // receives each Ethernet frame. Returns the number emitted.
    template<class Emit>
    unsigned receiveAmsdu(Bytes frame,uint32_t status,const uint8_t *own,const uint8_t *peer,
                          const SupplicantSecurity &security,CcmpKeys &keys,uint8_t *output,size_t capacity,Emit &&emit) {
        lastDrop=Drop::Amsdu;
        if(!output || !frame.data || frame.size<24 || (frame.data[4]&1))return 0;
        const unsigned offset=validate(frame,own,peer,security,keys,true,lastDrop);
        if(!offset)return 0;
        lastDrop=Drop::Amsdu;
        // First pass: the whole A-MSDU must parse before its PN is committed.
        for(int pass=0;pass<2;++pass) {
            if(pass && !verified(frame,status,own,peer,keys,false,true)){lastDrop=Drop::Crypto;return 0;}
            unsigned count=0;
            for(size_t pos=offset;pos<frame.size;) {
                if(frame.size-pos<14)return count;
                const auto *s=frame.data+pos;const size_t msdu=(size_t(s[12])<<8)|s[13];
                unsigned type=0;
                if(msdu<8 || msdu>frame.size-pos-14 || !same(s,own) || (s[6]&1) || !snapType(s+14,type) ||
                   capacity<msdu-8+14)return count;
                if(pass) {
                    const size_t length=msdu-8+14;
                    for(unsigned i=0;i<12;++i)output[i]=s[i];
                    output[12]=s[20];output[13]=s[21];
                    for(size_t i=0;i<length-14;++i)output[14+i]=s[22+i];
                    emit(Bytes{output,length});++count;
                }
                pos+=14+msdu;
                if(pos<frame.size)pos=(pos-offset+3)/4*4+offset;
            }
            if(pass){lastDrop=Drop::None;return count;}
        }
        return 0;
    }
};
}
