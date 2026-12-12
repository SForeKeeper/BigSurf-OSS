// SPDX-License-Identifier: BSD-3-Clause
// Bounded cfg80211-style element inheritance for an affiliated AP or a
// nontransmitted BSSID. Fragment chains follow their owning IE.
#pragma once
#include "SupplicantABI.h"
#include "Protocol.hpp"

namespace bigsurf {
struct ProfileElements {
    // Each pointer returned by next() spans one complete element.
    static const uint8_t *next(Bytes &ies) {
        if(ies.size<2 || ies.data[1]>ies.size-2)return nullptr;
        const auto *e=ies.data;const unsigned n=2+e[1];
        ies.data+=n;ies.size-=n;return e;
    }
    static const uint8_t *find(Bytes ies,unsigned id,int ext=-1) {
        while(const auto *e=next(ies))
            if(e[0]==id && (ext<0 || (e[1] && e[2]==ext)))return e;
        return nullptr;
    }
    static bool listed(const uint8_t *non,const uint8_t *e) {
        if(!non || non[1]<3)return false;
        unsigned n=non[3];
        if(n+3U>non[1] || n+3U+non[4+n]>non[1])return false;
        const uint8_t *list=non+4;
        unsigned id=e[0];
        if(id==255){if(!e[1])return false;list+=n;n=*list++;id=e[2];}
        for(unsigned i=0;i<n;++i)if(list[i]==id)return true;
        return false;
    }
    static bool append(uint8_t *out,size_t &used,const uint8_t *in,size_t length) {
        if(length>BS_SUPPLICANT_MAX_FRAME-used)return false;
        for(size_t i=0;i<length;++i)out[used++]=in[i];
        return true;
    }
    static bool valid(Bytes ies) {
        while(next(ies)){}
        return ies.size==0;
    }
    // cfg80211_defrag_mle strips two independent fragment headers, first
    // WLAN_EID_FRAGMENT, then MLE_SUBELEM_FRAGMENT inside the assembled MLE.
    static Bytes assemble(const uint8_t *e,Bytes &tail,unsigned fragment,uint8_t *out) {
        size_t used=0;
        for(;;) {
            if(!append(out,used,e+2,e[1]))return {};
            if(e[1]!=255 || tail.size<2 || tail.data[0]!=fragment)break;
            e=next(tail);
            if(!e)return {};
        }
        return {out,used};
    }
    static bool inherit(Bytes parent,Bytes profile,uint8_t *out,size_t &used,const uint8_t *mbssidMl=nullptr) {
        const auto *non=find(profile,255,56);
        // Preserve whole fragment chains with their owning element. Profile
        // overrides and additions keep their ordering within the profile.
        for(unsigned pass=0;pass<2;++pass) {
            Bytes ies=pass?profile:parent;
            bool include=false;unsigned previousLength=0;
            while(const auto *e=next(ies)) {
                if(e[0]==242)include=include && previousLength==255;
                else {
                    include=e[0]!=71 && e[0]!=83 && !(e[0]==255 && (!e[1] || e[2]==56));
                    if(mbssidMl && e[0]==255 && e[1] && e[2]==107)include=e==mbssidMl;
                    else if(!pass && include)
                        include=!(e[0]==255 && e[2]==107) && !listed(non,e) &&
                            !find(profile,e[0],e[0]==255?e[2]:-1);
                }
                if(include && !append(out,used,e,2U+e[1]))return false;
                previousLength=e[1];
            }
            if(ies.size)return false;
        }
        return true;
    }
};
}
