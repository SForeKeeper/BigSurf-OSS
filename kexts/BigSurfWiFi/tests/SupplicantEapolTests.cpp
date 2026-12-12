// SPDX-License-Identifier: BSD-3-Clause
#include "src/SupplicantEapol.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static Error send(void *,const wire::SecurityKey &){return Error::None;}
int main() {
    const uint8_t own[]={2,1,2,3,4,5},peer[]={2,6,7,8,9,10},pae[]={1,0x80,0xc2,0,0,3};
    BSSupplicantEapol request={};request.cookie=1;request.length=8;request.noEncrypt=1;
    std::memcpy(request.destination,peer,6);const uint8_t payload[]={2,3,0,4,0x11,0x22,0x33,0x44};
    std::memcpy(request.data,payload,sizeof(payload));SupplicantEapol control;
    check(control.begin(request,own,peer,0x123,false)==Error::None,"preauthorization plaintext EAPOL accepted");
    auto frame=control.frame();
    check(frame.size==40 && frame.data[0]==8 && frame.data[1]==1 && u16(frame.data+22)==0x1230 &&
          !std::memcmp(frame.data+4,peer,6) && !std::memcmp(frame.data+10,own,6) &&
          !std::memcmp(frame.data+16,peer,6) && !std::memcmp(frame.data+32,payload,8),"ToDS SNAP frame and sequence encoded");
    request.data[4]=0xff;check(frame.data[36]==0x11,"frame owns copied service payload");request.data[4]=0x11;
    check(control.begin(request,own,peer,0,false)==Error::Busy,"no overwrite while device owns frame");
    uint64_t cookie=0;check(!control.complete(0,cookie) && !control.complete(2,cookie) && control.pending(),"only exact single-frame completion accepted");
    check(control.complete(1,cookie) && cookie==1 && !control.pending(),"real completion releases control frame");
    check(!control.complete(1,cookie),"duplicate completion rejected");
    check(control.begin(request,own,peer,0,false)==Error::Invalid,"cookie replay rejected");
    request.cookie=2;request.noEncrypt=0;
    check(control.begin(request,own,peer,0,false)==Error::NotReady,"encrypted TX requires acknowledged PTK");
    check(control.begin(request,own,peer,0,true)==Error::None && control.frame().data[1]==0x41,"firmware encryption selected without host IV");
    control.complete(1,cookie);request.cookie=3;request.noEncrypt=2;
    check(control.begin(request,own,peer,0,true)==Error::Invalid,"encryption flag bounded");request.noEncrypt=1;
    request.reserved[1]=1;check(control.begin(request,own,peer,0,true)==Error::Invalid,"reserved fields refused");request.reserved[1]=0;
    request.length=3;check(control.begin(request,own,peer,0,true)==Error::Invalid,"short EAPOL refused");
    request.length=BS_SUPPLICANT_MAX_EAPOL+1;check(control.begin(request,own,peer,0,true)==Error::Invalid,"oversized EAPOL refused before copy");
    request.length=8;request.data[3]=9;check(control.begin(request,own,peer,0,true)==Error::Invalid,"truncated EAPOL body refused");request.data[3]=4;
    std::memset(request.destination,0,6);check(control.begin(request,own,peer,0,true)==Error::Invalid,"zero destination refused");
    std::memset(request.destination,0xff,6);check(control.begin(request,own,peer,0,true)==Error::Invalid,"unrelated group destination refused");
    std::memcpy(request.destination,pae,6);check(control.begin(request,own,peer,0,true)==Error::None,"PAE group accepted");control.complete(1,cookie);
    request.cookie=4;request.length=BS_SUPPLICANT_MAX_EAPOL;request.data[2]=0x0f;request.data[3]=0x7c;
    check(control.begin(request,own,peer,0xffff,true)==Error::None && control.frame().size==4000 && u16(control.frame().data+22)==0xfff0,"maximum frame and sequence wrap bounded");control.complete(1,cookie);
    request.length=8;request.data[2]=0;request.data[3]=4;request.cookie=5;
    check(control.begin(request,own,peer,0,true)==Error::None,"barrier frame staged");
    unsigned polls=0,pauses=0;bool installed=false;
    check(control.wait([&](){++polls;if(polls==3)control.complete(1,cookie);return true;},[](){return true;},[&](){++pauses;check(!installed,"key cannot overtake pending control TX");})==Error::None && polls==3 && pauses==2,"barrier waits for actual completion");
    installed=true;check(!control.pending(),"key mutation can follow barrier");
    ++request.cookie;control.begin(request,own,peer,0,true);polls=pauses=0;
    check(control.wait([&](){++polls;return true;},[](){return true;},[&](){++pauses;},3)==Error::Timeout && polls==3 && pauses==3 && control.pending(),"missing completion is bounded and remains device owned");
    check(control.wait([](){return false;},[](){return true;},[](){})==Error::NotReady,"nested or unavailable dispatcher fails barrier");
    check(control.wait([&](){control.reset();return true;},[](){return false;},[](){})==Error::NotReady,"generation reset never masquerades as completion");
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};uint8_t output[BS_SUPPLICANT_MAX_EAPOL+8]={},rx[4100]={};bool encrypted=false;
    rx[0]=8;rx[1]=2;std::memcpy(rx+4,own,6);std::memcpy(rx+10,peer,6);std::memcpy(rx+16,peer,6);
    const uint8_t snap[]={0xaa,0xaa,3,0,0,0,0x88,0x8e};std::memcpy(rx+24,snap,8);std::memcpy(rx+32,payload,8);
    auto receive=[&](size_t length=40,uint32_t status=3){return SupplicantEapol::receive({rx,length},status,own,peer,keys,output,sizeof(output),encrypted);};
    check(receive()==16 && !encrypted && !std::memcmp(output,peer,6) && !std::memcmp(output+8,payload,8),"RX converts expected AP EAPOL into private envelope");
    check(receive(60)==16,"Ethernet padding excluded from delivered EAPOL");
    check(!receive(39),"truncated RX body rejected");check(!receive(40,2),"bad RX CRC rejected");check(!receive(40,0x203),"plaintext frame with encrypted descriptor rejected");
    rx[31]=0;check(!receive(),"ordinary data cannot pass EAPOL channel");rx[31]=0x8e;
    rx[10]^=2;check(!receive(),"wrong transmitter rejected");rx[10]^=2;
    rx[4]^=2;check(!receive(),"wrong receiver rejected");std::memcpy(rx+4,pae,6);check(receive()==16,"PAE receiver accepted");std::memcpy(rx+4,own,6);
    rx[16]|=1;check(!receive(),"group source refused");rx[16]&=~1U;
    rx[1]=1;check(!receive(),"ToDS input refused");rx[1]=6;check(!receive(),"fragmented RX refused");rx[1]=2;
    rx[22]=1;check(!receive(),"noninitial fragment refused");rx[22]=0;
    rx[1]=0x82;check(!receive(),"unexpected HT control refused");rx[1]=2;
    std::memmove(rx+26,rx+24,16);rx[0]=0x88;rx[24]=rx[25]=0;
    check(receive(42)==16,"QoS EAPOL payload parsed");rx[24]=0x80;check(!receive(42),"A-MSDU cannot bypass controlled port");rx[24]=0;
    std::memmove(rx+34,rx+26,16);std::memset(rx+26,0,8);rx[26]=1;rx[29]=0x20;rx[1]=0x42;
    check(!receive(50,0x243),"protected EAPOL requires installed key");uint8_t key[16]={1};
    check(keys.install(0,false,key,16,0,0,nullptr,send)==Error::None,"install production CCMP owner");
    check(!receive(50,0x203),"bad MIC never exposed");
    check(receive(50,0x243)==16 && encrypted,"MIC verified EAPOL reports encrypted");
    check(!receive(50,0x243),"CCMP replay rejected");rx[26]=2;check(receive(50,0x243)==16,"next PN accepted");
    rx[24]=1;rx[26]=1;check(receive(50,0x243)==16,"independent QoS replay counter");
    keys.invalidate();rx[26]=3;check(!receive(50,0x243),"faulted key owner closes EAPOL too");
    std::printf("PASS SupplicantEapolTests checks=%u\n",checks);
}
