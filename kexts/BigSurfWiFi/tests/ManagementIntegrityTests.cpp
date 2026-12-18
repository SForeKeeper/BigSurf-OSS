// SPDX-License-Identifier: BSD-3-Clause
#include "ManagementIntegrity.hpp"
#include <openssl/evp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
using namespace bigsurf;
static unsigned checks;
static void check(bool ok,const char *label){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",label);std::exit(1);}}
static void hex(const char *text,uint8_t *out) {
    for(size_t i=0;text[2*i];++i){unsigned value=0;check(std::sscanf(text+2*i,"%2x",&value)==1,"hex fixture");out[i]=value;}
}
struct Firmware {
    unsigned calls=0;Error result=Error::None;wire::SecurityKey commands[32]={};
    static Error send(void *ctx,const wire::SecurityKey &command) {
        auto &self=*static_cast<Firmware *>(ctx);check(self.calls<32,"firmware capture bound");self.commands[self.calls++]=command;return self.result;
    }
};
static const uint8_t peer[]={2,3,4,5,6,7};
static uint8_t frame[64];
static Bytes bip(const uint8_t *key,unsigned id,uint64_t ipn,unsigned subtype=0xc0) {
    std::memset(frame,0,sizeof(frame));frame[0]=subtype;std::memset(frame+4,255,6);
    std::memcpy(frame+10,peer,6);std::memcpy(frame+16,peer,6);frame[24]=3;
    const unsigned length=subtype==0xd0?46:44,offset=length-18;
    frame[offset]=76;frame[offset+1]=16;put16(frame+offset+2,id);
    for(unsigned i=0;i<6;++i)frame[offset+4+i]=ipn>>(8*i);
    // Independent AP authenticator: OpenSSL CMAC over AAD || body with zero MIC.
    uint8_t message[64]={frame[0],0},digest[16]={};size_t digestLength=0;
    std::memcpy(message+2,frame+4,18);std::memcpy(message+20,frame+24,length-24);
    check(EVP_Q_mac(nullptr,"CMAC",nullptr,"AES-128-CBC",nullptr,key,16,message,length-4,digest,16,&digestLength) && digestLength==16,
          "independent OpenSSL AP CMAC");std::memcpy(frame+length-8,digest,8);return {frame,length};
}
int main() {
    uint8_t key[16],message[64],digest[16],expected[16];
    hex("2b7e151628aed2a6abf7158809cf4f3c",key);
    hex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e5130c81c46a35ce411e5fbc1191a0a52eff69f2445df4f9b17ad2b417be66c3710",message);
    // RFC 4493 section 4 / NIST SP 800-38B known-answer vectors.
    const unsigned lengths[]={0,16,40,64};
    const char *answers[]={"bb1d6929e95937287fa37d129b756746","070a16b46b4d4144f79bdd9dd04a287c",
        "dfa66747de9ae63030ca32611497c827","51f0bebf7e3b9d92fc49741779363cfe"};
    for(unsigned i=0;i<4;++i) {
        hex(answers[i],expected);Bytes parts[]={{message,lengths[i]}};
        check(managementCmac(key,parts,1,digest) && !std::memcmp(digest,expected,16),"actual kernel crypto matches RFC 4493");
        for(unsigned split=0;split<=lengths[i];++split) {
            Bytes splitParts[]={{message,split},{message+split,lengths[i]-split}};
            check(managementCmac(key,splitParts,2,digest) && !std::memcmp(digest,expected,16),"all chunk boundaries preserve CMAC");
        }
    }
    Bytes invalid[]={ {nullptr,1} };check(!managementCmac(key,invalid,1,digest),"invalid digest span rejected");
    IntegrityKeys keys;Firmware firmware;
    auto install=[&](unsigned id,const uint8_t *material,uint64_t pn=0){return keys.install(id,material,16,pn,&firmware,Firmware::send);};
    auto receive=[&](Bytes packet){return keys.receive(packet,peer);};
    check(install(3,key)==Error::Invalid && install(8,key)==Error::Invalid,"integrity key namespace is 4 through 7");
    check(install(4,key,9)==Error::None && keys.active(4) && keys.available(),"firmware-acknowledged IGTK published");
    const auto &command=firmware.commands[0];
    check(command.action==1 && command.stationMask==1 && command.id==4 && command.flags==0x6a &&
          !command.rxPn && !command.txPn && !std::memcmp(command.material,key,16),"Linux SEC_KEY CMAC/MFP/MCAST/NO_TX payload");
    check(!receive(bip(key,4,9)) && receive(bip(key,4,10))==26,"initial IGTK IPN and actual CMAC verified");
    check(!receive({frame,44}),"replayed management frame rejected");
    auto packet=bip(key,4,1000);frame[packet.size-1]^=1;
    check(!receive(packet) && receive(bip(key,4,11))==26,"invalid MIC cannot advance IPN");
    packet=bip(key,4,12);frame[1]=0x38;check(receive(packet)==26,"AAD masks retry/power/more-data flags");
    packet=bip(key,4,13);frame[10]^=2;check(!receive(packet),"foreign transmitter rejected");
    packet=bip(key,4,13);frame[16]^=2;check(!receive(packet),"foreign BSSID rejected");
    packet=bip(key,4,13);frame[4]=2;check(!receive(packet),"unicast cannot use IGTK");
    packet=bip(key,4,13);frame[26]=75;check(!receive(packet),"wrong trailing element rejected");
    packet=bip(key,4,13);frame[27]=15;check(!receive(packet),"wrong MMIE size rejected");
    packet=bip(key,4,13);frame[28]=5;check(!receive(packet),"inactive key ID rejected");
    packet=bip(key,4,13);frame[1]=0x40;check(!receive(packet),"group BIP does not use Protected bit");
    packet=bip(key,4,13);frame[22]=1;check(!receive(packet),"fragmented BIP refused");
    check(receive(bip(key,4,13,0xa0))==26 && receive(bip(key,4,14,0xd0))==28,"disassociation and group action authenticated");
    const unsigned before=firmware.calls;check(install(4,key,0)==Error::None && firmware.calls==before &&
          !receive(bip(key,4,14)),"duplicate IGTK install never resets replay state or firmware");
    uint8_t other[16];for(unsigned i=0;i<16;++i)other[i]=key[i]^0x5a;
    check(install(5,other,20)==Error::None && keys.active(5) && !keys.active(4) && firmware.calls==before+2,
          "rotation removes old IGTK before installing replacement");
    check(firmware.commands[before].action==3 && firmware.commands[before].id==4 && firmware.commands[before].flags==0x6a,
          "IGTK removal retains exact cipher namespace");
    check(!receive(bip(key,4,15)) && receive(bip(other,5,21))==26,"old key rejected and rotated IPN honored");
    check(install(4,key)==Error::Invalid && keys.active(5),"retired identical IGTK cannot be resurrected");
    check(keys.remove(5,&firmware,Firmware::send)==Error::None && !keys.available(),"last IGTK removed");
    check(install(5,other)==Error::Invalid,"deleted key tombstone retains replay protection");
    keys.reset();firmware.result=Error::Timeout;
    check(install(4,key)==Error::Timeout && keys.faulted() && !keys.available(),"ambiguous firmware install fails closed");
    check(install(4,key)==Error::NotReady,"fault requires firmware epoch reset");
    keys.reset();firmware.result=Error::None;
    check(install(4,key,CcmpKeys::MaxPn-1)==Error::None && receive(bip(key,4,CcmpKeys::MaxPn)) &&
          !receive(bip(key,4,0)),"48-bit IPN cannot wrap");
    check(install(6,key,20)==Error::None && install(7,other)==Error::None && keys.active(4) && keys.active(6) &&
          keys.active(7) && firmware.commands[firmware.calls-1].flags==0x4a,"BIGTK rotation can retain two beacon keys alongside IGTK");
    check(!receive(bip(key,6,99)),"BIGTK cannot authenticate group robust management");
    uint8_t beacon[54]={0x80};beacon[36]=76;beacon[37]=16;beacon[38]=6;beacon[40]=21;
    const Bytes b={beacon,sizeof(beacon)};
    check(!keys.receiveBeacon(b,0x60f) && !keys.receiveBeacon(b,0x6cf) && keys.receiveBeacon(b,0x64f) &&
          !keys.receiveBeacon(b,0x64f),"only a firmware-authenticated beacon advances the BIGTK IPN");
    check(install(6,key)==Error::None && !keys.receiveBeacon(b,0x64f),"duplicate beacon install preserves replay state");
    beacon[38]=4;beacon[40]=22;check(!keys.receiveBeacon(b,0x64f),"beacons cannot use IGTK");
    std::printf("PASS ManagementIntegrityTests checks=%u\n",checks);
}
