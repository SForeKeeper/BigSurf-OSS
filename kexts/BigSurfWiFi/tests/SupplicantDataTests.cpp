// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantData.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static Error send(void *,const wire::SecurityKey &){return Error::None;}
int main() {
    const uint8_t own[]={2,1,2,3,4,5},peer[]={2,6,7,8,9,10},source[]={2,11,12,13,14,15};
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};SupplicantSecurity security;SupplicantData data;
    uint8_t ethernet[4000]={},frame[4096]={},output[4096]={};
    std::memcpy(ethernet,source,6);std::memcpy(ethernet+6,own,6);ethernet[12]=8;ethernet[14]=0x45;
    auto tx=[&](size_t length=64){return SupplicantData::transmit({ethernet,length},own,peer,0x123,security,keys,frame,sizeof(frame));};
    check(!tx(),"unassociated data TX closed");security.associate(peer,false);check(!tx(),"open BSS remains closed before explicit grant");
    security.port(1,keys);check(tx()==82 && frame[0]==8 && frame[1]==1 && u16(frame+22)==0x1230 &&
        !std::memcmp(frame+4,peer,6) && !std::memcmp(frame+16,source,6) && frame[30]==8 && frame[32]==0x45,"authorized Ethernet converted to non-QoS ToDS SNAP");
    ethernet[12]=0x88;ethernet[13]=0x8e;check(!tx(),"network stack cannot send competing EAPOL");ethernet[12]=8;ethernet[13]=0;
    ethernet[6]^=2;check(!tx(),"foreign Ethernet source refused");ethernet[6]^=2;
    check(!tx(13) && !tx(3983),"Ethernet bounds validated before copy");
    check(tx(3982)==4000,"maximum firmware TX frame bounded");
    ethernet[12]=0;ethernet[13]=100;check(!tx(),"unsupported native LLC-length frames refused");
    ethernet[12]=0x81;ethernet[13]=0x37;check(tx()==82 && frame[29]==0xf8,"IPX bridge tunnel SNAP exception");ethernet[12]=8;ethernet[13]=0;
    tx();frame[1]=2;std::memcpy(frame+4,own,6);std::memcpy(frame+10,peer,6);std::memcpy(frame+16,source,6);
    auto rx=[&](size_t length=82,uint32_t status=3){return data.receive({frame,length},status,own,peer,security,keys,output,sizeof(output));};
    check(rx()==64 && !std::memcmp(output,own,6) && !std::memcmp(output+6,source,6) && output[12]==8 && output[14]==0x45,"FromDS frame converted directly to Ethernet");
    // Duplicate detection moved to RX ingress (BlockAck.hpp DuplicateFilter,
    // before reordering, as iwl_mld_is_dup); this layer checks only the PN.
    frame[1]|=8;check(rx()==64,"retry bit alone is not refused here");frame[1]=2;
    frame[10]^=2;check(!rx(),"foreign AP refused");frame[10]^=2;
    frame[4]^=2;check(!rx(),"foreign unicast receiver refused");frame[4]^=2;
    frame[1]=6;check(!rx(),"fragmented data refused");frame[1]=2;
    frame[22]|=1;check(!rx(),"fragment number refused");frame[22]&=~1U;
    frame[30]=0x88;frame[31]=0x8e;check(!rx(),"RX EAPOL never enters ordinary network or kernel handshake");frame[30]=8;frame[31]=0;
    frame[27]=1;check(!rx(),"unknown LLC OUI refused");frame[27]=0;
    check(!rx(31) && !rx(82,0x203),"short frame and cipher descriptor mismatch rejected");
    security.port(0,keys);check(!rx() && !tx(),"revocation immediately closes both directions");
    security.associate(peer,true);uint8_t key[16]={1};
    check(keys.install(0,false,key,16,0,0,nullptr,send)==Error::None && keys.install(1,true,key,16,4,0,nullptr,send)==Error::None,"CCMP PTK and GTK acknowledged");
    check(security.port(1,keys)==Error::None && tx()==82 && frame[1]==0x41,"RSN data requests firmware encryption");
    frame[1]=2;std::memcpy(frame+4,own,6);std::memcpy(frame+10,peer,6);std::memcpy(frame+16,source,6);
    check(!rx(),"unencrypted ordinary data rejected on RSN even with open port");
    std::memmove(frame+32,frame+24,58);std::memset(frame+24,0,8);frame[24]=1;frame[27]=0x20;frame[1]=0x42;
    check(!rx(90,0x203),"bad MIC never delivered");
    check(rx(90,0x243)==64 && output[14]==0x45,"protected RX strips verified IV and SNAP");
    check(!rx(90,0x243),"CCMP PN replay rejected before Ethernet delivery");
    frame[24]=2;check(rx(90,0x243)==64,"next encrypted unicast PN accepted");
    frame[4]=1;frame[27]=0x60;frame[24]=4;check(!rx(90,0x243),"GTK initial RSC enforced");
    frame[24]=5;check(rx(90,0x243)==64 && output[0]==1,"GTK multicast data delivered");
    frame[27]=0x20;frame[24]=6;check(!rx(90,0x243),"multicast cannot use pairwise key namespace");
    // A hardware de-aggregated A-MSDU: every subframe carries the PN of the
    // A-MSDU; later subframes may repeat it (RX_FLAG_ALLOW_SAME_PN).
    frame[4]=own[0];frame[27]=0x20;frame[24]=6;check(rx(90,0x243)==64,"PN 6");
    check(!rx(90,0x243),"repeated PN refused for a plain MPDU");
    check(data.receive({frame,90},0x243,own,peer,security,keys,output,sizeof(output),true)==64,"repeated PN allowed for a later subframe");
    frame[24]=5;check(!data.receive({frame,90},0x243,own,peer,security,keys,output,sizeof(output),true),"a lower PN is a replay even for a subframe");
    // Payload validation precedes the PN commit: a refused LLC header does
    // not consume PN 7, which then still delivers.
    frame[24]=7;frame[32]=1;check(!rx(90,0x243),"unknown LLC refused");frame[32]=0xaa;check(rx(90,0x243)==64,"PN 7 not consumed by the refused frame");
    // QoS Data TX on TID 0 (mac80211 ieee80211_set_qos_hdr): 26-byte header.
    uint8_t qos[4096]={};
    const auto qosSize=SupplicantData::transmit({ethernet,64},own,peer,0x456,security,keys,qos,sizeof(qos),0);
    check(qosSize==84 && qos[0]==0x88 && qos[1]==0x41 && u16(qos+22)==0x4560 && qos[24]==0 && qos[25]==0 &&
          qos[26]==0xaa && qos[32]==8 && qos[34]==0x45,"QoS Data TID 0 with SNAP after the QoS control");
    check(SupplicantData::transmit({ethernet,64},own,peer,1,security,keys,qos,sizeof(qos),5)==84 && qos[24]==5,"QoS TID in the QoS control");
    check(!SupplicantData::transmit({ethernet,64},own,peer,1,security,keys,qos,sizeof(qos),8),"TSPEC TIDs refused");
    check(!SupplicantData::transmit({ethernet,3981},own,peer,1,security,keys,qos,sizeof(qos),0) &&
          SupplicantData::transmit({ethernet,3980},own,peer,1,security,keys,qos,sizeof(qos),0)==4000,"QoS frame bound");
    // QoS Data RX (protected): header 26, CCMP header, SNAP.
    uint8_t q[4096]={};q[0]=0x88;q[1]=0x42;std::memcpy(q+4,own,6);std::memcpy(q+10,peer,6);std::memcpy(q+16,source,6);
    put16(q+22,0x500);q[24]=5;q[26]=8;q[29]=0x20;const uint8_t snap[8]={0xaa,0xaa,3,0,0,0,8,0};std::memcpy(q+34,snap,8);q[42]=0x45;
    check(data.receive({q,98},0x243,own,peer,security,keys,output,sizeof(output))==70 && output[12]==8 && output[14]==0x45,"QoS data RX");
    q[24]|=0x80;check(!data.receive({q,98},0x243,own,peer,security,keys,output,sizeof(output)),"A-MSDU Present needs the A-MSDU path");
    // Software A-MSDU (ieee80211_amsdu_to_8023s): two subframes, the first
    // padded to 4 bytes, each DA ours.
    uint8_t a[4096]={};std::memcpy(a,q,34);a[24]=0x80;a[26]=9;a[29]=0x20;
    size_t pos=34;
    auto subframe=[&](uint8_t marker,size_t payload){std::memcpy(a+pos,own,6);std::memcpy(a+pos+6,source,6);
        a[pos+12]=static_cast<uint8_t>((8+payload)>>8);a[pos+13]=static_cast<uint8_t>(8+payload);
        std::memcpy(a+pos+14,snap,8);a[pos+22]=marker;pos+=14+8+payload;};
    subframe(0x45,3);pos=(pos-34+3)/4*4+34;subframe(0x46,20);
    std::vector<std::vector<uint8_t>> out;
    auto emit=[&](Bytes e){out.push_back(std::vector<uint8_t>(e.data,e.data+e.size));};
    check(data.receiveAmsdu({a,pos},0x243,own,peer,security,keys,output,sizeof(output),emit)==2 && out.size()==2 &&
          out[0].size()==17 && out[0][14]==0x45 && out[1].size()==34 && out[1][14]==0x46 && !std::memcmp(out[1].data()+6,source,6),
          "A-MSDU subframes delivered as Ethernet frames");
    out.clear();check(!data.receiveAmsdu({a,pos},0x243,own,peer,security,keys,output,sizeof(output),emit) && out.empty(),"A-MSDU PN replay");
    a[26]=10;a[34]^=2;check(!data.receiveAmsdu({a,pos},0x243,own,peer,security,keys,output,sizeof(output),emit) && out.empty(),
          "a foreign subframe DA drops the whole A-MSDU (and its LLC-as-DA forgery)");
    a[34]^=2;check(data.receiveAmsdu({a,pos},0x243,own,peer,security,keys,output,sizeof(output),emit)==2,"PN 10 not consumed by the refused A-MSDU");
    keys.invalidate();check(!tx() && !rx(90,0x243),"key failure closes TX and RX despite prior grant");
    std::printf("PASS SupplicantDataTests checks=%u\n",checks);
}
