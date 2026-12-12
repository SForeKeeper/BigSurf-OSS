// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include <stddef.h>
namespace bigsurf {
// All production operations run on the controller command gate. The channel
// retains neither user memory nor its owner's pointer; stop explicitly unbinds.
class SupplicantChannel {
public:
    // Slots that droppable events (scan frames, unrelated management) never
    // take, so SCAN_DONE, TX reports, state changes and the current
    // association's EAPOL/auth/assoc frames always fit while the owner drains.
    static constexpr unsigned Capacity=32,Reserve=8,KindLimit=32;
private:
    const void *owner_=nullptr;
    uint64_t generation_=1,sequence_=0;
    unsigned read_=0,write_=0,count_=0;
    unsigned link_=0;
    bool exhausted_=false;
    BSSupplicantEvent events_[32]={};
    uint32_t dropped_[KindLimit]={};
public:
    bool bound() const {return owner_!=nullptr;}
    bool owns(const void *owner) const {return owner && owner_==owner;}
    uint64_t generation() const {return generation_;}
    unsigned queued() const {return count_;}
    // Auth and association events default to the link chosen by the SME.
    void associationLink(unsigned encoded) {link_=encoded;}
    bool advance() {
        link_=0;
        read_=write_=count_=0;
        if(generation_==UINT64_MAX){exhausted_=true;return false;}
        ++generation_;return true;
    }
    bool bind(const void *owner) {
        if(!owner || owner_ || exhausted_ || !advance())return false;
        owner_=owner;return true;
    }
    void unbind(const void *owner) {
        if(!owns(owner))return;
        owner_=nullptr;advance();
    }
    bool accepts(const void *owner,const BSSupplicantRequest &request) const {
        return !exhausted_ && owns(owner) && request.version==BS_SUPPLICANT_ABI_VERSION &&
            request.size==sizeof(request) && request.generation==generation_;
    }
    // Refused events while bound, per event kind (registry counters).
    uint32_t dropped(uint32_t kind) const {return kind<KindLimit?dropped_[kind]:0;}
    bool push(uint32_t kind,const uint8_t *data,size_t length,uint32_t frequency=0,uint32_t flags=0,int32_t signalDbm=-127,unsigned receivedLink=0) {
        return store(kind,data,length,frequency,flags,signalDbm,Capacity,receivedLink);
    }
    // A droppable event: refused (and counted) once only the reserve is left.
    bool offer(uint32_t kind,const uint8_t *data,size_t length,uint32_t frequency=0,uint32_t flags=0,int32_t signalDbm=-127,unsigned receivedLink=0) {
        return store(kind,data,length,frequency,flags,signalDbm,Capacity-Reserve,receivedLink);
    }
private:
    bool store(uint32_t kind,const uint8_t *data,size_t length,uint32_t frequency,uint32_t flags,int32_t signalDbm,unsigned limit,unsigned receivedLink) {
        if(!bound())return false;
        if(exhausted_ || count_>=limit || length>BS_SUPPLICANT_MAX_FRAME ||
           (length && !data) || sequence_==UINT64_MAX){if(kind<KindLimit && dropped_[kind]<UINT32_MAX)++dropped_[kind];return false;}
        auto &event=events_[write_];event={};
        event.version=BS_SUPPLICANT_ABI_VERSION;event.kind=kind;event.generation=generation_;
        event.sequence=++sequence_;event.length=static_cast<uint32_t>(length);
        event.link=BSLinkScopedEvent(kind)?(receivedLink?receivedLink:link_):0;
        event.frequency=frequency;event.flags=flags;event.signalDbm=signalDbm;
        for(size_t i=0;i<length;++i)event.data[i]=data[i];
        write_=(write_+1)%32;++count_;return true;
    }
public:
    const BSSupplicantEvent *front() const {return count_?&events_[read_]:nullptr;}
    void pop() {if(count_){events_[read_]={};read_=(read_+1)%32;--count_;}}
};
static_assert(sizeof(BSSupplicantRequest)==16,"supplicant request ABI");
static_assert(sizeof(BSSupplicantStatus)==32,"supplicant status ABI");
static_assert(offsetof(BSSupplicantEvent,data)==48,"supplicant event ABI");
}
