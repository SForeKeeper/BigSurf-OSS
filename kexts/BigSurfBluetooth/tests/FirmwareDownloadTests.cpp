// SPDX-License-Identifier: GPL-2.0-or-later
// Literal Intel vendor-event fixtures and the pinned ibt-0190-0291-iml.sfi
// blob (data only, passed by the test runner) exercise the production
// secure-send planning and result classification. No reference code runs.
#include "FirmwareCore.hpp"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>
using namespace be201bt;
static unsigned checks=0;
static void check(bool ok,const char *name) { ++checks; if (!ok) { std::fprintf(stderr,"FAIL %s\n",name); std::exit(1); } }
static void results() {
    using R=SecureSendResult;
    const uint8_t ok[]={0xff,5,6,0,0x09,0xfc,0};
    const uint8_t bootParams[]={0xff,5,6,0,0x0e,0xfc,0};
    const uint8_t status[]={0xff,5,6,0,0x09,0xfc,0x12};
    const uint8_t failed[]={0xff,5,6,1,0x09,0xfc,0};
    const uint8_t shortResult[]={0xff,4,6,0,0x09,0xfc};
    const uint8_t longResult[]={0xff,6,6,0,0x09,0xfc,0,0};
    const uint8_t bootup[]={0xff,7,2,0,1,0,0,0,0};
    const uint8_t complete[]={0x0e,4,1,0x09,0xfc,0};
    check(secureSendResult(ok,sizeof ok)==R::Success,"secure send result success");
    // Payload fragment 230 of the Surface IML is in Write Boot Params (0xfc0e). The
    // earlier driver required opcode 0xfc09 here; Linux checks neither field.
    check(secureSendResult(bootParams,sizeof bootParams)==R::Success,"result opcode is not validated, as Linux");
    check(secureSendResult(status,sizeof status)==R::Success,"result status byte is not validated, as Linux");
    check(secureSendResult(failed,sizeof failed)==R::Failed,"nonzero result sets INTEL_FIRMWARE_FAILED");
    check(secureSendResult(shortResult,sizeof shortResult)==R::Ignored,"short result ignored");
    check(secureSendResult(longResult,sizeof longResult)==R::Ignored,"long result ignored");
    check(secureSendResult(bootup,sizeof bootup)==R::NotResult,"bootup is not a result");
    check(secureSendResult(complete,sizeof complete)==R::NotResult,"command complete is not a result");
    check(secureSendResult(ok,sizeof ok-1)==R::NotResult,"length mismatch is not classified");
    const uint8_t empty[]={0xff,0};
    check(secureSendResult(empty,sizeof empty)==R::NotResult && secureSendResult(nullptr,7)==R::NotResult,"plen 0 / null");
    check(bootupEvent(bootup,sizeof bootup),"six-byte intel_bootup");
    check(!bootupEvent(ok,sizeof ok) && !bootupEvent(bootup,sizeof bootup-1),"bootup length");
}
static void plan() {
    check(secureSendCommands(0)==0 && secureSendCommands(1)==1 && secureSendCommands(252)==1 &&
          secureSendCommands(253)==2 && secureSendCommands(504)==2,"252-byte secure send chunks");
    std::vector<uint8_t> image(964,0);
    // Two aligned fragments: one 8-byte command, then a 257-byte command
    // joined by a 3-byte Intel_NOP into one 260-byte fragment (two chunks).
    const uint8_t nop[]={0x01,0xfc,0x05,0,0,0,0,0};
    image.insert(image.end(),std::begin(nop),std::end(nop));
    std::vector<uint8_t> big={0x02,0xfc,254}; big.resize(257,0xaa);
    big.insert(big.end(),{0x01,0xfc,0});
    image.insert(image.end(),big.begin(),big.end());
    check(secureSendPlan(image.data(),image.size(),1)==3+1+2,"ECDSA headers + 8-byte + 260-byte fragments");
    check(secureSendPlan(image.data(),image.size(),0)==1+2+2+1+2,"RSA headers use 256-byte key/signature");
    check(secureSendPlan(image.data(),image.size(),2)==0,"unsupported engine");
    check(secureSendPlan(image.data(),image.size()-1,1)==0,"truncated payload");
    check(secureSendPlan(image.data(),963,1)==0 && secureSendPlan(nullptr,2000,1)==0,"short or null image");
}
static void pinnedIML(const char *path) {
    std::ifstream file(path,std::ios::binary);
    const std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),std::istreambuf_iterator<char>());
    check(data.size()==57344,"pinned IML size");
    uint32_t boot=0;
    check(sfi(data.data(),data.size(),boot) && boot==0x30098800,"IML boot address matches Linux dmesg 0x30098800");
    // Surface run 2: 468 TX completions over two attempts = 2 x (Read Version
    // + 233 secure sends), i.e. every IML command completed in both attempts.
    check(secureSendPlan(data.data(),data.size(),1)==233,"IML sends 3 ECDSA header + 230 payload commands");
    size_t last=964,offset=964;
    while (offset<data.size()) { last=offset; offset+=payloadFragment(data.data()+offset,data.size()-offset); }
    check(offset==data.size() && le16(data.data()+last)==0xfc0e,"final IML fragment is Write Boot Params");
}
int main(int argc,char **argv) {
    if (argc!=2) { std::fprintf(stderr,"usage: FirmwareDownloadTests ibt-0190-0291-iml.sfi\n"); return 2; }
    results(); plan(); pinnedIML(argv[1]);
    std::printf("PASS FirmwareDownloadTests checks=%u\n",checks);
}
