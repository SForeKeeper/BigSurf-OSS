// SPDX-License-Identifier: MIT
#pragma once
#include "RamAperture.hpp"
#include "InheritedPlane.hpp"
#include "../GPU/GpuBufferTypes.hpp"
#include "../GPU/GpuMemory.hpp"
namespace BigSurfGpu { class Controller; }

namespace BigSurfDisplay {
enum class RamHandoffState : uint8_t { Empty, Prepared, Active, Returned, Faulted };
// Allocation shape. The default is the IOFramebuffer path's scattered pages.
// The #36 R2-B early redirect needs one CPU-physically contiguous block (IONDRV
// takes the console base from a single device-memory range) with a tail past
// the frame: IONDRVFramebuffer::getApertureRange asks for rowBytes*height+128.
struct RamLayout {
    bool contiguous=false;
    uint64_t tailBytes=0; // added before page rounding; at most 64 KiB
    // #103 runtime sources: the frame floor (the largest source frame; 0 =
    // the console's) and a second GGTT binding of the same pages (aliasAddress).
    uint64_t frameBytes=0;
    bool alias=false;
};

// Owns the complete scattered RAM allocation/use/aperture lifecycle. The
// controller must already have prepared its qualified memory service. Caller
// serializes all methods. No destructor cleanup: a failed surface write or a
// still-published console can require retaining this object until reboot.
class RamHandoff final {
public:
    explicit RamHandoff(BigSurfGpu::Controller &controller,RamLayout layout={})
        :controller_(controller),layout_(layout) {}
    RamHandoff(const RamHandoff &)=delete;
    RamHandoff &operator=(const RamHandoff &)=delete;
    // #103: choose the layout before prepare (Empty only).
    Status configure(RamLayout layout) {
        if(state_!=RamHandoffState::Empty) return Status::Busy;
        layout_=layout;return Status::Ok;
    }
    // Sleepable, outside every workloop gate. Source must be the controller's
    // checked inherited aperture map; verify its physical/virtual extent here.
    // It identifies the inherited console for return; it is never read.
    // Every partial allocation stays owned until close() succeeds.
    Status prepare(const Scanout &,uint64_t oldGpuAddress,IOMemoryMap *source);
    // Under the owning IOFramebuffer gate, after its console pause. Publishes
    // the zeroed RAM with a store fence (no pixel copy from BAR2). All CPU
    // writers must be quiesced. No controller/lifecycle-lock calls here.
    // The plane's real power/resource lease must cover the whole operation.
    Status commit(InheritedPlane &,uint32_t timeoutUs,PlaneRetirement &);
    // #44: after a failed commit whose surface write may have landed, return
    // the plane to the inherited surface (InheritedPlane::revert). The RAM was
    // never exported; success leaves Returned with no hardware use, so close()
    // can free it. Failure keeps everything (Faulted, hardware may use RAM).
    Status revert(InheritedPlane &,uint32_t timeoutUs,PlaneRetirement &);
    // Retained allocation; only available after the new surface has retired
    // the old surface. First export makes console detachment a close condition.
    IODeviceMemory *copyRange();
    // Called before findConsole publishes fFrameBuffer (the exact-target
    // kIOVRAMSaveAttribute query). Keep every candidate map until detachment;
    // replacing an earlier pin here could unmap the console still using it.
    // Bounded to eight distinct maps; exhaustion rejects another publication.
    Status pinConsoleMapping(IOMemoryMap *,uintptr_t frameBuffer,uint64_t offset);
    // Publication candidate policy: pin RAM while Active, or validate the
    // inherited mapping while Returned. Neither path proves PE publication.
    Status prepareConsoleMapping(IOMemoryMap *,uintptr_t frameBuffer,uint64_t offset);
    // Keep the actual superclass-published VA alive, independently of our WC
    // initialization map. Invoke at the qualified publication boundary before
    // any superclass teardown can release the console's map.
    Status observeRamConsole(const ConsoleVideo &,IOMemoryMap *,uintptr_t frameBuffer,uint64_t offset);
    // Return to the preserved inherited surface, without copying to BAR2.
    // Does not retire the RAM use lease until console detachment is proven.
    Status returnToInherited(InheritedPlane &,uint32_t timeoutUs,PlaneRetirement &);
    // Caller has switched IOFB's aperture selection back and republished the
    // inherited console. Check its real PE snapshot and superclass map before
    // allowing close. A null or foreign map never proves detachment.
    Status observeInheritedConsole(const ConsoleVideo &,IOMemoryMap *,uintptr_t frameBuffer,uint64_t offset);
    // Sleepable, outside every workloop gate. Only unused or hardware-retired,
    // console-detached allocations can be retired/unmapped/freed. Cleanup
    // failures retain handles/maps and can be retried without double-retire.
    Status close();
    RamHandoffState state() const { return state_; }
    bool hardwareMayUseRam() const { return hardwareMayUse_; }
    bool consoleMayUseRam() const { return exposed_; }
    BigSurfGpu::BufferHandle handle() const { return handle_; }
    BigSurfGpu::Result memoryResult() const { return memoryResult_; }
    uint64_t gpuAddress() const { return gpuAddress_; }
    // #103: the alias binding (RamLayout::alias), 256 KiB aligned; 0 without.
    uint64_t aliasAddress() const { return aliasGpu_; }
    // #103: zero the first bytes of the block through the WC map and fence
    // (a new source starts black). Active only, bytes <= the allocation.
    Status clearFrame(uint64_t bytes);
    // Contiguous layout only, after a successful prepare: the CPU-physical base
    // of the whole allocation (0 otherwise) and the allocation size.
    uint64_t physicalBase() const { return physical_; }
    uint64_t allocationBytes() const { return allocation_; }
private:
    BigSurfGpu::Controller &controller_;
    RamLayout layout_;
    RamAperture aperture_;
    BigSurfGpu::BufferHandle handle_{},alias_{};
    uint64_t aliasGpu_=0;
    BigSurfGpu::Result memoryResult_=BigSurfGpu::Result::Ok;
    Scanout geometry_{};
    IOMemoryMap *source_=nullptr,*consoleMaps_[8]{};
    uint64_t oldGpu_=0,gpuAddress_=0,bytes_=0,allocation_=0,physical_=0;
    bool userHeld_=false,hardwareMayUse_=false,exposed_=false,revertible_=false;
    RamHandoffState state_=RamHandoffState::Empty;
    Status fail(Status status) { state_=RamHandoffState::Faulted;return status; }
    Status memoryStatus(BigSurfGpu::Result);
    void releaseConsoleMaps();
    Status matchInheritedConsole(const ConsoleVideo &,IOMemoryMap *,uintptr_t,uint64_t) const;
};
}
