// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>

namespace be201 {
// Prepared IOVM mappings owned by this driver, never raw CPU physical addresses.
// This preparation phase does not publish any address to hardware.
struct DmaRegion {
    IOMapper *mapper = nullptr; // borrowed from BootDma's device mapper
    IOBufferMemoryDescriptor *memory = nullptr;
    IODMACommand *command = nullptr;
    uint64_t bus = 0;
    size_t size = 0;
    bool allocate(size_t bytes);
    void zero();
    void release();
    void *data() const { return memory ? memory->getBytesNoCopy() : nullptr; }
};
// Non-contiguous 4 KiB page pool for buffers whose hardware descriptors carry an
// independent 64-bit DMA address per slot (RX buffers, command/TX payloads, and
// 64-byte TB0 headers). Avoids multi-megabyte kIOMemoryPhysicallyContiguous
// allocations that fail under physical memory fragmentation after long uptime.
// Mirrors Linux iwlwifi per-page RX (pcie/gen1_2/rx.c:iwl_pcie_rx_alloc_page)
// and per-frame TX/command DMA mapping (pcie/gen1_2/tx-gen2.c).
struct DmaPagePool {
    static constexpr size_t PageSize = 4096;
    IOMapper *mapper = nullptr; // borrowed from BootDma's device mapper
    IOBufferMemoryDescriptor *memory = nullptr;
    IODMACommand *command = nullptr;
    uint64_t *buses = nullptr;
    unsigned pageCount = 0;
    bool allocate(unsigned pages);
    void zero();
    void release();
    bool allocated() const { return memory != nullptr && buses != nullptr && pageCount != 0; }
    uint8_t *pageData(unsigned index) const {
        return memory && index < pageCount
            ? static_cast<uint8_t *>(memory->getBytesNoCopy()) + size_t(index) * PageSize
            : nullptr;
    }
    uint64_t pageBus(unsigned index) const {
        return buses && index < pageCount ? buses[index] : 0;
    }
    template<class Visit> void each(Visit visit) const {
        if (!buses) return;
        for (unsigned i = 0; i < pageCount; ++i) visit(buses[i], PageSize);
    }
};
struct BootDma {
    IOMapper *mapper = nullptr;
    bool exposed = false;
    static constexpr unsigned RxCount = 512;
    DmaRegion context, scratch, peripheral, commandRing, rxTransfer, rxCompletion, rxStatus;
    DmaPagePool rxBuffers;
    DmaRegion iml, firmwareSections[192], pnvmSections[64], pnvmDescriptors;
    unsigned firmwareCount = 0, pnvmCount = 0;
    size_t imlOffset = 0, imlBytes = 0;
    // Cached firmware and PNVM DMA mappings survive standby stop/start cycles
    // so display-sleep wake performs zero multi-page contiguous allocations
    // under DisableIoMapper. Unlike Linux, which frees and reallocates iml and
    // fw_img on every start (pcie/ctxt-info-v2.c:iwl_pcie_ctxt_info_v2_alloc,
    // iwl_pcie_ctxt_info_v2_free; pcie/ctxt-info.c:iwl_pcie_init_fw_sec), we
    // retain the allocations and zero + re-copy pristine image bytes on every
    // cache hit because BE201 firmware mutates its DRAM/paging sections in
    // place while running.
    bool firmwarePrepared = false;
    const uint8_t *firmwareSource = nullptr;
    size_t firmwareLength = 0;
    uint16_t firmwareRevision = 0;
    uint8_t firmwareMap[192] = {}, firmwareMapIndex[192] = {};
    size_t firmwareSectionOffset[192] = {}, firmwareSectionLength[192] = {};
    bool pnvmPrepared = false;
    const uint8_t *pnvmSource = nullptr;
    size_t pnvmLength = 0;
    uint32_t pnvmSku[3] = {};
    uint16_t pnvmMac = 0, pnvmRf = 0;
    bool pnvmFragmented = false;
    uint64_t pnvmBase = 0;
    uint32_t pnvmTotal = 0;
    unsigned pnvmChunkCount = 0;
    size_t pnvmChunkOffset[64] = {}, pnvmChunkLength[64] = {};
    bool allocate();
    // prph_scratch.ctrl_cfg.step_cfg from UEFI UefiCnvCommonSTEP, packed as
    // Linux fw/uefi.c:iwl_uefi_step_parse; zero when absent.
    uint32_t stepMailbox0 = 0, stepMailbox1 = 0;
    bool prepareFirmware(const uint8_t *, size_t, uint16_t);
    bool preparePnvm(const uint8_t *, size_t, const uint32_t *, uint16_t, uint16_t, bool);
    // Visits every allocated region as (bus address, bytes) (#676).
    template<class Visit> void each(Visit visit) const {
        const DmaRegion *fixed[]={&context,&scratch,&peripheral,&commandRing,&rxTransfer,&rxCompletion,&rxStatus,&iml,&pnvmDescriptors};
        for(const auto *region:fixed)visit(region->bus,region->size);
        rxBuffers.each(visit);
        for(const auto &region:firmwareSections)visit(region.bus,region.size);
        for(const auto &region:pnvmSections)visit(region.bus,region.size);
    }
    void release();
};
}
