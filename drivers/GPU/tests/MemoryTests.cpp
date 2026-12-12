// SPDX-License-Identifier: MIT
#include "../GpuMemory.hpp"
#include "../GpuBuffer.hpp"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <map>
using namespace BigSurfGpu;
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#x); std::abort(); } } while (0)
struct Io : GgttIo {
    struct Event { char kind; uint64_t address, value; };
    std::vector<Event> events;
    size_t failAt = 0;
    std::map<uint64_t,uint64_t> ptes;
    size_t reads=0,failReadAt=0;
    Result readPte(uint64_t a,uint64_t &p) override {
        ++reads; p=ptes[a]; return reads==failReadAt ? Result::Io : Result::Ok;
    }
    Result event(char kind, uint64_t address = 0, uint64_t value = 0) {
        events.push_back({kind,address,value});
        return failAt && events.size() == failAt ? Result::Io : Result::Ok;
    }
    Result writePte(uint64_t a, uint64_t p) override { ptes[a]=p; return event('w',a,p); }
    Result mediaWriteBarrier() override { return event('b'); }
    Result completeUpdate() override { return event('i'); }
};
static void encoding() {
    uint64_t out = 0;
    CHECK(systemPte(0x123456000,0,out) == Result::Ok && out == 0x123456001);
    CHECK(systemPte(0x123456000,3,out) == Result::Ok && out == 0x30000123456001);
    CHECK(systemPte(0x123456001,0,out) == Result::Invalid);
    CHECK(systemPte(0,0,out) == Result::Invalid);
    CHECK(systemPte(0x10000000000000,0,out) == Result::Invalid);
    CHECK(systemPte(0x400000000000,0,out) == Result::Invalid);
    CHECK(systemPte(0x3ffffffff000,0,out) == Result::Ok);
    CHECK(systemPte(0x1000,4,out) == Result::Invalid);
    CHECK(!validPages({UINT64_MAX-4095,4096}));
    uint64_t bytes=0;
    CHECK(linearDptBytes(0,bytes)==Result::Invalid);
    CHECK(linearDptBytes(SIZE_MAX,bytes)==Result::Invalid);
    CHECK(linearDptBytes(513,bytes)==Result::Ok && bytes==8192);
    uint64_t table[1024],pages[513];
    for(auto &p:table) p=0xdeadbeef;
    for(size_t i=0;i<513;++i) pages[i]=0x100000000ULL+i*4096;
    pages[512]=1;
    CHECK(writeLinearDpt(table,8192,pages,513,3)==Result::Invalid);
    for(auto p:table) CHECK(p==0xdeadbeef);
    pages[512]=0x100200000ULL;
    CHECK(writeLinearDpt(table,8192,pages,513,3)==Result::Ok);
    CHECK(table[0]==0x30000100000001ULL && table[512]==0x30000100200001ULL);
    for(size_t i=513;i<1024;++i) CHECK(table[i]==0);
    CHECK(writeLinearDpt(table,4096,pages,513,3)==Result::Invalid);
}
static void allocator() {
    AddressSpace s;
    CHECK(s.initialize({0x2000000,256*4096}) == Result::Ok);
    CHECK(s.initialize({0x1000,4096}) == Result::Busy);
    Reservation bios;
    CHECK(s.reserve({0x2002000,3*4096},bios) == Result::Ok);
    // Independent page occupancy oracle, including fragmentation and releases.
    bool occupied[256]{}; occupied[2]=occupied[3]=occupied[4]=true;
    std::vector<Reservation> live;
    uint32_t seed = 42;
    for (unsigned n = 0; n < 3000; ++n) {
        seed = seed*1664525u + 1013904223u;
        if (!live.empty() && (seed & 3) == 0) {
            size_t index = (seed >> 8) % live.size();
            auto r = live[index];
            for (size_t p=(r.range.base-0x2000000)/4096;p<(r.range.base-0x2000000+r.range.bytes)/4096;++p) occupied[p]=false;
            CHECK(s.release(r)==Result::Ok);
            CHECK(s.release(r)==Result::Invalid);
            live.erase(live.begin()+index);
        } else {
            unsigned count=1+((seed>>8)%8), alignment=1u<<((seed>>16)%4);
            unsigned expected=256;
            for (unsigned p=0;p+count<=256;p+=alignment) {
                bool free=true; for(unsigned q=p;q<p+count;++q) if(occupied[q]) free=false;
                if(free) {expected=p;break;}
            }
            Reservation r;
            auto result=s.allocate(count*4096,alignment*4096,r);
            if(expected==256 || live.size()==63) CHECK(result==Result::Exhausted);
            else {
                CHECK(result==Result::Ok);
                CHECK(r.range.base==0x2000000+expected*4096);
                for(unsigned p=expected;p<expected+count;++p) occupied[p]=true;
                live.push_back(r);
            }
        }
    }
    Reservation clash;
    CHECK(s.reserve(bios.range,clash)==Result::Conflict);
    CHECK(s.release(bios)==Result::Ok);
    for(auto r:live) CHECK(s.release(r)==Result::Ok);
    CHECK(s.empty());
}
static void discovery() {
    constexpr uint64_t base=0x2000000;
    // Independent bitmap oracle: preserve both present entries and nonzero
    // firmware metadata, including a run ending at the allocation-window edge.
    uint32_t random=12345;
    for(unsigned trial=0;trial<512;++trial) {
        Io io; Ggtt g(io);
        bool occupied[32]{};
        for(unsigned i=0;i<32;++i) {
            random=random*1664525+1013904223;
            occupied[i]=((random>>27)&3)==0;
            if(occupied[i]) io.ptes[base+i*4096]=(i&1) ? 1 : 2;
        }
        CHECK(g.discover({base,32*4096})==Result::Ok);
        CHECK(io.reads==32 && io.events.empty());
        Mapping mappings[32];
        unsigned next=0;
        for(unsigned i=0;i<32;++i) if(!occupied[i]) {
            CHECK(g.reserve(4096,4096,mappings[next])==Result::Ok);
            CHECK(mappings[next].reservation.range.base==base+i*4096);
            ++next;
        }
        Mapping exhausted;
        CHECK(g.reserve(4096,4096,exhausted)==Result::Exhausted);
        CHECK(io.events.empty());
    }
    for(size_t cut=1;cut<=32;++cut) {
        Io io; Ggtt g(io); io.failReadAt=cut;
        CHECK(g.discover({base,32*4096})==Result::Fault);
        CHECK(io.reads==cut && io.events.empty());
        Mapping blocked;
        CHECK(g.reserve(4096,4096,blocked)==Result::Fault);
        CHECK(g.discover({base,4096})==Result::Fault);
    }
    {
        Io io; Ggtt g(io); Mapping blocked;
        io.ptes[base]=UINT64_MAX;
        CHECK(g.discover({base,4096})==Result::Fault);
        CHECK(g.reserve(4096,4096,blocked)==Result::Fault && io.events.empty());
    }
    {
        Io io; Ggtt g(io); Mapping blocked;
        for(unsigned i=0;i<65;++i) io.ptes[base+i*8192]=1;
        CHECK(g.discover({base,130*4096})==Result::Fault);
        CHECK(g.reserve(4096,4096,blocked)==Result::Fault && io.events.empty());
    }
}
static void mappings() {
    uint64_t pages[126]; for(unsigned i=0;i<126;++i) pages[i]=0x100000000ULL+i*4096;
    Io io; Ggtt g(io); Mapping a,b;
    CHECK(g.initialize({0x2000000,256*4096})==Result::Ok);
    Reservation firmware; CHECK(g.protect({0x2000000,4096},firmware)==Result::Ok);
    CHECK(g.reserve(62*4096,4096,a)==Result::Ok);
    CHECK(a.reservation.range.base==0x2001000);
    CHECK(g.bind(a,pages,62,0)==Result::Ok);
    CHECK(io.events.size()==63 && io.events.back().kind=='i');
    CHECK(g.reserve(4096,4096,b)==Result::Ok);
    CHECK(g.bind(b,pages,1,0)==Result::Ok);
    CHECK(io.events[63].kind=='w' && io.events[64].kind=='b' && io.events[65].kind=='i');
    CHECK(g.retain(a)==Result::Ok);
    CHECK(g.unbind(a)==Result::Busy);
    CHECK(g.discard(a)==Result::Busy);
    CHECK(g.releaseUser(a)==Result::Ok);
    CHECK(g.unbind(a)==Result::Ok);
    CHECK(g.discard(a)==Result::Ok);
    CHECK(g.unbind(b)==Result::Ok && g.discard(b)==Result::Ok);
    // Every failure cut in 126 writes, two barriers and invalidation must
    // preserve the reservation and prohibit further operations.
    for(size_t cut=1;cut<=129;++cut) {
        Io bad; bad.failAt=cut; Ggtt fault(bad); Mapping m;
        CHECK(fault.initialize({0x2000000,128*4096})==Result::Ok);
        CHECK(fault.reserve(126*4096,4096,m)==Result::Ok);
        auto id=m.reservation.id;
        CHECK(fault.bind(m,pages,126,0)==Result::Fault);
        CHECK(m.state==MappingState::Faulted && m.reservation.id==id);
        CHECK(bad.events.size()==cut);
        CHECK(fault.discard(m)==Result::Fault && fault.unbind(m)==Result::Fault);
        CHECK(bad.events.size()==cut);
    }
    Io invalid; Ggtt clean(invalid); Mapping m;
    CHECK(clean.initialize({0x2000000,128*4096})==Result::Ok);
    CHECK(clean.reserve(126*4096,4096,m)==Result::Ok);
    pages[125]=1;
    CHECK(clean.bind(m,pages,126,0)==Result::Invalid && invalid.events.empty());
    CHECK(clean.discard(m)==Result::Ok);
    pages[125]=0x100000000ULL+125*4096;
    for(size_t cut=1;cut<=129;++cut) {
        Io removal; Ggtt g(removal); Mapping m;
        CHECK(g.initialize({0x2000000,128*4096})==Result::Ok);
        CHECK(g.reserve(126*4096,4096,m)==Result::Ok);
        CHECK(g.bind(m,pages,126,2)==Result::Ok);
        CHECK(removal.events.size()==129);
        removal.failAt=129+cut;
        CHECK(g.unbind(m)==Result::Fault);
        CHECK(m.state==MappingState::Faulted && m.reservation.id!=0);
        CHECK(g.discard(m)==Result::Fault);
        CHECK(removal.events.size()==129+cut);
    }
}
struct Ram : RamIo {
    uint64_t pages[126]{};
    bool live = false;
    unsigned frees = 0;
    bool allocationFails = false, releaseFails = false, publishFails = false;
    Ram() { for (unsigned i=0;i<126;++i) pages[i]=0x100000000ULL+i*4096; }
    Result allocate(uint64_t bytes) override {
        CHECK(bytes<=sizeof(pages)/sizeof(pages[0])*4096);
        CHECK(!live); live=true;
        return allocationFails ? Result::Exhausted : Result::Ok;
    }
    const uint64_t *devicePages() const override { return pages; }
    Result publishCpuWrites() override { return publishFails ? Result::Io : Result::Ok; }
    Result release() override {
        if(releaseFails) return Result::Io;
        ++frees; live=false; return Result::Ok;
    }
};
static void buffers() {
    Io io; Ggtt g(io); Ram ram; RamBuffer buffer(ram,g);
    CHECK(g.initialize({0,4096})==Result::Invalid);
    CHECK(g.initialize({0x7ff000,8192})==Result::Invalid);
    CHECK(g.initialize({0xfedff000,8192})==Result::Invalid);
    CHECK(g.initialize({lnlGgttStart,lnlGgttEnd-lnlGgttStart})==Result::Ok);
    CHECK(buffer.bind(4096,0)==Result::NotReady);
    CHECK(buffer.allocate(4095)==Result::Invalid && !ram.live);
    CHECK(buffer.allocate(4096)==Result::Ok);
    CHECK(buffer.allocate(4096)==Result::Busy);
    ram.publishFails=true;
    CHECK(buffer.bind(4096,0)==Result::Io && io.events.empty());
    CHECK(buffer.state()==MappingState::Empty && ram.live);
    ram.publishFails=false;
    CHECK(buffer.bind(4096,0)==Result::Ok);
    CHECK(buffer.gpuAddress()==lnlGgttStart);
    CHECK(buffer.bind(4096,0)==Result::Busy);
    CHECK(buffer.retain()==Result::Ok);
    CHECK(buffer.close()==Result::Busy && ram.frees==0);
    CHECK(buffer.releaseUser()==Result::Ok);
    ram.releaseFails=true;
    CHECK(buffer.close()==Result::Io && ram.live && ram.frees==0);
    CHECK(buffer.state()==MappingState::Empty && buffer.gpuAddress()==0);
    auto count=io.events.size();
    ram.releaseFails=false;
    CHECK(buffer.close()==Result::Ok && !ram.live && ram.frees==1);
    CHECK(io.events.size()==count);
    CHECK(buffer.close()==Result::Ok && ram.frees==1);
    // Partial allocation teardown is retryable without accidentally permitting bind.
    ram.allocationFails=true; ram.releaseFails=true;
    CHECK(buffer.allocate(4096)==Result::Exhausted && buffer.allocated());
    CHECK(buffer.bind(4096,0)==Result::NotReady);
    ram.releaseFails=false;
    CHECK(buffer.close()==Result::Ok && !buffer.allocated());
    // The buffer owner must retain real backing at EVERY failed install/removal
    // point, even if a write failed after reaching hardware.
    for(unsigned removing=0;removing<2;++removing) {
        for(size_t cut=1;cut<=129;++cut) {
            Io faults; Ggtt table(faults); Ram storage; RamBuffer b(storage,table);
            CHECK(table.initialize({0x2000000,128*4096})==Result::Ok);
            CHECK(b.allocate(126*4096)==Result::Ok);
            if(removing) {
                CHECK(b.bind(4096,0)==Result::Ok);
                faults.failAt=faults.events.size()+cut;
                CHECK(b.close()==Result::Fault);
            } else {
                faults.failAt=cut;
                CHECK(b.bind(4096,0)==Result::Fault);
            }
            CHECK(b.state()==MappingState::Faulted && b.gpuAddress()==0);
            CHECK(b.close()==Result::Fault);
            CHECK(storage.live && storage.frees==0 && b.allocated());
        }
    }
}
static void readback() {
    const uint64_t pages[]={0x100000000ULL,0x240003000ULL,0x130007000ULL};
    for(unsigned clearing=0;clearing<2;++clearing) for(unsigned failure=0;failure<2;++failure)
        for(unsigned cut=0;cut<3;++cut) {
            Io io; Ggtt table(io); Mapping mapping;
            CHECK(table.initialize({0x2000000,3*pageSize})==Result::Ok);
            CHECK(table.reserve(3*pageSize,pageSize,mapping)==Result::Ok);
            CHECK(table.bind(mapping,pages,3,3)==Result::Ok);
            CHECK(table.verify(mapping,pages,3,3)==Result::Ok);
            if(clearing) CHECK(table.unbind(mapping)==Result::Ok);
            if(failure) io.failReadAt=io.reads+cut+1;
            else io.ptes[0x2000000+cut*pageSize]^=1;
            CHECK((clearing ? table.verifyCleared(mapping) : table.verify(mapping,pages,3,3))==Result::Fault);
            CHECK(table.faulted() && mapping.state==MappingState::Faulted && mapping.reservation.id);
            CHECK(table.discard(mapping)==Result::Fault);
        }
}
unsigned registerTests();
int main() {
    encoding(); allocator(); discovery(); mappings(); buffers(); readback();
    checks += registerTests();
    std::printf("{\"PASS\":%u,\"FAIL\":0}\n",checks);
}
