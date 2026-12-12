// SPDX-License-Identifier: MIT
#pragma once
#include "DisplayCore.hpp"

namespace BigSurfDisplay {
// #44: when BigSurfFramebuffer (org.bigsurf.Display, Auxiliary KC) adopts the
// RAM scanout that BigSurfDisplayEarly (org.bigsurf.DisplayEarly, Boot KC) set
// up in #36, instead of IONDRV. Free of IOKit: the adapter gathers the facts in
// start() before super::start (registry properties, the console, GFX0's
// IODeviceMemory ranges) and this decides. The framebuffer never opens the
// nub, maps MMIO or takes a lease: DisplayEarly keeps the RAM, the memory
// service and the display leases until reboot.
//
// Adopt rule, every item required:
//  - no other IOFramebuffer in the registry;
//  - exactly one BigSurfDisplayEarly child of the nub with
//    BigSurfRamScanout=redirected, BigSurfRamScanoutStep=done, and
//    ...Physical, ...Bytes, ...DeviceMemoryIndex present (page-aligned,
//    nonzero, no wrap at 2^64);
//  - the console: checked geometry (depth 32, rotation 0), base&~3 ==
//    Physical with no offset, outside BAR0 and BAR2, and
//    rowBytes*height + 128 <= Bytes (IONDRV's aperture rule, EarlyRedirect.hpp);
//  - the nub's range at DeviceMemoryIndex is exactly [Physical, Bytes), not a
//    BAR (no BAR register lookup returns it), disjoint from BAR0, BAR2 and
//    every other range.
// There is no fallback: a refusal leaves the nub to IONDRV, never to BAR2.
struct EarlyFacts {
    unsigned services=0;       // BigSurfDisplayEarly children (registry and metaclass name)
    const char *state=nullptr; // BigSurfRamScanout (nullptr: absent or not a string)
    const char *step=nullptr;  // BigSurfRamScanoutStep
    bool havePhysical=false,haveBytes=false,haveIndex=false;
    uint64_t physical=0,bytes=0,index=0; // ...Physical, ...Bytes, ...DeviceMemoryIndex
};
struct NubRange {
    uint64_t physical=0,length=0; // getPhysicalSegment(0, kIOMemoryMapperNone), getLength()
    bool bar=false;               // a BAR register lookup returns this range
};
struct AdoptInput {
    unsigned framebuffers=0;      // IOFramebuffers in the registry other than ours
    EarlyFacts early{};
    bool haveConsole=false;
    ConsoleVideo console{};
    const NubRange *ranges=nullptr;
    unsigned rangeCount=0;
    Range bar0{},bar2{};          // GFX0's MMIO BAR and graphics aperture BAR
};
enum class AdoptRefusal : uint8_t {
    None, OtherFramebuffer, NoEarly, ManyEarly, NotRedirected, StepNotDone, MissingFacts,
    BadFacts, NoBars, FactsInBar, NoConsole, Console, ConsoleInBar, ConsoleBase, ConsoleExtent,
    RangeIndex, RangeMismatch, RangeIsBar, RangeOverlap
};
// "adopted", or "refused-<reason>" (the BigSurfFramebufferAdopt property).
const char *adoptRefusalName(AdoptRefusal);
struct Adoption {
    AdoptRefusal refusal=AdoptRefusal::None;
    Scanout scanout{};     // the console on the RAM block (base == aperture.base)
    unsigned rangeIndex=0; // the nub range exported as the system aperture
    Range aperture{};      // [Physical, Physical+Bytes)
};
Adoption adoptEarlyScanout(const AdoptInput &);
}
