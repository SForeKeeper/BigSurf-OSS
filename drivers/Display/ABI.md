# Target ABI qualification

This candidate targets the supplied macOS 26.7.1, build 25G241,
`RELEASE_X86_64` KDK and the pinned MacKernelSDK
`3f750085caa17ec3a7880f11c11bf4f48cd6a164`. `target-profile.json` pins the
release binary, release DWARF, selected public headers, and KPI symbolsets by
SHA-256. Building against a different target requires a fresh ABI audit.

Release `IOGraphicsFamily` x86_64 UUID is
`74AA6483-8AB4-3A94-8143-5E306C16D7DA`; `IONDRVSupport` is
`7CD8B8F3-ACFE-3104-809B-93F0B5736E69`. No private structure is reproduced or
written. Compile-time assertions require `sizeof(IOGraphicsDevice)==0x88`,
`sizeof(IOFramebuffer)==0x1d0` and `sizeof(PE_Video)==0x90`.

The supported descriptor accessor is the public virtual
`IOService::getPlatform()->getConsoleInfo(PE_Video*)`. The exact kernel copies
0x90 bytes and returns zero. The exported `getPlatform` KPI is available in
IOKit. `PE_current_console` has a kernel symbol but is absent from the exact
KPI symbolsets; this candidate does not link it. Direct `_PE_state` access
would also be wrong: the release structure is larger than the SDK declaration.
The only Unsupported dependency intended here is the boot-argument API,
subject to the produced candidate's undefined-symbol audit.

The generic `PE_Video.v_pixelFormat` string does not identify pixel channels:
XNU initializes it to `PPPPPPPP`. The exact Apple boot fallback establishes
our accepted **depth exactly 32, rotation 0** convention:

- `IOBootNDRV::fromRegistryEntry` at 0x2496 calls `getPlatform` at 0x253e and
  virtual `getConsoleInfo` at 0x254c; it masks the base and retains depth.
- `IOBootNDRV::doStatus` selector 18 dispatches to 0x6b17. It fills pixel type
  2, pixel size 32, component count 3, component size 8 in its VPBlock.
- `IONDRVFramebuffer::getPixelInformation` at 0x3fc4 dispatches that format to
  0x40f0 and uses `IO32BitDirectPixels` at 0x4203, with R=0x00ff0000,
  G=0x0000ff00, B=0x000000ff at 0x4286..0x4297.

