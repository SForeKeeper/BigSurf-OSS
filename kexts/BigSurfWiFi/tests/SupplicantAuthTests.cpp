// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantAuth.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static const uint8_t ap[6]={2,3,4,5,6,7},host[6]={2,8,9,10,11,12};
static BSSupplicantAuth request() {
    BSSupplicantAuth auth={};auth.lease={1,sizeof(auth.lease),1};auth.cookie=1;auth.frequency=5180;
    auth.length=30;auth.ssidLength=3;std::memcpy(auth.ssid,"AP1",3);std::memcpy(auth.bssid,ap,6);
    auth.frame[0]=0xb0;std::memcpy(auth.frame+4,ap,6);std::memcpy(auth.frame+10,host,6);std::memcpy(auth.frame+16,ap,6);
    put16(auth.frame+26,1);return auth;
}
int main() {
    SupplicantAuth state;auto auth=request();uint64_t cookie=0;
    check(SupplicantAuth::valid(auth,host),"Open System request valid");
    // #673 6 GHz channel centres (5955 + 20 n MHz up to 7115) are accepted.
    auth.frequency=6135;check(SupplicantAuth::valid(auth,host),"6 GHz channel 37 valid");
    auth.frequency=7115;check(SupplicantAuth::valid(auth,host),"6 GHz channel 233 valid");
    auth.frequency=6140;check(!SupplicantAuth::valid(auth,host),"off the 6 GHz raster refused");
    auth.frequency=5935;check(!SupplicantAuth::valid(auth,host),"5935 MHz (channel 2) refused");auth.frequency=5180;
    check(!state.transmitFrame().data && !state.complete(1,cookie),"no invented TX before request");
    check(state.stage(auth,host)==Error::None && state.selected() && state.pending(),"request copied and peer selected");
    check(!state.transmitFrame().data,"firmware protection start is mandatory");
    ++auth.cookie;check(state.stage(auth,host)==Error::Busy,"device ownership prevents overwrite");
    state.protectedSessionStarted();auto frame=state.transmitFrame();
    check(frame.size==30 && !u16(frame.data+22) && state.transmitted(),"first frame starts sequence zero");
    check(!state.transmitFrame().data && !state.complete(2,cookie),"no duplicate TX or cumulative ACK fabrication");
    check(state.complete(1,cookie) && cookie==1 && !state.pending(),"exact completion returns original cookie");
    auth.cookie=1;check(state.stage(auth,host)==Error::Invalid,"repeated cookie refused");
    auth.cookie=2;check(state.stage(auth,host)==Error::None,"next frame may follow completion");
    frame=state.transmitFrame();check(u16(frame.data+22)==16,"802.11 sequence advances independently of cookie");
    check(state.complete(1,cookie) && cookie==2,"second completion owns correct frame");
    auth.cookie=3;auth.frequency=5200;check(state.stage(auth,host)==Error::Busy,"peer/channel change requires disconnect");auth.frequency=5180;
    auth.frame[4]^=2;check(!SupplicantAuth::valid(auth,host),"spoofed receiver refused");auth=request();
    auth.frame[10]^=2;check(!SupplicantAuth::valid(auth,host),"spoofed source refused");auth=request();
    auth.frame[0]=0xc0;check(!SupplicantAuth::valid(auth,host),"selector cannot inject arbitrary management subtype");auth=request();
    auth.frame[1]=0x40;check(!SupplicantAuth::valid(auth,host),"protected auth refused");auth=request();
    auth.length=4001;check(!SupplicantAuth::valid(auth,host),"oversized frame refused");auth=request();
    auth.ssidLength=33;check(!SupplicantAuth::valid(auth,host),"SSID bounds checked");auth=request();
    auth.cookie=3;put16(auth.frame+24,3);put16(auth.frame+28,126);auth.length=36;
    for(unsigned i=30;i<36;++i)auth.frame[i]=i;
    check(state.stage(auth,host)==Error::None,"SAE H2E commit accepted as opaque supplicant payload");
    frame=state.transmitFrame();check(frame.size==36 && u16(frame.data+28)==126 && frame.data[35]==35,"SAE bytes not rewritten");
    check(state.complete(1,cookie),"SAE completion");
    uint8_t reply[36];std::memcpy(reply,auth.frame,sizeof(reply));
    std::memcpy(reply+4,host,6);std::memcpy(reply+10,ap,6);
    check(state.accepts({reply,sizeof(reply)},5180,host),"matching SAE response accepted");
    reply[1]=8;check(state.accepts({reply,sizeof(reply)},5180,host),"AP retry bit accepted for supplicant retransmission handling");
    for(unsigned flags=0;flags<256;++flags) {
        reply[1]=static_cast<uint8_t>(flags);
        check(state.accepts({reply,sizeof(reply)},5180,host)==!(flags&~0x38U),"all authentication flag combinations follow management header contract");
    }
    reply[1]=8;
    reply[10]^=2;check(!state.accepts({reply,sizeof(reply)},5180,host),"foreign AP cannot feed authentication");reply[10]^=2;
    check(!state.accepts({reply,sizeof(reply)},5200,host) && !state.accepts({reply,29},5180,host),"wrong channel and short reply rejected");
    put16(reply+24,0);check(!state.accepts({reply,sizeof(reply)},5180,host),"wrong auth algorithm rejected");
    state.reset();check(!state.selected() && !state.accepts({reply,sizeof(reply)},5180,host),"reset invalidates old exchange");
    {
        // 802.11r over the air: algorithm 2, one request carrying MDE/FTE/RSNE.
        SupplicantAuth ft;auto request2=request();put16(request2.frame+24,2);
        static const uint8_t elements[]={54,3,0x12,0x34,1,55,2,0,0};
        std::memcpy(request2.frame+30,elements,sizeof(elements));request2.length=30+sizeof(elements);
        check(SupplicantAuth::valid(request2,host),"FT authentication request valid");
        put16(request2.frame+26,2);check(!SupplicantAuth::valid(request2,host),"FT request is transaction 1");put16(request2.frame+26,1);
        put16(request2.frame+28,1);check(!SupplicantAuth::valid(request2,host),"FT request carries status 0");put16(request2.frame+28,0);
        put16(request2.frame+24,1);check(!SupplicantAuth::valid(request2,host),"Shared Key stays refused");put16(request2.frame+24,2);
        check(ft.stage(request2,host)==Error::None,"FT request staged");ft.protectedSessionStarted();
        auto sent=ft.transmitFrame();check(sent.size==request2.length && !std::memcmp(sent.data+30,elements,sizeof(elements)),"FT elements sent unchanged");
        uint8_t answer[39];std::memcpy(answer,sent.data,sizeof(answer));std::memcpy(answer+4,host,6);std::memcpy(answer+10,ap,6);
        put16(answer+26,2);check(ft.accepts({answer,sizeof(answer)},5180,host),"FT response (transaction 2) accepted");
        put16(answer+26,1);check(!ft.accepts({answer,sizeof(answer)},5180,host),"FT transaction 1 from the AP ignored");
        put16(answer+26,2);put16(answer+24,0);check(!ft.accepts({answer,sizeof(answer)},5180,host),"Open System reply to FT ignored");
    }
    std::printf("PASS SupplicantAuthTests checks=%u\n",checks);
}
