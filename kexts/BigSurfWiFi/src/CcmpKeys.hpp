// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Wire.hpp"
namespace bigsurf {
// Station-mode CCMP-128 only. The caller serializes operations on the workloop.
// This is also the key owner for the userspace handshake adapter; it does
// not contain a supplicant or a software encryption fallback.
class CcmpKeys {
public:
    using Send = Error (*)(void *, const wire::SecurityKey &);
    static constexpr uint64_t MaxPn = 0xffffffffffffULL;
private:
    struct Slot {
        bool used=false,installed=false,mfp=false;
        uint8_t material[16]={};
        uint64_t receive[17]={}; // QoS/non-QoS data 0..15; robust management 16.
    };
public:
    // A bank lives with its MLD (PTK) or affiliate (GTK). Destroying a view
    // for one link must not erase a surviving link's pairwise replay window.
    struct Bank {
        Slot slots[4];
        uint32_t stationMask=1;
        bool failed=false;
        void reset() {erase(slots,sizeof(slots));failed=false;}
        ~Bank() {reset();}
    };
private:
    Bank &pairwise,&groups;
    Bank &bank(bool group) {return group?groups:pairwise;}
    const Bank &bank(bool group) const {return group?groups:pairwise;}
    static void erase(void *p,size_t n) {
        volatile uint8_t *bytes=static_cast<volatile uint8_t *>(p);
        while(n--)*bytes++=0;
    }
    static bool equal(const uint8_t *a,const uint8_t *b) {
        unsigned difference=0;for(unsigned i=0;i<16;++i)difference|=a[i]^b[i];
        return difference==0;
    }
    static uint32_t flags(bool group,bool mfp=false) {return 2U|(group?0x48U:0U)|(mfp?0x20U:0U);}
    Error submit(void *context,Send send,wire::SecurityKey &command) {
        const auto result=send(context,command);erase(&command,sizeof(command));
        // A failed/ambiguous firmware transaction cannot leave the port usable.
        if(result!=Error::None)invalidate();
        return result;
    }
public:
    CcmpKeys(Bank &ptk,Bank &gtk):pairwise(ptk),groups(gtk) {}
    void reset() {pairwise.reset();groups.reset();} // After firmware stop or complete peer teardown.
    bool faulted() const {return pairwise.failed;}
    void invalidate() {pairwise.failed=true;}
    bool active(unsigned id,bool group) const {
        return !faulted() && id<4 && bank(group).slots[id].installed;
    }
    bool matches(unsigned id,bool group,const uint8_t *key,size_t length) const {
        return key && length==16 && active(id,group) && equal(bank(group).slots[id].material,key);
    }
    uint32_t stationMask(bool group) const{return bank(group).stationMask;}
    bool managementKey() const{return active(0,false) && pairwise.slots[0].mfp;}
    Error install(unsigned id,bool group,const uint8_t *key,size_t length,
                  uint64_t receivePn,uint64_t transmitPn,void *context,Send send,bool mfp=false) {
        if(id>=4 || !key || length!=16 || receivePn>MaxPn || transmitPn>=MaxPn || !send || (mfp && (group || id)))
            return Error::Invalid;
        if(faulted())return Error::NotReady;
        auto &slot=bank(group).slots[id];
        if(slot.used && equal(slot.material,key)) {
            // Never reset firmware TX PN or host replay counters on retransmitted
            // key installation. A removed key cannot be resurrected in this epoch.
            return slot.installed && slot.mfp==mfp?Error::None:Error::Invalid;
        }
        if(slot.installed)return Error::Busy; // Caller must drain TX, then remove.
        wire::SecurityKey command={};command.action=1;command.stationMask=bank(group).stationMask;
        command.id=id;command.flags=flags(group,mfp);command.txPn=transmitPn;
        // Linux leaves rx_seq zero; replay is validated by the host, per TID.
        for(unsigned i=0;i<16;++i)command.material[i]=key[i];
        const auto result=submit(context,send,command);
        if(result!=Error::None)return result;
        erase(&slot,sizeof(slot));slot.used=slot.installed=true;slot.mfp=mfp;
        for(unsigned i=0;i<16;++i)slot.material[i]=key[i];
        for(auto &counter:slot.receive)counter=receivePn;
        return Error::None;
    }
    Error remove(unsigned id,bool group,void *context,Send send) {
        if(id>=4 || !send)return Error::Invalid;
        if(faulted())return Error::NotReady;
        auto &slot=bank(group).slots[id];if(!slot.installed)return Error::None;
        wire::SecurityKey command={};command.action=3;command.stationMask=bank(group).stationMask;
        command.id=id;command.flags=flags(group,slot.mfp);
        const auto result=submit(context,send,command);
        if(result==Error::None)slot.installed=false;
        return result;
    }
    // Called after address/BSSID validation, before giving plaintext to the
    // network stack, in delivery order (after block-ack reordering, as
    // mac80211 checks the PN after the driver's reorder buffer). No fragmented
    // CCMP. c107 leaves the IV and strips the MIC (Linux mld/rx.c).
    // samePn: a later subframe of one hardware de-aggregated A-MSDU may
    // repeat the PN (mld/rx.c:1687-1690 RX_FLAG_ALLOW_SAME_PN). amsdu: the
    // frame is a whole A-MSDU parsed in software; otherwise A-MSDU Present
    // must be clear.
    bool receive(Bytes frame,uint32_t status,const uint8_t *bssid,const uint8_t *address,bool samePn=false,bool amsdu=false) {
        if(faulted() || !frame.data || !bssid || !address || frame.size<32)return false;
        const auto *p=frame.data;
        if((p[0]!=0x08 && p[0]!=0x88) || (p[1]&0xc7)!=0x42 || (p[22]&15))return false;
        // From-DS, no More Fragments/Order, protected data, expected transmitter.
        for(unsigned i=0;i<6;++i)if(p[10+i]!=bssid[i])return false;
        const bool group=p[4]&1;
        if(!group)for(unsigned i=0;i<6;++i)if(p[4+i]!=address[i])return false;
        const unsigned header=p[0]==0x88?26:24;
        if(frame.size<header+8 || (header==26 && bool(p[24]&0x80)!=amsdu) || (amsdu && header!=26))return false;
        // Unlike older iwx firmware, MLD uses CCM + MIC_OK, not DEC_DONE.
        if((status&0x743)!=0x243)return false;
        const auto *iv=p+header;
        if(iv[2] || (iv[3]&0x3f)!=0x20)return false;
        const unsigned id=iv[3]>>6,tid=header==26?p[24]&15:0;
        if(!active(id,group))return false;
        const uint64_t pn=uint64_t(iv[0])|(uint64_t(iv[1])<<8)|(uint64_t(iv[4])<<16)|
            (uint64_t(iv[5])<<24)|(uint64_t(iv[6])<<32)|(uint64_t(iv[7])<<40);
        auto &previous=bank(group).slots[id].receive[tid];
        if(pn<previous || (pn==previous && !samePn))return false;
        previous=pn;return true;
    }
    // Firmware verifies CCMP MIC and leaves the IV on unicast management.
    // Linux mac80211 gives robust management its own replay index, 16.
    bool receiveManagement(Bytes frame,uint32_t status,const uint8_t *peer,const uint8_t *own) {
        if(!managementKey() || !frame.data || !peer || !own || frame.size<34)return false;
        const auto *p=frame.data;
        if((p[0]!=0xc0 && p[0]!=0xa0 && p[0]!=0xd0) || (p[1]&~0x38U)!=0x40 || (p[22]&15) ||
           (status&0x7c3)!=0x243)return false;
        for(unsigned i=0;i<6;++i)if(p[4+i]!=own[i] || p[10+i]!=peer[i] || p[16+i]!=peer[i])return false;
        const auto *iv=p+24;if(iv[2] || iv[3]!=0x20)return false;
        const uint64_t pn=uint64_t(iv[0])|(uint64_t(iv[1])<<8)|(uint64_t(iv[4])<<16)|
            (uint64_t(iv[5])<<24)|(uint64_t(iv[6])<<32)|(uint64_t(iv[7])<<40);
        if(pn<=pairwise.slots[0].receive[16])return false;
        pairwise.slots[0].receive[16]=pn;return true;
    }
};
}
