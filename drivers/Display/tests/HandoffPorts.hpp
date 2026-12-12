// SPDX-License-Identifier: MIT
#pragma once
#ifndef BIGSURF_RAM_HANDOFF_HOST
#error Test ports must never be included in a kernel candidate
#endif
#include "AperturePorts.hpp"
#include "../../GPU/GpuBufferTypes.hpp"
#include "../../GPU/GpuMemory.hpp"
#include <vector>
class IOPCIDevice;
namespace BigSurfGpu {
// Replaces only Controller's boundary, not the production RamHandoff,
// RamAperture or InheritedPlane state machines. Real Controller/MemoryService
// are separately compiled and exercised by the GPU suite and exact KDK build.
class Controller {
public:
    IOPCIDevice *firmwareDevice=nullptr;
    IOPCIDevice *device() {assert(!inFramebufferGate);return firmwareDevice;}
    enum class Op { Allocate,Acquire,Verify,Retire,Free };
    std::vector<Op> calls;
    IOBufferMemoryDescriptor *memory=nullptr;
    BufferHandle allocated{};
    uint32_t users=0;
    uint64_t address=0x4000000,bytes=0,next=1;
    unsigned failAt=0;
    bool inFramebufferGate=false,failedAllocateHasHandle=false,wrongBytes=false,wrongDescriptorSize=false;
    RegisterIo *displayPort=nullptr;
    uint64_t displayGeneration=0,nextDisplayGeneration=1;
    unsigned displayOpens=0,displayCloses=0;
    Result displayOpenResult=Result::Ok,displayCloseResult=Result::Ok;
    Result prepareDisplayRegisters(DisplayRegisterAccess &out) {
        assert(!inFramebufferGate);++displayOpens;
        if(displayOpenResult!=Result::Ok)return displayOpenResult;
        if(displayGeneration || out.io || out.generation)return Result::Busy;
        if(!displayPort)return Result::NotReady;
        displayGeneration=nextDisplayGeneration++;out={displayPort,displayGeneration};return Result::Ok;
    }
    Result releaseDisplayRegisters(DisplayRegisterAccess access) {
        assert(!inFramebufferGate);++displayCloses;
        if(displayCloseResult!=Result::Ok)return displayCloseResult;
        if(access.io!=displayPort || !displayGeneration || access.generation!=displayGeneration)return Result::Invalid;
        displayGeneration=0;return Result::Ok;
    }
    Result enter(Op op) {
        assert(!inFramebufferGate);calls.push_back(op);
        return failAt==calls.size()?Result::Io:Result::Ok;
    }
    bool lastContiguous=false;
    Result allocateScanout(uint64_t size,uint64_t alignment,BufferHandle &out,bool contiguous=false) {
        assert(!memory && !out.id && alignment==4096);
        lastContiguous=contiguous;
        auto result=enter(Op::Allocate);
        if(result==Result::Ok || failedAllocateHasHandle) {
            bytes=size;memory=new IOBufferMemoryDescriptor(wrongDescriptorSize?size+4096:size);
            allocated={next++,17};out=allocated;
        }
        return result;
    }
    // #103: the alias binding of the one allocation (a second GGTT address).
    BufferHandle aliasHandle{};uint64_t aliasAt=0x5000000,aliasAlignment=0;unsigned aliasCalls=0;
    Result aliasResult=Result::Ok;
    Result aliasScanout(BufferHandle source,uint64_t alignment,BufferHandle &out,uint64_t &gpu) {
        assert(valid(source) && !out.id && !inFramebufferGate);++aliasCalls;aliasAlignment=alignment;
        if(aliasResult!=Result::Ok)return aliasResult;
        aliasHandle={next++,17};out=aliasHandle;gpu=aliasAt;return Result::Ok;
    }
    bool valid(BufferHandle handle) { return memory && handle.id==allocated.id && handle.generation==allocated.generation; }
    Result acquireBuffer(BufferHandle handle,BufferView &out) {
        assert(valid(handle) && !out.memory);
        auto result=enter(Op::Acquire);
        if(result==Result::Ok) { ++users;memory->retain();out={memory,address,wrongBytes?bytes+4096:bytes}; }
        return result;
    }
    Result verifyBuffer(BufferHandle handle) {
        assert(valid(handle) || (aliasHandle.id && handle.id==aliasHandle.id));return enter(Op::Verify);
    }
    Result retireBufferUse(BufferHandle handle) {
        assert(valid(handle) && users);
        auto result=enter(Op::Retire);if(result==Result::Ok)--users;return result;
    }
    Result freeBuffer(BufferHandle handle) {
        if(aliasHandle.id && handle.id==aliasHandle.id) {
            auto result=enter(Op::Free);if(result==Result::Ok)aliasHandle={};return result;
        }
        assert(valid(handle) && !users && !aliasHandle.id);
        auto result=enter(Op::Free);
        if(result==Result::Ok) { memory->release();memory=nullptr;allocated={}; }
        return result;
    }
};
}
