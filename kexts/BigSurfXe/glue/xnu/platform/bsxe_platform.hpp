// SPDX-License-Identifier: MIT
// BigSurfXe platform layer (PLAN.md §2 X7, §6.3): the XNU side of the NullMoth shim boundary
// (bsdcompat/include/nmx_xnu.h) for 00:02.0, plus the C++ entry points the service (X6) and the
// stage-2a probe (X12) call. The nmx_xnu_* C entry points keep NullMoth's names and signatures; this
// header only adds BigSurf's own.
//
// Pinned-SDK surface used (MacKernelSDK 3f750085, Headers/IOKit/pci/IOPCIDevice.h): the non-virtual
// extendedConfigRead/Write{8,16,32}(IOByteCount) accessors (:735-775), getBusNumber/getDeviceNumber/
// getFunctionNumber (:584-598), getDeviceMemoryWithRegister (:608) and kIOInterruptTypePCIMessaged (:219).
// No configureInterrupts (absent from the pinned header) and no (UInt8 offset) config overloads (internal,
// :461-471). PLAN-ADDENDA A14.
#ifndef BSXE_PLATFORM_HPP
#define BSXE_PLATFORM_HPP

#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stddef.h>
#include <stdint.h>

#include "CfgStats.hpp"
#include "DmaPolicy.hpp"
#include "Dmar.hpp"

extern "C" {
/* PLAN-ADDENDA A1: 0 on a hit with data and size set (bytes owned by the kext image, never freed). Miss: ENOENT;
 * an entry whose SHA-256 does not match firmware.lock: EIO (served to nobody). Defined in bsxe_firmware.cpp. */
int bsxe_fw_lookup(const char *name, const void **data, size_t *size);
/* PLAN-ADDENDA A26 (declared by X6 in glue/xnu/service/bsxe_service.hpp; defined in bsxe_pci.cpp): masks every
 * MSI source this layer created and refuses to enable any again; non-blocking, safe from a thread_call. For plain
 * MSI the mask is soft only (bsxe_irq_gate.hpp): irq_action drops every later delivery instead (X13R2). */
void bsxe_irq_disable_all(void);
/* Review C14/F11: 0 when [pa, pa + size) may be mapped, EPERM (logged ev=cfg-refused what=bar2-map) when it
 * overlaps GFX0's BAR2. Called by kmapPhys and, through X2 edit E-SHIM-BAR2-MAP, by nmx_vm.cpp's
 * nmx_xnu_map_phys/map_pages. Before pciBind no BAR2 range is known and the check fails closed (EPERM,
 * what=bar2-unknown; agy review 4 F-04), so no kernel mapping is possible until stage 2. */
int bsxe_map_phys_check(uint64_t pa, size_t size);
/*
 * Review C2: explicit devres unwind of a LinuxKPI pci_dev. `dev` is &pdev->dev (opaque here); `release_list`
 * runs lkpi_devres_release_free_list on it. Called by the shim (X2 edits E-LKPI-DEVRES-1/-2, linux_pci.c) at the
 * two points where Linux's driver core runs devres_release_all. Ordering contract for X13:
 *   probe failure (any xe_pci_probe error, including -ECANCELED from an abort at G2/G3):
 *     xe's error labels unwind -> bsxe_devres_unwind(.., "probe-fail") -> put_device (last ref: the LinuxKPI
 *     release, devres list now empty) -> attach_on sees no driver -> nmx_bus_remove_device frees the softc.
 *   stage 6 / handback (glue-plan §7.3 step 3, nmx_port_detach):
 *     pdrv->remove (xe_pci_remove) -> bsxe_devres_unwind(.., "detach") -> pci_dev_put (last ref) ->
 *     linux_pci_detach_device returns 0 -> nmx_bus_remove_device frees the softc.
 *   Inside the unwind: xe's devm actions newest first (irq_uninstall frees its MSI vector through
 *   nmx_xnu_pci_irq_teardown; guc_fini_hw; ggtt_fini; drm_dev_put -> drmm actions incl. bsxe_ggtt_release),
 *   then any glue vector still registered is disabled and removed from its work loop (orphaned) so no handler
 *   can run against the freed softc. The COMMAND guard keeps refusing pcim's Memory-Space clear throughout.
 *   Invariant: the caller still holds its own pci_dev reference during the unwind (both edit points do), so
 *   drm_dev_init_release's put_device never drops the last reference inside the list walk; otherwise the
 *   LinuxKPI release would re-enter lkpi_devres_release_free_list on the list being walked (use-after-free; the
 *   host test evidence/X7/devres-host-test shows both). LinuxKPI walks the live list (no splice as Linux's
 *   devres_release_all): a devm action that removes another devm entry during the walk is unsupported.
 *   X13 runs §7.3 steps 4-8 only after nmx_port_detach (or the failed attach) returned; a watchdog quarantine
 *   runs none of this (§2.3).
 */
void bsxe_devres_unwind(void *dev, void (*release_list)(void *dev), const char *where);
}

