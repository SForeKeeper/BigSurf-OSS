// SPDX-License-Identifier: MIT
#include <string>
#include "../GpuRegisters.hpp"
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <vector>
using namespace BigSurfGpu;
namespace {
unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr,"register FAIL line %d: %s\n",__LINE__,#x); std::abort(); } } while (0)
struct Registers : RegisterIo {
    struct Event { char kind; uint32_t offset; uint64_t value; };
    std::vector<Event> events;
    std::map<uint32_t,uint32_t> values{{0xd8c,0x05010000},{0x380d8c,0x05000000},
                                     {0xdfc,0},{0x380dfc,0},{0x1901f8,0},{0xfd0,1},
                                     {0x4800,12},{0x4804,14},{0x4808,15},{0x480c,60},
                                     {0x384800,12},{0x384804,14},{0x384808,15},{0x38480c,60}};
    uint64_t time = 0;
    size_t failAt = 0;
    bool acknowledge = true, stuckClock = false;
    std::map<uint32_t,uint64_t> ptes;
    Result read64(uint32_t offset,uint64_t &value) override {
        value=ptes[offset]; return event('R',offset,value);
    }
    Result event(char kind,uint32_t offset,uint64_t value) {
        events.push_back({kind,offset,value});
        return events.size()==failAt ? Result::Io : Result::Ok;
    }
    Result read32(uint32_t offset,uint32_t &value) override {
        auto it=values.find(offset);
        CHECK(it!=values.end());
        value=it->second;
        return event('r',offset,value);
    }
    std::function<void(Registers &,uint32_t,uint32_t)> onWrite;
    Result write32(uint32_t offset,uint32_t value) override {
        if(acknowledge && (offset==0xa188 || offset==0x38a188))
            values[offset==0xa188 ? 0xdfc : 0x380dfc]=value&1;
        // PAT entries are plain storage; the hook models one that does not stick.
        if((offset&~0x380000U)>=0x4800 && (offset&~0x380000U)<0x4810) {
            if(onWrite) onWrite(*this,offset,value); else values[offset]=value;
        }
        // A reported write failure may nevertheless have reached the device.
        return event('w',offset,value);
    }
    Result write64(uint32_t offset,uint64_t value) override {
        ptes[offset]=value; return event('q',offset,value);
    }
    uint64_t nowUs() override { return time; }
    void delayUs(unsigned us) override { if(!stuckClock) time+=us; }
};
void readBarriers(const Registers &io) {
    for(size_t i=0;i<io.events.size();++i) if(io.events[i].kind=='r' || io.events[i].kind=='R') {
        CHECK(i>=4);
        for(size_t n=i-4;n<i;++n)
            CHECK(io.events[n].kind=='w' && io.events[n].offset==0x130030 && io.events[n].value==0);
    }
}
void nominal() {
    Registers io; LnlRegisters regs(io);
    CHECK(regs.acquire(Gt::Primary)==Result::NotReady);
    CHECK(regs.writeGgtt(0x800000,0)==Result::NotReady);
    CHECK(io.events.empty());
    CHECK(regs.qualify()==Result::Ok && regs.idle());
    CHECK(regs.qualify()==Result::Busy);
    CHECK(io.events.size()==20);
    CHECK(regs.acquire(Gt::Primary)==Result::Ok);
    auto count=io.events.size();
    CHECK(regs.acquire(Gt::Primary)==Result::Ok && io.events.size()==count);
    CHECK(regs.release(Gt::Primary)==Result::Ok && io.events.size()==count);
    CHECK(regs.writeGgtt(0x800000,0)==Result::NotReady);
    CHECK(regs.acquire(Gt::Media)==Result::Ok);
    CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::NotReady);
    uint8_t pat=0;
    CHECK(regs.prepareScanoutPat(pat)==Result::Ok && pat==3);
    CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::Ok);
    CHECK(io.events.back().kind=='q' && io.events.back().offset==0x804000 &&
          io.events.back().value==0x30000100000001);
    count=io.events.size();
    CHECK(regs.writeGgtt(0x7ff000,0)==Result::Invalid);
    CHECK(regs.writeGgtt(0xfee00000,0)==Result::Invalid);
    CHECK(regs.writeGgtt(0x800001,0)==Result::Invalid);
    CHECK(regs.writeGgtt(0x800000,0x30000000000003)==Result::Invalid);
    CHECK(regs.writeGgtt(0x800000,0x30400000000001)==Result::Invalid);
    CHECK(io.events.size()==count);
    CHECK(regs.mediaWriteBarrier()==Result::Ok);
    CHECK(io.events.back().offset==0x380d8c && io.events.back().value==0);
    CHECK(regs.flushGgttWrites()==Result::Ok && io.events.back().offset==0x1901f8);
    CHECK(regs.release(Gt::Media)==Result::Ok);
    CHECK(regs.release(Gt::Primary)==Result::Ok && regs.idle());
    CHECK(regs.release(Gt::Primary)==Result::Invalid);
    CHECK(regs.acquire(static_cast<Gt>(2))==Result::Invalid);
    readBarriers(io);
}
void failures() {
    for(unsigned release=0;release<2;++release) for(size_t cut=1;cut<=6;++cut) {
        Registers io; LnlRegisters regs(io);
        CHECK(regs.qualify()==Result::Ok);
        if(release) CHECK(regs.acquire(Gt::Media)==Result::Ok);
        io.failAt=io.events.size()+cut;
        CHECK((release ? regs.release(Gt::Media) : regs.acquire(Gt::Media))==Result::Fault);
        CHECK(regs.faulted() && !regs.idle());
        auto count=io.events.size();
        CHECK(regs.acquire(Gt::Primary)==Result::Fault);
        CHECK(regs.release(Gt::Media)==Result::Fault);
        CHECK(regs.flushGgttWrites()==Result::Fault);
        CHECK(io.events.size()==count);
    }
    for(unsigned stuck=0;stuck<2;++stuck) {
        Registers io; LnlRegisters regs(io);
        CHECK(regs.qualify()==Result::Ok);
        io.acknowledge=false; io.stuckClock=stuck;
        CHECK(regs.acquire(Gt::Primary)==Result::Fault);
        CHECK(io.time==(stuck ? 0 : 50000));
        CHECK(io.events.size()<=25026 && regs.faulted());
    }
    {
        Registers io; LnlRegisters regs(io);
        io.values[0xd8c]=0x05000000; // Media version is NOT valid graphics IP.
        CHECK(regs.qualify()==Result::Invalid && io.events.size()==5);
        CHECK(regs.acquire(Gt::Primary)==Result::NotReady);
    }
    {
        Registers io; LnlRegisters regs(io);
        io.values[0x380dfc]=1;
        CHECK(regs.qualify()==Result::Conflict);
        for(auto e:io.events) CHECK(e.offset!=0xa188 && e.offset!=0x38a188);
    }
    {
        Registers io; LnlRegisters regs(io);
        CHECK(regs.qualify()==Result::Ok);
        io.values[0xdfc]=UINT32_MAX; io.acknowledge=false;
        CHECK(regs.acquire(Gt::Primary)==Result::Fault);
    }
    {
        Registers io; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        io.values[0xfd0]=0;
        auto count=io.events.size();
        CHECK(regs.prepareScanoutPat(pat)==Result::Busy && pat==7 && !regs.faulted());
        CHECK(io.time==10);
        for(size_t i=count;i<io.events.size();++i)
            CHECK(io.events[i].offset!=0xfd4 && !(io.events[i].offset==0xfd0 && io.events[i].kind=='w'));
        io.values[0xfd0]=1; io.values[0x38480c]=12;
        CHECK(regs.prepareScanoutPat(pat)==Result::Invalid && pat==7);
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::NotReady);
    }
    // Acquisition (5 I/O), selector (1), 8 reads with workaround (40), release (1).
    for(size_t cut=1;cut<=47;++cut) {
        Registers io; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        io.failAt=io.events.size()+cut;
        CHECK(regs.prepareScanoutPat(pat)==Result::Fault && pat==7 && regs.faulted());
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::Fault);
        if(cut>5) CHECK(io.events.back().offset==0xfd0 && io.events.back().kind=='w');
    }
}
// Surface firmware leaves PAT 0-3 at 0 on both GTs (Lane D pat-baseline).
void programmedPat() {
    auto zero=[](Registers &io){
        for(uint32_t i=0;i<4;++i) io.values[0x4800+4*i]=io.values[0x384800+4*i]=0;
    };
    {
        Registers io; zero(io); LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        auto begin=io.events.size();
        CHECK(regs.prepareScanoutPat(pat)==Result::Ok && pat==3 && regs.patWrites()==2);
        CHECK(io.values[0x480c]==0x3c && io.values[0x38480c]==0x3c);
        for(uint32_t i=0;i<3;++i) CHECK(io.values[0x4800+4*i]==0 && io.values[0x384800+4*i]==0);
        // Order: semaphore acquired, selector multicast, eight reads, primary
        // write while the semaphore is held, media plain write, two readbacks,
        // then the semaphore is released.
        std::vector<size_t> writes;
        size_t selector=0,release=0,primaryRead=0,mediaRead=0;
        for(size_t i=begin;i<io.events.size();++i) {
            const auto &e=io.events[i];
            if(e.kind=='w' && e.offset==0xfd4) { CHECK(e.value==0x80000000); selector=i; }
            if(e.kind=='w' && (e.offset==0x480c || e.offset==0x38480c)) { CHECK(e.value==0x3c); writes.push_back(i); }
            if(e.kind=='w' && e.offset==0xfd0) { CHECK(e.value==1); release=i; }
            if(e.kind=='r' && e.offset==0x480c) primaryRead=i;
            if(e.kind=='r' && e.offset==0x38480c) mediaRead=i;
        }
        CHECK(writes.size()==2 && io.events[writes[0]].offset==0x480c && io.events[writes[1]].offset==0x38480c);
        CHECK(selector<writes[0] && writes[1]<primaryRead && primaryRead<mediaRead && mediaRead<release);
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::Ok);
        // Idempotent: a second qualification finds the entry and writes nothing.
        CHECK(regs.prepareScanoutPat(pat)==Result::Ok && pat==3 && regs.patWrites()==2);
        readBarriers(io);
    }
    {
        // Only the GT that reads 0 is programmed.
        Registers io; zero(io); io.values[0x38480c]=0x3c; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        CHECK(regs.prepareScanoutPat(pat)==Result::Ok && pat==3 && regs.patWrites()==1);
        for(auto e:io.events) CHECK(!(e.kind=='w' && e.offset==0x38480c));
    }
    {
        // An existing common 0x3c entry at another index is reused: no write,
        // even with a nonzero index 3, and PTEs must carry that index.
        Registers io; zero(io);
        io.values[0x4804]=io.values[0x384804]=0x3c; io.values[0x480c]=io.values[0x38480c]=0x0c;
        LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        CHECK(regs.prepareScanoutPat(pat)==Result::Ok && pat==1 && regs.patWrites()==0);
        for(auto e:io.events) CHECK(!(e.kind=='w' && (e.offset&~0x380000U)>=0x4800 && (e.offset&~0x380000U)<0x4810));
        CHECK(io.values[0x480c]==0x0c && io.values[0x38480c]==0x0c);
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::NotReady);
        CHECK(regs.writeGgtt(0x800000,0x10000100000001)==Result::Ok);
        CHECK(io.events.back().kind=='q' && io.events.back().value==0x10000100000001);
    }
    for(uint32_t offset:{0x480cU,0x38480cU}) {
        // A nonzero, non-0x3c firmware value is never overwritten.
        Registers io; zero(io); io.values[offset]=0x0c; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        CHECK(regs.prepareScanoutPat(pat)==Result::Invalid && pat==7 && regs.patWrites()==0);
        for(auto e:io.events) CHECK(!(e.kind=='w' && (e.offset==0x480c || e.offset==0x38480c)));
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::NotReady && !regs.faulted());
    }
    for(uint32_t offset:{0x480cU,0x38480cU}) {
        // The write does not stick: refuse, release the semaphore, no fault.
        Registers io; zero(io); LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        io.onWrite=[offset](Registers &r,uint32_t o,uint32_t v){ if(o!=offset) r.values[o]=v; };
        CHECK(regs.prepareScanoutPat(pat)==Result::Conflict && pat==7 && regs.patWrites()==2);
        CHECK(!regs.faulted() && io.events.back().kind=='w' && io.events.back().offset==0xfd0);
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::NotReady);
    }
    // Acquisition (5), selector (1), 8 reads (40), two writes, two readbacks
    // (10), release (1): every failure point faults closed with no mapping.
    for(size_t cut=1;cut<=59;++cut) {
        Registers io; zero(io); LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        io.failAt=io.events.size()+cut;
        CHECK(regs.prepareScanoutPat(pat)==Result::Fault && pat==7 && regs.faulted());
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::Fault);
    }
}
void displayMapping() {
    Registers io; LnlRegisters regs(io); DisplayGgttIo backend(regs); Ggtt table(backend);
    CHECK(regs.qualify()==Result::Ok);
    CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
    uint8_t pat;
    CHECK(regs.prepareScanoutPat(pat)==Result::Ok);
    // An inherited stolen-memory entry must survive byte-for-byte, including DM.
    io.ptes[0x804000]=0x180000003;
    CHECK(table.discover({0x800000,64*4096})==Result::Ok);
    Mapping mapping;
    CHECK(table.reserve(63*4096,4096,mapping)==Result::Ok);
    CHECK(mapping.reservation.range.base==0x801000);
    uint64_t pages[63]; for(unsigned i=0;i<63;++i) pages[i]=0x200000000ULL+i*4096;
    CHECK(table.bind(mapping,pages,63,pat)==Result::Ok);
    CHECK(io.ptes[0x804000]==0x180000003);
    CHECK(io.ptes[0x804008]==0x30000200000001ULL);
    CHECK(table.retain(mapping)==Result::Ok);
    CHECK(table.unbind(mapping)==Result::Busy);
    // The display consumer must call releaseUser only AFTER hardware retirement.
    CHECK(table.releaseUser(mapping)==Result::Ok);
    CHECK(table.unbind(mapping)==Result::Ok && table.discard(mapping)==Result::Ok);
    CHECK(io.ptes[0x804000]==0x180000003);
    for(unsigned i=1;i<64;++i) CHECK(io.ptes[0x804000+8*i]==0);
    unsigned barriers=0;
    for(auto e:io.events) {
        if(e.kind=='w' && e.offset==0x380d8c) ++barriers;
        // Display completion must not silently issue GuC invalidation and call
        // an unacknowledged request completed.
        CHECK(e.offset!=0xcf7c && e.offset!=0xcf80 && e.offset!=0x38cf7c && e.offset!=0x38cf80);
    }
    CHECK(barriers==2);
    CHECK(regs.release(Gt::Media)==Result::Ok && regs.release(Gt::Primary)==Result::Ok);
    readBarriers(io);
}
}
// #36 K5 probe: program=false reads PAT and reports; it never writes a PAT
// entry. The primary GT is read as the programming path reads it: steering
// semaphore taken, selector group0/instance0 (multicast bit), eight reads,
// semaphore released. Those and the read flushes are its only writes.
void inspectedPat() {
    auto zero=[](Registers &io){
        for(uint32_t i=0;i<4;++i) io.values[0x4800+4*i]=io.values[0x384800+4*i]=0;
    };
    auto quiet=[](const Registers &io,size_t begin){
        size_t acquire=0,selector=0,release=0,first=0,last=0;unsigned reads=0,selectors=0,releases=0;
        for(size_t i=begin;i<io.events.size();++i) {
            const auto &e=io.events[i];
            if(e.kind=='r' && e.offset==0xfd0 && !acquire) acquire=i;
            if(e.kind=='w' && e.offset==0xfd4) { CHECK(e.value==0x80000000); selector=i; ++selectors; }
            if(e.kind=='w' && e.offset==0xfd0) { CHECK(e.value==1); release=i; ++releases; }
            if(e.kind=='w') CHECK(e.offset==0x130030 || e.offset==0xfd4 || e.offset==0xfd0);
            if(e.kind=='r' && (e.offset&~0x380000U)>=0x4800 && (e.offset&~0x380000U)<0x4810) {
                if(!first) first=i;
                last=i; ++reads;
            }
        }
        CHECK(selectors==1 && releases==1 && reads==8);
        CHECK(acquire && acquire<selector && selector<first && last<release);
    };
    struct Case { uint32_t primary1, media1, primary3, media3; PatDecision decision; uint8_t index; };
    const Case cases[]={{0,0,0,0,PatDecision::Program,3},{0x3c,0x3c,0x0c,0,PatDecision::Reuse,1},
                        {0,0,0x3c,0x3c,PatDecision::Reuse,3},{0,0,0x3c,0,PatDecision::Program,3},
                        {0,0,0x0c,0,PatDecision::Refuse,7},{0,0x3c,0,0x0c,PatDecision::Refuse,7}};
    for(auto c:cases) {
        Registers io; zero(io);
        io.values[0x4804]=c.primary1; io.values[0x384804]=c.media1;
        io.values[0x480c]=c.primary3; io.values[0x38480c]=c.media3;
        LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        auto begin=io.events.size();
        CHECK(regs.prepareScanoutPat(pat,false)==Result::Ok && pat==c.index);
        CHECK(regs.patDecision()==c.decision && regs.patWrites()==0 && !regs.faulted());
        quiet(io,begin);
        CHECK(io.values[0x480c]==c.primary3 && io.values[0x38480c]==c.media3);
        const uint64_t pte=0x100000001ULL|(uint64_t(c.index&3)<<52);
        CHECK(regs.writeGgtt(0x800000,pte)==(c.decision==PatDecision::Refuse?Result::NotReady:Result::Ok));
    }
    {
        // The programming path records the same decision.
        Registers io; zero(io); io.values[0x480c]=0x0c; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        CHECK(regs.prepareScanoutPat(pat)==Result::Invalid && regs.patDecision()==PatDecision::Refuse);
    }
    {
        // A busy semaphore: no selector, no release of another client's
        // semaphore, no decision, nothing usable.
        Registers io; zero(io); io.values[0xfd0]=0; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        auto begin=io.events.size();
        CHECK(regs.prepareScanoutPat(pat,false)==Result::Busy && pat==7 && !regs.faulted());
        CHECK(regs.patDecision()==PatDecision::None);
        for(size_t i=begin;i<io.events.size();++i) CHECK(io.events[i].kind!='w' || io.events[i].offset==0x130030);
        CHECK(regs.writeGgtt(0x800000,0x30000100000001)==Result::NotReady);
    }
    // Acquisition (5), selector (1), 8 reads (40), release (1): every failure
    // faults closed with no usable index; after acquisition the semaphore is
    // still released.
    for(size_t cut=1;cut<=47;++cut) {
        Registers io; zero(io); LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.qualify()==Result::Ok);
        CHECK(regs.acquire(Gt::Primary)==Result::Ok && regs.acquire(Gt::Media)==Result::Ok);
        io.failAt=io.events.size()+cut;
        CHECK(regs.prepareScanoutPat(pat,false)==Result::Fault && pat==7 && regs.faulted());
        if(cut>5) CHECK(io.events.back().offset==0xfd0 && io.events.back().kind=='w');
        for(auto e:io.events) CHECK(!(e.kind=='w' && (e.offset&~0x380000U)>=0x4800 && (e.offset&~0x380000U)<0x4810));
    }
    {
        Registers io; LnlRegisters regs(io); uint8_t pat=7;
        CHECK(regs.prepareScanoutPat(pat,false)==Result::NotReady && regs.patDecision()==PatDecision::None);
        CHECK(std::string(patDecisionName(PatDecision::Program))=="program-index3");
    }
}
unsigned registerTests() { nominal(); failures(); programmedPat(); inspectedPat(); displayMapping(); return checks; }
