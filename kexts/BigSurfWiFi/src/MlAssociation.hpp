// SPDX-License-Identifier: BSD-3-Clause
// The command gate constructs the STA's Basic MLE from the selected BSSes
// and matches the AP's per-STA statuses to the same request. The buffers
// also hold reassembled fragments, so none of them live on the kernel stack.
#pragma once
#include "ProfileElements.hpp"
#include "MlScanInfo.h"
#include "Negotiation.hpp"

namespace bigsurf {
class MlAssociation : private ProfileElements {
    uint8_t body_[BS_SUPPLICANT_MAX_FRAME], profile_[BS_SUPPLICANT_MAX_FRAME], encoded_[BS_SUPPLICANT_MAX_FRAME];
    size_t used_=0;
    static bool same(const uint8_t *a,const uint8_t *b) {
        for(unsigned i=0;i<6;++i)if(a[i]!=b[i])return false;
        return true;
    }
    // ieee80211_fragment_element uses different continuation IDs for
    // subelements and IEs. Each length excludes its own header.
    static bool fragments(uint8_t *out,size_t &used,unsigned id,unsigned continuation,Bytes bytes) {
        while(bytes.size) {
            const size_t n=bytes.size>255?255:bytes.size;
            uint8_t header[]={static_cast<uint8_t>(id),static_cast<uint8_t>(n)};
            if(!append(out,used,header,2) || !append(out,used,bytes.data,n))return false;
            id=continuation;bytes.data+=n;bytes.size-=n;
        }
        return true;
    }
public:
    BSMlAssociationInfo info={};
    ht::Link partners[BS_ML_LINKS];
    uint8_t transitionTimeout=0;
    uint16_t mediumSync=0;
    // Removal timers and setup exchanges belong to the association cookie.
    uint64_t removeAt=0, responseBy=0;
    uint16_t allowedTids=0xffff;
    uint16_t removing=0, removed=0, awaitingKeys=0, regulatory=0;
    // mac80211 holds the BSS for every accepted link until removal. Keep
    // the firmware bind fields even when the scan cache evicts that BSSID.
    struct Binding {
        uint16_t interval=0;
        uint8_t rateCount=0,rates[15]={},dtim=0,profileIndex=0,transmitter[6]={};
        void save(uint16_t beacon,unsigned period,Bytes supported,unsigned index,const uint8_t *ta) {
            interval=beacon;dtim=static_cast<uint8_t>(period);profileIndex=static_cast<uint8_t>(index);
            rateCount=static_cast<uint8_t>(supported.size<sizeof(rates)?supported.size:sizeof(rates));
            for(unsigned i=0;i<rateCount;++i)rates[i]=supported.data[i];
            for(unsigned i=0;i<6;++i)transmitter[i]=ta[i];
        }
    } binding[BS_ML_LINKS];
    uint32_t addingFrequency=0;
    uint8_t token=0, adding=BS_ML_LINKS;
    bool reconfig=false, peerSetup=false, setupTx=false, refreshPower=false;
    bool selected=false,emlsr=false;
    void reset() {info={};selected=emlsr=reconfig=peerSetup=setupTx=refreshPower=false;
        removing=removed=awaitingKeys=regulatory=0;removeAt=responseBy=0;addingFrequency=0;adding=BS_ML_LINKS;
        for(auto &bss:binding)bss={};transitionTimeout=0;mediumSync=0;used_=0;}