namespace bsxe {

// ---- identity and binding (bsxe_pci.cpp) ---------------------------------------------------------------

constexpr uint16_t kGfxVendor = 0x8086;
constexpr uint16_t kGfxDevice = 0x64a0;  // Arc 130V, Lunar Lake (BRIEF.md)

struct GfxIdentity {
    uint16_t vendor, device, subvendor, subdevice;
    uint8_t revision;
    uint32_t classCode;   // progif | subclass << 8 | class << 16
    uint8_t bus, dev, func;
    unsigned barsFromRegistry;  // BAR registers prefilled from assigned-addresses
    bool ggcFromMmio;           // GMCH_CTRL 0x50 seeded from the BAR0 GGC mirror
    uint32_t ggc;               // MMIO 0x108040 when ggcFromMmio
    uint16_t command;           // COMMAND as read once at bind
};

// Reads only IORegistry properties and IOPCIDevice location getters (no config cycle): vendor-id 0x8086,
// device-id 0x64a0, class-code base 0x03, location 0/2/0. Writes the identity it saw into `out` (may be null).
bool pciIsGfx0(IOPCIDevice *pci, GfxIdentity *out);
// Iterates IOPCIDevice services with pciIsGfx0 and returns GFX0 retained, or null. No config cycle.
IOPCIDevice *pciFindGfx0();

// Allocates the funnel lock and resets the statistics; idempotent. The service calls it at start() (before
// any BSXE_TIMED_PCI) and platformFini() at stop() after the shim has detached. pciBind calls it too.
int platformInit();
void platformFini();

// Makes `pci` the only device the config funnel serves (D25), seeds the read-once cache from the registry,
// seeds GMCH_CTRL from the BAR0 GGC mirror (6.14 xe_ttm_stolen_mgr.c:128), and reads COMMAND once (timed).
// Returns 0, kEINVAL (not GFX0), kEBUSY (already bound) or kEIO (no lock). Retains `pci`. Does not open it:
// the probe opens GFX0 itself (D24) through BSXE_TIMED_PCI.
int pciBind(IOPCIDevice *pci, GfxIdentity *out);
// Forgets the device (releases it) after the shim has detached. The cache and statistics stay readable.
void pciUnbind();
// #683 H2.2: after an S4 resume, before xe_pm_resume: drops the config cache and sets Memory and Bus Master.
void pciResume();
// #749: after xe_pm_suspend returned 0 at S4: clears Bus Master (Memory and I/O stay), as Linux's pci_disable_device.
void pciSuspend();
IOPCIDevice *pciBound();  // not retained

// ---- config funnel statistics (bsxe_pci.cpp; bsxe_cfg_stats() is the C view) ---------------------------

// Copies the counters and the slow ring under the funnel lock. The stage view tracks bsxe_current_stage().
void cfgSnapshot(CfgStats &out);
// Reads and max (ns) counted since `stage` began; zeros if no access was made during `stage`.
void cfgStageView(int stage, uint64_t *reads, uint64_t *maxNs);

// Timing for IOPCIDevice calls made outside the funnel (open, getInterruptType, setBusMasterEnable, ...).
uint64_t pciTimerStart();
void pciTimerEnd(uint64_t start, const char *tag, bool write);

}  // namespace bsxe

