// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantManagement.hpp"
#include "SupplicantDisconnect.hpp"
#include <openssl/evp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static const uint8_t own[]={2,1,2,3,4,5},peer[]={2,6,7,8,9,10},key[16]={1,2,3,4};
static Error firmware(void *,const wire::SecurityKey &){return Error::None;}
static uint8_t frame[80];
static Bytes packet(unsigned subtype=0xc0,bool encrypted=false,uint64_t pn=1) {
    std::memset(frame,0,sizeof(frame));frame[0]=subtype;frame[1]=encrypted?0x40:0;
    std::memcpy(frame+4,own,6);std::memcpy(frame+10,peer,6);std::memcpy(frame+16,peer,6);
    unsigned offset=24;
    if(encrypted){frame[24]=pn;frame[25]=pn>>8;frame[27]=0x20;
        for(unsigned i=0;i<4;++i)frame[28+i]=pn>>(16+8*i);offset+=8;}
    frame[offset]=subtype==0xd0?8:6;frame[offset+1]=0;
    if(subtype==0xd0){frame[offset+2]=0x12;frame[offset+3]=0x34;}
    return {frame,offset+(subtype==0xd0?4U:2U)};
}
static Bytes bip(uint64_t pn) {
    packet();std::memset(frame+4,255,6);frame[26]=76;frame[27]=16;put16(frame+28,4);
    for(unsigned i=0;i<6;++i)frame[30+i]=pn>>(8*i);
    uint8_t input[40]={0xc0,0},digest[16];size_t size=0;
    std::memcpy(input+2,frame+4,18);std::memcpy(input+20,frame+24,20);
    check(EVP_Q_mac(nullptr,"CMAC",nullptr,"AES-128-CBC",nullptr,key,16,input,sizeof(input),digest,16,&size) && size==16,
          "independent AP CMAC");std::memcpy(frame+36,digest,8);return {frame,44};
}
int main() {
    using Rx=SupplicantManagement::Rx;
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};IntegrityKeys integrity;uint8_t output[80];size_t length;bool verified;
    auto receive=[&](Bytes p,uint32_t status=3,bool pmf=true,size_t capacity=sizeof(output)) {
        return SupplicantManagement::receive(p,status,pmf,own,peer,keys,integrity,output,capacity,length,verified);
    };
    check(receive(packet())==Rx::Accepted && !verified && length==26,"before PTK, ordinary AP disconnect remains valid");
    check(keys.install(0,false,key,16,0,0,nullptr,firmware,true)==Error::None &&
          integrity.install(4,key,16,0,nullptr,firmware)==Error::None,"install production PMF key owners");
    check(receive(packet())==Rx::Unprotected && !verified && length==26 && output[24]==6,
          "spoofable deauthentication reports SA Query input, not connection loss");
    check(receive(packet(0xa0))==Rx::Unprotected,"unprotected disassociation also requires SA Query");
    check(receive(packet(0xd0))==Rx::Drop,"unprotected robust action cannot satisfy SA Query");
    auto p=packet(0xd0);frame[24]=4;check(receive(p)==Rx::Ignore,"public action not mistaken for protected robust management");
    check(receive(packet(0xc0,true,1),0x243,true,25)==Rx::Drop && !verified && !length,
          "short output rejected before replay counter update");
    check(receive(packet(0xc0,true,1),0x243)==Rx::Accepted && verified && length==26 && !output[1] && output[24]==6,
          "CCMP-verified deauthentication removes IV and records protection");
    BSSupplicantDisconnected loss={};check(peerDisconnect({output,length},5180,5180,own,peer,loss) && loss.reason==6,
          "normalized protected disconnect reaches actual connection-loss parser");
    check(receive(packet(0xc0,true,1),0x243)==Rx::Drop,"protected disconnect replay rejected");
    check(receive(packet(0xd0,true,100),0x203)==Rx::Drop && receive(packet(0xd0,true,2),0x243)==Rx::Accepted &&
          verified && length==28 && output[24]==8 && output[26]==0x12,"bad hardware MIC cannot poison management PN; SA Query body retained");
    p=packet(0xa0,true,3);frame[4]|=1;check(receive(p,0x243)==Rx::Drop,"CCMP cannot replace group integrity protection");
    check(receive(bip(1),3,true,25)==Rx::Drop && receive(bip(1))==Rx::Accepted && verified && length==26,
          "real group CMAC checked, MMIE stripped, short output does not consume IPN");
    check(receive({frame,44})==Rx::Drop,"group IPN replay rejected");
    p=bip(100);frame[43]^=1;check(receive(p,0x243)==Rx::Drop,"hardware MIC success cannot override bad software BIP CMAC");
    check(receive(bip(2))==Rx::Accepted && verified,"bad group MIC leaves IPN unchanged");
    p=packet();std::memset(frame+4,255,6);check(receive(p)==Rx::Unprotected,"missing group MMIE cannot force disconnect");
    p=packet();frame[10]^=2;check(receive(p)==Rx::Drop,"foreign transmitter ignored");
    check(receive(packet(),0)==Rx::Drop,"bad CRC cannot trigger SA Query");
    check(receive(packet(),3,false)==Rx::Accepted && !verified,"non-PMF profile retains plaintext disconnect");
    check(receive(packet(0xc0,true,3),0x243,false)==Rx::Drop,"non-PMF profile cannot claim protected management");
    SupplicantManagement tx;BSSupplicantManagement request={};request.cookie=1;request.frequency=5180;request.length=28;
    request.frame[0]=0xd0;std::memcpy(request.frame+4,peer,6);std::memcpy(request.frame+10,own,6);std::memcpy(request.frame+16,peer,6);
    request.frame[24]=8;request.frame[26]=0x12;request.frame[27]=0x34;
    auto begin=[&](bool protectedKey=true,bool pmf=true){return tx.begin(request,own,peer,5180,0x123,pmf,protectedKey);};
    check(begin(false)==Error::Invalid && !tx.pending(),"SA Query cannot transmit without acknowledged MFP PTK");
    check(begin()==Error::None && tx.pending() && tx.frame().size==28 && tx.frame().data[1]==0x40 &&
          u16(tx.frame().data+22)==0x1230 && tx.frame().data[26]==0x12,"SA Query protected bit/sequence encoded; transaction ID retained");
    request.frame[26]=0xff;check(tx.frame().data[26]==0x12 && begin()==Error::Busy,"TX owns immutable frame copy");
    uint64_t cookie=0;check(!tx.complete(2,cookie) && tx.pending() && tx.complete(1,cookie) && cookie==1 &&
          !tx.complete(1,cookie),"one real firmware completion publishes original cookie exactly once");
    check(begin()==Error::Invalid,"completed TX cookie cannot replay");request.cookie=2;
    request.frame[25]=1;check(begin()==Error::None,"SA Query response shares protected TX path");tx.reset();
    request.frame[25]=2;check(begin()==Error::Invalid,"unsupported SA Query action rejected");request.frame[25]=0;
    request.frame[24]=4;check(begin()==Error::Invalid,"unimplemented action cannot use this IPC");request.frame[24]=8;
    request.frame[1]=0x40;check(begin()==Error::Invalid,"userspace cannot supply pre-encrypted management frame");request.frame[1]=0;
    request.length=27;check(begin()==Error::Invalid,"truncated transaction ID rejected");request.length=28;
    request.frequency=2412;check(begin()==Error::Invalid,"off-channel SA Query rejected");
    request.frequency=5180;tx.reset();request.cookie=3;
    check(begin(false,false)==Error::Invalid,"SA Query needs negotiated PMF");
    // 802.11v BSS Transition Management Response (WNM 10/8): status, delay, target BSSID.
    request.frame[24]=10;request.frame[25]=8;request.frame[26]=1;request.frame[27]=0;request.frame[28]=0;
    std::memcpy(request.frame+29,peer,6);request.length=35;
    check(begin(false,false)==Error::None && !tx.protectedFrame() && tx.frame().size==35 && tx.frame().data[1]==0 &&
          !std::memcmp(tx.frame().data+29,peer,6),"BTM response goes out plain without PMF");
    tx.reset();request.cookie=4;
    check(begin(false,true)==Error::Invalid,"PMF association sends no robust action before its key");
    check(begin(true,true)==Error::None && tx.protectedFrame() && tx.frame().data[1]==0x40,"BTM response protected under PMF");
    tx.reset();request.cookie=5;
    // 802.11k Neighbor Report Request (RRM 5/4) with a dialog token.
    request.frame[24]=5;request.frame[25]=4;request.frame[26]=7;request.length=27;
    check(begin(false,false)==Error::None && tx.frame().size==27 && tx.frame().data[24]==5,"neighbor report request accepted");
    tx.reset();request.cookie=6;
    request.length=25;check(begin(false,false)==Error::Invalid,"action without an action code rejected");request.length=27;
    request.frame[24]=4;check(begin(false,false)==Error::Invalid,"public actions stay outside this IPC");
    request.frame[24]=6;check(begin(true,true)==Error::Invalid,"FT over-the-DS action not offered");
    request.length=BS_SUPPLICANT_MAX_TX_FRAME+1;request.frame[24]=10;
    check(begin(false,false)==Error::Invalid,"oversized action rejected");
    std::printf("PASS SupplicantManagementTests checks=%u\n",checks);
}
