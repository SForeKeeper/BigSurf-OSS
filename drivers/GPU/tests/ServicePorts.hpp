// SPDX-License-Identifier: MIT
#pragma once
#ifndef BIGSURF_GPU_SERVICE_HOST
#error Host test ports must never be included in a kernel candidate
#endif
#include "../GpuBuffer.hpp"
#include "../GpuRegisters.hpp"
#include <cassert>
#include <map>
#include <vector>
#include <cstring>

namespace ServiceTest {
struct Model {
    bool inGate=false,failAllocate=false,failConfigure=false,failComplete=false;
    bool failBindPublish=false;
    bool scattered=false,lastContiguous=false;
    bool failMmioOpen=false;
    unsigned mapsOpened=0,mapsClosed=0,lifecycleLocks=0;
    const void *lifecycleOwner=nullptr;
    uint32_t failWriteOffset=0;
    unsigned allocated=0,freed=0,registerReads=0,registerWrites=0;
    uint64_t time=0,nextDma=0x100000000;
    std::map<uint32_t,uint64_t> registers{
        {0xd8c,0x05010000},{0x380d8c,0x05000000},{0xdfc,0},{0x380dfc,0},
        {0xfd0,1},{0x4800,12},{0x4804,14},{0x4808,15},{0x480c,60},
        {0x384800,12},{0x384804,14},{0x384808,15},{0x38480c,60},{0x1901f8,0}};
};
extern Model model;
}
using IOReturn=int;
constexpr IOReturn kIOReturnSuccess=0;
class OSObject {
public:
    unsigned references=1;
    virtual ~OSObject()=default;
    void retain() { ++references; }
    void release() {
        assert(references);
        if(this==ServiceTest::model.lifecycleOwner) assert(!ServiceTest::model.lifecycleLocks);
        if(!--references) delete this;
    }
};
class IOService: public OSObject {};
class IODeviceMemory;
class IOPCIDevice: public IOService {
public:
    bool allowOpen=true;IOService *openedBy=nullptr;
    unsigned opens=0,closes=0;
    std::map<unsigned,uint16_t> config{{0,0x8086},{2,0x64a0},{0x2c,0x1414},{0x2e,0x0093}};
    std::map<unsigned,IODeviceMemory *> bars;
    bool open(IOService *owner) {if(!allowOpen || openedBy)return false;openedBy=owner;++opens;return true;}
    void close(IOService *owner) {assert(owner==openedBy);openedBy=nullptr;++closes;}
    uint16_t configRead16(unsigned offset) {return config[offset];}
    IODeviceMemory *getDeviceMemoryWithRegister(unsigned offset) {return bars[offset];}
};
class IOMemoryDescriptor: public OSObject {};
class IOBufferMemoryDescriptor: public IOMemoryDescriptor {
public:
    explicit IOBufferMemoryDescriptor(uint64_t bytes): words(bytes/8,0) {}
    void *getBytesNoCopy() { return words.data(); }
    std::vector<uint64_t> words;
};
class IOCommandGate;
class IOWorkLoop: public OSObject {
public:
    static IOWorkLoop *workLoop() { return new IOWorkLoop; }
    IOReturn addEventSource(IOCommandGate *);
    IOReturn removeEventSource(IOCommandGate *);
};
class IOCommandGate: public OSObject {
public:
    using Action=IOReturn (*)(OSObject *,void *,void *,void *,void *);
    static IOCommandGate *commandGate(OSObject *owner) {
        auto gate=new IOCommandGate; gate->owner_=owner; return gate;
    }
    IOWorkLoop *getWorkLoop() const { return loop_; }
    IOReturn runAction(Action action,void *arg) {
        assert(!ServiceTest::model.inGate && loop_);
        ServiceTest::model.inGate=true;
        auto result=action(owner_,arg,nullptr,nullptr,nullptr);
        ServiceTest::model.inGate=false;
        return result;
    }
    IOWorkLoop *loop_=nullptr;
    OSObject *owner_=nullptr;
};
inline IOReturn IOWorkLoop::addEventSource(IOCommandGate *gate) { gate->loop_=this; return 0; }
inline IOReturn IOWorkLoop::removeEventSource(IOCommandGate *gate) { gate->loop_=nullptr; return 0; }

