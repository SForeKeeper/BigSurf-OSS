// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantSecurity.hpp"

namespace bigsurf {
// mac80211/key.c keeps inactive links' group keys in software. An IEEE link
// ID can survive without a firmware station ID; using it as a station bit
// would install another affiliate's key into the association link.
class MlRsnKeys {
    struct Staged {uint64_t pn,replay[16];uint8_t material[16];bool used,present;};
    bool beaconProtection_=false;
    Staged staged_[BS_ML_LINKS][8]={};
public:
    struct Owners {
        uint32_t ptkGeneration,ptkStationMask;
        struct Link {uint32_t generation[3];uint32_t indices,stationMask;} link[BS_ML_LINKS];
    } owners={};
    ~MlRsnKeys(){reset();}
    void reset() {
        volatile uint8_t *bytes=reinterpret_cast<volatile uint8_t *>(staged_);
        for(size_t i=0;i<sizeof(staged_);++i)bytes[i]=0;
        owners={};beaconProtection_=false;
    }
    // Preserve each key's replay floor across removal. A protected setup
    // must confirm the material again before it can own a station.
    void removeSetup(unsigned id) {
        for(auto &slot:staged_[id])slot.present=false;
        owners.link[id].indices=owners.link[id].stationMask=0;
    }
    // Only a staged owner can supply the initial replay floor for a future
    // firmware upload. Do not expose these bytes through the control ABI.
    const uint8_t *staged(unsigned id,unsigned index,uint64_t &pn) const {
        if(id>=BS_ML_LINKS || index>=8 || owners.link[id].stationMask || !staged_[id][index].present)return nullptr;
        pn=staged_[id][index].pn;return staged_[id][index].material;
    }
    // Switching off a link removes its firmware group keys. Preserve the
    // last delivered PN of each TID and each integrity key under the IEEE
    // ID, even when another affiliate later reuses this station number.
    Error switchGroupKeys(unsigned id,CcmpKeys::Bank &ptk,CcmpKeys::Bank &gtk,IntegrityKeys &integrity,
                          bool enable,void *context,CcmpKeys::Send send) {
        CcmpKeys view(ptk,gtk);
        for(unsigned i=0;i<8;++i) {
            auto &s=staged_[id][i];
            Error result=Error::None;
            if(enable && s.present) {
                if(i<4){
                    result=view.install(i,true,s.material,16,s.pn,0,context,send);
                    if(result==Error::None)for(unsigned t=0;t<16;++t)gtk.slots[i].receive[t]=s.replay[t];
                } else result=integrity.install(i,s.material,16,s.pn,context,send);
            } else if(!enable && i<4 && view.active(i,true)) {
                for(unsigned t=0;t<16;++t)s.replay[t]=gtk.slots[i].receive[t];
                result=view.remove(i,true,context,send);
            } else if(!enable && i>=4 && integrity.active(i)) {
                s.pn=integrity.replay(i);
                result=integrity.remove(i,context,send);
            }
            if(result!=Error::None){view.invalidate();return result;}
        }
        owners.link[id].stationMask=enable?gtk.stationMask:0;
        if(!enable){gtk.reset();integrity.reset();}
        return Error::None;
    }
    bool beaconProtection() const{return beaconProtection_;}
    bool ready(uint16_t accepted) const {
        if(!accepted || !owners.ptkStationMask)return false;
        for(unsigned id=0;id<BS_ML_LINKS;++id)if(accepted&(1U<<id)){
            const auto bits=owners.link[id].indices;
            if(!(bits&15) || !(bits&0x30) || (beaconProtection_ && !(bits&0xc0)))return false;
        }
        return true;
    }
    Error change(const BSMlKey &request,uint16_t accepted,unsigned assoc,
                 SupplicantSecurity &security,CcmpKeys &keys,IntegrityKeys &integrity,
                 void *context,CcmpKeys::Send send,SupplicantSecurity::Boundary before,SupplicantSecurity::Boundary after,
                 CcmpKeys::Bank *activeGroups=nullptr,IntegrityKeys *activeIntegrity=nullptr,CcmpKeys::Bank *ptk=nullptr,bool restoring=false) {
        const auto &key=request.key;
        if(request.reserved || !SupplicantSecurity::valid(key,true))return Error::Invalid;
        if(!security.managementProtected() || keys.faulted() || assoc>=BS_ML_LINKS || !(accepted&(1U<<assoc)))return Error::NotReady;
        const int id=request.linkId;
        if(key.group?(id<0 || id>=static_cast<int>(BS_ML_LINKS) || !(accepted&(1U<<id))):id!=-1)return Error::Invalid;
        const unsigned index=key.index;
        if(!key.group || static_cast<unsigned>(id)==assoc){
            const bool present=index>=4?integrity.active(index):keys.active(index,key.group);
            const bool same=index>=4?integrity.matches(index,key.material,16):keys.matches(index,key.group,key.material,16);
            const auto result=security.key(key,keys,context,send,before,after,true);
            if(result!=Error::None)return result;
            if(key.action?same:!present)return Error::None;
            if(!key.group){
                owners.ptkStationMask=key.action?keys.stationMask(false):0;
                if(key.action)++owners.ptkGeneration;
                return Error::None;
            }
        }
        auto &slot=staged_[id][index];
        if(key.action) {
            unsigned difference=0;
            for(unsigned i=0;i<16;++i)difference|=slot.material[i]^key.material[i];
            if(slot.used && !difference) {
                if(slot.present)return Error::None;
                if(!restoring)return Error::Invalid;
                for(auto &floor:slot.replay)if(floor<key.receivePn)floor=key.receivePn;
                if(slot.pn<key.receivePn)slot.pn=key.receivePn;
                if(index==4 || index==5) {
                    staged_[id][index^1].present=false;owners.link[id].indices&=~0x30U;
                }
                slot.present=true;owners.link[id].indices|=1U<<index;
                ++owners.link[id].generation[index<4?0:index<6?1:2];
                return Error::None;
            }
        } else if(!slot.present)return Error::None;
        if(activeGroups) {
            // The private security context supplies this affiliate's BIP
            // bank. The global PTK bank and the RX/TX fence are shared.
            CcmpKeys view(*ptk,*activeGroups);
            SupplicantSecurity scoped;
            scoped.associate(key.peer,true,activeIntegrity);
            const auto result=scoped.key(key,view,context,send,before,after,true);
            if(result!=Error::None)return result;
        }
        if(key.action) {
            if(index==4 || index==5)staged_[id][index^1].present=false;
            for(unsigned i=0;i<16;++i)slot.material[i]=key.material[i];
            for(auto &value:slot.replay)value=key.receivePn;
            slot.pn=key.receivePn;slot.used=slot.present=true;
        } else slot.present=false;
        auto &owner=owners.link[id];
        if(key.action){
            // hostap wpa_auth_ml_group_kdes uses one beacon-protection
            // policy across all accepted links. Retain it through rotation.
            if(index>=6)beaconProtection_=true;
            if(index==4 || index==5)owner.indices&=~0x30U;
            owner.indices|=1U<<index;
            ++owner.generation[index<4?0:index<6?1:2];
        } else owner.indices&=~(1U<<index);
        if(activeGroups)owner.stationMask=owner.indices?activeGroups->stationMask:0;
        else if(static_cast<unsigned>(id)==assoc)owner.stationMask=owner.indices?keys.stationMask(true):0;
        return Error::None;
    }
};
}
