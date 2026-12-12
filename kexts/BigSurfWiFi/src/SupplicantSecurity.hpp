// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "CcmpKeys.hpp"
#include "ManagementIntegrity.hpp"
namespace bigsurf {
// Firmware-independent authorization owner. The caller holds the controller
// gate and supplies real TX-drain/RX-fence boundaries for key mutations.
class SupplicantSecurity {
    uint8_t peer_[6]={};
    bool associated_=false,secured_=false,granted_=false,changing_=false,mlReady_=true;
    IntegrityKeys *integrity_=nullptr;
public:
    using Boundary=Error (*)(void *);
    void reset() {for(auto &v:peer_)v=0;associated_=secured_=granted_=changing_=false;integrity_=nullptr;mlReady_=true;}
    void associate(const uint8_t *peer,bool secured,IntegrityKeys *integrity=nullptr) {
        reset();for(unsigned i=0;i<6;++i)peer_[i]=peer[i];associated_=true;secured_=secured;
        if(secured)integrity_=integrity;
    }
    void mlKeysReady(bool ready){mlReady_=ready;}
    bool secured() const {return secured_;}
    bool managementProtected() const {return integrity_!=nullptr;}
    bool authorized(const CcmpKeys &keys) const {
        if(!mlReady_ || !associated_ || !granted_ || changing_ || keys.faulted())return false;
        if(!secured_)return true;
        if(!keys.active(0,false))return false;
        if(integrity_ && (!integrity_->available() || !keys.managementKey()))return false;
        for(unsigned i=0;i<4;++i)if(keys.active(i,true))return true;
        return false;
    }
    Error port(unsigned authorized,const CcmpKeys &) {
        if(authorized>1)return Error::Invalid;
        if(!authorized){granted_=false;return Error::None;}
        // Upstream authorizes early with a cached PMKSA (SAE): its EAPOL state
        // machine reports the port authorized at association, before the
        // 4-way handshake (wpas_glue.c eapol_sm cb). Linux mac80211 records
        // that and still sends nothing without keys. Keep the intent;
        // authorized() opens data only once every required key is installed.
        if(!associated_)return Error::NotReady;
        granted_=true;return Error::None;
    }
    static bool valid(const BSSupplicantKey &request,bool scoped=false) {
        if(request.action>1 || request.group>1 || request.index>(scoped?7:5) || (!request.group && request.index) ||
           request.reserved || request.reserved2[0] || request.reserved2[1] || request.receivePn>CcmpKeys::MaxPn)return false;
        if(request.group) {for(auto byte:request.peer)if(byte!=0xff)return false;}
        else {unsigned any=0;for(auto byte:request.peer)any|=byte;if(!any || (request.peer[0]&1))return false;}
        if(!request.action) {
            if(request.receivePn)return false;
            for(auto byte:request.material)if(byte)return false;
        }
        return true;
    }
    Error key(const BSSupplicantKey &request,CcmpKeys &keys,void *context,CcmpKeys::Send send,
              Boundary before,Boundary after,bool scoped=false) {
        if(!valid(request,scoped) || !send || !before || !after)return Error::Invalid;
        if(changing_)return Error::Busy;
        if(keys.faulted())return Error::NotReady;
        const bool group=request.group!=0,management=request.index>=4;
        const bool active=management?(integrity_ && integrity_->active(request.index)):keys.active(request.index,group);
        // Supplicant clears never-installed keys before selecting a BSS.
        if(!request.action && !active)return Error::None;
        if(!associated_ || !secured_)return Error::NotReady;
        if(management && !integrity_)return Error::NotReady;
        if(!group)for(unsigned i=0;i<6;++i)if(request.peer[i]!=peer_[i])return Error::Invalid;
        if(request.action && management && integrity_->matches(request.index,request.material,16))return Error::None;
        if(request.action && !management && keys.matches(request.index,group,request.material,16))
            return group || keys.managementKey()==bool(integrity_)?Error::None:Error::Invalid;
        changing_=true; // Neither TX nor RX data can cross a key transition.
        auto result=before(context);
        if(management) {
            if(result==Error::None)result=request.action?
                integrity_->install(request.index,request.material,16,request.receivePn,context,send):
                integrity_->remove(request.index,context,send);
        } else {
            if(result==Error::None && active)result=keys.remove(request.index,group,context,send);
            if(result==Error::None && request.action)
                result=keys.install(request.index,group,request.material,16,request.receivePn,0,context,send,!group && integrity_);
        }
        if(result==Error::None)result=after(context);
        if(result!=Error::None){keys.invalidate();if(integrity_)integrity_->invalidate();granted_=false;}
        if(!request.action && !group)granted_=false;
        changing_=false;return result;
    }
};
// Firmware echoes an opaque aligned payload into the sole RX queue. Drop data
// during mutation until this marker is consumed on the controller gate, so an
// old-key packet cannot enter new-key replay state. Multi-RXQ needs a bitmap.
class RxKeyFence {
    uint32_t cookie_=0;bool pending_=false;
    uint8_t command_[20]={};
public:
    void reset() {cookie_=0;pending_=false;for(auto &v:command_)v=0;}
    bool pending() const {return pending_;}
    bool begin() {
        if(pending_ || cookie_==UINT32_MAX)return false;
        ++cookie_;pending_=true;
        put32(command_+4,1);put32(command_+8,8);put32(command_+16,cookie_);return true;
    }
    Bytes command() const {return {command_,sizeof(command_)};}
    bool complete(Bytes bytes) {
        if(!pending_ || !bytes.data || bytes.size!=12 || u32(bytes.data)!=8 ||
           u32(bytes.data+4)!=0 || u32(bytes.data+8)!=cookie_)return false;
        pending_=false;return true;
    }
};
template<class Pending,class Pump,class Healthy,class Pause>
Error drainBoundary(Pending pending,Pump pump,Healthy healthy,Pause pause,unsigned budget=1000) {
    for(unsigned i=0;i<budget;++i) {
        if(!healthy())return Error::NotReady;
        if(!pending())return Error::None;
        if(!pump() || !healthy())return Error::NotReady;
        if(!pending())return Error::None;
        pause();
    }
    return Error::Timeout;
}
static_assert(sizeof(BSSupplicantKey)==64,"traffic key ABI");
static_assert(sizeof(BSSupplicantPort)==24,"controlled port ABI");
}
