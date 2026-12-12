// SPDX-License-Identifier: MIT
#pragma once
#ifdef BIGSURF_GPU_CONTROLLER_HOST
#include "tests/ControllerPorts.hpp"
#else
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#endif
#include "GpuService.hpp"

namespace BigSurfGpu {
// Shared hardware authority, embedded in the PCI-attached framebuffer. Provider
// lifecycle calls are serialized by IOKit. The inherited-scanout path performs
// no MMIO writes. prepareMemory() is a separate explicit display-memory opt-in,
// serialized by a sleepable lifecycle lock and a register command gate.
class Controller final {
public:
    Controller() = default;
    ~Controller();
    Controller(const Controller &) = delete;
    Controller &operator=(const Controller &) = delete;
    static bool matches(IOService *provider);
    bool open(IOService *provider, IOService *owner);
    Result close();
    // #102: give up the IOPCIDevice open so another driver can open GFX0, and
    // keep everything else: the provider retain, a live memory service (its
    // GGTT bindings and RAM) and display registers. Afterwards no new memory
    // or display lease is granted; close() then only releases the provider.
    // NotReady when not open, Invalid when already yielded.
    Result yieldProvider();
    // Sleepable setup/teardown outside all workloop gates. A separate UC BAR0
    // mapping is retained by the shared controller, independently of the memory
    // service. One display client only; no concurrent reset/configuration owner.
    // The client serializes register operations (including IOFB-gated flips)
    // for the complete lease. No power or firmware qualification is implied.
    Result prepareDisplayRegisters(DisplayRegisterAccess &);
    // Caller has restored/retired every plane, queue, power and firmware use.
    // close() refuses while this lease exists. Stale generations cannot release
    // a newer mapping, even if an allocator reuses its address.
    Result releaseDisplayRegisters(DisplayRegisterAccess);
    // Sleepable client-thread calls; do not call while holding a workloop gate.
    // QualifiedIdentity requires independent proof of the device's IOMMU state.
    // PatPolicy::Inspect is the probe-only service (no PAT write).
    Result prepareMemory(Span allocationWindow, DmaMode, PatPolicy = PatPolicy::Program);
    // contiguous: one CPU-physically contiguous backing (#36 R2-B early redirect).
    Result allocateScanout(uint64_t bytes, uint64_t alignment, BufferHandle &, bool contiguous = false);
    Result allocateDpt(BufferHandle source, BufferHandle &);
    // #103: a second GGTT binding of source's pages (MemoryService::createAlias).
    Result aliasScanout(BufferHandle source, uint64_t alignment, BufferHandle &, uint64_t &gpuAddress);
    Result acquireBuffer(BufferHandle, BufferView &);
    Result publishBuffer(BufferHandle);
    Result verifyBuffer(BufferHandle);
    // Read-only check of the firmware plane's GGTT span; see MemoryService.
    Result verifyInheritedMapping(Span gpu, uint64_t stolenOffset);
    MemorySnapshot memorySnapshot() const;
    Result exerciseMemory(ExerciseObserver, void *context);
    Result retireBufferUse(BufferHandle);
    Result freeBuffer(BufferHandle);
    Result closeMemory();
    IOPCIDevice *device() const { return pci_; }
    // Returns a retained, page-aligned framebuffer-only descriptor; never BAR0.
    // Optional stolenOffset is the offset in this same checked BAR2 descriptor,
    // published only on success. On Xe2 BAR2 is the stolen-memory (DSM)
    // window, NOT the GGTT: this is a DSM offset. The plane's GGTT address
    // comes from PLANE_SURF and is checked with verifyInheritedMapping().
    IODeviceMemory *inheritedFramebuffer(uint64_t base, uint64_t length,uint64_t *stolenOffset=nullptr) const;
private:
    IOPCIDevice *pci_ = nullptr;
    IOService *owner_ = nullptr;
    IOLock *lock_ = nullptr;
    MemoryService *memory_ = nullptr;
    IOKitMmio *display_ = nullptr;
    bool ownerHeld_ = false;
    bool yielded_ = false; // pci_ retained, its open given up (yieldProvider)
    uint64_t nextMemoryGeneration_ = 1;
    uint64_t displayGeneration_ = 0,nextDisplayGeneration_ = 1;
};
}
