// SPDX-License-Identifier: MIT
#include "../GpuService.hpp"
#include <cstdio>
#include <cstdlib>
ServiceTest::Model ServiceTest::model;
using namespace BigSurfGpu;
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { std::fprintf(stderr,"service FAIL line %d: %s\n",__LINE__,#x); std::abort(); } } while (0)
static IOPCIDevice device;
static IOService owner;
static void initialize(MemoryService &service,uint64_t generation=1) {
    CHECK(service.initialize(&device,&owner,{0x2000000,4*1024*1024},DmaMode::DeviceMapped,generation)==Result::Ok);
    CHECK(ServiceTest::model.registers[0xdfc]==0 && ServiceTest::model.registers[0x380dfc]==0);
}
static void lifetime() {
    ServiceTest::model={};
    MemoryService service; initialize(service);
    BufferHandle pixels,dpt; BufferView view;
    CHECK(service.create(8192,4096,pixels)==Result::Ok && pixels.id);
    CHECK(service.createDpt(pixels,dpt)==Result::Ok && dpt.id!=pixels.id);
    CHECK(service.stop()==Result::Busy);
    CHECK(service.retire(pixels)==Result::Invalid); // cannot consume the DPT pin
    CHECK(service.destroy(pixels)==Result::Busy);
    CHECK(service.acquire(dpt,view)==Result::Ok && view.memory && view.bytes==4096);
    CHECK(view.gpuAddress==0x2200000 && !(view.gpuAddress&(linearDptAlignment-1)));
    auto table=static_cast<IOBufferMemoryDescriptor *>(view.memory);
    CHECK(table->words[0]==0x30000100000001ULL && table->words[1]==0x30000100001001ULL);
    for(size_t i=2;i<table->words.size();++i) CHECK(table->words[i]==0);
    CHECK(service.destroy(dpt)==Result::Busy);
    CHECK(service.acquire(pixels,view)==Result::Busy); // don't overwrite a retained view
    view.memory->release(); view={};
    CHECK(service.retire(dpt)==Result::Ok);
    CHECK(service.destroy(dpt)==Result::Ok);
    CHECK(service.destroy(pixels)==Result::Ok);
    CHECK(service.acquire(pixels,view)==Result::NotReady);
    BufferHandle later;
    CHECK(service.create(4096,4096,later)==Result::Ok && later.id>pixels.id && later.id>dpt.id);
    CHECK(service.destroy(pixels)==Result::Invalid);
    CHECK(service.destroy(later)==Result::Ok);
    CHECK(service.stop()==Result::Ok);
    CHECK(ServiceTest::model.allocated==ServiceTest::model.freed);
    MemoryService restarted; initialize(restarted,2);
    BufferHandle fresh;
    CHECK(restarted.create(4096,4096,fresh)==Result::Ok && fresh.id==pixels.id);
    CHECK(fresh.generation!=pixels.generation);
    CHECK(restarted.acquire(pixels,view)==Result::NotReady);
    CHECK(restarted.destroy(pixels)==Result::Invalid);
    CHECK(restarted.destroy(fresh)==Result::Ok && restarted.stop()==Result::Ok);
}
static void diagnostics() {
    ServiceTest::model={}; ServiceTest::model.scattered=true;
    MemoryService service; initialize(service); BufferHandle buffer; BufferView view;
    CHECK(service.create(64*pageSize,pageSize,buffer)==Result::Ok);
    CHECK(service.verify(buffer)==Result::Ok);
    auto state=service.snapshot();
    CHECK(state.ready && !state.faulted && state.powerIdle && state.buffers==1);
    CHECK(state.writes==64 && state.barriers==1 && state.externalUsers==0);
    CHECK(service.publish(buffer)==Result::NotReady);
    CHECK(service.acquire(buffer,view)==Result::Ok);
    auto ram=static_cast<IOBufferMemoryDescriptor *>(view.memory);
    ram->words[0]=0x12345678;
    CHECK(service.publish(buffer)==Result::Ok && service.snapshot().externalUsers==1);
    CHECK(service.retire(buffer)==Result::Ok);
    CHECK(service.destroy(buffer)==Result::Ok);
    // A CPU view owns its RAM independently after display/DMA use is retired.
    CHECK(ram->words[0]==0x12345678 && ram->references==1);
    view.memory->release();
    state=service.snapshot();
    CHECK(state.buffers==0 && state.writes==128 && state.barriers==2 && state.powerIdle);
    CHECK(service.stop()==Result::Ok);
    CHECK(service.verify(buffer)==Result::NotReady && service.publish(buffer)==Result::NotReady);
}
static void failures() {
    for(unsigned mode=0;mode<3;++mode) {
        ServiceTest::model={};
        MemoryService service; initialize(service); BufferHandle buffer;
        ServiceTest::model.failConfigure=mode==0;
        ServiceTest::model.failAllocate=mode==1;
        ServiceTest::model.failBindPublish=mode==2;
        CHECK(service.create(4096,4096,buffer)!=Result::Ok);
        CHECK(!buffer.id);
        CHECK(service.stop()==Result::Ok);
        CHECK(ServiceTest::model.allocated==ServiceTest::model.freed);
    }
    {
        ServiceTest::model={};
        MemoryService service; initialize(service); BufferHandle buffer;
        CHECK(service.create(4096,4096,buffer)==Result::Ok);
        ServiceTest::model.failComplete=true;
        CHECK(service.destroy(buffer)==Result::Io);
        CHECK(service.stop()==Result::Busy && ServiceTest::model.freed==0);
        ServiceTest::model.failComplete=false;
        CHECK(service.destroy(buffer)==Result::Ok && ServiceTest::model.freed==1);
        CHECK(service.stop()==Result::Ok);
    }
    {
        ServiceTest::model={};
        MemoryService service; initialize(service); BufferHandle source,dpt;
        CHECK(service.create(4096,4096,source)==Result::Ok);
        ServiceTest::model.failBindPublish=true;
        CHECK(service.createDpt(source,dpt)==Result::Io && !dpt.id);
        CHECK(service.destroy(source)==Result::Ok); // dependency pin was unwound
        CHECK(service.stop()==Result::Ok && ServiceTest::model.freed==2);
    }
    // Last case intentionally quarantines real service allocations in the model:
    // failed PTE writes must leave both child and source pinned until a reboot.
    {
        ServiceTest::model={};
        MemoryService service; initialize(service); BufferHandle source,dpt;
        CHECK(service.create(4096,4096,source)==Result::Ok);
        ServiceTest::model.failWriteOffset=0x811000;
        CHECK(service.createDpt(source,dpt)==Result::Fault && dpt.id);
        CHECK(ServiceTest::model.allocated==2 && ServiceTest::model.freed==0);
        CHECK(service.destroy(dpt)==Result::Fault && service.destroy(source)==Result::Busy);
        CHECK(service.stop()==Result::Busy);
        CHECK(service.retire(source)==Result::Invalid);
    }
}
struct ExerciseLog {
    std::vector<ExerciseEvent> events;
    bool failPublish=false;
    static void observe(void *context,const ExerciseEvent &event) {
        auto &log=*static_cast<ExerciseLog *>(context);
        CHECK(!ServiceTest::model.inGate);
        CHECK(event.sequence==log.events.size()+1);
        log.events.push_back(event);
        if(log.failPublish && event.beginning && event.phase==ExercisePhase::Publish)
            ServiceTest::model.failBindPublish=true;
    }
};
static void exercise() {
    {
        ServiceTest::model={}; ServiceTest::model.scattered=true;
        MemoryService service; ExerciseLog log;
        CHECK(service.exercise(ExerciseLog::observe,&log)==Result::NotReady);
        initialize(service);
        CHECK(service.exercise(nullptr,&log)==Result::NotReady);
        BufferHandle occupied;
        CHECK(service.create(pageSize,pageSize,occupied)==Result::Ok);
        CHECK(service.exercise(ExerciseLog::observe,&log)==Result::Busy && log.events.empty());
        CHECK(service.destroy(occupied)==Result::Ok);
        const auto before=service.snapshot();
        CHECK(service.exercise(ExerciseLog::observe,&log)==Result::Ok);
        CHECK(log.events.size()==43); // 3 * 6 operations + 3 DPT operations, each paired
        unsigned allocated=0,dpt=0;
        for(size_t i=0;i+1<log.events.size();i+=2) {
            const auto &begin=log.events[i]; const auto &end=log.events[i+1];
            CHECK(begin.beginning && !end.beginning && begin.phase==end.phase);
            CHECK(begin.pages==end.pages && begin.elapsedUs<=end.elapsedUs);
            CHECK(end.result==Result::Ok && !end.memory.faulted && end.memory.powerIdle);
            if(begin.phase==ExercisePhase::Allocate) {
                CHECK(begin.memory.buffers==0 && end.memory.buffers==1);
                CHECK(begin.pages==(allocated==0 ? 1U : allocated==1 ? 64U : 2U));
                ++allocated;
            }
            if(begin.phase==ExercisePhase::AllocateDpt) { ++dpt; CHECK(begin.pages==2); }
        }
        CHECK(allocated==3 && dpt==1);
        const auto &last=log.events.back();
        CHECK(last.phase==ExercisePhase::Complete && !last.beginning && last.result==Result::Ok);
        CHECK(!last.memory.buffers && !last.memory.externalUsers && last.memory.powerIdle);
        CHECK(last.memory.writes-before.writes==136 && last.memory.barriers-before.barriers==2);
        CHECK(service.exercise(ExerciseLog::observe,&log)==Result::Busy);
        CHECK(service.stop()==Result::Ok && ServiceTest::model.allocated==ServiceTest::model.freed);
    }
    {
        ServiceTest::model={}; MemoryService service; initialize(service);
        ExerciseLog log; log.failPublish=true;
        CHECK(service.exercise(ExerciseLog::observe,&log)==Result::Io);
        CHECK(log.events.size()==6 && log.events.back().phase==ExercisePhase::Publish);
        CHECK(log.events.back().result==Result::Io && !log.events.back().beginning);
        CHECK(service.snapshot().buffers==1 && service.snapshot().externalUsers==1);
        CHECK(service.exercise(ExerciseLog::observe,&log)==Result::Busy);
        CHECK(service.stop()==Result::Busy && !ServiceTest::model.freed);
        // The diagnostic has never armed hardware. The test owner can explicitly
        // retire its known first lease after inspecting the retained failure.
        BufferHandle buffer{1,1}; BufferView view;
        ServiceTest::model.failBindPublish=false;
        CHECK(service.acquire(buffer,view)==Result::Ok);
        CHECK(view.memory->references==2); // failed runner dropped its CPU view
        view.memory->release();
        CHECK(service.retire(buffer)==Result::Ok && service.retire(buffer)==Result::Ok);
        CHECK(service.destroy(buffer)==Result::Ok && service.stop()==Result::Ok);
    }
}
// Surface fixture: Lane D's log ring 20261105T023422-b13-s1-5-s4 records the
// GOP plane at surf=0xfea00000, pte-first=0x800003 (stolen offset 0x800000,
// DM|present), size=0x2ff03ff (1024x768) and stride=0x40 (4096 bytes): 768
// pages. The BAR2 offset of the GOP console is the same 0x800000.
static void surfaceInherited() {
    constexpr uint64_t surf=0xfea00000,stolen=0x800000,bytes=768*pageSize;
    auto entry=[](uint64_t gpu){ return uint32_t(0x800000+(gpu/pageSize)*8); };
    auto seed=[&]{
        for(uint64_t i=0;i<bytes/pageSize;++i)
            ServiceTest::model.registers[entry(surf+i*pageSize)]=(stolen+i*pageSize)|3;
    };
    ServiceTest::model={}; seed();
    MemoryService service;
    CHECK(service.verifyInherited({surf,bytes},stolen)==Result::NotReady);
    initialize(service); seed();
    CHECK(ServiceTest::model.registers[entry(surf)]==0x800003);
    const auto writes=ServiceTest::model.registerWrites;
    CHECK(service.verifyInherited({surf,bytes},stolen)==Result::Ok);
    // Read only: FORCEWAKE set+clear on both GTs plus Wa_15015404425 dummy
    // writes; never a 64-bit GSM write.
    for(uint64_t i=0;i<bytes/pageSize;++i)
        CHECK(ServiceTest::model.registers[entry(surf+i*pageSize)]==((stolen+i*pageSize)|3));
    CHECK(ServiceTest::model.registerWrites>writes && service.snapshot().powerIdle);
    CHECK(service.snapshot().writes==0);
    CHECK(ServiceTest::model.registers[0xdfc]==0 && ServiceTest::model.registers[0x380dfc]==0);
    // A wrong DSM offset, a missing DM bit, a PAT bit, a cleared or a shifted
    // entry anywhere in the span is a conflict.
    CHECK(service.verifyInherited({surf,bytes},stolen+pageSize)==Result::Conflict);
    const uint64_t last=entry(surf+bytes-pageSize),good=(stolen+bytes-pageSize)|3;
    for(uint64_t bad:{good&~2ULL,good|(1ULL<<52),0ULL,good+pageSize,good|4}) {
        ServiceTest::model.registers[last]=bad;
        CHECK(service.verifyInherited({surf,bytes},stolen)==Result::Conflict);
    }
    ServiceTest::model.registers[last]=good;
    CHECK(service.verifyInherited({surf,bytes},stolen)==Result::Ok);
    // A larger span reaches beyond the firmware mapping and fails closed.
    CHECK(service.verifyInherited({surf,bytes+pageSize},stolen)==Result::Conflict);
    for(Span bad:{Span{surf+1,bytes},Span{surf,0},Span{lnlGgttVaEnd,pageSize},Span{0,pageSize},
                  Span{lnlGgttVaEnd-0x100000,0x200000},Span{0x7ff000,pageSize}})
        CHECK(service.verifyInherited(bad,stolen)==Result::Invalid);
    // #46: the GOP's 2880x1920 frame at the same 0xfea00000 passes GUC_GGTT_TOP
    // (0xfee00000) but stays in the 4 GiB GGTT VA: read and verified, never written.
    {
        constexpr uint64_t native=0x1518000;
        for(uint64_t i=0;i<native/pageSize;++i)
            ServiceTest::model.registers[entry(surf+i*pageSize)]=(stolen+i*pageSize)|3;
        const auto before=service.snapshot().writes;
        CHECK(service.verifyInherited({surf,native},stolen)==Result::Ok);
        CHECK(service.snapshot().writes==before);
        ServiceTest::model.registers[entry(surf+native-pageSize)]=0;
        CHECK(service.verifyInherited({surf,native},stolen)==Result::Conflict);
        ServiceTest::model.registers[entry(surf+native-pageSize)]=(stolen+native-pageSize)|3;
        ServiceTest::model.registers[entry(0xfffff000)]=(stolen)|3;
        CHECK(service.verifyInherited({0xfffff000,pageSize},stolen)==Result::Ok);
    }
    CHECK(service.verifyInherited({surf,bytes},stolen+1)==Result::Invalid);
    CHECK(service.snapshot().powerIdle && !service.snapshot().faulted);
    CHECK(service.stop()==Result::Ok);
    CHECK(service.verifyInherited({surf,bytes},stolen)==Result::NotReady);
}
// Surface firmware PAT: indices 0-3 read 0 on both GTs.
static void firmwarePat() {
    ServiceTest::model={};
    for(uint32_t i=0;i<4;++i) ServiceTest::model.registers[0x4800+4*i]=ServiceTest::model.registers[0x384800+4*i]=0;
    MemoryService service; initialize(service);
    auto state=service.snapshot();
    CHECK(state.ready && state.pat==3 && state.patWrites==2 && state.powerIdle);
    CHECK(ServiceTest::model.registers[0x480c]==0x3c && ServiceTest::model.registers[0x38480c]==0x3c);
    BufferHandle buffer;
    CHECK(service.create(pageSize,pageSize,buffer)==Result::Ok && service.verify(buffer)==Result::Ok);
    CHECK(service.destroy(buffer)==Result::Ok && service.stop()==Result::Ok);
    ServiceTest::model={};
    MemoryService preset; initialize(preset);
    CHECK(preset.snapshot().pat==3 && preset.snapshot().patWrites==0 && preset.stop()==Result::Ok);
    // A common 0x3c at index 1 is reused without a write; every PTE of a
    // binding then carries PAT index 1 (bits 53:52), never index 3.
    ServiceTest::model={};
    for(uint32_t i=0;i<4;++i) ServiceTest::model.registers[0x4800+4*i]=ServiceTest::model.registers[0x384800+4*i]=0;
    ServiceTest::model.registers[0x4804]=ServiceTest::model.registers[0x384804]=0x3c;
    MemoryService reused; initialize(reused);
    CHECK(reused.snapshot().pat==1 && reused.snapshot().patWrites==0);
    CHECK(ServiceTest::model.registers[0x480c]==0 && ServiceTest::model.registers[0x38480c]==0);
    BufferHandle mapped;
    CHECK(reused.create(4*pageSize,pageSize,mapped)==Result::Ok && reused.verify(mapped)==Result::Ok);
    unsigned ptes=0;
    for(auto &entry:ServiceTest::model.registers)
        if(entry.first>=0x800000 && (entry.second&1)) { ++ptes; CHECK(((entry.second>>52)&3)==1); }
    CHECK(ptes==4);
    CHECK(reused.destroy(mapped)==Result::Ok && reused.stop()==Result::Ok);
}
// #36 K5 probe service: PAT inspected, never programmed; the probe exercise
// (bind, verify, unbind + verify-cleared) still works with the reported index.
static void inspectedPat() {
    ServiceTest::model={};
    for(uint32_t i=0;i<4;++i) ServiceTest::model.registers[0x4800+4*i]=ServiceTest::model.registers[0x384800+4*i]=0;
    MemoryService service;
    CHECK(service.initialize(&device,&owner,{0x2000000,4*1024*1024},DmaMode::QualifiedIdentity,1,PatPolicy::Inspect)==Result::Ok);
    auto state=service.snapshot();
    CHECK(state.ready && state.pat==3 && state.patWrites==0 && state.patDecision==PatDecision::Program);
    CHECK(ServiceTest::model.registers[0x480c]==0 && ServiceTest::model.registers[0x38480c]==0);
    BufferHandle buffer;
    CHECK(service.create(3*1024*1024,pageSize,buffer)==Result::Ok && service.verify(buffer)==Result::Ok);
    CHECK(service.snapshot().writes==768 && service.snapshot().barriers==768/63);
    CHECK(service.destroy(buffer)==Result::Ok);
    for(auto &entry:ServiceTest::model.registers) if(entry.first>=0x800000) CHECK(!entry.second);
    CHECK(service.snapshot().writes==1536 && service.snapshot().powerIdle && service.stop()==Result::Ok);
    CHECK(ServiceTest::model.registers[0x480c]==0 && ServiceTest::model.registers[0x38480c]==0);
    // A Refuse decision still initializes (for the read-only checks) but binds nothing.
    ServiceTest::model={};
    ServiceTest::model.registers[0x480c]=0x0c;
    for(uint32_t i=0;i<3;++i) ServiceTest::model.registers[0x4800+4*i]=0;
    MemoryService refused;
    CHECK(refused.initialize(&device,&owner,{0x2000000,4*1024*1024},DmaMode::DeviceMapped,1,PatPolicy::Inspect)==Result::Ok);
    CHECK(refused.snapshot().patDecision==PatDecision::Refuse && refused.snapshot().patWrites==0);
    BufferHandle none;
    const auto writes=ServiceTest::model.registerWrites;
    CHECK(refused.create(pageSize,pageSize,none)==Result::NotReady && !none.id && !refused.snapshot().buffers);
    CHECK(ServiceTest::model.registerWrites==writes);
    CHECK(refused.stop()==Result::Ok);
}
static void contiguousBacking() {
    // #36 R2-B: the contiguity request reaches the backend; default stays scattered.
    ServiceTest::model={};
    MemoryService service; initialize(service);
    BufferHandle plain,joined;
    CHECK(service.create(pageSize,pageSize,plain)==Result::Ok && !ServiceTest::model.lastContiguous);
    CHECK(service.create(3*1024*1024+pageSize,pageSize,joined,true)==Result::Ok && ServiceTest::model.lastContiguous);
    CHECK(service.verify(joined)==Result::Ok);
    CHECK(service.destroy(joined)==Result::Ok && service.destroy(plain)==Result::Ok && service.stop()==Result::Ok);
}
static void aliasBinding() {
    // #103: a second GGTT binding of one buffer's pages, 256 KiB aligned.
    ServiceTest::model={};
    MemoryService service; initialize(service);
    BufferHandle pixels,alias,other,dpt; BufferView view; uint64_t gpu=0;
    CHECK(service.createAlias(pixels,0x40000,alias,gpu)==Result::Invalid && !alias.id); // no source
    CHECK(service.create(3*pageSize,pageSize,pixels,true)==Result::Ok);
    const auto allocated=ServiceTest::model.allocated;
    CHECK(service.createAlias(pixels,0x40000,alias,gpu)==Result::Ok && alias.id && alias.id!=pixels.id);
    CHECK(gpu==0x2040000 && !(gpu&0x3ffff) && ServiceTest::model.allocated==allocated); // no new backing
    for(uint64_t page=0;page<3;++page) {
        const auto source=ServiceTest::model.registers[0x800000+((0x2000000>>12)+page)*8];
        CHECK(source && ServiceTest::model.registers[0x800000+((gpu>>12)+page)*8]==source);
    }
    CHECK(service.verify(alias)==Result::Ok);
    CHECK(service.acquire(alias,view)==Result::NotReady && !view.memory);         // no CPU view of its own
    CHECK(service.createAlias(alias,0x40000,other,gpu)==Result::Invalid && !other.id); // never an alias of an alias
    CHECK(service.createDpt(alias,dpt)==Result::Invalid && !dpt.id);
    CHECK(service.destroy(pixels)==Result::Busy && service.stop()==Result::Busy); // pinned by the alias
    CHECK(service.destroy(alias)==Result::Ok);
    for(uint64_t page=0;page<3;++page) {
        CHECK(!ServiceTest::model.registers[0x800000+((0x2040000>>12)+page)*8]);
        CHECK(ServiceTest::model.registers[0x800000+((0x2000000>>12)+page)*8]); // the source stays bound
    }
    CHECK(service.verify(pixels)==Result::Ok && service.destroy(pixels)==Result::Ok && service.stop()==Result::Ok);
    CHECK(ServiceTest::model.allocated==ServiceTest::model.freed);
}
int main() {
    aliasBinding(); contiguousBacking(); lifetime(); diagnostics(); exercise(); surfaceInherited(); firmwarePat(); inspectedPat(); failures();
    std::printf("{\"PASS\":%u,\"FAIL\":0,\"quarantined_test_buffers\":2}\n",checks);
}