namespace BigSurfGpu {
enum class DmaMode { DeviceMapped, QualifiedIdentity };
class IOKitRam final: public RamIo {
public:
    Result configure(IOPCIDevice *,DmaMode,bool contiguous=false) {
        assert(!ServiceTest::model.inGate);
        ServiceTest::model.lastContiguous=contiguous;
        return ServiceTest::model.failConfigure ? Result::NotReady : Result::Ok;
    }
    Result allocate(uint64_t bytes) override {
        auto &model=ServiceTest::model;
        assert(!model.inGate && !memory_);
        if(model.failAllocate) return Result::Exhausted;
        memory_=new IOBufferMemoryDescriptor(bytes);
        ++model.allocated;
        pages_.resize(bytes/pageSize);
        for(auto &page:pages_) { page=model.nextDma; model.nextDma+=pageSize*(model.scattered ? 3 : 1); }
        return Result::Ok;
    }
    const uint64_t *devicePages() const override { return pages_.data(); }
    Result publishCpuWrites() override {
        return ServiceTest::model.inGate && ServiceTest::model.failBindPublish ? Result::Io : Result::Ok;
    }
    Result release() override {
        auto &model=ServiceTest::model;
        assert(!model.inGate);
        if(memory_ && model.failComplete) return Result::Io;
        if(memory_) { memory_->release(); memory_=nullptr; ++model.freed; }
        pages_.clear();
        return Result::Ok;
    }
    IOBufferMemoryDescriptor *memory() const { return memory_; }
private:
    IOBufferMemoryDescriptor *memory_=nullptr;
    std::vector<uint64_t> pages_;
};
class IOKitMmio final: public RegisterIo {
public:
    Result open(IOPCIDevice *) {
        auto &m=ServiceTest::model;assert(!m.inGate);
        if(opened_)return Result::Busy;
        if(m.failMmioOpen)return Result::Io;
        opened_=true;++m.mapsOpened;return Result::Ok;
    }
    void close() {auto &m=ServiceTest::model;assert(!m.inGate);if(opened_){++m.mapsClosed;opened_=false;}}
    Result read32(uint32_t offset,uint32_t &value) override {
        auto &m=ServiceTest::model; assert(m.inGate && opened_);
        assert(m.registers.count(offset));
        value=uint32_t(m.registers[offset]); ++m.registerReads; return Result::Ok;
    }
    Result read64(uint32_t offset,uint64_t &value) override {
        auto &m=ServiceTest::model; assert(m.inGate && opened_);
        value=m.registers[offset]; ++m.registerReads; return Result::Ok;
    }
    Result write32(uint32_t offset,uint32_t value) override {
        auto &m=ServiceTest::model; assert(m.inGate && opened_);
        ++m.registerWrites;
        if(offset==m.failWriteOffset) return Result::Io;
        if(offset==0xa188 || offset==0x38a188)
            m.registers[offset==0xa188 ? 0xdfc : 0x380dfc]=value&1;
        // PAT entries 0-3 (primary/media) are plain storage.
        if((offset&~0x380000U)>=0x4800 && (offset&~0x380000U)<0x4810) m.registers[offset]=value;
        return Result::Ok;
    }
    Result write64(uint32_t offset,uint64_t value) override {
        auto &m=ServiceTest::model; assert(m.inGate && opened_);
        ++m.registerWrites;
        m.registers[offset]=value;
        return offset==m.failWriteOffset ? Result::Io : Result::Ok;
    }
    uint64_t nowUs() override { return ServiceTest::model.time; }
    void delayUs(unsigned us) override { ServiceTest::model.time+=us; }
private:
    bool opened_=false;
};
}