// Wraps one IOPCIDevice call (an expression or statement) in the funnel's timing: counted into bsxe_cfg_stats
// with reg 0xffff width 0, logged ev=cfg-slow when it took 1 ms or more. Example:
//   bool ok = false; BSXE_TIMED_PCI("open", ok = pci->open(this));
#define BSXE_TIMED_PCI(tag, call)                                  \
    do {                                                           \
        uint64_t bsxe_timed_t0_ = ::bsxe::pciTimerStart();         \
        call;                                                      \
        ::bsxe::pciTimerEnd(bsxe_timed_t0_, (tag), false);         \
    } while (0)
#define BSXE_TIMED_PCI_W(tag, call)                                \
    do {                                                           \
        uint64_t bsxe_timed_t0_ = ::bsxe::pciTimerStart();         \
        call;                                                      \
        ::bsxe::pciTimerEnd(bsxe_timed_t0_, (tag), true);          \
    } while (0)

namespace bsxe {

// ---- DMA (bsxe_dma.cpp) --------------------------------------------------------------------------------

constexpr unsigned kDmaBits = 46;  // xe_device.c:481-486, xe_pci.c:162 (Xe2 dma_mask_size)
constexpr uint64_t kDmaMask46 = (1ULL << kDmaBits) - 1;

// Collects the glue-plan §4.1 inputs for GFX0 without touching the GPU: copyMapperForDevice, IOMapper::gSystem
// (classified, never waited on), iommu-parent, DMAR from the platform expert's "ACPI Tables", and the GFX
// unit's GSTS through a read-only UC mapping of base + 0x1c. `dmar` is caller storage for in.dmar.
void dmaGatherInputs(IOPCIDevice *gfx, DmaForce force, DmaInputs &in, DmarInfo &dmar);
// decideDma over dmaGatherInputs, then bsxe_dma_set_policy(mode). Returns the decision (rc 0 or kRcDmaRefused).
DmaDecision dmaQualifyAndSet(IOPCIDevice *gfx, DmaForce force);
DmaMode dmaPolicy();

// ---- kernel mappings (bsxe_kmap.cpp) ------------------------------------------------------------------

enum class KCache : uint8_t { Uncached, WriteCombined, WriteThrough, WriteBack };

// Maps [pa, pa + size) into the kernel at an IOKit-chosen address (never kIOMapOverwrite, N-221). Returns the
// address of `pa` and the map in *map (release with kunmapPhys), or null.
void *kmapPhys(uint64_t pa, size_t size, KCache cache, bool readOnly, IOMemoryMap **map);
void kunmapPhys(IOMemoryMap *map);
// A WC kernel view of system RAM (glue-plan §4.4 W1): maps with kIOMapWriteCombineCache, then clflushes every
// line of the range through the new view and mfences, so dirty lines left by the WB aliases (physmap, the
// shim chunk's own mapping) are written back before any WC write and cannot be evicted over it later.
void *kmapRamWc(uint64_t pa, size_t size, IOMemoryMap **map);
// clflush each 64-byte line of [va, va + len), then mfence.
void clflushRange(const volatile void *va, size_t len);
// Orders earlier WC stores before what follows (sfence), e.g. before publishing PTEs to the GPU.
void wcPublish();
// Reads one 32-bit register through a fresh read-only UC mapping of its page; false when the map failed.
bool readPhys32Uc(uint64_t pa, uint32_t *value);

// ---- firmware (bsxe_firmware.cpp) ---------------------------------------------------------------------

// Re-hashes every embedded entry against its firmware.lock SHA-256 (arm / stage 1). Returns the number of
// entries in *count and true when all matched; a mismatching entry is never served by bsxe_fw_lookup.
bool firmwareArmCheck(unsigned *count);

}  // namespace bsxe

#endif
