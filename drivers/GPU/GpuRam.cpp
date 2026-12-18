// SPDX-License-Identifier: MIT
#include "GpuRam.hpp"
#include "GpuDma.hpp"
#include <IOKit/IOMapper.h>
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <mach/task.h>

namespace BigSurfGpu {
Result IOKitRam::configure(IOPCIDevice *device, DmaMode mode, bool contiguous) {
    if (configured_ || memory_ || dma_ || pages_) return Result::Busy;
    if (!device || (mode != DmaMode::DeviceMapped && mode != DmaMode::QualifiedIdentity))
        return Result::Invalid;
    if (mode == DmaMode::DeviceMapped) {
        mapper_ = IOMapper::copyMapperForDevice(device);
        if (!mapper_) return Result::NotReady;
    } else {
        // Re-qualify at the point of use: no device or system mapper, no
        // iommu-parent, and the DMAR GFX unit's GSTS.TES clear (GpuDma).
        // A mapper appearing since the caller's decision also refuses.
        if (qualifyDma(device).choice != DmaChoice::QualifiedIdentity) return Result::Conflict;
    }
    mode_ = mode;
    contiguous_ = contiguous;
    configured_ = true;
    return Result::Ok;
}
Result IOKitRam::allocate(uint64_t bytes) {
    if (!configured_) return Result::NotReady;
    if (memory_ || dma_ || pages_) return Result::Busy;
    // Bound resource consumption for the initial display/DPT service. 256 MiB
    // is ample for the internal panel and avoids unbounded user-controlled RAM.
    if (!validPages({0, bytes}) || bytes > 256ULL * 1024 * 1024) return Result::Invalid;
    bytes_ = bytes;
    const IOOptionBits options = kIODirectionInOut | kIOMemoryKernelUserShared | kIOMapWriteCombineCache;
    if (contiguous_) {
        // Host-physically contiguous (kIOMemoryPhysicallyContiguous alone is
        // not honoured when a system mapper exists) and below the DMA limit,
        // page aligned by the mask's clear low bits.
        const mach_vm_address_t mask = ((mach_vm_address_t(1) << lnlDmaBits) - 1) & ~mach_vm_address_t(pageSize - 1);
        memory_ = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            options | kIOMemoryHostPhysicallyContiguous, bytes, mask);
    } else {
        memory_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, bytes, pageSize);
    }
    if (!memory_) return Result::Exhausted;
    auto cpu = memory_->getBytesNoCopy();
    if (!cpu || memory_->getLength() != bytes || (uintptr_t(cpu) & (pageSize - 1)))
        return Result::Invalid;
    if (contiguous_) {
        IOByteCount run = 0;
        const auto first = memory_->getPhysicalSegment(0, &run, kIOMemoryMapperNone);
        if (!first || (first & (pageSize - 1)) || run < bytes) return Result::Conflict;
    }
    bzero(cpu, bytes);
    IODMACommand::SegmentOptions spec{};
    spec.fStructSize = sizeof(spec);
    spec.fNumAddressBits = lnlDmaBits;
    spec.fMaxSegmentSize = pageSize;
    spec.fMaxTransferSize = bytes;
    spec.fAlignment = spec.fAlignmentLength = spec.fAlignmentInternalSegments = pageSize;
    // kUnmapped explicitly avoids fallback to the system mapper for a separately
    // qualified identity device. kMapped always carries this device's mapper.
    dma_ = IODMACommand::withSpecification(kIODMACommandOutputHost64, &spec,
        mode_ == DmaMode::DeviceMapped ? IODMACommand::kMapped : IODMACommand::kUnmapped,
        mapper_, nullptr);
    if (!dma_) return Result::Exhausted;
    if (dma_->setMemoryDescriptor(memory_, false) != kIOReturnSuccess ||
        dma_->prepare() != kIOReturnSuccess) return Result::Io;
    prepared_ = true;
    if (dma_->getIOMemoryDescriptor() != memory_) return Result::Invalid;
    auto count = bytes / pageSize;
    pages_ = static_cast<uint64_t *>(IOMalloc(count * sizeof(uint64_t)));
    if (!pages_) return Result::Exhausted;
    UInt64 offset = 0;
    for (uint64_t i = 0; i < count; ++i) {
        IODMACommand::Segment64 segment{};
        UInt32 segments = 1;
        auto before = offset;
        if (dma_->gen64IOVMSegments(&offset, &segment, &segments) != kIOReturnSuccess ||
            segments != 1 || segment.fLength != pageSize || offset != before + pageSize)
            return Result::Invalid;
        uint64_t pte;
        if (systemPte(segment.fIOVMAddr, 0, pte) != Result::Ok) return Result::Invalid;
        // getIOMemoryDescriptor rejects a whole copied descriptor, but XNU can
        // also bounce individual pages without changing that descriptor. Prove
        // every generated DMA page reaches the original CPU-visible allocation.
        // These CPU addresses are comparison evidence only, never GPU PTE input.
        IOByteCount contiguous=0;
        const auto cpuPage=memory_->getPhysicalSegment(before,&contiguous,kIOMemoryMapperNone);
        const auto dmaPage=mapper_ ? mapper_->mapToPhysicalAddress(segment.fIOVMAddr) : segment.fIOVMAddr;
        if(!cpuPage || (cpuPage&(pageSize-1)) || contiguous<pageSize || dmaPage!=cpuPage)
            return Result::Conflict;
        pages_[i] = segment.fIOVMAddr;
    }
    if (offset != bytes || dma_->getIOMemoryDescriptor() != memory_) return Result::Invalid;
    ready_ = true;
    return publishCpuWrites();
}
Result IOKitRam::publishCpuWrites() {
    if (!ready_) return Result::NotReady;
    // x86 WC writes must reach the coherent system-memory fabric before the
    // controller publishes GPU translations or arms a plane. Callers must also
    // serialize concurrent writers; this is not a cross-CPU producer fence.
    __asm__ volatile("sfence" ::: "memory");
    return Result::Ok;
}
Result IOKitRam::release() {
    // RamBuffer calls only after completed unbind and reservation release.
    // Keep all backing if the DMA mapper cannot complete teardown.
    if (prepared_) {
        if (dma_->complete(true, false) != kIOReturnSuccess) return Result::Io;
        prepared_ = false;
    }
    // Do not use clear(autoComplete=true): the XNU implementation loops over
    // complete() without propagating an error. Explicit completion above lets
    // this owner retain memory when the mapper cannot finish teardown.
    if (dma_ && dma_->clearMemoryDescriptor(false) != kIOReturnSuccess) return Result::Io;
    ready_ = false;
    if (dma_) { dma_->release(); dma_ = nullptr; }
    if (memory_) { memory_->release(); memory_ = nullptr; }
    if (pages_) { IOFree(pages_, (bytes_ / pageSize) * sizeof(uint64_t)); pages_ = nullptr; }
    if (mapper_) { mapper_->release(); mapper_ = nullptr; }
    bytes_ = 0;
    configured_ = false;
    contiguous_ = false;
    return Result::Ok;
}
}
