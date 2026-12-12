#include "ProbeCore.hpp"
#include <initializer_list>
#include "TransportLayout.hpp"
#include <cassert>
#include <cstring>
#include <initializer_list>
int main() {
    using namespace be201bt;
    assert(identity(0x8086,0xa876)); assert(!identity(0x8086,0xa840));
    assert(!validRegister(3,0)); assert(validRegister(4,0));
    assert(!validRegister(4,1)); assert(!validRegister(4,SIZE_MAX-3));
    assert(!validRegister(0,SIZE_MAX));
    assert(!strcmp(bootImage(1),"rom"));
    assert(!strcmp(bootImage(2),"intermediate-loader"));
    assert(!strcmp(bootImage(4),"operational-firmware"));
    assert(!strcmp(bootImage(7),"operational-firmware"));
    assert(!strcmp(bootImage(0xffffffff),"inaccessible"));
    assert(!strcmp(bootImage(4|(1<<14)),"fault-or-lockdown"));
    assert(expectedBoot(3,2)); assert(expectedBoot(7,4));
    assert(!expectedBoot(7,2)); assert(!expectedBoot(3,1));
    assert(!expectedBoot(0xffffffff,4));
    uint8_t output[8] {}; assert(readVersionCommand(output,7)==0);
    assert(readVersionCommand(output,8)==8);
    const uint8_t expected[]={1,0,0,0,5,0xfc,1,0xff};
    assert(!memcmp(output,expected,8));
    const uint8_t event[]={0x0e,10,1,5,0xfc,0,0x12,4,0x37,0x1e,0,0};
    assert(readVersionComplete(event,sizeof(event)));
    for (size_t n=0;n<sizeof(event);++n) assert(!readVersionComplete(event,n));
    uint8_t malformed[sizeof(event)];
    for (unsigned field: {0u,1u,3u,4u,5u,7u}) {
        memcpy(malformed,event,sizeof(event)); malformed[field]^=0xff;
        assert(!readVersionComplete(malformed,sizeof(malformed)));
    }
    assert(!readVersionComplete(nullptr,99));
    // Evidence helper only: Linux's descriptor bound, never a fault condition.
    for(unsigned raw=0;raw<65536;++raw)assert(validTxCompletion(raw)==(raw<32));
    assert(validTxCompletion(0xffff001fu)); assert(!validTxCompletion(0x81000020u));
    assert(validIndex(31,TxCount)); assert(!validIndex(32,TxCount));
    assert(validIndex(63,RxCount)); assert(!validIndex(64,RxCount));
    assert(!receiveLength(0)); assert(!receiveLength(4096));
    assert(receiveLength(4088)); assert(!receiveLength(4089));
}
