// SPDX-License-Identifier: BSD-3-Clause
#include "BootDma.hpp"
#include "FirmwareImage.hpp"
#include <IOKit/IOLib.h>
#include <libkern/libkern.h>
#include <libkern/OSByteOrder.h>
#include <mach/mach_types.h>

bool be201::DmaRegion::allocate(size_t bytes) {
    release();
    // Without a device IOMapper (OpenCore DisableIoMapper) the bus address is
    // physical, so a multi-page region must be physically contiguous to form
    // the single segment the firmware needs, as Linux dma_alloc_coherent is.
    // BZ uses 64-bit DMA (pcie/gen1_2/trans.c addr_size 64); the mask's low
    // zero bits make the region page aligned.
    // Linux dma_alloc_coherent returns blocks naturally aligned to their
    // power-of-two size (buddy allocator); firmware paging and section blocks
    // may rely on that, so align to the rounded size (4 KiB to 2 MiB).
    uint64_t alignment = 4096;
    while (alignment < bytes && alignment < (2ULL << 20)) alignment <<= 1;
    memory = mapper ? IOBufferMemoryDescriptor::withCapacity(bytes, kIODirectionInOut)
                    : IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                          kIODirectionInOut | kIOMemoryPhysicallyContiguous, bytes,
                          0xFFFFFFFFFFFFF000ULL & ~(alignment - 1));
    if (!memory) return false;
    bzero(memory->getBytesNoCopy(), bytes);
    command = IODMACommand::withSpecification(IODMACommand::OutputHost64, 64, bytes,
                                              IODMACommand::kMapped, bytes, 4096, mapper);
    if (!command || command->setMemoryDescriptor(memory) != kIOReturnSuccess) { release(); return false; }
    IODMACommand::Segment64 segment {};
    UInt64 offset = 0; UInt32 count = 1;
    if (command->gen64IOVMSegments(&offset, &segment, &count) != kIOReturnSuccess ||
        count != 1 || segment.fLength != bytes || offset != bytes ||
        !segment.fIOVMAddr || (segment.fIOVMAddr & 4095)) { release(); return false; }
    bus = segment.fIOVMAddr; size = bytes;
    return true;
}
void be201::DmaRegion::zero() {
    if (memory && size) bzero(memory->getBytesNoCopy(), size);
}
void be201::DmaRegion::release() {
    if (command) { command->clearMemoryDescriptor(); command->release(); command = nullptr; }
    if (memory) { memory->release(); memory = nullptr; }
    bus = 0; size = 0;
}
bool be201::DmaPagePool::allocate(unsigned pages) {
    release();
    if (!pages) return false;
    const size_t total = size_t(pages) * PageSize;
    // Omitting kIOMemoryPhysicallyContiguous lets XNU satisfy large pools from
    // scattered 0-order 4 KiB pages while keeping the kernel mapping contiguous.
    memory = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, total, PageSize);
    if (!memory) return false;
    bzero(memory->getBytesNoCopy(), total);
    buses = static_cast<uint64_t *>(IOMalloc(sizeof(uint64_t) * pages));
    if (!buses) { memory->release(); memory = nullptr; return false; }
    bzero(buses, sizeof(uint64_t) * pages);
    pageCount = pages;
    command = IODMACommand::withSpecification(IODMACommand::OutputHost64, 64, PageSize,
                                              IODMACommand::kMapped, total, PageSize, mapper);
    if (!command || command->setMemoryDescriptor(memory) != kIOReturnSuccess) { release(); return false; }
    for (unsigned i = 0; i < pages; ++i) {
        IODMACommand::Segment64 segment {};
        UInt64 offset = UInt64(i) * PageSize;
        UInt32 count = 1;
        if (command->gen64IOVMSegments(&offset, &segment, &count) != kIOReturnSuccess ||
            count != 1 || segment.fLength != PageSize || offset != UInt64(i + 1) * PageSize ||
            !segment.fIOVMAddr || (segment.fIOVMAddr & (PageSize - 1))) {
            release();
            return false;
        }
        buses[i] = segment.fIOVMAddr;
    }
    return true;
}
void be201::DmaPagePool::zero() {
    if (memory && pageCount) bzero(memory->getBytesNoCopy(), size_t(pageCount) * PageSize);
}
void be201::DmaPagePool::release() {
    if (command) { command->clearMemoryDescriptor(); command->release(); command = nullptr; }
    if (memory) { memory->release(); memory = nullptr; }
    if (buses) { IOFree(buses, sizeof(uint64_t) * pageCount); buses = nullptr; }
    pageCount = 0;
}
bool be201::BootDma::allocate() {
    DmaRegion *regions[]={&context,&scratch,&peripheral,&commandRing,&rxTransfer,&rxCompletion,&rxStatus,&iml,&pnvmDescriptors};
    for(auto *region:regions) region->mapper=mapper;
    rxBuffers.mapper=mapper;
    for(auto &region:firmwareSections) region.mapper=mapper;
    for(auto &region:pnvmSections) region.mapper=mapper;
    // Reuse persistent transport rings and RX page pool across standby/restart
    // cycles (matching Linux iwl_pcie_rx_alloc lifetime) so wakes perform zero
    // multi-page contiguous allocations.
    if (context.data() && scratch.data() && peripheral.data() && commandRing.data() &&
        rxTransfer.data() && rxCompletion.data() && rxStatus.data() && rxBuffers.allocated()) {
        context.zero(); scratch.zero(); peripheral.zero(); commandRing.zero();
        rxTransfer.zero(); rxCompletion.zero(); rxStatus.zero(); rxBuffers.zero();
    } else {
        release();
        for(auto *region:regions) region->mapper=mapper;
        rxBuffers.mapper=mapper;
        for(auto &region:firmwareSections) region.mapper=mapper;
        for(auto &region:pnvmSections) region.mapper=mapper;
        if (!context.allocate(4096) || !scratch.allocate(4096) || !peripheral.allocate(4096) ||
            !commandRing.allocate(65536) || !rxTransfer.allocate(RxCount * 16) ||
            !rxCompletion.allocate(4096) || !rxStatus.allocate(4096) ||
            !rxBuffers.allocate(RxCount)) { release(); return false; }
    }
    auto *transfer = static_cast<uint8_t *>(rxTransfer.data());
    for (unsigned i = 0; i < RxCount; ++i) {
        OSWriteLittleInt16(transfer, i * 16, static_cast<uint16_t>(i + 1));
        OSWriteLittleInt64(transfer, i * 16 + 8, rxBuffers.pageBus(i));
    }
    // Context-v2 fixed offsets, Linux iwl-context-info-v2.h. This is an
    // address/layout preparation only: scratch firmware sections/config and
    // actual queue register initialization must precede any ROM kick.
    auto *ctx = static_cast<uint8_t *>(context.data());
    OSWriteLittleInt64(ctx, 8, peripheral.bus);
    OSWriteLittleInt64(ctx, 16, rxStatus.bus);
    OSWriteLittleInt64(ctx, 24, peripheral.bus + 2048);
    OSWriteLittleInt64(ctx, 32, peripheral.bus + 3072);
    OSWriteLittleInt64(ctx, 52, commandRing.bus);
    OSWriteLittleInt64(ctx, 60, rxCompletion.bus);
    OSWriteLittleInt16(ctx, 68, 5); // log2(256 command entries) - 3
    OSWriteLittleInt16(ctx, 70, 9); // 512 RX entries as log2
    OSWriteLittleInt64(ctx, 88, scratch.bus);
    return true;
}
void be201::BootDma::release() {
    // Failed DMA-stop acknowledgement deliberately retains mappings. They must
    // not be unmapped while the device may still hold firmware-visible pointers.
    if(exposed) return;
    rxBuffers.release(); rxStatus.release(); rxCompletion.release(); rxTransfer.release();
    commandRing.release(); peripheral.release(); scratch.release(); context.release();
    iml.release(); pnvmDescriptors.release();
    for (auto &section : firmwareSections) section.release();
    for (auto &section : pnvmSections) section.release();
    firmwareCount = pnvmCount = 0; imlOffset = 0; imlBytes = 0;
    firmwarePrepared = false; firmwareSource = nullptr; firmwareLength = 0; firmwareRevision = 0;
    bzero(firmwareMap, sizeof(firmwareMap));
    bzero(firmwareMapIndex, sizeof(firmwareMapIndex));
    bzero(firmwareSectionOffset, sizeof(firmwareSectionOffset));
    bzero(firmwareSectionLength, sizeof(firmwareSectionLength));
    pnvmPrepared = false; pnvmSource = nullptr; pnvmLength = 0;
    bzero(pnvmSku, sizeof(pnvmSku)); pnvmMac = pnvmRf = 0; pnvmFragmented = false; pnvmBase = 0; pnvmTotal = 0;
    pnvmChunkCount = 0;
    bzero(pnvmChunkOffset, sizeof(pnvmChunkOffset));
    bzero(pnvmChunkLength, sizeof(pnvmChunkLength));
}

