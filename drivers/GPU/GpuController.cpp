// SPDX-License-Identifier: MIT
#include "GpuController.hpp"
#ifndef BIGSURF_GPU_CONTROLLER_HOST
#include <mach/vm_param.h>
#endif

namespace BigSurfGpu {
namespace {
class Guard final {
public:
    explicit Guard(IOLock *lock) : lock_(lock) { if(lock_) IOLockLock(lock_); }
    ~Guard() { if(lock_) IOLockUnlock(lock_); }
    Guard(const Guard &)=delete;
    Guard &operator=(const Guard &)=delete;
private:
    IOLock *lock_;
};
}
Controller::~Controller() {
    // Active/quarantined memory and display clients each retain the owner,
    // preventing this destructor while their device references still exist.
    if(lock_) IOLockFree(lock_);
}
bool Controller::matches(IOService *provider) {
    auto pci = OSDynamicCast(IOPCIDevice, provider);
    return pci && pci->configRead16(kIOPCIConfigVendorID) == 0x8086 &&
        pci->configRead16(kIOPCIConfigDeviceID) == 0x64a0 &&
        pci->configRead16(kIOPCIConfigSubSystemVendorID) == 0x1414 &&
        pci->configRead16(kIOPCIConfigSubSystemID) == 0x0093;
}
bool Controller::open(IOService *provider, IOService *owner) {
    if (pci_ || !owner) return false;
    if(!lock_) lock_=IOLockAlloc();
    if(!lock_) return false;
    Guard guard(lock_);
    auto pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || !pci->open(owner)) return false;
    // Retain the provider independently of the framebuffer's attachment lifetime.
    pci->retain();
    pci_ = pci;
    owner_ = owner; // borrowed; owner must close before destruction
    return true;
}
Result Controller::close() {
    IOService *releaseOwner=nullptr;
    {
        Guard guard(lock_);
        if(display_) return Result::Busy;
        if(memory_) {
            auto result=memory_->stop();
            if(result!=Result::Ok) return result;
            delete memory_; memory_=nullptr;
        }
        if(ownerHeld_) { releaseOwner=owner_; ownerHeld_=false; }
        if(pci_) { if(!yielded_) pci_->close(owner_); pci_->release(); }
        pci_=nullptr; owner_=nullptr; yielded_=false;
    }
    if(releaseOwner) releaseOwner->release();
    return Result::Ok;
}
Result Controller::yieldProvider() {
    Guard guard(lock_);
    if(yielded_) return Result::Invalid;
    if(!pci_ || !owner_) return Result::NotReady;
    pci_->close(owner_);
    yielded_=true;
    return Result::Ok;
}
Result Controller::prepareDisplayRegisters(DisplayRegisterAccess &out) {
    Guard guard(lock_);
    if(out.io || out.generation) return Result::Busy;
    if(!pci_ || !owner_ || yielded_) return Result::NotReady;
    if(display_) return Result::Busy;
    if(nextDisplayGeneration_==UINT64_MAX) return Result::Exhausted;
    auto mapping=new IOKitMmio;
    if(!mapping) return Result::Exhausted;
    auto result=mapping->open(pci_);
    if(result!=Result::Ok) { mapping->close();delete mapping;return result; }
    // Mapping alone has made no hardware mutation. Only a successfully mapped
    // access is published and takes the independent display-owner reference.
    owner_->retain();
    display_=mapping;displayGeneration_=nextDisplayGeneration_++;
    out={display_,displayGeneration_};
    return Result::Ok;
}
Result Controller::releaseDisplayRegisters(DisplayRegisterAccess access) {
    IOService *releaseOwner=nullptr;
    {
        Guard guard(lock_);
        if(!access.io || !access.generation) return Result::Invalid;
        if(!display_) return Result::NotReady;
        if(access.io!=display_ || access.generation!=displayGeneration_) return Result::Invalid;
        display_->close();delete display_;display_=nullptr;displayGeneration_=0;
        releaseOwner=owner_;
    }
    // The final release can invoke lifecycle code; never do it under lock_.
    if(releaseOwner) releaseOwner->release();
    return Result::Ok;
}
Result Controller::prepareMemory(Span window,DmaMode mode,PatPolicy pat) {
    IOService *releaseOwner=nullptr;
    Result result;
    {
        Guard guard(lock_);
        if(!pci_ || yielded_) return Result::NotReady;
        if(memory_) return Result::Busy;
        if(nextMemoryGeneration_==UINT64_MAX) return Result::Exhausted;
        memory_=new MemoryService;
        if(!memory_) return Result::Exhausted;
        owner_->retain(); ownerHeld_=true;
        result=memory_->initialize(pci_,owner_,window,mode,nextMemoryGeneration_++,pat);
        if(result!=Result::Ok && memory_->stop()==Result::Ok) {
            delete memory_; memory_=nullptr;
            releaseOwner=owner_; ownerHeld_=false;
        }
    }
    if(releaseOwner) releaseOwner->release();
    return result;
}
Result Controller::closeMemory() {
    IOService *releaseOwner=nullptr;
    {
        Guard guard(lock_);
        if(!memory_) return Result::Ok;
        auto result=memory_->stop();
        if(result!=Result::Ok) return result;
        delete memory_; memory_=nullptr;
        releaseOwner=owner_; ownerHeld_=false;
    }
    if(releaseOwner) releaseOwner->release();
    return Result::Ok;
}
Result Controller::allocateScanout(uint64_t bytes,uint64_t alignment,BufferHandle &out,bool contiguous) {
    Guard guard(lock_);
    return memory_ ? memory_->create(bytes,alignment,out,contiguous) : Result::NotReady;
}
Result Controller::allocateDpt(BufferHandle source,BufferHandle &out) {
    Guard guard(lock_);
    return memory_ ? memory_->createDpt(source,out) : Result::NotReady;
}
Result Controller::aliasScanout(BufferHandle source,uint64_t alignment,BufferHandle &out,uint64_t &gpuAddress) {
    Guard guard(lock_);
    return memory_ ? memory_->createAlias(source,alignment,out,gpuAddress) : Result::NotReady;
}
Result Controller::acquireBuffer(BufferHandle handle,BufferView &out) {
    Guard guard(lock_);
    return memory_ ? memory_->acquire(handle,out) : Result::NotReady;
}
Result Controller::publishBuffer(BufferHandle handle) {
    Guard guard(lock_);
    return memory_ ? memory_->publish(handle) : Result::NotReady;
}
Result Controller::verifyBuffer(BufferHandle handle) {
    Guard guard(lock_);
    return memory_ ? memory_->verify(handle) : Result::NotReady;
}
Result Controller::verifyInheritedMapping(Span gpu,uint64_t stolenOffset) {
    Guard guard(lock_);
    return memory_ ? memory_->verifyInherited(gpu,stolenOffset) : Result::NotReady;
}
MemorySnapshot Controller::memorySnapshot() const {
    Guard guard(lock_);
    return memory_ ? memory_->snapshot() : MemorySnapshot{};
}
Result Controller::exerciseMemory(ExerciseObserver observer, void *context) {
    Guard guard(lock_);
    return memory_ ? memory_->exercise(observer,context) : Result::NotReady;
}
Result Controller::retireBufferUse(BufferHandle handle) {
    Guard guard(lock_);
    return memory_ ? memory_->retire(handle) : Result::NotReady;
}
Result Controller::freeBuffer(BufferHandle handle) {
    Guard guard(lock_);
    return memory_ ? memory_->destroy(handle) : Result::NotReady;
}
static bool extent(IODeviceMemory *memory, uint64_t &base, uint64_t &end) {
    if (!memory) return false;
    IOByteCount contiguous = 0;
    base = memory->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    auto length = memory->getLength();
    if (!base || !length || contiguous < length || length > UINT64_MAX - base) return false;
    end = base + length;
    return true;
}
IODeviceMemory *Controller::inheritedFramebuffer(uint64_t base, uint64_t length,uint64_t *stolenOffset) const {
    Guard guard(lock_);
    if (!pci_ || !base || !length || (base & PAGE_MASK) || length > UINT64_MAX - PAGE_MASK)
        return nullptr;
    auto rounded = (length + PAGE_MASK) & ~uint64_t(PAGE_MASK);
    if (rounded > UINT64_MAX - base) return nullptr;
    auto end = base + rounded;
    auto aperture = pci_->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2);
    uint64_t apertureBase, apertureEnd, mmioBase, mmioEnd;
    if (!extent(aperture, apertureBase, apertureEnd) ||
        !extent(pci_->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0), mmioBase, mmioEnd) ||
        base < apertureBase || end > apertureEnd || (base < mmioEnd && mmioBase < end)) return nullptr;
    auto range=IODeviceMemory::withSubRange(aperture, base - apertureBase, rounded);
    if(range && stolenOffset)*stolenOffset=base-apertureBase;
    return range;
}
}
