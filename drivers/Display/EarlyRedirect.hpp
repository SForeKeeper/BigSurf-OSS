// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
// #36 R2-B: the order, refusals and rollback of the early RAM redirect, kept
// free of IOKit so the host suite runs the production sequence. The IOKit
// adapter (EarlyService.cpp, class BigSurfDisplayEarly in org.bigsurf.DisplayEarly)
// implements the steps; it starts from the Boot KC, before the System KC (and
// so IONDRVSupport) is loaded.
//
// IONDRV contract (25G241 IONDRVSupport, IOBootNDRV::fromRegistryEntry
// 0x2496..0x26dc): the console base from getPlatform()->getConsoleInfo,
// masked with ~3, must lie in [p, p+len) of one of the nub's "IODeviceMemory"
// ranges (p = getPhysicalSegment(0, kIOMemoryMapperNone)), and
// IOSubMemoryDescriptor::withSubRange(range, base-p, rowBytes*height) must
// succeed (base-p+rowBytes*height <= len). Also: no nonzero
// IOFBDependentIndex, PCI function 0, at least one range.
// IONDRVFramebuffer::getApertureRange (0x3a0e) then asks for
// rowBytes*height+128 bytes of the same base (makeSubRange 0x3956; a physical
// withAddressRange when no range holds it), and IOFramebuffer maps the
// aperture write-combined (kIOFBMapCacheMode = kIOMapWriteCombineCache on x86).
struct NdrvRange { uint64_t physical=0,length=0; };
// Index of the first range IOBootNDRV would take for this console, or -1.
int bootNdrvRange(uint64_t consoleBase,uint64_t rowBytes,uint64_t height,const NdrvRange *,unsigned count);

// Boot arguments and conflicts read once by the adapter.
struct EarlyArgs {
    int ram=0;                 // bigsurf-ram: only 3 arms the redirect
    bool verbose=false;        // -v (#36: no verbose console drawing)
    int display=0;             // bigsurf-display: 0 or 2 (#44 adopt token) proceed
    int xe=0;                  // bigsurfxe (Lane D)
    int gpuTest=0;             // bigsurf-gpu-test
    int probe=0;               // bigsurf-display-probe
    bool windowGiven=false;    // bigsurf-ggtt-start and -bytes both present
    uint64_t windowBase=0,windowBytes=0;
    bool xeLoaded=false;       // BigSurfXe metaclass registered
    int xeContract=0;          // bigsurf-ram-xe: 1 admits BigSurfXe in the same boot (#102)
};
// nullptr when armed, else the refusal state published as BigSurfRamScanout.
const char *earlyRedirectRefusal(const EarlyArgs &);

// #46: the RAM block is the console frame (rowBytes*height, from the GOP mode
// OpenCore picked) plus earlyTailBytes, page-rounded, and lies inside the GGTT
// window: 0x301000 at 1024x768 (stride 4096), 0x1519000 at 2880x1920 (stride
// 11520). 0 when the console geometry does not normalize (prepare refuses it).
constexpr uint64_t earlyTailBytes=4096; // covers IONDRV's rowBytes*height+128 aperture
uint64_t earlyScanoutBytes(const ConsoleVideo &);
// "refused-window-small" when that block cannot fit the window, else nullptr.
// Checked in start() from the console alone, before the PCI open, so a
// full-resolution boot with the 1024x768 window refuses by name instead of at
// the GGTT allocation.
const char *earlyWindowRefusal(const ConsoleVideo &,uint64_t windowBytes);

enum class RedirectStep : uint8_t {
    None, Prepare, Flip, DeviceMemory, Console, Verify, Done
};
const char *redirectStepName(RedirectStep);
enum class RedirectState : uint8_t {
    Idle,       // not run
    Refused,    // failed before the flip; released, everything as the firmware left it
    Redirected, // scanning RAM; IONDRV range and console point at it
    RolledBack, // failed at or after the flip's write; flipped back, console and ranges restored, released
    Retained    // ambiguous hardware state or a failed rollback: nothing more is touched
};
const char *redirectStateName(RedirectState);

class RedirectPorts {
public:
    // Everything up to a prepared, GGTT-bound, zeroed RAM surface; no plane write.
    virtual Status prepare()=0;
    // PLANE_SURF to RAM and its retirement (InitialRamScanout::activate).
    virtual Status flip()=0;
    // After a failed flip: may the plane already scan RAM (write attempted)?
    virtual bool flipAttempted() const=0;
    // Back to the inherited surface: InitialRamScanout::returnToInherited after
    // a completed flip, revertFlip after a failed one whose write may have landed.
    virtual Status flipBack()=0;
    // Append the RAM block to the GPU nub's IODeviceMemory array / undo it.
    virtual Status addDeviceRange()=0;
    virtual Status removeDeviceRange()=0;
    // PE console base -> RAM physical | 1 (kPEBaseAddressChange) / back.
    virtual Status redirectConsole()=0;
    virtual Status restoreConsole()=0;
    // The console reads back the RAM base and bootNdrvRange picks our range.
    virtual Status verify()=0;
    // Close every lease and free the RAM: only when hardware cannot use it.
    virtual Status release()=0;
protected:
    ~RedirectPorts()=default;
};
struct RedirectOutcome {
    RedirectState state=RedirectState::Idle;
    RedirectStep failed=RedirectStep::None; // the step that failed (None on success)
    Status status=Status::Ok;               // that step's status
    Status rollback=Status::Ok;             // first failing rollback/release status
};
RedirectOutcome runEarlyRedirect(RedirectPorts &);
}