Pinned XNU `pexpert/i386/pe_init.c` preserves the boot physical address.
`osfmk/console/video_console.c` shows low-bit physical-address flags and the
separate `v_offset`. `normalizeConsoleVideo` rejects an unsupported bit-1 value,
normalizes bit 0 and checks offset arithmetic. `BigSurfFramebuffer` (#44) reads
the console once, in `start()`, before IOFramebuffer publishes its own
`fFrameBuffer` virtual address, and adopts it only at DisplayEarly's physical
RAM base (`EarlyAdoption.hpp`); a console in BAR0 or BAR2 is refused. No
inference is made from a previous Linux boot's framebuffer base.

The exact release implementation uses protected SDK members `fFrameBuffer` at
0x140, `fVramMap` at 0x158 and `fVramMapOffset` at 0x160. These offsets match
release DWARF and stay asserted at compile time in the subclass (and in the
ABI probe). The adopted framebuffer neither reads nor writes them: the BAR2
alias check (`sameScanout`, `IOSubMemoryDescriptor` parent identity) went with
the BAR2 aperture in #44. `RamHandoff::observeInheritedConsole` and
`matchConsoleVideo` keep that identity rule, host-tested, for the early
bundle's class.

The following compiler vtable indexes (excluding Itanium header words) must
be independently compared against release DWARF in the validator lane. Size
assertions alone do not establish this compatibility.

| Override/accessor | Release index |
| --- | --- |
| free | 0x12 |
| start / stop | 0xb8 / 0xb9 |
| isConsoleDevice | 0x131 |
| getApertureRange / getVRAMRange / enableController | 0x135 / 0x136 / 0x137 |
| getPixelFormats / getDisplayModeCount / getDisplayModes | 0x138 / 0x139 / 0x13a |
| getInformationForDisplayMode / getPixelFormatsForDisplayMode | 0x13b / 0x13c |
| getPixelInformation / getCurrentDisplayMode / setDisplayMode | 0x13d / 0x13e / 0x13f |
| getStartupDisplayMode | 0x142 |
| setAttribute / getAttribute | 0x145 / 0x146 |
| getConnectionCount | 0x14a |
| connectFlags (BigSurfHeadFramebuffer, #595) | 0x152 |
| setAttributeForConnection / getAttributeForConnection | 0x14b / 0x14c |
| IOPlatformExpert::getConsoleInfo | 0x11d |

The exact IONDRV personalities use category `IOFramebuffer` and scores up to
20000. This driver uses the same category and exact PCI/subsystem matching
with score 21000. It refuses to start while any other `IOFramebuffer` is in the
registry and never opens the PCI provider (IONDRV and IOFramebuffer do not
either). It does not terminate `.Display_boot`, detach WindowServer or change
`AAPL,iokit-ignore-ndrv`. Matching priority is an early-boot selection mechanism;
it does not make a running-driver replacement safe.

The adopt rule additionally reads GFX0's `IODeviceMemory` ranges
(`getDeviceMemoryCount`/`WithIndex`, slots 0xda/0xdb), each range's
`getPhysicalSegment(0, kIOMemoryMapperNone)` and `getLength` (slots 0x27/0x39),
and `IOPCIDevice::getDeviceMemoryWithRegister` (0x120) for the six BAR
registers: a range returned by no BAR lookup is untagged. All are checked
against release DWARF by the runner. Registry and property reads
(`IORegistryIterator`, `getName`, `getMetaClass`, `copyProperty`,
`OSString`/`OSNumber`) are ordinary KPI.

KPI symbolset audit distinguishes the exact pinned `System.kext/PlugIns`
IOKit, Libkern, Mach and Unsupported files from real provider binaries. Those
symbolsets declare exported KPI names using undefined/indirect entries, so
preflight reads their external names with `nm -gj`. Defined-only `nm -gUj`
remains required for IOGraphicsFamily and IOPCIFamily. The candidate's own
unresolved inventory uses `nm -uj`; every name must match a declared qualified
provider, and direct `_PE_state` / `_PE_current_console` remain forbidden.

## Scattered-RAM aperture

`RamAperture` retains the actual `IOBufferMemoryDescriptor` supplied by the GPU
memory service and a full WC mapping of it. `copyRange()` returns that retained
allocation through the legacy `IODeviceMemory *` return type. It does not
reconstruct a physical range, demand physical contiguity, or allocate a shadow
framebuffer. The cast is an exact-target ABI bridge, not a portable assertion
that an IOBuffer object has IODeviceMemory's C++ dynamic type.

This facade is also used by Apple's own `IODeviceMemory` factories, which
return general/subrange memory descriptors. The exact 25G241 consumers use
base `IOMemoryDescriptor` operations. The material call sites are:

| Consumer | Exact x86_64 behavior |
| --- | --- |
| `getApertureRangeWithLength`, 0x166c6 | Calls the aperture override and checks descriptor length. |
| `doSetup`, 0xfaf5–0xfc00 | Obtains aperture and VRAM descriptors; subtracts their first physical addresses for `fVramMapOffset`; maps the aperture WC and assigns its virtual address to `fFrameBuffer`. Returning the same descriptor for both ranges gives offset zero. |
| `RemoveCursor` / `DisplayCursor` | Maps the aperture WC and draws through its virtual address. |
| `restoreFramebuffer`, 0x1606d / 0x162fa | Uses the base redirect operation and recreates a WC aperture map when needed. This does not create a new RAM allocation. |
| `initFB`, 0x1bc41 | Obtains and maps the aperture WC. |
| Base `getVRAMRange`, 0x1d0bc | Tail-calls `getApertureRangeWithLength`; there is no physical-range construction here. |
| Normal/shared framebuffer user clients, 0x240a4 / 0x2481a | Return the VRAM descriptor as `IOMemoryDescriptor`; shared-client VRAM access also checks local privilege. |

`tools/inspect-framebuffer-aperture.py` captures these consumers from the
hash-pinned image using LLVM and explicitly selects x86_64. `otool`'s linear
decode can run through an embedded jump table and miss the next function
boundary at 0x1d0bc; its earlier attribution of that tail call to
`setWSAAAttribute` must not be used. Its inventory flag is not runtime qualification.

Normal console publication in `findConsole` loads `fFrameBuffer` at 0x110fb
and stores it in `PE_Video.v_baseAddr` at 0x11102. The exact kernel's
`initialize_screen` branches at 0xffffff80003b4e33: with `kernel_map` present
and bit 0 clear, it uses the supplied virtual address plus offset and bypasses
physical `io_map`. That path does not require contiguous physical pages.
The raw console address must remain mapped until console detachment; a GPU
retirement indication alone does not authorize releasing its CPU mapping.

`RamAperture::matchConsole()` therefore checks the actual superclass map's
allocation identity, complete logical extent, WC options, zero VRAM offset,
virtual framebuffer pointer and unchanged geometry. It does not reuse the
inherited BAR2 physical-contiguity check. `IOMemoryMap` retains its actual
descriptor, including when mappings are reused; surviving user maps can keep
the allocation alive after the driver's CPU mapping is closed. The service's
DMA/plane lease remains a separate lifetime requirement.

At IOFramebuffer open, 0x19eb7 disables the console (operation 7) before the
`enableController` call at 0x19f7b. Pinned XNU `gc_pause` disables text output
under the console lock and progress drawing under its own lock. This is the
initial image-copy boundary to integrate with, not a blind switch in `start()`.
`setBackingFramebuffer` and `switchBackingFramebuffer` are success no-ops at
0x1d0e2/0x1d0ea and cannot perform publication.

Until #44 the subclass overrode two exact-target lifecycle hooks to pin the
scattered-RAM console map. The adopted framebuffer keeps the superclass's
`getAttribute`/`setAttribute` (DisplayEarly's RAM is never released, so no map
needs a pin); the slots stay audited (0x145/0x146, vtable byte offsets
0xa28/0xa30) and the evidence below stays for any later RAM owner:

- `findConsole` calls `getAttribute('vrsv')` at 0x1104c, after checking a
  nonzero framebuffer/geometry and before publishing the selected VA. Only
  success plus a zero value excludes the candidate; an error still permits
  selection. The RAM path pins the actual map here before PE can use its VA.
- `saveFramebuffer` also asks for `'vrsv'` at 0x15909. It skips saving on an
  error or zero value. Base `getAttribute` returns Unsupported for this selector,
  so a successfully pinned RAM candidate delegates to it and preserves that
  behavior. Returning success/one would inadvertently enable VRAM saving.
- `stop` closes the system and controller gates at 0x10998/0x109bb, then calls
  `setAttribute('stop',0)` at 0x109cd before controller unhook and teardown.
  The callback can retain the current map, or verify an already-completed
  inherited-console return. Its error result does not cancel stop. Both gates
  are opened at 0x10ed6/0x10ee2 before the subclass's outer stop resumes.
- `isConsoleDevice` is called earlier in `open`, at 0x19e76, before controller
  enable and new aperture mapping. It cannot be the sole RAM-map lifetime hook.

Candidate pins are bounded and kept through later candidates: a prepublication
callback does not prove PE has stopped using the preceding map. The same-map
case is deduplicated. Exhaustion returns the explicit console-exclusion value.
Actual inherited PE/map validation after hardware retirement releases these pins;
prospective mapping validation alone never authorizes cleanup. These pins remain
in `RamHandoff`, host-tested, with no kernel caller since #44.

The bridge is compiled and its descriptor-map slots are checked against the
exact KDK; its ownership/cache/extent rejection and surviving-map behavior also
have host-port tests. Those tests do not execute macOS VM, the panic console,
WindowServer mappings or real page retirement. The early redirect still uses it
to map and fence its contiguous block; IONDRV and the adopted framebuffer export
the physical range appended to GFX0, not the bridge descriptor. Hardware
acceptance remains separate.


The firmware retrieval adapter additionally uses `IOPCIDevice::configRead32`.
The SDK's single-offset wrapper is resolved through the candidate's exact-KDK
export check. Its virtual `(IOPCIAddressSpace, UInt8)` overload is independently
checked at slot 0x10a against release DWARF and the compiled member pointer.
The DWARF matcher requires its linkage name, because the release debug data
also includes an alternate class declaration with a one-byte overload at
0x110. Those overloads are not interchangeable. Physical descriptor creation
is checked through the existing undefined-symbol/export validation; map and
physical-segment methods retain their existing slot checks.

## Early-redirect registry contract (#102)

BigSurfXe's stage-2 probe reads, from the `BigSurfDisplayEarly` entry under
GFX0, the properties listed in README.md "Early RAM redirect": the existing
`BigSurfRamScanout` (string), `BigSurfRamScanoutStep` (string),
`BigSurfRamScanoutGpu`, `...Physical`, `...Bytes` (64-bit numbers), and, only
with `bigsurf-ram-xe=1` after a redirect, `BigSurfRamScanoutProviderOpen`
(`yielded`/`held`), `...PatIndex` (32-bit), `...InheritedSurface`,
`...WindowBase`, `...WindowBytes` (64-bit), `...PowerIdle` (boolean) and
`...Contract` (32-bit, 1). The names, types and values are fixed: changing
one is a cross-kext ABI change and needs the probe changed with it.