bool be201::BootDma::prepareFirmware(const uint8_t *p, size_t n, uint16_t revision) {
    Image image;
    if (!scratch.data() || inspect(p,n,image) != Result::Valid ||
        (image.aliveVersion != 7 && image.aliveVersion != 8)) return false;
    auto *s = static_cast<uint8_t *>(scratch.data());
    OSWriteLittleInt16(s,0,revision);
    OSWriteLittleInt16(s,4,1724/4);
    OSWriteLittleInt32(s,8,(1U<<16)|(1U<<17)|0xc0000);
    OSWriteLittleInt64(s,48,rxTransfer.bus);
    OSWriteLittleInt32(s,76,stepMailbox0);OSWriteLittleInt32(s,80,stepMailbox1);
    OSWriteLittleInt32(context.data(),96,1660);
    if (firmwarePrepared && firmwareSource == p && firmwareLength == n && firmwareRevision == revision &&
        iml.data() && firmwareCount) {
        // BE201 firmware writes into its DRAM/paging sections in place while
        // running, so a cache hit must zero each retained page (including tail
        // padding) and re-copy pristine bytes from p before rewriting scratch.
        iml.zero();
        memcpy(iml.data(), p + imlOffset, imlBytes);
        for (unsigned i = 0; i < firmwareCount; ++i) {
            firmwareSections[i].zero();
            memcpy(firmwareSections[i].data(), p + firmwareSectionOffset[i], firmwareSectionLength[i]);
            OSWriteLittleInt64(s, 124 + unsigned(firmwareMap[i]) * 512 + unsigned(firmwareMapIndex[i]) * 8,
                               firmwareSections[i].bus);
        }
        return true;
    }
    iml.release();
    for (auto &section : firmwareSections) section.release();
    firmwareCount = 0; imlOffset = 0; imlBytes = 0; firmwarePrepared = false;
    firmwareSource = nullptr; firmwareLength = 0; firmwareRevision = 0;
    bzero(firmwareMap, sizeof(firmwareMap));
    bzero(firmwareMapIndex, sizeof(firmwareMapIndex));
    bzero(firmwareSectionOffset, sizeof(firmwareSectionOffset));
    bzero(firmwareSectionLength, sizeof(firmwareSectionLength));
    if (!iml.allocate((image.imlLength + 4095) & ~size_t(4095))) return false;
    memcpy(iml.data(),p+image.imlOffset,image.imlLength);
    imlOffset = image.imlOffset;
    imlBytes = image.imlLength;
    unsigned group=0, counts[3]={};
    for(size_t pos=88;pos<n;) {
        uint32_t type=le32(p+pos),len=le32(p+pos+4); pos+=8;
        if(type==19) {
            const uint32_t address=le32(p+pos);
            if(address==0xffffcccc || address==0xaaaabbbb) {
                if ((group==0 && address!=0xffffcccc) || (group==1 && address!=0xaaaabbbb) || group>=2) return false;
                ++group;
            } else {
                if(firmwareCount>=192 || counts[group]>=64 || len<=4 || len-4>32768) return false;
                const unsigned idx = firmwareCount++;
                auto &section=firmwareSections[idx];
                if(!section.allocate((size_t(len-4)+4095)&~size_t(4095))) return false;
                memcpy(section.data(),p+pos+4,len-4);
                // Firmware layout is UMAC first in the map, LMAC second.
                const unsigned map = group==0 ? 1 : group==1 ? 0 : 2;
                const unsigned slot = counts[group]++;
                firmwareMap[idx] = static_cast<uint8_t>(map);
                firmwareMapIndex[idx] = static_cast<uint8_t>(slot);
                firmwareSectionOffset[idx] = pos + 4;
                firmwareSectionLength[idx] = len - 4;
                OSWriteLittleInt64(s,124+map*512+slot*8,section.bus);
            }
        }
        pos+=(size_t(len)+3)&~size_t(3);
    }
    if (group==2 && counts[0] && counts[1] && counts[2]) {
        firmwarePrepared = true;
        firmwareSource = p;
        firmwareLength = n;
        firmwareRevision = revision;
        return true;
    }
    return false;
}

