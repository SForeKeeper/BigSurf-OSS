// SPDX-License-Identifier: BSD-3-Clause
#include "../BootCore.hpp"
#include <cassert>
#include <vector>
#include <fstream>
#include <iterator>
struct Mock {
    uint32_t value=0; unsigned polls=0, delays=0, writes=0; bool ready=false, removed=false;
    uint32_t read(uint32_t reg) { assert(reg==0x24); ++polls; return removed ? UINT32_MAX : value | (ready ? 1U<<20 : 0); }
    void write(uint32_t reg,uint32_t v) { assert(reg==0x24); value=v; ++writes; }
    void delay(unsigned n) { delays+=n; }
};
struct ResetMock {
    uint32_t interface=0, mailbox=0, control=0; unsigned writes=0, delayed=0;
    bool ready=true, ownership=true, removed=false;
    uint32_t read(uint32_t reg) {
        if (removed) return UINT32_MAX;
        if (!reg) return interface;
        if (reg==0x88) return mailbox;
        assert(reg==0x24); return control | (ready ? 1U<<20 : 0);
    }
    void write(uint32_t reg,uint32_t value) {
        ++writes;
        if (!reg) interface=ownership ? value : value & ~0x00400000;
        else if(reg==0x88) mailbox=value;
        else { assert(reg==0x24); control=value & ~(1U<<31); }
    }
    void delay(unsigned n) { delayed+=n; }
};
using Bytes = std::vector<uint8_t>;
void word(Bytes &b, uint32_t n) { for (unsigned i=0; i<4; ++i) b.push_back(n >> (i*8)); }
void tlv(Bytes &b, uint32_t type, Bytes data) {
    word(b,type); word(b,data.size()); b.insert(b.end(),data.begin(),data.end());
    while(b.size()%4) b.push_back(0);
}
int main(int argc, char **argv) {
    for(unsigned raw=0;raw<65536;++raw)assert(be201::rxClosedIndex(static_cast<uint16_t>(raw))==raw%512);
    uint8_t received[4096]={8,0,0,0,1,0,0,0};
    // A complete stale second packet is not a second BZ receive notification.
    received[64]=8;received[68]=0xfe;received[69]=0x0c;
    assert(be201::firstRxPacketLength(received,sizeof(received))==8);
    assert(!be201::firstRxPacketLength(nullptr,sizeof(received)));
    for(size_t n=0;n<=12;++n)assert(be201::firstRxPacketLength(received,n)==(n>=12?8:0));
    received[0]=4;assert(be201::firstRxPacketLength(received,8)==4);
    received[0]=3;assert(!be201::firstRxPacketLength(received,sizeof(received)));
    received[0]=0xff;received[1]=0x3f;assert(!be201::firstRxPacketLength(received,sizeof(received)));
    received[0]=0;received[1]=0;assert(!be201::firstRxPacketLength(received,sizeof(received)));
    received[2]=0x55;received[3]=0x55;assert(!be201::firstRxPacketLength(received,sizeof(received)));

    Mock stop;stop.value=1U<<28;
    assert(be201::stopBusMaster(stop) && stop.delays==10000);
    stop={};assert(!be201::stopBusMaster(stop) && stop.delays==10100);
    ResetMock reset;
    assert(be201::resetAndActivate(reset)==be201::ResetResult::Ready);
    assert(reset.delayed==10000 && !(reset.interface&0x00400000) && !(reset.mailbox&32) && !(reset.control&((1U<<21)|64)));
    reset={}; reset.ready=false;
    assert(be201::resetAndActivate(reset)==be201::ResetResult::ActivationTimeout && reset.delayed==35000);
    reset={}; reset.ownership=false;
    assert(be201::resetAndActivate(reset)==be201::ResetResult::OwnershipTimeout && reset.delayed==50);
    reset={}; reset.interface=0x40000000;
    assert(be201::resetAndActivate(reset)==be201::ResetResult::Persistent && !reset.writes);
    reset={}; reset.removed=true;
    assert(be201::resetAndActivate(reset)==be201::ResetResult::Inaccessible && !reset.writes);
    Mock m; m.ready=true; assert(be201::wake(m)==be201::WakeResult::Ready);
    assert(m.writes==2 && !(m.value & (1U<<21)));
    m={}; assert(be201::wake(m)==be201::WakeResult::TimedOut);
    assert(m.writes==2 && m.delays==15002 && !(m.value & (1U<<21)));
    m={}; m.removed=true; assert(be201::wake(m)==be201::WakeResult::Removed && !m.writes);
    m={}; m.value=1U<<21; assert(be201::wake(m)==be201::WakeResult::Busy && !m.writes);
    be201::Alive alive;
    Bytes notification(144); notification[0]=0xfe; notification[1]=0xca; notification[116]=42;
    assert(be201::parseAlive(notification.data(), notification.size(), 7, alive) && alive.sku[0]==42);
    assert(!be201::parseAlive(notification.data(), notification.size(), 8, alive));
    notification.resize(152);
    assert(be201::parseAlive(notification.data(), notification.size(), 8, alive));
    notification[0]=0; assert(!be201::parseAlive(notification.data(), notification.size(), 8, alive));
    be201::PnvmSelection selected; uint32_t sku[3]={42,0,0};
    Bytes pnvm, skuBytes(12); skuBytes[0]=42;
    tlv(pnvm,64,skuBytes); tlv(pnvm,58,{0x46,0,0x12,1}); tlv(pnvm,19,{0,0,0,0,1});
    assert(be201::selectPnvm(pnvm.data(),pnvm.size(),sku,0x46,0x112,selected)==be201::Result::Valid);
    assert(selected.hardware && selected.chunks==1);
    assert(be201::selectPnvm(pnvm.data(),pnvm.size(),sku,0x46,0x111,selected)==be201::Result::MissingBootData);
    be201::Image image;
    Bytes b(88); b[4]=0x49; b[5]=0x57; b[6]=0x4c; b[7]=0x0a;
    Bytes version(12); version[0]=107;
    tlv(b,36,version); tlv(b,52,{1}); tlv(b,19,{0,0,0,0,1}); tlv(b,48,{1,2,3,4});
    auto c101External=b;c101External[96]=101;
    assert(be201::inspect(c101External.data(),c101External.size(),image)==be201::Result::Valid && !image.pnvmLength);
    assert(be201::inspect(b.data(),b.size(),image)==be201::Result::MissingBootData);
    tlv(b,74,pnvm);
    assert(be201::inspect(b.data(),b.size(),image)==be201::Result::Valid);
    assert(image.pnvmLength==pnvm.size());
    assert(be201::selectPnvm(b.data()+image.pnvmOffset,image.pnvmLength,sku,0x46,0x112,selected)==be201::Result::Valid);
    auto duplicatePnvm=b;tlv(duplicatePnvm,74,pnvm);
    assert(be201::inspect(duplicatePnvm.data(),duplicatePnvm.size(),image)==be201::Result::Malformed);
    auto emptyPnvm=b;tlv(emptyPnvm,74,{});
    assert(be201::inspect(emptyPnvm.data(),emptyPnvm.size(),image)==be201::Result::Malformed);
    assert(be201::inspect(b.data(),b.size(),image)==be201::Result::Valid);
    assert(image.core==107 && image.imlLength==1 && image.sections==1 && image.commands==1);
    for(size_t n=0;n<b.size();++n) assert(be201::inspect(b.data(),n,image)!=be201::Result::Valid);
    auto bad=b; bad[96]=102;
    assert(be201::inspect(bad.data(),bad.size(),image)==be201::Result::WrongCore);
    auto c101=b; c101[96]=101;  // the image Linux booted on this Surface
    assert(be201::inspect(c101.data(),c101.size(),image)==be201::Result::Valid);
    bad=b; bad[92]=255; bad[93]=255; bad[94]=255; bad[95]=255;
    assert(be201::inspect(bad.data(),bad.size(),image)==be201::Result::Truncated);
    bad=b; tlv(bad,52,{1});
    assert(be201::inspect(bad.data(),bad.size(),image)==be201::Result::Malformed);
    assert(be201::target(0x8086,0xa840) && !be201::target(0x8086,0x2725));
    if(argc>=2) {
        std::ifstream f(argv[1],std::ios::binary); assert(f.good());
        Bytes actual((std::istreambuf_iterator<char>(f)),{});
        assert(be201::inspect(actual.data(),actual.size(),image)==be201::Result::Valid);
        assert(image.core==107);
        assert(image.aliveVersion==8 && image.fragmentedPnvm);
        assert(image.pnvmLength==295956);
        const uint32_t surfaceSku[3]={0x61121,0,0};
        const auto *embedded=actual.data()+image.pnvmOffset;
        assert(be201::selectPnvm(embedded,image.pnvmLength,surfaceSku,0x46,0x112,selected)==be201::Result::Valid);
        assert(selected.chunks==2);
        uint32_t pnvmVersion=0;std::vector<size_t> sizes;
        for(size_t pos=selected.begin;pos<selected.end;) {
            uint32_t type=be201::le32(embedded+pos),length=be201::le32(embedded+pos+4);pos+=8;
            if(type==62 && length==4)pnvmVersion=be201::le32(embedded+pos);
            if(type==19 && be201::le32(embedded+pos)!=0xddddeeee)sizes.push_back(length-4);
            pos+=(size_t(length)+3)&~size_t(3);
        }
        assert(pnvmVersion==0x7d912a89 && sizes==std::vector<size_t>({1656,27820}));
    }
    if(argc>=3) {
        std::ifstream f(argv[2],std::ios::binary);assert(f.good());
        Bytes actual((std::istreambuf_iterator<char>(f)),{});
        uint32_t firstSku[3]={};bool found=false;
        for(size_t pos=0;pos+8<=actual.size();) {
            uint32_t type=be201::le32(actual.data()+pos),length=be201::le32(actual.data()+pos+4);pos+=8;
            assert(length<=actual.size()-pos);
            if(type==64 && length==12)for(unsigned i=0;i<3;++i)firstSku[i]=be201::le32(actual.data()+pos+i*4);
            if(type==58 && length>=4 && actual[pos]==0x46 && actual[pos+1]==0 && actual[pos+2]==0x12 && actual[pos+3]==1) {
                assert(be201::selectPnvm(actual.data(),actual.size(),firstSku,0x46,0x112,selected)==be201::Result::Valid);
                assert(selected.chunks==2);found=true;break;
            }
            pos+=(size_t(length)+3)&~size_t(3);
        }
        assert(found);
    }
}
