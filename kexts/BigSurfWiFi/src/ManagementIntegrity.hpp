// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "CcmpKeys.hpp"
namespace bigsurf {
// Adapter to the independently verified OpenBSD AES-CMAC already linked into
// the kext. The host test compiles those same AES/CMAC sources, not a substitute.
bool managementCmac(const uint8_t key[16],const Bytes *parts,size_t count,uint8_t digest[16]);

// BIP-CMAC-128 keys for one affiliated station. Linux keeps one receive
// IGTK and separate beacon slots. Retired key tombstones protect their IPNs.
class IntegrityKeys {
    struct Slot {bool used=false,installed=false;uint8_t material[16]={};uint64_t receive=0;} slots_[4];
    bool failed_=false;
    static void erase(void *memory,size_t size) {
        volatile uint8_t *p=static_cast<volatile uint8_t *>(memory);while(size--)*p++=0;
    }
    static bool equal(const uint8_t *a,const uint8_t *b,size_t size) {
        unsigned difference=0;for(size_t i=0;i<size;++i)difference|=a[i]^b[i];return difference==0;
    }
    Error submit(unsigned id,unsigned action,const uint8_t *key,void *context,CcmpKeys::Send send) {
        wire::SecurityKey command={};command.action=action;command.stationMask=stationMask;command.id=id;
        command.flags=id<6?0x6a:0x4a; // mld/key.c sets MFP only for the IGTK.
        if(key)for(unsigned i=0;i<16;++i)command.material[i]=key[i];
        const auto result=send(context,command);erase(&command,sizeof(command));
        if(result!=Error::None)failed_=true;return result;
    }
public:
    uint32_t stationMask=1; // Firmware station of the affiliate that received these keys.
    ~IntegrityKeys(){reset();}
    void reset(){erase(slots_,sizeof(slots_));failed_=false;} // After firmware/DMA stop only.
    void invalidate(){failed_=true;}
    bool faulted() const{return failed_;}
    bool active(unsigned id) const{return !failed_ && id>=4 && id<=7 && slots_[id-4].installed;}
    uint64_t replay(unsigned id) const {return slots_[id-4].receive;}
    bool available() const{return active(4) || active(5);}
    bool matches(unsigned id,const uint8_t *key,size_t length) const {
        return key && length==16 && active(id) && equal(slots_[id-4].material,key,16);
    }
    Error remove(unsigned id,void *context,CcmpKeys::Send send) {
        if(id<4 || id>7 || !send)return Error::Invalid;
        if(failed_)return Error::NotReady;
        auto &slot=slots_[id-4];if(!slot.installed)return Error::None;
        const auto result=submit(id,3,nullptr,context,send);if(result==Error::None)slot.installed=false;return result;
    }
    // Caller holds the gate and surrounds changes with TX drain + RX fence.
    Error install(unsigned id,const uint8_t *key,size_t length,uint64_t ipn,void *context,CcmpKeys::Send send) {
        if(id<4 || id>7 || !key || length!=16 || ipn>CcmpKeys::MaxPn || !send)return Error::Invalid;
        if(failed_)return Error::NotReady;
        auto &slot=slots_[id-4];
        if(slot.used && equal(slot.material,key,16))return slot.installed?Error::None:Error::Invalid;
        // Exactly one firmware IGTK, including rotation from 4 to 5 and back.
        for(unsigned old=id<6?4:id;old<=(id<6?5:id);++old)if(active(old)) {
            const auto result=remove(old,context,send);if(result!=Error::None)return result;
        }
        const auto result=submit(id,1,key,context,send);if(result!=Error::None)return result;
        erase(&slot,sizeof(slot));slot.used=slot.installed=true;slot.receive=ipn;
        for(unsigned i=0;i<16;++i)slot.material[i]=key[i];return Error::None;
    }
    bool receiveBeacon(Bytes frame,uint32_t status) {
        // mld/rx.c relies on firmware replay detection even for beacons filtered
        // before the host sees them. The KDE also supplies the initial IPN.
        if(failed_ || (status&0x700)==0 || (status&0xcc)!=0x4c || frame.size<54)return false;
        const uint8_t *mmie=frame.data+frame.size-18;
        if(mmie[0]!=76 || mmie[1]!=16)return false;
        const unsigned id=u16(mmie+2);if(id<6 || !active(id))return false;
        uint64_t ipn=0;for(unsigned i=0;i<6;++i)ipn|=uint64_t(mmie[4+i])<<(8*i);
        if(ipn<=slots_[id-4].receive)return false;
        slots_[id-4].receive=ipn;return true;
    }
    // Firmware's non-beacon management status is not authentication evidence:
    // Linux passes these to mac80211 for BIP verification. Verify CMAC ourselves
    // and update IPN only after the constant-time MIC comparison succeeds.
    // Returns the authenticated frame length with the trailing MMIE removed.
    size_t receive(Bytes frame,const uint8_t *peer) {
        if(failed_ || !frame.data || !peer || frame.size<44 || frame.size>4096)return 0;
        const auto *p=frame.data;
        if((p[0]!=0xc0 && p[0]!=0xa0 && p[0]!=0xd0) || (p[1]&~0x38U) ||
           !(p[4]&1) || (u16(p+22)&15) || !equal(p+10,peer,6) || !equal(p+16,peer,6))return 0;
        const auto *mmie=p+frame.size-18;
        if(mmie[0]!=76 || mmie[1]!=16)return 0;
        const unsigned id=u16(mmie+2);if(id>5 || !active(id))return 0;
        uint64_t ipn=0;for(unsigned i=0;i<6;++i)ipn|=uint64_t(mmie[4+i])<<(8*i);
        auto &slot=slots_[id-4];if(ipn<=slot.receive)return 0;
        uint8_t aad[20]={p[0],static_cast<uint8_t>(p[1]&~0x38U)},zero[8]={},digest[16]={};
        for(unsigned i=0;i<18;++i)aad[2+i]=p[4+i];
        const Bytes parts[]={{aad,sizeof(aad)},{p+24,frame.size-24-8},{zero,sizeof(zero)}};
        const bool valid=managementCmac(slot.material,parts,3,digest) && equal(digest,mmie+10,8);
        erase(digest,sizeof(digest));if(!valid)return 0;
        slot.receive=ipn;return frame.size-18;
    }
};
}
