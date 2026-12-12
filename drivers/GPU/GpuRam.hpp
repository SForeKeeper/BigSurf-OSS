// SPDX-License-Identifier: MIT
#pragma once
#include "GpuBuffer.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/pci/IOPCIDevice.h>

namespace BigSurfGpu {
enum class DmaMode { DeviceMapped, QualifiedIdentity };

// Real wired-RAM backend. configure/allocate/release may block: run on a sleepable
// controller lifecycle thread, never from interrupts or under a simple lock.
// QualifiedIdentity requires platform evidence that this device's DMA
// addresses are CPU physical addresses; lack of iommu-parent alone is NOT proof.
// configure() re-runs qualifyDma() (GpuDma.hpp) and refuses without it.
// No CPU/device address substitution or bounce buffer is allowed for scanout.
class IOKitRam final : public RamIo {
public:
    IOKitRam() = default;
    IOKitRam(const IOKitRam &) = delete;
    IOKitRam &operator=(const IOKitRam &) = delete;
    // contiguous (#36 R2-B): one CPU-physically contiguous allocation below
    // the GPU's DMA limit, so IONDRV can take it as a single device range.
    Result configure(IOPCIDevice *, DmaMode, bool contiguous = false);
    Result allocate(uint64_t bytes) override;
    const uint64_t *devicePages() const override { return pages_; }
    Result publishCpuWrites() override;
    Result release() override;
    // Borrowed; caller must retain for exported mappings and keep RamBuffer's
    // usage lease until scanout has stopped and all mapping owners are gone.
    IOBufferMemoryDescriptor *memory() const { return memory_; }
    // Deliberately no automatic release: a destructor cannot prove quiescence.
    // The containing controller must require successful RamBuffer::close().
private:
    IOMapper *mapper_ = nullptr;
    IODMACommand *dma_ = nullptr;
    IOBufferMemoryDescriptor *memory_ = nullptr;
    uint64_t *pages_ = nullptr;
    uint64_t bytes_ = 0;
    DmaMode mode_ = DmaMode::DeviceMapped;
    bool configured_ = false;
    bool contiguous_ = false;
    bool ready_ = false;
    bool prepared_ = false;
};
}
