// SPDX-License-Identifier: BSD-3-Clause
// Materialize cfg80211 per-STA scan results on the RX command gate. RNR
// entries authorize a channel lookup or probe, never a BSS on their own.
#pragma once
#include "MlScanInfo.h"
#include "ProfileElements.hpp"
#include "SixGhz.hpp"

namespace bigsurf {
class MultiLinkScan : private ProfileElements {
    uint8_t mle_[BS_SUPPLICANT_MAX_FRAME], sta_[BS_SUPPLICANT_MAX_FRAME], image_[BS_SUPPLICANT_MAX_FRAME];
    struct Neighbor {
        const uint8_t *address=nullptr;
        unsigned frequency=0;
        uint8_t change=0;
        bool conflict=false, mldOnly=false;
    };
    static bool unicast(const uint8_t *mac) {
        return !(mac[0]&1) && (mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5]);
    }
    static bool same(const uint8_t *a,const uint8_t *b) {
        for(unsigned i=0;i<6;++i)if(a[i]!=b[i])return false;
        return true;
    }
    static unsigned frequency(unsigned op,unsigned ch) {
        if(op>=81 && op<=84 && ch>=1 && ch<=14)return ch==14?2484:2407+5*ch;
        if((op==112 || (op>=115 && op<=130)) && ch>=36 && ch<=181)return 5000+5*ch;
        if(op>=131 && op<=137 && op!=136 && ch<=233 && ch%4==1)return 5950+5*ch;
        return 0;
    }
    static bool neighbors(Bytes ies,unsigned mld,Neighbor (&links)[16]) {
        while(const auto *e=next(ies)) {
            if(e[0]!=201)continue;
            const uint8_t *p=e+2,*end=p+e[1];
            while(p<end) {
                if(end-p<4)return false;
                const unsigned type=p[0]&3,count=1+(p[0]>>4),len=p[1],freq=frequency(p[2],p[3]);
                p+=4;
                if(!len || count*len>static_cast<size_t>(end-p))return false;
                for(unsigned i=0;i<count;++i,p+=len) {
                    const uint8_t *params=nullptr,*addr=nullptr;
                    if(type==0 && len>=16) {
                        if((p[11]&12)==4 || !unicast(p+1))continue;
                        params=p+13;addr=p+1;
                    } else if(type==1 && len>=3)params=p;
                    if(!params || params[0]!=mld || !freq)continue;
                    const unsigned bits=u16(params+1);
                    auto &link=links[bits&15];
                    if((bits&0x2000) || (link.frequency && link.frequency!=freq) ||
                       (addr && link.address && !same(addr,link.address)))link.conflict=true;
                    link.frequency=freq;link.change=(bits>>4)&255;
                    if(addr)link.address=addr;
                    link.mldOnly=!link.address;
                }
            }
        }
        return !ies.size;
    }
    // cfg80211_gen_reporter_rnr gives a materialized partner the reverse
    // lookup to the AP whose frame supplied its TSF and per-STA profile.
    static bool appendReporter(uint8_t *out,size_t &used,Bytes frame,unsigned freq,const uint8_t *ml) {
        const Bytes ies={frame.data+36,frame.size-36};
        const auto *ssid=find(ies,0);
        if(!ssid)return false;
        const bool sixGhz=SupplicantScan::sixGhzFrequency(freq);
        const unsigned channel=sixGhz?six::channelOf(freq):freq==2484?14:freq<2500?(freq-2407)/5:(freq-5000)/5;
        const auto *classes=find(ies,59);
        const unsigned op=classes && classes[1]?classes[2]:sixGhz?131:channel==14?82:
            channel<=13?81:channel<=48?115:channel<=64?118:channel<=144?121:125;
        uint8_t rnr[22]={201,20,0,16,static_cast<uint8_t>(op),static_cast<uint8_t>(channel),255};
        for(unsigned i=0;i<6;++i)rnr[7+i]=frame.data[16+i];
        put32(rnr+13,six::shortSsid(ssid+2,ssid[1]));
        rnr[17]=2|((u16(ml)&0x200)?12:0);rnr[18]=static_cast<uint8_t>(-128);
        put16(rnr+20,static_cast<uint16_t>((ml[9]&15)|(unsigned(ml[10])<<4)));
        return append(out,used,rnr,sizeof(rnr));
    }
    size_t generate(Bytes frame,unsigned freq,Bytes profile,const uint8_t *sta,const uint8_t *ml,
                    unsigned linkId,const Neighbor &neighbor) {
        size_t used=0;
        append(image_,used,frame.data,36);
        for(unsigned i=0;i<6;++i)image_[10+i]=image_[16+i]=sta[3+i];
        const auto tsf=[](const uint8_t *p){return uint64_t(u32(p+4))<<32|u32(p);};
        put64(image_+24,tsf(frame.data+24)+tsf(sta+11));
        put16(image_+32,u16(sta+9));put16(image_+34,u16(profile.data));
        const Bytes parent={frame.data+36,frame.size-36};
        const Bytes elements={profile.data+2,profile.size-2};
        const auto *non=find(elements,255,56);
        if(!valid(elements) || find(elements,255,107) || (non && (non[1]<3 ||
           3U+non[3]>non[1] || 3U+non[3]+non[4+non[3]]!=non[1])))return 0;
        if(!inherit(parent,elements,image_,used))return 0;
        const unsigned len=3U+ml[2];
        if(len>255)return 0;
        const uint8_t head[]={255,static_cast<uint8_t>(len),107};
        const size_t base=used+3;
        if(!append(image_,used,head,sizeof(head)) || !append(image_,used,ml,len-1))return 0;
        image_[base+9]=static_cast<uint8_t>(linkId);image_[base+10]=neighbor.change;
        BSMlScanInfo common={};
        if(!neighbor.mldOnly && BSMlReadCommon(ml,len-1,&common) && !common.mldId &&
           !appendReporter(image_,used,frame,freq,ml))return 0;
        return used;
    }
public:
    // mac80211 mlme.c:3516-3591 records which beacon last advertised a
    // changed affiliate counter. A direct beacon restores its own reporter.
    template<class Observe> static void parameterChanges(Bytes ies,const uint8_t *ap,unsigned reporter,Observe observe) {
        Bytes tail=ies;
        while(const auto *e=next(tail)){
            BSMlScanInfo common={};
            if(e[0]!=255 || e[1]<2 || e[2]!=107 || !BSMlReadCommon(e+3,e[1]-1,&common) ||
               common.linkId!=reporter || !same(common.address,ap))continue;
            Neighbor links[16]={};
            if(!neighbors(ies,common.mldId,links))return;
            for(unsigned id=0;id<15;++id)
                if(id!=reporter && links[id].address && !links[id].conflict && links[id].change!=255)
                    observe(id,links[id].change);
            if(e[13]!=255)observe(reporter,e[13]);
            return;
        }
    }
    // The caller supplies the observed BSSID's MBSSID index. An additional
    // MLE for another nontransmitted AP cannot identify this reporting BSS.
    // Report receives eligible hints before any complete profile reaches emit.
    template<class Report,class Emit> bool profiles(Bytes frame,unsigned freq,unsigned index,Report report,Emit emit) {
        if(!frame.data || frame.size<36 || frame.size>sizeof(image_))return 0;
        const Bytes ies={frame.data+36,frame.size-36};
        if(!find(ies,255,107) || !valid(ies))return 0;
        Bytes tail=ies;
        while(const auto *e=next(tail)) {
            if(e[0]!=255 || !e[1] || e[2]!=107)continue;
            BSMlScanInfo info={};
            if(!BSMlReadCommon(e+3,e[1]-1,&info) || (info.mldId && info.mldId!=index))continue;
            Bytes body=assemble(e,tail,242,mle_);
            if(!body.size)return 0;
            const uint8_t *ml=body.data+1;
            const size_t offset=3U+ml[2];
            Bytes subs={body.data+offset,body.size-offset};
            Neighbor links[16]={};
            if(!valid(subs) || !neighbors(ies,info.hasMldId?info.mldId:index,links))return 0;
            uint16_t hints=0,seen=static_cast<uint16_t>(1U<<info.linkId);
            for(unsigned i=0;i<15;++i)
                if(i!=info.linkId && links[i].frequency && !links[i].conflict)hints|=1U<<i;
            report(hints,info.linkId);
            while(const auto *sub=next(subs)) {
                if(sub[0]!=0)continue;
                const auto data=assemble(sub,subs,254,sta_);
                if(data.size<3)continue;
                const unsigned control=u16(sta_),id=control&15;
                if(!(control&0x10))continue;
                if(seen&(1U<<id))break;
                seen|=1U<<id;
                if((control&0xe0)!=0xe0 || !(hints&(1U<<id)))continue;
                const unsigned required=17+((control&0x100)?2:0)+
                    ((control&0x200)?1+!!(control&0x400):0)+!!(control&0x800)+
                    !!(control&0x1000)+!!(control&0x2000);
                const size_t header=2U+sta_[2];
                if(sta_[2]<required || header+2>data.size || !unicast(sta_+3) ||
                   same(sta_+3,frame.data+16) || (links[id].address && !same(sta_+3,links[id].address)))continue;
                const Bytes profile={sta_+header,data.size-header};
                const size_t size=generate(frame,freq,profile,sta_,ml,id,links[id]);
                if(size)emit(Bytes{image_,size},links[id].frequency,info.linkId,id,links[id].mldOnly);
            }
            return true;
        }
        return 0;
    }
};
}