    // Authentication binds the AP MLD and reporting ID to the scan entry;
    // station setup can subsequently refer only to affiliates of that MLD.
    static bool matches(const BSMlPeer &ap,unsigned id,Bytes ies) {
        BSMlScanInfo scan={};
        return id<BS_ML_LINKS && BSMlBssInfo(ies.data,ies.size,&scan) &&
               scan.linkId==id && same(scan.address,ap.address);
    }
    void select(const BSMlPeer &ap,const uint8_t *local) {
        reset();selected=true;info.ap=ap;
        for(unsigned i=0;i<6;++i)info.localMld[i]=local[i];
    }
    bool begin(const BSMlSetup &setup,const BSSupplicantAssociate &request) {
        if(!selected || !same(setup.ap.address,info.ap.address) || setup.ap.id!=info.ap.id ||
           setup.ap.reserved>1 || info.ap.id>=BS_ML_LINKS || setup.requested&0x8000 ||
           !(setup.requested&(1U<<info.ap.id)) || setup.ieLength>sizeof(setup.ies))return false;
        info.query={request.lease,request.cookie};info.accepted=info.aid=info.disabled=0;
        info.requested=setup.requested;
        used_=0;
        // IWL_MLD_EMLSR_CAPA in mld/mac80211.c encodes
        // 32 us padding and 64 us transition delay. The MLD capability
        // follows the optional EML field in the Basic common information.
        uint8_t common[]={107,0,1,9,0,0,0,0,0,0,0,0,0,0};
        if(emlsr){common[1]=0x80;common[3]=11;common[10]=0x33;}
        reconfig=setup.ap.reserved==1;
        if(reconfig)common[emlsr?13:11]=0x20;
        append(body_,used_,common,emlsr?14:12);
        for(unsigned i=0;i<6;++i)body_[4+i]=info.localMld[i];
        for(unsigned id=0;id<BS_ML_LINKS;++id) {
            auto &link=info.links[id];link={};
            if(!(setup.requested&(1U<<id)))continue;
            const auto &candidate=setup.links[id];
            if(candidate.reserved || candidate.disabled>1 || candidate.offset>setup.ieLength ||
               candidate.length>setup.ieLength-candidate.offset || (candidate.bssid[0]&1))return false;
            if(id==info.ap.id && (candidate.disabled || candidate.length || !same(candidate.bssid,request.bssid) ||
               candidate.frequency!=request.frequency))return false;
            link.frequency=candidate.frequency;
            for(unsigned i=0;i<6;++i){link.bssid[i]=candidate.bssid[i];link.local[i]=info.localMld[i];}
            // Reuse the interface address on the association link. The XOR
            // is injective across the other IEEE IDs, including sparse IDs.
            if(id!=info.ap.id){link.local[0]|=2;link.local[5]^=static_cast<uint8_t>(id^info.ap.id);}
            if(candidate.disabled)info.disabled|=static_cast<uint16_t>(1U<<id);
        }
        return true;
    }
    // ieee80211_assoc_add_ml_elem omits Listen Interval and Current AP
    // from each complete profile. Common SME IEs are inherited unless the
    // SME provides an override. Band-specific capabilities use this BSS.
    bool profile(unsigned id,uint16_t capability,Bytes rates,const ht::RequestElements &link,
                 const ht::RequestElements &outer,Bytes extra,bool outerExtendedRates,bool restore=false) {
        if(!rates.size || rates.size>12 || !valid(extra) || find(extra,255,107))return false;
        size_t n=0;
        uint8_t fixed[]={static_cast<uint8_t>(id|0x30),0,7,0,0,0,0,0,0,0,0};
        for(unsigned i=0;i<6;++i)fixed[3+i]=info.links[id].local[i];
        if(restore) {
            // Reconfiguration per-STA control encodes ADD_LINK in bits 7..10.
            fixed[1]=1;
            used_=0;
            uint8_t common[]={107,static_cast<uint8_t>(emlsr?0x72:0x52),0,
                              static_cast<uint8_t>(emlsr?11:9),0,0,0,0,0,0,0,0,0,0};
            for(unsigned i=0;i<6;++i)common[4+i]=info.localMld[i];
            if(emlsr)common[10]=0x33;
            common[emlsr?13:11]=0x20;
            append(body_,used_,common,emlsr?14:12);
        }
        put16(fixed+9,capability);
        append(profile_,n,fixed,sizeof(fixed));
        const Bytes first={rates.data,rates.size>8?8:rates.size};
        fragments(profile_,n,1,242,first);
        if(rates.size>8)fragments(profile_,n,50,242,{rates.data+8,rates.size-8});
        const Bytes ours[]={link.htBytes(),link.vhtBytes(),link.heBytes(),link.sixBytes(),link.regConnBytes(),link.ehtBytes(),link.wmmBytes()};
        const Bytes parent[]={outer.htBytes(),outer.vhtBytes(),outer.heBytes(),outer.sixBytes(),outer.regConnBytes(),outer.ehtBytes(),outer.wmmBytes()};
        uint8_t ids[8],exts[8];unsigned count=0,extended=0;
        if(outerExtendedRates && rates.size<=8)ids[count++]=50;
        for(unsigned i=0;i<7;++i) {
            if(ours[i].size){if(!append(profile_,n,ours[i].data,ours[i].size))return false;}
            else if(!restore && parent[i].size) {
                if(parent[i].data[0]==255)exts[extended++]=parent[i].data[2];
                else ids[count++]=parent[i].data[0];
            }
        }
        if(!append(profile_,n,extra.data,extra.size))return false;
        if(count || extended) {
            uint8_t non[21]={56,static_cast<uint8_t>(count)};
            for(unsigned i=0;i<count;++i)non[2+i]=ids[i];
            non[2+count]=static_cast<uint8_t>(extended);
            for(unsigned i=0;i<extended;++i)non[3+count+i]=exts[i];
            if(!fragments(profile_,n,255,242,{non,3U+count+extended}))return false;
        }
        return fragments(body_,used_,0,254,{profile_,n});
    }
    // ieee80211_ml_reconfiguration measures the timer in beacon intervals
    // of the removed BSS. A later advertising beacon cannot postpone expiry.
    bool announcement(Bytes ies,uint64_t now,unsigned fallbackInterval) {
        if(!reconfig || !valid(ies))return false;
        while(const auto *ie=next(ies)) {
            if(ie[0]!=255 || ie[1]<4 || ie[2]!=107 || (ie[3]&7)!=2)continue;
            const Bytes body=assemble(ie,ies,242,body_);
            if(body.size<4)return false;
            const unsigned ctl=u16(body.data+1), common=body.data[3];
            const unsigned required=1+((ctl&16)?6:0)+((ctl&32)?2:0)+((ctl&64)?2:0)+((ctl&128)?2:0);
            if(common<required || 3U+common>body.size ||
               ((ctl&16) && !same(body.data+4,info.ap.address)))return false;
            Bytes subs={body.data+3+common,body.size-3-common};
            uint16_t mask=0;uint64_t deadline=0;
            while(const auto *sub=next(subs)) {
                if(sub[0]!=0)continue;
                const auto profile=assemble(sub,subs,254,profile_);
                if(profile.size<3)return false;
                const auto control=u16(profile.data);
                unsigned id=control&15,offset=3+((control&32)?6:0);
                if(profile.data[2]<offset-2+((control&64)?2:0)+((control&2048)?2:0) ||
                   2U+profile.data[2]>profile.size)return false;
                if((control&0x780) || !(info.accepted&(1U<<id)))continue;
                unsigned count=(control&64)?u16(profile.data+offset):0;
                unsigned interval=binding[id].interval?binding[id].interval:fallbackInterval;
                uint64_t at=now+((count>1?count-1ULL:0)*interval*1024+999)/1000;
                if(!mask || at<deadline)deadline=at;
                mask|=1U<<id;
            }
            if(subs.size)return false;
            if(mask && mask==removing && removeAt<deadline)deadline=removeAt;
            removing=mask;removeAt=deadline;
            return true;
        }
        return false;
    }
    Bytes requestElement() {
        size_t n=0;
        return fragments(encoded_,n,255,242,{body_,used_})?Bytes{encoded_,n}:Bytes{};
    }
    // The single AID is in the outer response. Each requested partner must
    // have its own status, even when the AP declines it (mac80211
    // ieee80211_assoc_config_link). Publish a bitmap only after all match.
    bool response(Bytes ies,uint16_t aid,const ht::Own &own,unsigned restore=BS_ML_LINKS,unsigned reporter=BS_ML_LINKS) {
        if(!valid(ies))return false;
        uint16_t mapped=0xffff;
        bool mappingSeen=false,defaultMap=true;
        Bytes tail=ies,body={};
        while(const auto *e=next(tail)) {
            if(e[0]==255 && e[1] && e[2]==109) {
                // ieee80211_parse_adv_t2l accepts a bidirectional advertised
                // map with all eight TIDs sharing a single link set.
                if(mappingSeen || e[1]<2)return false;
                mappingSeen=true;
                const unsigned control=e[3];
                if((control&0xcb)!=2)return false;
                defaultMap=control&4;
                unsigned offset=4;
                if(!defaultMap && (e[1]<3 || e[offset++]!=255))return false;
                if(control&16)offset+=3;
                const unsigned width=(control&32)?1:2;
                if(offset+(defaultMap?0:8*width)!=2U+e[1])return false;
                if(!defaultMap)for(unsigned tid=0;tid<8;++tid,offset+=width) {
                    const uint16_t m=width==1?e[offset]:u16(e+offset);
                    if(!m || (tid && m!=mapped))return false;
                    mapped=m;
                }
                continue;
            }
            if(e[0]!=255 || e[1]<3 || e[2]!=107 || (e[3]&7))continue;
            if(body.size)return false;
            body=assemble(e,tail,242,body_);
            if(!body.size)return false;
        }
        BSMlScanInfo ap={};
        if(body.size<4 || !BSMlReadCommon(body.data+1,body.size-1,&ap) ||
           ap.linkId!=(restore<BS_ML_LINKS?reporter:info.ap.id) || !same(ap.address,info.ap.address))return false;
        const unsigned ctrl=u16(body.data+1);
        uint16_t seen=static_cast<uint16_t>(1U<<ap.linkId),accepted=seen;
        const size_t start=3U+body.data[3];
        Bytes subs={body.data+start,body.size-start};
        while(const auto *s=next(subs)) {
            if(s[0]==254)return false;
            if(s[0]!=0)continue;
            Bytes p=assemble(s,subs,254,profile_);
            if(p.size<3)return false;
            const unsigned control=u16(p.data),id=control&15,sl=p.data[2];
            const unsigned min=7+((control&64)?2:0)+((control&128)?8:0)+((control&256)?2:0)+
                ((control&512)?((control&1024)?2:1):0)+!!(control&2048)+!!(control&4096)+!!(control&8192);
            if(id>=BS_ML_LINKS || (control&0x30)!=0x30 || sl<min || p.size<2+sl+4 ||
               (restore<BS_ML_LINKS && id!=restore) || !(info.requested&(1U<<id)) || (seen&(1U<<id)) || !same(p.data+3,info.links[id].bssid))return false;
            if(control&64)binding[id].interval=u16(p.data+9);
            const auto *fixed=p.data+2+sl;
            Bytes profileIEs={fixed+4,p.size-(2+sl+4)};
            if(!valid(profileIEs) || find(profileIEs,255,107))return false;
            seen|=static_cast<uint16_t>(1U<<id);
            auto &link=info.links[id];link.capabilities=u16(fixed);link.status=u16(fixed+2);
            if(!link.status) {
                size_t effective=0;
                if(!inherit(ies,profileIEs,encoded_,effective))return false;
                partners[id].associate(own,{encoded_,effective});
                accepted|=static_cast<uint16_t>(1U<<id);
            }
        }
        if(restore<BS_ML_LINKS) {
            const auto bit=static_cast<uint16_t>(1U<<restore);
            if(subs.size || !(accepted&bit) || !partners[restore].peer.eht)return false;
            info.accepted|=bit;
            if(allowedTids&bit)info.tidLinks|=bit;
            else info.disabled|=bit;
            awaitingKeys|=bit;removed&=~bit;
            return true;
        }
        // The peer MLD capability follows the optional EML capability.
        const unsigned capsOffset=3+9+((ctrl&64)?2:0)+((ctrl&128)?2:0);
        peerSetup=(u16(body.data+capsOffset)&0x2000)!=0;
        if(subs.size || seen!=info.requested || !(mapped&(1U<<ap.linkId)))return false;
        info.defaultMap=defaultMap;
        allowedTids=mapped;info.tidLinks=mapped&accepted;
        info.disabled|=accepted&~mapped;
        emlsr=emlsr && ap.hasEml && (ap.eml&1);
        const unsigned timeout=(ap.eml>>11)&15;
        // IEEE80211_EML_CAP_TRANSITION_TIMEOUT_64TU is encoded as 10.
        transitionTimeout=timeout>10?10:static_cast<uint8_t>(timeout);
        // ieee80211_mle_get_eml_med_sync_delay supplies this standard
        // default when the AP omits the optional field.
        mediumSync=(ctrl&64)?u16(body.data+12):0x10ac;
        info.aid=aid;info.accepted=accepted;
        return true;
    }
};
}
