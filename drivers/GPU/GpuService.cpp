// SPDX-License-Identifier: MIT
#include "GpuService.hpp"

namespace BigSurfGpu {
Result MemoryService::initialize(IOPCIDevice *device, IOService *owner, Span window, DmaMode mode, uint64_t generation,
                                 PatPolicy patPolicy) {
    if(device_ || loop_ || gate_) return Result::Busy;
    if(!device || !owner || !generation || !contains({lnlGgttStart,lnlGgttEnd-lnlGgttStart},window) ||
       window.bytes>256ULL*1024*1024 ||
       (mode!=DmaMode::DeviceMapped && mode!=DmaMode::QualifiedIdentity)) return Result::Invalid;
    if(patPolicy!=PatPolicy::Program && patPolicy!=PatPolicy::Inspect) return Result::Invalid;
    device_=device; window_=window; mode_=mode; generation_=generation; patPolicy_=patPolicy;
    loop_=IOWorkLoop::workLoop();
    gate_=IOCommandGate::commandGate(owner);
    if(!loop_ || !gate_) return Result::Exhausted;
    if(loop_->addEventSource(gate_)!=kIOReturnSuccess) return Result::Io;
    auto result=mmio_.open(device);
    if(result!=Result::Ok) return result;
    result=invoke(Action::Initialize);
    ready_=result==Result::Ok;
    return result;
}
Result MemoryService::beginPower() {
    auto result=registers_.acquire(Gt::Primary);
    if(result!=Result::Ok) return result;
    primary_=true;
    result=registers_.acquire(Gt::Media);
    if(result==Result::Ok) media_=true;
    return result;
}
Result MemoryService::endPower(Result result) {
    if(registers_.faulted()) return Result::Fault;
    if(media_) {
        if(registers_.release(Gt::Media)!=Result::Ok) return Result::Fault;
        media_=false;
    }
    if(primary_) {
        if(registers_.release(Gt::Primary)!=Result::Ok) return Result::Fault;
        primary_=false;
    }
    return result;
}
IOReturn MemoryService::gated(OSObject *,void *arg,void *,void *,void *) {
    auto &r=*static_cast<Request *>(arg);
    auto &s=*r.service;
    if(r.action==Action::Publish) {
        r.result=(s.registers_.faulted() || s.ggtt_.faulted()) ? Result::Fault : r.slot->buffer.publishCpuWrites();
        return kIOReturnSuccess;
    }
    if(r.action==Action::Acquire) {
        r.result=s.registers_.faulted() ? Result::Fault : r.slot->buffer.retain();
        return kIOReturnSuccess;
    }
    if(r.action==Action::Retire) {
        r.result=r.slot->buffer.releaseUser();
        return kIOReturnSuccess;
    }
    if(r.action==Action::Initialize) {
        r.result=s.registers_.qualify();
        if(r.result!=Result::Ok) return kIOReturnSuccess;
    } else if(r.action==Action::Unmap) {
        if(r.slot->buffer.users()) { r.result=Result::Busy; return kIOReturnSuccess; }
        if(r.slot->buffer.state()==MappingState::Empty) { r.result=Result::Ok; return kIOReturnSuccess; }
        if(r.slot->buffer.state()==MappingState::Faulted) { r.result=Result::Fault; return kIOReturnSuccess; }
    }
    r.result=s.beginPower();
    if(r.result==Result::Ok) {
        switch(r.action) {
        case Action::Initialize:
            r.result=s.registers_.prepareScanoutPat(s.pat_,s.patPolicy_==PatPolicy::Program);
            if(r.result==Result::Ok) r.result=s.ggtt_.discover(s.window_);
            break;
        case Action::Bind: r.result=r.slot->buffer.bind(r.slot->alignment,s.pat_); break;
        case Action::Unmap: r.result=r.slot->buffer.unmap(); break;
        case Action::Verify: r.result=r.slot->buffer.verify(s.pat_); break;
        case Action::VerifyInherited: r.result=s.checkInherited(r.span,r.stolen); break;
        default: r.result=Result::Invalid; break;
        }
    }
    r.result=s.endPower(r.result);
    return kIOReturnSuccess;
}
Result MemoryService::checkInherited(Span span,uint64_t stolen) {
    // Both GTs are awake here. Read only; the first mismatch stops the scan.
    for(uint64_t offset=0;offset<span.bytes;offset+=pageSize) {
        uint64_t expected,pte;
        if(stolenPte(stolen+offset,expected)!=Result::Ok) return Result::Invalid;
        auto result=registers_.readGgtt(span.base+offset,pte);
        if(result!=Result::Ok) return result;
        if(pte!=expected) return Result::Conflict;
    }
    return Result::Ok;
}
Result MemoryService::verifyInherited(Span span,uint64_t stolen) {
    if(!ready_) return Result::NotReady;
    if(registers_.faulted() || ggtt_.faulted()) return Result::Fault;
    // #46: the inherited GOP surface may sit above GUC_GGTT_TOP (read only).
    if(!contains({lnlGgttStart,lnlGgttVaEnd-lnlGgttStart},span) || (stolen&(pageSize-1)) ||
       span.bytes>256ULL*1024*1024 || stolen>(uint64_t(1)<<lnlDmaBits)-span.bytes)
        return Result::Invalid;
    return invoke(Action::VerifyInherited,nullptr,span,stolen);
}
Result MemoryService::invoke(Action action,Slot *slot,Span span,uint64_t stolen) {
    if(!gate_) return Result::NotReady;
    Request request{this,action,slot,Result::NotReady,span,stolen};
    if(gate_->runAction(gated,&request)!=kIOReturnSuccess) return Result::Io;
    return request.result;
}
MemoryService::Slot *MemoryService::find(BufferHandle handle) const {
    if(!handle.id || handle.generation!=generation_) return nullptr;
    for(auto slot:slots_) if(slot && slot->id==handle.id) return slot;
    return nullptr;
}
Result MemoryService::create(uint64_t bytes,uint64_t alignment,BufferHandle &out,bool contiguous) {
    return createSlot(bytes,alignment,nullptr,out,contiguous);
}
Result MemoryService::createDpt(BufferHandle parent,BufferHandle &out) {
    auto source=find(parent);
    if(!source || source->parent || source->buffer.state()!=MappingState::Bound) return Result::Invalid;
    uint64_t bytes;
    auto result=linearDptBytes(source->bytes/pageSize,bytes);
    if(result!=Result::Ok) return result;
    return createSlot(bytes,linearDptAlignment,source,out);
}
Result MemoryService::createAlias(BufferHandle parent,uint64_t alignment,BufferHandle &out,uint64_t &gpuAddress) {
    auto source=find(parent);
    if(!source || source->parent || source->buffer.state()!=MappingState::Bound) return Result::Invalid;
    auto result=createSlot(source->bytes,alignment,source,out,false,true);
    if(result==Result::Ok) {
        auto slot=find(out);
        gpuAddress=slot ? slot->buffer.gpuAddress() : 0;
        if(!gpuAddress) result=Result::Fault;
    }
    return result;
}
Result MemoryService::createSlot(uint64_t bytes,uint64_t alignment,Slot *source,BufferHandle &out,bool contiguous,
                                 bool alias) {
    if(out.id) return Result::Busy;
    if(!ready_) return Result::NotReady;
    if(registers_.faulted() || ggtt_.faulted()) return Result::Fault;
    // An inspected Refuse decision leaves no usable PAT index: bind nothing.
    if(registers_.patDecision()==PatDecision::Refuse) return Result::NotReady;
    if(!validPages({0,bytes}) || bytes>256ULL*1024*1024 || alignment<pageSize ||
       (alignment&(alignment-1))) return Result::Invalid;
    unsigned index=0;
    while(index<8 && slots_[index]) ++index;
    if(index==8 || next_==UINT64_MAX) return Result::Exhausted;
    auto slot=new Slot(ggtt_,alias);
    if(!slot) return Result::Exhausted;
    slots_[index]=slot;
    slot->id=next_++; slot->bytes=bytes; slot->alignment=alignment; slot->aliased=alias;
    // Return a handle even on an ambiguous failure, so the retained allocation
    // remains visible to the owner. destroy() refuses any unsafe reclamation.
    out={slot->id,generation_};
    Result result=Result::Ok;
    if(alias) {
        // #103: no backing of its own; the source's pages, pinned below.
        slot->alias.borrow(&source->ram,bytes);
        result=slot->buffer.allocate(bytes);
        if(result==Result::Ok) result=invoke(Action::Acquire,source);
        if(result==Result::Ok) slot->parent=source->id;
    } else {
        result=slot->ram.configure(device_,mode_,contiguous);
        if(result==Result::Ok) result=slot->buffer.allocate(bytes);
    }
    if(result==Result::Ok && source && !alias) {
        result=invoke(Action::Acquire,source);
        if(result==Result::Ok) {
            slot->parent=source->id;
            result=writeLinearDpt(static_cast<volatile uint64_t *>(slot->ram.memory()->getBytesNoCopy()),
                bytes,source->ram.devicePages(),source->bytes/pageSize,pat_);
        }
    }
    if(result==Result::Ok) result=invoke(Action::Bind,slot);
    if(result!=Result::Ok) {
        // A Bound/Faulted mapping is retained on power-release failure even if
        // its PTE writes succeeded. Never turn that failure into usable output.
        if(!registers_.faulted() && slot->buffer.state()!=MappingState::Faulted &&
           destroy(out)==Result::Ok) out={};
    }
    return result;
}
Result MemoryService::acquire(BufferHandle handle,BufferView &out) {
    if(out.memory) return Result::Busy;
    auto slot=find(handle);
    if(!ready_ || !slot || !slot->ram.memory()) return Result::NotReady;
    if(slot->externalUsers==UINT32_MAX) return Result::Exhausted;
    auto result=invoke(Action::Acquire,slot);
    if(result!=Result::Ok) return result;
    ++slot->externalUsers;
    slot->ram.memory()->retain();
    out={slot->ram.memory(),slot->buffer.gpuAddress(),slot->bytes};
    return Result::Ok;
}
Result MemoryService::publish(BufferHandle handle) {
    auto slot=find(handle);
    if(!ready_ || !slot || !slot->externalUsers) return Result::NotReady;
    return invoke(Action::Publish,slot);
}
Result MemoryService::verify(BufferHandle handle) {
    auto slot=find(handle);
    if(!ready_ || !slot || slot->buffer.state()!=MappingState::Bound) return Result::NotReady;
    return invoke(Action::Verify,slot);
}
MemorySnapshot MemoryService::snapshot() const {
    MemorySnapshot out{};
    out.generation=generation_; out.window=window_; out.pat=pat_;
    out.ready=ready_; out.faulted=registers_.faulted() || ggtt_.faulted();
    out.powerIdle=registers_.idle(); out.writes=ggtt_.writeCount(); out.barriers=ggtt_.barrierCount();
    out.patWrites=registers_.patWrites(); out.patDecision=registers_.patDecision();
    for(auto slot:slots_) if(slot) { ++out.buffers; out.externalUsers+=slot->externalUsers; }
    return out;
}
Result MemoryService::retire(BufferHandle handle) {
    auto slot=find(handle);
    // An external client cannot accidentally consume a DPT's dependency pin.
    if(!slot || !slot->externalUsers) return Result::Invalid;
    auto result=invoke(Action::Retire,slot);
    if(result==Result::Ok) --slot->externalUsers;
    return result;
}
Result MemoryService::destroy(BufferHandle handle) {
    auto slot=find(handle);
    if(!slot) return Result::Invalid;
    auto result=invoke(Action::Unmap,slot);
    if(result!=Result::Ok) return result;
    // This path is outside the command gate. All DMA completion is explicit.
    result=slot->buffer.close();
    if(result!=Result::Ok) return result;
    // configure() can own a mapper even before RamBuffer.allocate() is called.
    result=slot->ram.release();
    if(result!=Result::Ok) return result;
    if(slot->parent) {
        auto parent=find({slot->parent,generation_});
        if(!parent || invoke(Action::Retire,parent)!=Result::Ok) return Result::Fault;
    }
    for(auto &entry:slots_) if(entry==slot) entry=nullptr;
    delete slot;
    return Result::Ok;
}
Result MemoryService::stop() {
    for(auto slot:slots_) if(slot) return Result::Busy;
    if(!registers_.idle()) return Result::Fault;
    ready_=false;
    mmio_.close();
    if(gate_) {
        if(loop_ && gate_->getWorkLoop()==loop_ && loop_->removeEventSource(gate_)!=kIOReturnSuccess)
            return Result::Io;
        gate_->release(); gate_=nullptr;
    }
    if(loop_) { loop_->release(); loop_=nullptr; }
    device_=nullptr;
    return Result::Ok;
}
}
