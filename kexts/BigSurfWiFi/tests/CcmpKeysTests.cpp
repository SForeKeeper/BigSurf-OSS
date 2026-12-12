// SPDX-License-Identifier: BSD-3-Clause
// Production key owner with only synchronous firmware submission substituted.
#include "CcmpKeys.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *name) {++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",name);std::exit(1);}}
struct Firmware {
    unsigned calls=0;Error result=Error::None;wire::SecurityKey last={};
    static Error send(void *context,const wire::SecurityKey &command) {
        auto &self=*static_cast<Firmware *>(context);++self.calls;self.last=command;return self.result;
    }
};
static const uint8_t ap[6]={2,3,4,5,6,7},host[6]={2,8,9,10,11,12};
static uint8_t frame[42];
static Bytes packet(uint64_t pn,unsigned id=0,bool group=false,unsigned tid=0,bool qos=false) {
    std::memset(frame,0,sizeof(frame));frame[0]=qos?0x88:8;frame[1]=0x42;
    std::memcpy(frame+4,host,6);if(group)frame[4]=1;
    std::memcpy(frame+10,ap,6);frame[24]=static_cast<uint8_t>(tid);
    auto *iv=frame+(qos?26:24);iv[0]=pn;iv[1]=pn>>8;iv[3]=(id<<6)|0x20;
    for(unsigned i=0;i<4;++i)iv[i+4]=pn>>(16+8*i);
    return {frame,sizeof(frame)};
}
int main() {
    CcmpKeys::Bank ptk,gtk;CcmpKeys keys{ptk,gtk};Firmware firmware;uint8_t key[16],other[16];
    for(unsigned i=0;i<16;++i){key[i]=i+1;other[i]=i+21;}
    auto install=[&](unsigned id,bool group,const uint8_t *material,uint64_t rx=0,uint64_t tx=0) {
        return keys.install(id,group,material,16,rx,tx,&firmware,Firmware::send);
    };
    auto receive=[&](Bytes bytes,uint32_t status=0x243){return keys.receive(bytes,status,ap,host);};
    check(!receive(packet(1)),"keyless protected data rejected");
    check(keys.install(0,false,key,15,0,0,&firmware,Firmware::send)==Error::Invalid,"short key refused");
    check(install(4,false,key)==Error::Invalid && firmware.calls==0,"invalid key index never reaches firmware");
    check(install(0,false,key,0,CcmpKeys::MaxPn)==Error::Invalid,"exhausted TX PN refused");
    check(install(0,false,key,7,9)==Error::None,"PTK installs synchronously");
    const auto *wire=reinterpret_cast<const uint8_t *>(&firmware.last);
    check(firmware.calls==1 && u32(wire)==1 && u32(wire+4)==1 && u32(wire+8)==0 && u32(wire+12)==2,"SEC_KEY v1 PTK literal fields");
    check(!std::memcmp(wire+16,key,16) && u32(wire+64)==0 && u32(wire+68)==0 &&
          u32(wire+72)==9 && u32(wire+76)==0,"firmware key and TX PN; host RX PN");
    bool zero=true;for(unsigned i=32;i<64;++i)zero &= wire[i]==0;
    check(zero,"unused material/MIC bytes zero");
    check(!receive(packet(7)) && receive(packet(8)) && !receive(packet(8)),"initial RSC and repeated PN enforced");
    check(install(0,false,key)==Error::None && firmware.calls==1,"identical reinstall never resets firmware TX PN");
    check(!receive(packet(8)) && receive(packet(9)),"identical reinstall preserves host replay watermark");
    check(install(0,false,other)==Error::Busy && firmware.calls==1,"live key replacement requires explicit removal");
    check(receive(packet(8,0,false,7,true)),"QoS replay windows are per TID");
    check(!receive(packet(8,0,false,7,true)),"QoS replay rejected");
    check(!receive(packet(100),0x203),"bad MIC rejected");
    check(receive(packet(10)),"bad MIC cannot poison replay counter");
    check(!receive(packet(100),0x543),"unexpected GCMP cipher refused");
    check(!receive(packet(100),0x242),"bad CRC refused");
    packet(100);frame[10]^=2;check(!receive({frame,sizeof(frame)}),"foreign transmitter rejected");
    packet(100);frame[4]^=2;check(!receive({frame,sizeof(frame)}),"foreign destination rejected");
    packet(100);frame[1]|=4;check(!receive({frame,sizeof(frame)}),"fragmentation refused before PN update");
    packet(100);frame[22]=1;check(!receive({frame,sizeof(frame)}),"noninitial fragment refused");
    packet(100,0,false,3,true);frame[24]|=0x80;check(!receive({frame,sizeof(frame)}),"unimplemented A-MSDU refused");
    packet(100);frame[27]&=~0x20;check(!receive({frame,sizeof(frame)}),"missing ExtIV refused");
    packet(100);frame[26]=1;check(!receive({frame,sizeof(frame)}),"nonzero CCMP reserved octet refused");
    check(!receive({frame,31}) && !receive({nullptr,40}),"short/null packets bounded");
    check(receive(packet(11)),"all malformed frames leave replay watermark intact");
    check(install(1,true,other,20)==Error::None && firmware.last.flags==0x4a,"GTK uses CCMP MCAST NO_TX flags");
    check(!receive(packet(20,1,true)) && receive(packet(21,1,true)),"GTK RSC enforced");
    check(!receive(packet(21,1,false)),"group and pairwise key namespaces cannot alias");
    check(keys.remove(0,false,&firmware,Firmware::send)==Error::None,"PTK removal acknowledged");
    check(firmware.last.action==3 && firmware.last.flags==2 && firmware.last.stationMask==1,"remove command exact fields");
    zero=true;wire=reinterpret_cast<const uint8_t *>(&firmware.last);for(unsigned i=16;i<80;++i)zero &= wire[i]==0;
    check(zero,"removal sends no key or PN material");
    const auto removedCalls=firmware.calls;
    check(!receive(packet(12)) && install(0,false,key)==Error::Invalid && firmware.calls==removedCalls,"deleted key cannot reset nonce by resurrection");
    check(install(0,false,other)==Error::None && receive(packet(1)),"new PTK starts independent replay state");
    firmware.result=Error::Timeout;
    check(keys.remove(0,false,&firmware,Firmware::send)==Error::Timeout && keys.faulted(),"ambiguous removal latches fault");
    check(!keys.active(1,true) && !receive(packet(22,1,true)),"ambiguous key state closes all encrypted traffic");
    const auto failureCalls=firmware.calls;
    check(install(2,true,key)==Error::NotReady && firmware.calls==failureCalls,"fault forbids further key commands until reset");
    keys.reset();firmware.result=Error::Firmware;
    check(install(0,false,key)==Error::Firmware && !keys.active(0,false),"failed add never publishes installed key");
    keys.reset();firmware.result=Error::None;
    check(install(0,false,key)==Error::None && receive(packet(1)),"new firmware epoch permits new key state");
    check(keys.matches(0,false,key,16) && !keys.matches(0,false,other,16),"TX requires exact installed key identity");
    packet(100);frame[0]=0xc0;check(!receive({frame,sizeof(frame)}),"protected management requires separate PMF path");
    packet(100);frame[1]&=~0x40;check(!receive({frame,sizeof(frame)}),"missing protected bit cannot imply trusted hardware replay");
    check(receive(packet(CcmpKeys::MaxPn)) && !receive(packet(0)),"48-bit receive PN never wraps");
    keys.invalidate();check(!keys.active(0,false) && !receive(packet(2)),"pending TX key boundary explicitly closes encrypted traffic");
    keys.reset();
    check(keys.install(0,false,key,16,0,0,&firmware,Firmware::send,true)==Error::None &&
          firmware.last.flags==0x22 && keys.managementKey(),"PMF pairwise key uses firmware MFP flag");
    auto management=[&](uint64_t pn,uint32_t status=0x243) {
        packet(pn);frame[0]=0xc0;frame[1]=0x40;std::memcpy(frame+16,ap,6);
        return keys.receiveManagement({frame,sizeof(frame)},status,ap,host);
    };
    check(receive(packet(100)) && management(1),"management replay counter is independent of data TID zero");
    check(!management(1) && !management(2,0x203) && !management(2,0x2c3) && management(2),
          "management rejects replay, bad MIC and firmware replay-error without advancing PN");
    packet(3);frame[0]=0xa0;frame[1]=0x40;std::memcpy(frame+16,ap,6);frame[4]|=1;
    check(!keys.receiveManagement({frame,sizeof(frame)},0x243,ap,host),"PTK cannot authenticate group management");
    packet(3);frame[0]=0xd0;frame[1]=0x40;std::memcpy(frame+16,ap,6);
    check(keys.receiveManagement({frame,sizeof(frame)},0x243,ap,host),"protected action uses management replay index");
    check(keys.install(0,false,key,16,0,0,&firmware,Firmware::send,false)==Error::Invalid && keys.managementKey(),
          "identical key cannot change MFP semantics or reset counters");
    check(keys.remove(0,false,&firmware,Firmware::send)==Error::None && firmware.last.flags==0x22 && !management(4),
          "MFP remove uses original namespace and prevents further management RX");
    keys.reset();check(install(0,false,key)==Error::None && !management(1),"non-PMF key cannot authorize protected management");
    std::printf("PASS CcmpKeysTests checks=%u\n",checks);
}
