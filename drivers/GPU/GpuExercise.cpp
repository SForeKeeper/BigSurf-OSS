// SPDX-License-Identifier: MIT
#include "GpuService.hpp"

namespace BigSurfGpu {
Result MemoryService::exercise(ExerciseObserver observer, void *context) {
    if(!observer || !ready_) return Result::NotReady;
    if(exercised_ || snapshot().buffers) return Result::Busy;
    if(snapshot().faulted) return Result::Fault;
    exercised_=true;
    const auto start=mmio_.nowUs();
    uint32_t sequence=0;
    auto emit=[&](ExercisePhase phase,uint32_t pages,bool beginning,Result result) {
        ExerciseEvent event{};
        event.sequence=++sequence; event.pages=pages; event.phase=phase;
        event.beginning=beginning; event.result=result;
        const auto now=mmio_.nowUs();
        event.elapsedUs=now>=start ? now-start : 0;
        event.memory=snapshot();
        observer(context,event);
    };
    // The third case tests DPT allocation independently of linear scanout.
    // No acquired buffer is handed to any hardware consumer by this runner.
    const uint32_t sizes[]={1,64,2};
    for(unsigned test=0;test<3;++test) {
        const auto pages=sizes[test];
        BufferHandle source{},dpt{}; BufferView view{};
        Result result=Result::Ok;
        auto step=[&](ExercisePhase phase,auto operation) {
            emit(phase,pages,true,Result::NotReady);
            result=operation();
            emit(phase,pages,false,result);
            return result==Result::Ok;
        };
        // On failure preserve all service-owned resources/usage pins for
        // diagnosis. Release only this runner's temporary CPU reference.
        auto failed=[&]() {
            if(view.memory) { view.memory->release(); view.memory=nullptr; }
            return result;
        };
        if(!step(ExercisePhase::Allocate,[&]() { return create(pages*pageSize,pageSize,source); })) return failed();
        if(!step(ExercisePhase::Acquire,[&]() { return acquire(source,view); })) return failed();
        if(!step(ExercisePhase::Publish,[&]() {
            auto slot=find(source);
            auto words=static_cast<volatile uint64_t *>(slot->ram.memory()->getBytesNoCopy());
            for(uint64_t i=0;i<view.bytes/8;++i) words[i]=0x4253475055000000ULL ^ i;
            return publish(source);
        })) return failed();
        if(!step(ExercisePhase::Verify,[&]() { return verify(source); })) return failed();
        if(test==2) {
            if(!step(ExercisePhase::AllocateDpt,[&]() { return createDpt(source,dpt); })) return failed();
            if(!step(ExercisePhase::VerifyDpt,[&]() {
                auto checked=verify(dpt);
                if(checked!=Result::Ok) return checked;
                auto src=find(source); auto table=find(dpt);
                auto words=static_cast<volatile uint64_t *>(table->ram.memory()->getBytesNoCopy());
                for(uint64_t i=0;i<table->bytes/8;++i) {
                    uint64_t expected=0;
                    if(i<pages && systemPte(src->ram.devicePages()[i],pat_,expected)!=Result::Ok) return Result::Invalid;
                    if(words[i]!=expected) return Result::Fault;
                }
                return Result::Ok;
            })) return failed();
        }
        view.memory->release(); view.memory=nullptr;
        if(!step(ExercisePhase::Retire,[&]() { return retire(source); })) return failed();
        if(dpt.id && !step(ExercisePhase::DestroyDpt,[&]() { return destroy(dpt); })) return failed();
        if(!step(ExercisePhase::Destroy,[&]() { return destroy(source); })) return failed();
    }
    const auto state=snapshot();
    const auto result=(!state.buffers && !state.externalUsers && !state.faulted && state.powerIdle)
        ? Result::Ok : Result::Fault;
    emit(ExercisePhase::Complete,0,false,result);
    return result;
}
}
