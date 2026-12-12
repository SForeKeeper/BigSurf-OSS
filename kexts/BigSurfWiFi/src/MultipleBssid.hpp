// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "SupplicantABI.h"
#include "ProfileElements.hpp"
#include "MlScanInfo.h"

namespace bigsurf {
// cfg80211_parse_mbssid_data for the single-link SME. The command gate owns
// both scratch buffers. A synthesized image is borrowed only during emit().
class MultipleBssid : private ProfileElements {
    uint8_t merged_[BS_SUPPLICANT_MAX_FRAME],image_[BS_SUPPLICANT_MAX_FRAME];
    // A profile continues in the first subelement of the following MBSSID
    // element only when that subelement does not start another profile.
    size_t merge(const uint8_t *sub,Bytes subs,Bytes tail) {
        size_t used=0;
        for(;;) {
            if(!append(merged_,used,sub+2,sub[1]))return 0;
            if(subs.size)break;
            const uint8_t *m=nullptr;
            while((m=next(tail)) && m[0]!=71){}
            if(!m || m[1]<4)break;
            subs={m+3,size_t(m[1]-1)};sub=next(subs);
            if(!sub || sub[0]!=0 || sub[1]<2 || sub[2]==83)break;
        }
        return used;
    }
    size_t generate(Bytes frame,Bytes profile,uint8_t index,uint8_t bits) {
        const Bytes parent={frame.data+36,frame.size-36};
        size_t used=0;append(image_,used,frame.data,36);
        image_[34]=profile.data[2];image_[35]=profile.data[3];
        unsigned mask=(1U<<bits)-1;
        image_[21]=(image_[21]&~mask)|((image_[21]+index)&mask);
        // In an ML Probe Response the Basic MLE for a nontransmitted AP
        // may sit outside its MBSSID profile. cfg80211_gen_new_ie matches
        // the AP MLD ID to the Multiple BSSID-Index before copying it.
        Bytes ies=parent;
        const uint8_t *matched=nullptr;
        while(const auto *e=next(ies)) {
            BSMlScanInfo info={};
            if(e[0]==255 && e[1] && e[2]==107 && BSMlReadCommon(e+3,e[1]-1,&info) && info.mldId==index) {
                matched=e;break;
            }
        }
        if(!inherit(parent,profile,image_,used,matched))return 0;
        return used;
    }
    template<class Emit> void visitProfiles(Bytes frame,Emit emit) {
        if(!frame.data || frame.size<36)return;
        Bytes ies={frame.data+36,frame.size-36};
        // iwl_mld advertises SUPPORTS_ONLY_HE_MULTI_BSSID.
        if(!find(ies,71) || !find(ies,255,35))return;
        while(const auto *m=next(ies)) {
            if(m[0]!=71 || m[1]<4 || !m[2] || m[2]>8)continue;
            Bytes subs={m+3,size_t(m[1]-1)};
            while(const auto *sub=next(subs)) {
                if(sub[0]!=0 || sub[1]<4 || sub[2]!=83 || sub[3]!=2)continue;
                Bytes profile={merged_,merge(sub,subs,ies)};
                const auto *id=find(profile,85);
                if(!id || !id[1] || !id[2] || id[2]>46 || id[2]>=(1U<<m[2]))continue;
                emit(profile,id[2],m[2]);
            }
        }
    }
public:
    template<class Emit> void profiles(Bytes frame,Emit emit) {
        visitProfiles(frame,[&](Bytes profile,uint8_t index,uint8_t bits) {
            const auto size=generate(frame,profile,index,bits);
            if(size)emit(Bytes{image_,size},index);
        });
    }
    // Reconfiguration MLEs belong to their BSS. A nontransmitted affiliate
    // uses its own profile in the transmitter's beacon (cfg80211_gen_new_ie).
    template<class Emit> void associatedProfile(Bytes frame,unsigned index,const uint8_t *bssid,Emit emit) {
        visitProfiles(frame,[&](Bytes profile,unsigned id,unsigned bits) {
            if(id!=index)return;
            const unsigned mask=(1U<<bits)-1;
            const unsigned last=(frame.data[21]&~mask)|((frame.data[21]+id)&mask);
            for(unsigned i=0;i<5;++i)if(frame.data[16+i]!=bssid[i])return;
            if(last==bssid[5])emit(profile);
        });
    }
};
}
