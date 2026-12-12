// SPDX-License-Identifier: MIT
#pragma once
#ifdef BIGSURF_RAM_APERTURE_HOST
#include "tests/AperturePorts.hpp"
#else
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#endif
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
// Exact 25G241 IOFramebuffer descriptor bridge. Owns the original scattered RAM
// descriptor and a WC CPU mapping. No physical-range reconstruction or copied
// framebuffer is used. GPU mapping/usage ownership stays with MemoryService.
class RamAperture final {
public:
    RamAperture()=default;
    RamAperture(const RamAperture &)=delete;
    RamAperture &operator=(const RamAperture &)=delete;
    Status open(IOMemoryDescriptor *,const Scanout &geometry);
    // Retained actual allocation, through the legacy IODeviceMemory facade.
    // Return the same object for getApertureRange and getVRAMRange.
    IODeviceMemory *copyRange() const;
    // Borrowed WC virtual bytes for initialization before publication. Caller
    // synchronizes producers and invokes Controller::publishBuffer afterward.
    void *bytes() const;
    // Initialization only, after the old console/CPU writers are quiesced and
    // before exposing the new aperture. The buffer is already zeroed by its
    // allocation (GpuRam); nothing is copied, and the old aperture (BAR2) is
    // never read (#36). Fences this CPU's WC stores. No GPU use lease.
    Status publish();
    Status matchConsole(const ConsoleVideo &,IOMemoryMap *superMap,
                        uintptr_t frameBuffer,uint64_t vramOffset) const;
    // Validate a candidate superclass mapping before PE publishes its VA.
    // This checks mapping lifetime/identity only, not completed publication.
    Status matchMapping(IOMemoryMap *,uintptr_t frameBuffer,uint64_t vramOffset) const;
    // Explicit lifetime: only after console publication has detached. Surviving
    // user maps retain the actual allocation independently. Destruction cannot
    // infer this condition, so it does not automatically reclaim resources.
    void close();
private:
    IOBufferMemoryDescriptor *memory_=nullptr;
    IOMemoryMap *mapping_=nullptr;
    Scanout geometry_{};
};
}
