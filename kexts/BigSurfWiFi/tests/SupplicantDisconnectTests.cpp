// SPDX-License-Identifier: BSD-3-Clause
#include "SupplicantDisconnect.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
int main() {
    const uint8_t own[]={2,1,2,3,4,5},peer[]={2,6,7,8,9,10};
    BSSupplicantDeauthenticate request={};request.reason=3;std::memcpy(request.peer,peer,6);
    SupplicantDisconnect disconnect;
    check(disconnect.begin(request,own,peer,0x123),"selected peer deauthentication accepted");auto bytes=disconnect.frame();
    check(bytes.size==26 && bytes.data[0]==0xc0 && bytes.data[1]==0 && u16(bytes.data+22)==0x1230 && u16(bytes.data+24)==3 &&
          !std::memcmp(bytes.data+4,peer,6) && !std::memcmp(bytes.data+10,own,6) && !std::memcmp(bytes.data+16,peer,6),"exact non-PMF management frame");
    check(!disconnect.begin(request,own,peer,0),"one device-owned deauthentication at a time");
    check(!disconnect.complete(0) && !disconnect.complete(2) && disconnect.pending(),"invalid TX reclaim cannot finish disconnect");
    check(disconnect.complete(1) && !disconnect.pending() && !disconnect.complete(1),"completion exactly once");
    request.peer[5]^=1;check(!disconnect.begin(request,own,peer,0),"cannot deauthenticate a foreign peer");request.peer[5]^=1;
    request.reason=0;check(!SupplicantDisconnect::valid(request),"zero reason rejected");request.reason=65536;check(!SupplicantDisconnect::valid(request),"oversized reason rejected");
    request.reason=3;request.reserved2[1]=1;check(!SupplicantDisconnect::valid(request),"reserved bytes rejected");request.reserved2[1]=0;
    request.peer[0]|=1;check(!SupplicantDisconnect::valid(request),"group peer refused");request.peer[0]&=~1;
    request.flags=BS_SUPPLICANT_DEAUTH_ROAM;check(SupplicantDisconnect::valid(request),"roam teardown flag accepted");
    request.flags=2;check(!SupplicantDisconnect::valid(request),"unknown deauthentication flag rejected");request.flags=0;
    check(disconnect.begin(request,own,peer,65535) && u16(disconnect.frame().data+22)==0xfff0,"sequence wrap encoded");
    disconnect.reset();check(!disconnect.pending(),"epoch reset cancels old completion");
    uint8_t received[29]={0xc0};std::memcpy(received+4,own,6);std::memcpy(received+10,peer,6);std::memcpy(received+16,peer,6);put16(received+24,3);
    BSSupplicantDisconnected loss={};
    auto parse=[&](size_t size=26){return peerDisconnect({received,size},5180,5180,own,peer,loss);};
    check(parse() && loss.reason==3 && loss.source==0 && !std::memcmp(loss.peer,peer,6),"AP deauthentication preserves peer and reason");
    received[0]=0xa0;check(parse() && loss.source==1,"AP disassociation distinguished");received[0]=0xc0;
    received[1]=8;check(parse(),"retried complete management frame permitted");
    for(auto flag:{16,32,56}) {received[1]=flag;check(parse(),"mutable PMF AAD flags permitted");}
    for(auto flag:{1,2,4,64,128}) {received[1]=flag;check(!parse(),"unsupported management flags rejected");}
    received[1]=0;received[22]=1;check(!parse(),"fragmented management sequence rejected");received[22]=0;
    for(auto offset:{4,10,16}){received[offset+5]^=1;check(!parse(),"foreign receiver/AP/BSSID rejected");received[offset+5]^=1;}
    std::memset(received+4,255,6);check(parse(),"AP broadcast deauthentication accepted");std::memcpy(received+4,own,6);
    check(!peerDisconnect({received,26},2412,5180,own,peer,loss),"off-channel loss rejected");
    put16(received+24,0);check(!parse(),"reserved zero reason rejected");put16(received+24,65535);check(parse(),"unknown nonzero reason preserved");
    check(!parse(25) && !parse(27),"truncated reason or IE rejected");received[26]=221;received[27]=1;
    check(parse(29) && !parse(28),"complete trailing IEs only");
    uint8_t missed[20]={};put32(missed+12,255);
    check(missedBeacons({missed,19},0)==BeaconLoss::Malformed,"missed beacon minimum v5 size");
    {uint8_t longer[28]={};std::memcpy(longer,missed,sizeof missed);
     check(missedBeacons({longer,sizeof longer},0)==BeaconLoss::Connected,"missed beacon accepts appended firmware fields");}
    put32(missed,1);check(missedBeacons({missed,20},0)==BeaconLoss::Unrelated,"foreign firmware link ignored");put32(missed,0);
    put32(missed+4,8);put32(missed+8,18);check(missedBeacons({missed,20},0)==BeaconLoss::Connected,"below short threshold");
    put32(missed+4,9);check(missedBeacons({missed,20},0)==BeaconLoss::LowSignal,"short threshold is signal loss not disconnect");
    put32(missed+4,5);put32(missed+8,19);check(missedBeacons({missed,20},0)==BeaconLoss::Connected,"recent RX retains connection despite missed beacons");
    put32(missed+4,6);check(missedBeacons({missed,20},0)==BeaconLoss::Lost,"Linux long/since-RX thresholds cause connection loss");
    uint8_t raw[90]={};put16(raw,26);put32(raw+12,3);raw[64]=0xc0;
    check(disconnectMpdu({0,0xc1},{raw,90}),"deauthentication retained during RX data fence");
    raw[64]=0xa0;check(disconnectMpdu({0,0xc1},{raw,90}),"disassociation retained during RX data fence");
    raw[64]=8;check(!disconnectMpdu({0,0xc1},{raw,90}),"ordinary data remains suppressed");raw[64]=0xc0;
    check(!disconnectMpdu({0,0xc1},{raw,89}) && !disconnectMpdu({3,0xc1},{raw,90}),"descriptor size and group validated");
    put32(raw+12,0);check(!disconnectMpdu({0,0xc1},{raw,90}),"bad CRC not classified critical");put32(raw+12,3);
    put16(raw,27);check(!disconnectMpdu({0,0xc1},{raw,90}),"out-of-bounds MPDU not classified critical");
    std::printf("PASS SupplicantDisconnectTests checks=%u\n",checks);
}
