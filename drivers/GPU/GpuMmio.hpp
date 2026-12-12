// SPDX-License-Identifier: MIT
#pragma once
#include "GpuRegisters.hpp"
#include <IOKit/pci/IOPCIDevice.h>

namespace BigSurfGpu {
class IOKitMmio final : public RegisterIo {
public:
    IOKitMmio() = default;
    IOKitMmio(const IOKitMmio &) = delete;
    IOKitMmio &operator=(const IOKitMmio &) = delete;
    Result open(IOPCIDevice *);
    // Controller must prove all register/power/GGTT clients are quiescent first.
    void close();
    Result read32(uint32_t, uint32_t &) override;
    Result read64(uint32_t, uint64_t &) override;
    Result write32(uint32_t, uint32_t) override;
    Result write64(uint32_t, uint64_t) override;
    uint64_t nowUs() override;
    void delayUs(unsigned) override;
private:
    IOMemoryMap *map_ = nullptr;
    volatile uint8_t *base_ = nullptr;
    uint64_t bytes_ = 0;
    bool valid(uint32_t offset, unsigned width) const;
};
}
