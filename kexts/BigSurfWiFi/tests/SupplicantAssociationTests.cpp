// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantAssociation.hpp"
#include "MlAssociation.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static const uint8_t ap[]={2,3,4,5,6,7},host[]={2,8,9,10,11,12};
static const uint8_t rates[]={0x82,0x84,11,22,0x8c,18,0x98,36,0xb0,72,96,108};
static const uint8_t rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
static BSSupplicantAssociate request() {
    BSSupplicantAssociate r={};r.lease={1,sizeof(r.lease),7};r.cookie=2;r.frequency=5180;r.listenInterval=10;r.ssidLength=3;
    std::memcpy(r.bssid,ap,6);std::memcpy(r.ssid,"AP1",3);return r;
}
static BSSupplicantAuth peer() {
    BSSupplicantAuth r={};r.frequency=5180;r.ssidLength=3;std::memcpy(r.bssid,ap,6);std::memcpy(r.ssid,"AP1",3);return r;
}
static uint8_t responseBytes[64];
static Bytes response(unsigned status=0,bool secured=false) {
    std::memset(responseBytes,0,sizeof(responseBytes));auto *p=responseBytes;
    p[0]=0x10;std::memcpy(p+4,host,6);std::memcpy(p+10,ap,6);std::memcpy(p+16,ap,6);
    put16(p+24,secured?0x431:0x421);put16(p+26,status);put16(p+28,0xc123);
    p[30]=1;p[31]=8;std::memcpy(p+32,rates,8);p[40]=50;p[41]=4;std::memcpy(p+42,rates+8,4);return {p,46};
}
struct Firmware {
    SupplicantAssociation *state;unsigned calls=0;Error result=Error::None;SupplicantAssociation::Negotiated last={};
    static Error commit(void *context,const SupplicantAssociation::Negotiated &n) {
        auto &self=*static_cast<Firmware *>(context);++self.calls;self.last=n;
        check(!self.state->associated(),"association cannot precede firmware commit");return self.result;
    }
};
static void operatingClasses(int argc,char **argv) {
    uint8_t ie[256]={59,7,81,81,115,118,121,124,125};size_t length=9;
    if(argc==2) {
        FILE *file=std::fopen(argv[1],"rb");check(file,"open real hostap-generated IE block");
        length=std::fread(ie,1,sizeof(ie),file);check(!std::ferror(file) && std::feof(file),"read bounded generated IE block");std::fclose(file);
    }
    check(length>=4 && ie[0]==59 && length==2U+ie[1],"hostap emitted complete Supported Operating Classes");
    auto r=request();r.frequency=2412;r.ieLength=length;std::memcpy(r.ies,ie,length);
    check(SupplicantAssociation::valid(r),"production hostap operating classes accepted by kernel validator");
    auto p=peer();p.frequency=2412;SupplicantAssociation state;
    check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20)==Error::None,"operating classes accepted for association transmit");
    const auto elements=state.elements();unsigned copies=0;
    for(size_t offset=0;offset+2<=elements.size;offset+=2U+elements.data[offset+1])
        if(elements.data[offset]==59){++copies;check(elements.data[offset+1]+2U==length && !std::memcmp(elements.data+offset,ie,length),"operating class bytes preserved unchanged on wire");}
    check(copies==1,"operating class element serialized once");
    r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;r.ieLength=sizeof(rsn)+length;
    std::memcpy(r.ies,rsn,sizeof(rsn));std::memcpy(r.ies+sizeof(rsn),ie,length);
    check(SupplicantAssociation::valid(r),"secured hostap association retains operating classes alongside RSN");
    r=request();r.ieLength=2; r.ies[0]=59;r.ies[1]=0;check(!SupplicantAssociation::valid(r),"empty operating class element rejected");
    r.ieLength=3;r.ies[1]=1;r.ies[2]=81;check(!SupplicantAssociation::valid(r),"current class without supported class list rejected");
    r.ieLength=length-1;std::memcpy(r.ies,ie,length);check(!SupplicantAssociation::valid(r),"truncated operating class element rejected");
    r.ieLength=length*2;std::memcpy(r.ies+length,ie,length);check(!SupplicantAssociation::valid(r),"duplicate operating class element rejected");
    r.ieLength=4;r.ies[0]=45;r.ies[1]=2;check(!SupplicantAssociation::valid(r),"stack-owned HT capabilities remain rejected");
}
// Pass complete request/response MPDUs through the production encoder and
// response state machine. A refused affiliate still has an address for M2.
static void multiLink() {
    const uint8_t partner[]={2,3,4,5,6,9};
    BSMlSetup setup={};
    setup.ap={{2,4,6,8,10,12},2,0};
    setup.requested=(1U<<2)|(1U<<9);
    auto r=request();
    setup.links[2].frequency=r.frequency;std::memcpy(setup.links[2].bssid,r.bssid,6);
    setup.links[9].frequency=2412;std::memcpy(setup.links[9].bssid,partner,6);
    for(unsigned reject=0;reject<2;++reject) {
        MlAssociation ml;ml.select(setup.ap,host);
        check(ml.begin(setup,r),"sparse ML request");
        ht::RequestElements caps={};
        check(ml.profile(9,0x421,{rates,8},caps,caps,{},true),"complete request profile");
        auto mle=ml.requestElement();SupplicantAssociation state;
        check(state.begin(r,peer(),host,{rates,sizeof(rates)},0x421,0,{},{},{},nullptr,{},{},{},{},mle)==Error::None,
              "build ML association MPDU");
        Bytes elements=state.elements();
        auto *wire=ProfileElements::find(elements,255,107);
        check(wire && u16(wire+3)==0x100 && wire[5]==9 && !std::memcmp(wire+6,host,6) &&
              wire[14]==0 && u16(wire+16)==0x39 && wire[18]==7 &&
              std::memcmp(wire+19,host,6) && !std::memcmp(wire+19,ml.info.links[9].local,6) &&
              u16(wire+25)==0x421 && wire[27]==1,"request carries local MLD and distinct affiliate SA, capability and rates");
        uint8_t frame[160]={};auto legacy=response();
        std::memcpy(frame,legacy.data,legacy.size);
        // hostapd ieee80211_ml_build_assoc_resp includes Capabilities and
        // Status in the profile. Only the outer fixed fields contain an AID.
        uint8_t apMl[]={255,0,107,0x30,1,11,2,4,6,8,10,12,2,8,0,0,
            0,26,0xf9,9,20,2,3,4,5,6,9,100,0,0,0,0,0,0,0,0,0,0,1,8,0x21,4,0,0};
        apMl[1]=sizeof(apMl)-2;put16(apMl+sizeof(apMl)-2,reject?17:0);
        auto *element=frame+legacy.size;
        std::memcpy(element,apMl,sizeof(apMl));
        struct Context {MlAssociation &ml;unsigned commits;};
        Context ctx={ml,0};
        auto validate=[](void *c,const SupplicantAssociation::Negotiated &n){
            return static_cast<Context *>(c)->ml.response(n.elements,n.aid,{});
        };
        auto commit=[](void *c,const SupplicantAssociation::Negotiated &){++static_cast<Context *>(c)->commits;return Error::None;};
        const Bytes mpdu={frame,legacy.size+sizeof(apMl)};
        element[20]=250;
        check(state.response(mpdu,r.frequency,host,&ctx,commit,validate)==SupplicantAssociation::Response::Malformed &&
              !ctx.commits && !ml.info.accepted,"overlong STA info is dropped before firmware");
        element[20]=20;element[11]^=1;
        check(state.response(mpdu,r.frequency,host,&ctx,commit,validate)==SupplicantAssociation::Response::Malformed,
              "different AP MLD cannot complete exchange");
        element[11]^=1;
        const uint8_t mapping[]={255,11,109,0x22,0xff,4,4,4,4,4,4,4,4};
        std::memcpy(frame+mpdu.size,mapping,sizeof(mapping));
        const Bytes mapped={frame,mpdu.size+sizeof(mapping)};
        frame[mapped.size-1]=2;
        check(state.response(mapped,r.frequency,host,&ctx,commit,validate)==SupplicantAssociation::Response::Malformed,
              "advertised mapping must assign all TIDs to the same link set");
        frame[mapped.size-1]=4;
        check(state.response(mapped,r.frequency,host,&ctx,commit,validate)==SupplicantAssociation::Response::Associated &&
              ctx.commits==1 && ml.mediumSync==0x10ac && ml.info.tidLinks==4 && !ml.info.defaultMap && ml.info.aid==0x123 && ml.info.requested==516 &&
              ml.info.accepted==(reject?4:516) && ml.info.links[9].status==(reject?17:0),
              "AP response commits AID and only successful links");
    }
}
int main(int argc,char **argv) {
    multiLink();
    operatingClasses(argc,argv);
    using Result=SupplicantAssociation::Response;
    SupplicantAssociation state;Firmware firmware{&state};auto r=request();auto p=peer();
    auto begin=[&](){return state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20);};
    auto receive=[&](Bytes packet){return state.response(packet,5180,host,&firmware,Firmware::commit);};
    check(SupplicantAssociation::valid(r),"open association request");
    r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;check(!SupplicantAssociation::valid(r),"secured association needs RSN IE");
    r.ieLength=sizeof(rsn);std::memcpy(r.ies,rsn,sizeof(rsn));check(SupplicantAssociation::valid(r),"selected WPA2 CCMP RSN accepted");
    r.ies[20]=0x80;check(SupplicantAssociation::valid(r),"MFPC may be advertised without negotiated PMF");
    r.ies[20]=0xc0;check(!SupplicantAssociation::valid(r),"MFPR cannot use an unprotected runtime");
    r.ies[20]=0x80;r.ies[1]=26;r.ieLength=28;r.ies[22]=r.ies[23]=0;
    r.ies[24]=0;r.ies[25]=15;r.ies[26]=172;r.ies[27]=6;
    check(SupplicantAssociation::valid(r),"optional MFPC can declare BIP without requiring an IGTK from an unprotected AP");
    r.ies[20]=0;check(!SupplicantAssociation::valid(r),"management cipher requires advertised capability");
    r.ieLength=sizeof(rsn);std::memcpy(r.ies,rsn,sizeof(rsn));
    r.ies[19]=8;check(!SupplicantAssociation::valid(r),"SAE association requires negotiated PMF");r.ies[19]=2;
    r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;
    check(!SupplicantAssociation::valid(r),"PMF profile requires MFPC in selected RSN IE");
    r.ies[20]=0xc0;check(SupplicantAssociation::valid(r),"PMF required with default BIP-CMAC accepted");
    r.ies[19]=8;check(SupplicantAssociation::valid(r),"SAE selected RSN supported by protected kernel profile");r.ies[19]=2;
    r.ies[1]=26;r.ieLength=28;r.ies[22]=r.ies[23]=0;r.ies[24]=0;r.ies[25]=15;r.ies[26]=172;r.ies[27]=6;
    check(SupplicantAssociation::valid(r),"explicit zero PMKID count and BIP-CMAC suite accepted");
    r.ies[27]=11;check(!SupplicantAssociation::valid(r),"unimplemented BIP-GMAC suite rejected");
    r.ieLength=sizeof(rsn);std::memcpy(r.ies,rsn,sizeof(rsn));r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;
    r.ies[7]=2;check(!SupplicantAssociation::valid(r),"TKIP group cipher refused");r.ies[7]=4;
    r.ieLength=sizeof(rsn)-1;check(!SupplicantAssociation::valid(r),"truncated IE bounded");r.ieLength=sizeof(rsn);
    check(begin()==Error::None,"association request staged");
    auto tx=state.frame();check(tx.data[0]==0 && u16(tx.data+22)==0x20 && u16(tx.data+24)==0x431 && u16(tx.data+26)==10,"association subtype sequence and negotiated capabilities");
    check(tx.data[28]==0 && tx.data[29]==3 && !std::memcmp(tx.data+30,"AP1",3),"SSID emitted once");
    check(tx.data[33]==1 && tx.data[34]==8 && tx.data[43]==50 && tx.data[44]==4,"legacy supported and extended rates emitted");
    check(!std::memcmp(tx.data+tx.size-sizeof(rsn),rsn,sizeof(rsn)),"supplicant RSN IE preserved byte for byte");
    check(begin()==Error::Busy,"one association exchange at a time");
    check(receive(response(0,true))==Result::Associated && state.associated() && state.txPending(),"peer response may precede TX completion");
    check(firmware.calls==1 && firmware.last.aid==0x123 && firmware.last.rateCount==12,"firmware gets actual AID and negotiated rates");
    uint64_t cookie=0;check(state.complete(1,cookie) && cookie==2 && state.associated(),"late TX completion preserves association");
    check(receive(response(0,true))==Result::Ignore && firmware.calls==1,"duplicate response cannot reconfigure firmware");
    state.reset();r=request();check(begin()==Error::None,"new open exchange after reset");
    check(state.complete(1,cookie) && !state.associated(),"TX completion alone cannot associate");
    check(receive(response(17))==Result::Rejected && firmware.calls==1 && !state.associated(),"AP rejection does not commit firmware");
    // Status 30 (temporarily rejected during SA Query): the SME retries on the same authentication.
    check(!state.active() && !state.txPending(),"a rejection ends the attempt");
    check(begin()==Error::None && state.active(),"a new association request may follow a rejection");
    check(receive(response(30))==Result::Rejected && !state.active() && state.txPending(),"rejection before TX completion keeps the pending TX");
    check(begin()==Error::Busy,"no new request while the rejected one awaits TX completion");
    check(state.complete(1,cookie) && begin()==Error::None,"its completion releases the next attempt");
    state.reset();check(begin()==Error::None,"new exchange for ingress tests");
    auto rx=response();responseBytes[10]^=2;check(receive(rx)==Result::Ignore,"foreign AP ignored");
    rx=response();responseBytes[31]=255;check(receive(rx)==Result::Malformed,"malformed response IE rejected before commit");
    rx=response();put16(responseBytes+28,0xc000);check(receive(rx)==Result::Malformed,"zero AID rejected");
    // H2E-only (and HT/VHT/HE-only) APs list a BSS membership selector as a basic "rate".
    state.reset();check(begin()==Error::None,"new exchange for a membership selector");
    {const auto calls=firmware.calls;rx=response();responseBytes[41]=5;responseBytes[46]=0x80|123;rx.size=47;
     check(receive(rx)==Result::Associated && firmware.calls==calls+1 && firmware.last.rateCount==12,
           "SAE H2E-only selector is skipped, not treated as an unsupported basic rate");}
    state.reset();check(begin()==Error::None,"new exchange after the selector case");
    rx=response();put16(responseBytes+28,0xc000|2008);check(receive(rx)==Result::Malformed,"reserved AID rejected");
    rx=response();responseBytes[32]=0x81;check(receive(rx)==Result::Malformed,"unsupported mandatory rate rejected");
    rx=response(0,true);check(receive(rx)==Result::Malformed,"response privacy must match chosen profile");
    firmware.result=Error::Timeout;
    check(receive(response())==Result::FirmwareFailure && !state.associated(),"missing firmware acknowledgment cannot publish association");
    state.reset();r=request();r.bssid[5]^=1;check(begin()==Error::Invalid,"association peer cannot differ from authenticated peer");
    uint32_t cck=0,ofdm=0;const uint8_t basic[]={0x84,0xec};
    SupplicantAssociation::basicRates({basic,sizeof(basic)},cck,ofdm);
    check(cck==3 && ofdm==0x95,"Linux mandatory ACK fallback rates below selected basic rates");
    SupplicantAssociation::basicRates({nullptr,0},cck,ofdm);
    check(cck==15 && ofdm==0x15,"mandatory modulation fallback when no basic rates given");
    state.reset();r=request();firmware.result=Error::None;
    check(begin()==Error::None,"new exchange for AP reserved-bit compatibility");
    rx=response();put16(responseBytes+28,7);
    check(receive(rx)==Result::Associated && firmware.last.aid==7,"AID accepts omitted reserved high bits like net80211");
    for(unsigned flags=0;flags<256;++flags) {
        state.reset();check(begin()==Error::None,"fresh exchange for independent management flag fixture");
        rx=response();responseBytes[1]=static_cast<uint8_t>(flags);
        check(receive(rx)==((flags&~0x38U)?Result::Ignore:Result::Associated),"all association flag combinations follow management header contract");
    }
    // HT/VHT/WMM elements at mac80211's split points (mlme.c ieee80211_add_link_elems):
    // SSID, rates, extended rates, RSN, [HT], extended capabilities, [VHT],
    // RSNXE, [WMM]. Supplicant elements keep their order and bytes.
    {
        state.reset();r=request();r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;
        const uint8_t ext[]={127,8,0,0,0,0,0,0,0,0x40},rsnx[]={244,1,0x20};
        size_t n=0;std::memcpy(r.ies+n,rsn,sizeof(rsn));n+=sizeof(rsn);std::memcpy(r.ies+n,ext,sizeof(ext));n+=sizeof(ext);
        std::memcpy(r.ies+n,rsnx,sizeof(rsnx));n+=sizeof(rsnx);r.ieLength=static_cast<uint16_t>(n);
        uint8_t ht[28]={45,26,0xef,0x11,0x17,0xff,0xff},vht[14]={191,12,0xb0,0x71,0x90,0x03},wmm[9]={221,7,0,0x50,0xf2,2,0,1,0};
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9})==Error::None,"HT/VHT/WMM request staged");
        // 24 header + capability/listen 4, SSID 5, rates 10, extended rates 6.
        const auto f=state.frame();size_t pos=28+5+10+6;
        auto at=[&](const uint8_t *e,size_t size){const bool ok=pos+size<=f.size && !std::memcmp(f.data+pos,e,size);pos+=size;return ok;};
        check(at(rsn,sizeof(rsn)) && at(ht,28) && at(ext,sizeof(ext)) && at(vht,14) && at(rsnx,sizeof(rsnx)) && at(wmm,9) && pos==f.size,
              "RSN, HT, extended capabilities, VHT, RSNXE, WMM order");
        // #670 HE Capabilities directly after VHT (no supplicant element is
        // in mac80211's before_he list), before RSNXE and WMM.
        state.reset();
        uint8_t he[28]={255,26,35, 0x01,0x78,0x20,0x8a,0xc0,0xab};
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{he,28})==Error::None,"HT/VHT/HE/WMM request staged");
        const auto h=state.frame();pos=28+5+10+6;
        auto atH=[&](const uint8_t *e,size_t size){const bool ok=pos+size<=h.size && !std::memcmp(h.data+pos,e,size);pos+=size;return ok;};
        check(atH(rsn,sizeof(rsn)) && atH(ht,28) && atH(ext,sizeof(ext)) && atH(vht,14) && atH(he,28) && atH(rsnx,sizeof(rsnx)) &&
              atH(wmm,9) && pos==h.size,"RSN, HT, extended capabilities, VHT, HE, RSNXE, WMM order");
        state.reset();
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{nullptr,0},{wmm,9},nullptr,{he,28})==Error::Invalid,"HE without HT refused");
        he[1]=25;check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{he,28})==Error::Invalid,"malformed HE element refused");
        // #671 EHT Capabilities directly after HE, before RSNXE and WMM.
        he[1]=26;state.reset();
        const uint8_t eht[17]={255,15,108, 0x02,0, 0xcc,0x03,0x01,0x20,0x18,0x66,0,0,0x03, 0x22,0x22,0x22};
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{he,28},{eht,17})==Error::None,"HE/EHT request staged");
        const auto x=state.frame();pos=28+5+10+6;
        auto atX=[&](const uint8_t *e,size_t size){const bool ok=pos+size<=x.size && !std::memcmp(x.data+pos,e,size);pos+=size;return ok;};
        check(atX(rsn,sizeof(rsn)) && atX(ht,28) && atX(ext,sizeof(ext)) && atX(vht,14) && atX(he,28) && atX(eht,17) &&
              atX(rsnx,sizeof(rsnx)) && atX(wmm,9) && pos==x.size,"VHT, HE, EHT, RSNXE, WMM order");
        state.reset();
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{nullptr,0},{eht,17})==Error::Invalid,"EHT without HE refused");
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{he,28},{eht,16})==Error::Invalid,"malformed EHT element refused");
        // #673 HE 6 GHz Band Capabilities and the regulatory connectivity
        // element after HE, before EHT; on 6 GHz no HT/VHT, HE and HE 6 GHz required.
        {
            const uint8_t six[5]={255,3,59,0x3d,0x06},reg[4]={255,2,137,0x07};
            const auto low=r.frequency;r.frequency=p.frequency=6135;state.reset();
            check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{nullptr,0},{wmm,9},nullptr,{he,28},{eht,17},{six,5},{reg,4})==Error::None,
                  "6 GHz HE/EHT request staged");
            const auto y=state.frame();pos=28+5+10+6;
            auto atY=[&](const uint8_t *e,size_t size){const bool ok=pos+size<=y.size && !std::memcmp(y.data+pos,e,size);pos+=size;return ok;};
            check(atY(rsn,sizeof(rsn)) && atY(ext,sizeof(ext)) && atY(he,28) && atY(six,5) && atY(reg,4) && atY(eht,17) &&
                  atY(rsnx,sizeof(rsnx)) && atY(wmm,9) && pos==y.size,"HE, HE 6 GHz, regulatory connectivity, EHT order");
            state.reset();
            check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{nullptr,0},{wmm,9},nullptr,{he,28},{nullptr,0},{six,5})==Error::Invalid,"HT on 6 GHz refused");
            check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{nullptr,0},{wmm,9},nullptr,{he,28})==Error::Invalid,"6 GHz without HE 6 GHz capabilities refused");
            check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{nullptr,0},{wmm,9})==Error::Invalid,"6 GHz without HE refused");
            r.frequency=p.frequency=6140;check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{nullptr,0},{wmm,9},nullptr,{he,28},{nullptr,0},{six,5})==Error::Invalid,
                  "a frequency off the 6 GHz raster refused");
            r.frequency=p.frequency=low;
            check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{he,28},{nullptr,0},{six,5})==Error::Invalid,"HE 6 GHz element off 6 GHz refused");
            state.reset();
            check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{vht,14},{wmm,9},nullptr,{he,28},{nullptr,0},{nullptr,0},{reg,4})==Error::None,"regulatory connectivity on 5 GHz");
            state.reset();
        }
        state.reset();
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{vht,14},{nullptr,0})==Error::Invalid,"VHT without HT refused");
        ht[1]=25;check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{ht,28},{nullptr,0},{nullptr,0})==Error::Invalid,"malformed own element refused");
        ht[1]=26;
        check(state.begin(r,p,host,{rates,sizeof(rates)},0x431,0x20,{nullptr,0},{nullptr,0},{wmm,9})==Error::None,"WMM-only request");
        pos=28+5+10+6;const auto g=state.frame();
        check(g.size==pos+n+9 && !std::memcmp(g.data+g.size-9,wmm,9),"WMM after every non-vendor supplicant element");
        // Response elements reach the commit (valid during the callback).
        rx=response(0,true);responseBytes[46]=221;responseBytes[47]=0;rx.size=48;
        check(receive(rx)==Result::Associated && firmware.last.elements.size==18 && firmware.last.elements.data[0]==1 &&
              firmware.last.elements.data[16]==221,"response information elements handed to the commit");
    }
    {
        // #92 roaming: Reassociation Request with the Current AP, FT elements and RRM.
        static const uint8_t left[]={2,3,4,5,6,9};
        static const uint8_t ftRsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,4,0,0};
        static const uint8_t mde[]={54,3,0x12,0x34,1};
        uint8_t fte[84]={55,82};
        auto put=[&](std::initializer_list<Bytes> parts){r.ieLength=0;for(auto part:parts){std::memcpy(r.ies+r.ieLength,part.data,part.size);r.ieLength+=static_cast<uint32_t>(part.size);}};
        state.reset();r=request();r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;
        put({{ftRsn,sizeof(ftRsn)}});check(!SupplicantAssociation::valid(r),"FT-PSK without its mobility domain refused");
        put({{ftRsn,sizeof(ftRsn)},{mde,sizeof(mde)}});check(SupplicantAssociation::valid(r),"FT-PSK initial association with MDE");
        put({{ftRsn,sizeof(ftRsn)},{mde,sizeof(mde)},{fte,sizeof(fte)}});
        check(!SupplicantAssociation::valid(r),"an FTE belongs to a reassociation only");
        r.flags=BS_SUPPLICANT_ASSOC_REASSOCIATE;check(SupplicantAssociation::valid(r),"FT reassociation with MDE and FTE");
        fte[1]=40;put({{ftRsn,sizeof(ftRsn)},{mde,sizeof(mde)},{fte,42}});check(!SupplicantAssociation::valid(r),"short FTE refused");fte[1]=82;
        put({{rsn,sizeof(rsn)},{mde,sizeof(mde)}});check(!SupplicantAssociation::valid(r),"MDE without an FT AKM refused");
        r.flags=2;put({{rsn,sizeof(rsn)}});check(!SupplicantAssociation::valid(r),"unknown association flag refused");r.flags=0;
        put({{ftRsn,sizeof(ftRsn)},{mde,sizeof(mde)}});r.ies[19]=9;check(!SupplicantAssociation::valid(r),"FT-SAE requires PMF");
        r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;r.ies[20]=0xc0;check(SupplicantAssociation::valid(r),"FT-SAE with PMF");
        r.ies[19]=5;check(!SupplicantAssociation::valid(r),"802.1X-SHA256 carries no MDE");
        put({{rsn,sizeof(rsn)}});r.ies[19]=5;r.ies[20]=0xc0;check(SupplicantAssociation::valid(r),"WPA3-Enterprise 802.1X-SHA256 with PMF");
        r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;r.ies[20]=0;check(!SupplicantAssociation::valid(r),"802.1X-SHA256 requires PMF");
        {
            // PMKSA caching (#93): wpa_gen_wpa_ie_rsn puts one cached PMKID
            // after the capabilities, then BIP-CMAC-128 when PMF is in use.
            auto pmksa=[&](unsigned akm,uint16_t capabilities,unsigned count,unsigned present,bool bip){
                uint8_t e[64]={};std::memcpy(e,rsn,20);e[19]=static_cast<uint8_t>(akm);
                e[20]=static_cast<uint8_t>(capabilities);e[21]=static_cast<uint8_t>(capabilities>>8);
                size_t n=22;e[n++]=static_cast<uint8_t>(count);e[n++]=0;
                for(unsigned i=0;i<present*16;++i)e[n++]=static_cast<uint8_t>(0xa0+i);
                if(bip){e[n++]=0;e[n++]=15;e[n++]=172;e[n++]=6;}
                e[1]=static_cast<uint8_t>(n-2);put({{e,n}});
            };
            r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;
            pmksa(1,0,1,1,false);check(SupplicantAssociation::valid(r),"WPA2-Enterprise reconnect carries its cached PMKID");
            pmksa(1,0x80,1,1,true);check(SupplicantAssociation::valid(r),"cached PMKID then BIP-CMAC with optional PMF");
            pmksa(1,0,1,1,true);check(!SupplicantAssociation::valid(r),"BIP-CMAC after a PMKID needs MFPC");
            pmksa(1,0,2,1,false);check(!SupplicantAssociation::valid(r),"PMKID count beyond the element refused");
            r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF;
            pmksa(5,0xc0,1,1,true);check(SupplicantAssociation::valid(r),"WPA3-Enterprise reconnect with cached PMKID and BIP-CMAC");
            pmksa(5,0xc0,1,1,false);check(SupplicantAssociation::valid(r),"WPA3-Enterprise cached PMKID with the default BIP-CMAC");
            r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;
            pmksa(3,0,0,0,false);r.ieLength-=2;r.ies[1]-=2;
            std::memcpy(r.ies+r.ieLength,mde,sizeof(mde));r.ieLength+=sizeof(mde);
            check(SupplicantAssociation::valid(r),"FT-802.1X initial association with its MDE");
        }
        // Reassociation frame layout.
        r=request();r.security=BS_SUPPLICANT_SECURITY_RSN_CCMP;put({{ftRsn,sizeof(ftRsn)},{mde,sizeof(mde)},{fte,sizeof(fte)}});
        r.flags=BS_SUPPLICANT_ASSOC_REASSOCIATE;
        auto again=[&](const uint8_t *current,uint16_t capabilities=0x431){return state.begin(r,p,host,{rates,sizeof(rates)},capabilities,0x20,{},{},{},current);};
        check(again(nullptr)==Error::Invalid,"reassociation needs its Current AP");
        check(again(ap)==Error::Invalid,"Current AP is the BSS left, not the target");
        r.flags=0;check(again(left)==Error::Invalid,"a Current AP needs the REASSOCIATE flag");r.flags=BS_SUPPLICANT_ASSOC_REASSOCIATE;
        check(again(left)==Error::None && state.reassociation(),"reassociation staged");
        auto tx=state.frame();
        check(tx.data[0]==0x20 && !std::memcmp(tx.data+28,left,6) && tx.data[34]==0 && tx.data[35]==3,"Reassociation Request subtype and Current AP");
        auto e=state.elements();check(e.data==tx.data+34 && e.size==tx.size-34 && e.data[0]==0,"request elements start after the Current AP");
        check(!std::memcmp(tx.data+tx.size-sizeof(fte),fte,sizeof(fte)),"FTE preserved byte for byte");
        auto rx=response(0,true);check(receive(rx)==Result::Ignore,"an Association Response does not answer a reassociation");
        rx=response(0,true);responseBytes[0]=0x30;check(receive(rx)==Result::Associated,"Reassociation Response accepted");
        state.reset();r=request();check(begin()==Error::None && !state.reassociation() && state.elements().data==state.frame().data+28,"plain association elements at 28");
        rx=response();responseBytes[0]=0x30;check(receive(rx)==Result::Ignore,"a Reassociation Response does not answer an association");
        // RM Enabled Capabilities set the Radio Measurement capability bit.
        static const uint8_t rm[]={70,5,0x73,0,0,0,0};
        state.reset();r=request();put({{rm,sizeof(rm)}});
        check(SupplicantAssociation::valid(r) && again(nullptr,0x1421)==Error::None && (u16(state.frame().data+24)&0x1000),"RRM capability with RM element");
        state.reset();check(again(nullptr,0x421)==Error::None && !(u16(state.frame().data+24)&0x1000),"no RRM bit when the AP lacks RRM");
        state.reset();r.ieLength=0;check(again(nullptr,0x1421)==Error::None && !(u16(state.frame().data+24)&0x1000),"no RRM bit without the RM element");
        put({{rm,6}});r.ies[1]=4;check(!SupplicantAssociation::valid(r),"truncated RM element refused");
    }
    std::printf("PASS SupplicantAssociationTests checks=%u\n",checks);
}
