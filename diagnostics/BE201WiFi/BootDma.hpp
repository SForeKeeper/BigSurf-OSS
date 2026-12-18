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
    void release();
    void *data() const { return memory ? memory->getBytesNoCopy() : nullptr; }
};
struct BootDma {
    IOMapper *mapper = nullptr;
    bool exposed = false;
    static constexpr unsigned RxCount = 512;
    DmaRegion context, scratch, peripheral, commandRing, rxTransfer, rxCompletion, rxStatus, rxBuffers;
    DmaRegion iml, firmwareSections[192], pnvmSections[64], pnvmDescriptors;
    unsigned firmwareCount = 0, pnvmCount = 0;
    size_t imlBytes = 0;
    bool allocate();
    // prph_scratch.ctrl_cfg.step_cfg, from UEFI UefiCnvCommonSTEP as Linux
    // fw/uefi.c:iwl_uefi_step_parse packs it; zero when the variable is absent.
    uint32_t stepMailbox0 = 0, stepMailbox1 = 0;
    bool prepareFirmware(const uint8_t *, size_t, uint16_t);
    bool preparePnvm(const uint8_t *, size_t, const uint32_t *, uint16_t, uint16_t, bool);
    void release();
};
}