bool be201::BootDma::preparePnvm(const uint8_t *p,size_t n,const uint32_t *sku,
                                uint16_t mac,uint16_t rf,bool fragmented) {
    if (!scratch.data() || !sku) return false;
    if (pnvmPrepared && pnvmSource == p && pnvmLength == n && pnvmMac == mac && pnvmRf == rf &&
        pnvmFragmented == fragmented && memcmp(pnvmSku, sku, sizeof(pnvmSku)) == 0 && pnvmBase && pnvmTotal) {
        // Refresh retained PNVM buffers and descriptor table from p so a
        // previous boot cannot leave mutated bytes or stale descriptors behind.
        if (pnvmFragmented) {
            pnvmDescriptors.zero();
            for (unsigned i = 0; i < pnvmCount; ++i) {
                pnvmSections[i].zero();
                memcpy(pnvmSections[i].data(), p + pnvmChunkOffset[i], pnvmChunkLength[i]);
                OSWriteLittleInt64(pnvmDescriptors.data(), i * 8, pnvmSections[i].bus);
            }
        } else {
            pnvmSections[0].zero();
            auto *destination = static_cast<uint8_t *>(pnvmSections[0].data());
            for (unsigned i = 0; i < pnvmChunkCount; ++i) {
                memcpy(destination, p + pnvmChunkOffset[i], pnvmChunkLength[i]);
                destination += pnvmChunkLength[i];
            }
        }
        OSWriteLittleInt64(scratch.data(),16,pnvmBase);
        OSWriteLittleInt32(scratch.data(),24,pnvmTotal);
        return true;
    }
    pnvmDescriptors.release();
    for (auto &section : pnvmSections) section.release();
    pnvmCount = 0; pnvmPrepared = false; pnvmSource = nullptr; pnvmLength = 0;
    bzero(pnvmSku, sizeof(pnvmSku)); pnvmMac = pnvmRf = 0; pnvmFragmented = false;
    pnvmBase = 0; pnvmTotal = 0; pnvmChunkCount = 0;
    bzero(pnvmChunkOffset, sizeof(pnvmChunkOffset));
    bzero(pnvmChunkLength, sizeof(pnvmChunkLength));
    PnvmSelection selection;
    if(selectPnvm(p,n,sku,mac,rf,selection)!=Result::Valid || selection.chunks>64) return false;
    size_t offsets[64]={}, lengths[64]={}, total=0; unsigned count=0;
    for(size_t pos=selection.begin;pos<selection.end;) {
        uint32_t type=le32(p+pos),len=le32(p+pos+4);pos+=8;
        if(type==19 && le32(p+pos)!=0xddddeeee) {
            if(count>=64 || len<=4 || len-4>MaxImage-total) return false;
            offsets[count]=pos+4; lengths[count]=len-4; total+=len-4; ++count;
        }
        if(type==7) return false; // Unsupported descriptor encoding, never guess.
        pos+=(size_t(len)+3)&~size_t(3);
    }
    if(!count || !total || total>MaxImage) return false;
    uint64_t base=0;
    if(fragmented) {
        if(!pnvmDescriptors.allocate(4096)) return false;
        for(unsigned i=0;i<count;++i) {
            if(!pnvmSections[i].allocate((lengths[i]+4095)&~size_t(4095))) return false;
            ++pnvmCount; memcpy(pnvmSections[i].data(),p+offsets[i],lengths[i]);
            OSWriteLittleInt64(pnvmDescriptors.data(),i*8,pnvmSections[i].bus);
        }
        base=pnvmDescriptors.bus;
    } else {
        if(count!=2 || !pnvmSections[0].allocate((total+4095)&~size_t(4095))) return false;
        pnvmCount=1; auto *destination=static_cast<uint8_t *>(pnvmSections[0].data());
        for(unsigned i=0;i<count;++i) {memcpy(destination,p+offsets[i],lengths[i]);destination+=lengths[i];}
        base=pnvmSections[0].bus;
    }
    pnvmPrepared = true;
    pnvmSource = p;
    pnvmLength = n;
    memcpy(pnvmSku, sku, sizeof(pnvmSku));
    pnvmMac = mac;
    pnvmRf = rf;
    pnvmFragmented = fragmented;
    pnvmBase = base;
    pnvmTotal = static_cast<uint32_t>(total);
    pnvmChunkCount = count;
    for (unsigned i = 0; i < count; ++i) {
        pnvmChunkOffset[i] = offsets[i];
        pnvmChunkLength[i] = lengths[i];
    }
    OSWriteLittleInt64(scratch.data(),16,base);
    OSWriteLittleInt32(scratch.data(),24,pnvmTotal);
    return true;
}
