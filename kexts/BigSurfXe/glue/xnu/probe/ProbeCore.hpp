// SPDX-License-Identifier: MIT
// Hardware-independent part of the stage-2a probe, scanout checks and the stage-6 verify/scrub (PLAN.md X12).
//
// Freestanding C++17 like glue/core (PLAN.md D27): no IOKit, no allocation, caller-owned state. The kernel
// (ProbeXnu.cpp) and the host suite (tests/probe) supply the three seams below:
//   ProbeHw        one BAR0 access each (UC mapping, Wa_15015404425 read discipline), implemented over
//                  drivers/GPU LnlRegisters by ProbeLnl.hpp
//   ProbePlatform  GFX0 lookup/open/bind, DMA qualification, interrupt inventory, BAR0 map, publication to
//                  glue/xe; in the kernel these are glue/xnu/platform calls (PLAN-ADDENDA A23)
//   ProbeSink      stage-record keys (serviceRecord*), v1 log lines (bsxe_log_v1), breadcrumbs (serviceStep)
// The public C++ API that stage bodies (X13) call is bsxe_probe.hpp; this header documents the behaviour.
#ifndef BSXE_PROBECORE_HPP
#define BSXE_PROBECORE_HPP

#include "BalloonPlan.hpp"
#include "Core.hpp"
#include "DmaPolicy.hpp"
#include "ScanoutCheck.hpp"

namespace bsxe {

// ---- result codes (stage results; see bsxe_probe.hpp for which call returns which) ------------------------
// Reused from glue/core: kRcPteHash -1001, kRcFrameStopped -1002, kRcPlaneRegs -1003, kRcForcewakeBusy -1004,
// kRcDmaRefused -1005, kRcOwner -1006, and -kEIO (-5) for an MMIO fault, a failed GGTT scan/plan (glue-plan §4.5
// "faults closed (-5)") or a failed publication; kRcProbeIdentity -1014, kRcProbeXeInfo -1015 and kRcHandbackLive
// -1016 (PLAN-ADDENDA A42, Core.hpp).

// ---- expectations (glue-plan §2.1 stage-2 pass checks) ----------------------------------------------------
constexpr uint32_t kXeGraphicsVerx100 = 2004;  // GMD_ID graphics 20.04 (xe2 LNL)
constexpr uint32_t kXeMediaVerx100 = 2000;     // GMD_ID media 20.00
constexpr uint32_t kXeDmaBits = 46;            // 6.14 xe_pci.c:162, xe_device.c:481-486
constexpr uint32_t kXeTiles = 1;
constexpr uint32_t kXeGts = 2;                 // primary + media

// ---- fixed hardware facts ---------------------------------------------------------------------------------
constexpr uint64_t kBar0Bytes = 16ull << 20;   // drivers/GPU GpuMmio.cpp:12
constexpr uint64_t kWopcmBytes = 2ull << 20;   // 6.14 xe_wopcm.c:56,182-187 (LNL: WOPCM_SIZE); xe's drm_mm start
constexpr uint64_t kScanMargin = 64ull << 20;  // PLAN-ADDENDA A40 (2): default window end margin
constexpr uint64_t kGsmEntries = (8ull << 20) / 8;  // 8 MiB GSM at BAR0 + 8 MiB (6.14 xe_ggtt.c:232)
constexpr uint32_t kGgcGgmsShift = 6;          // 6.14 regs/xe_regs.h:35 GGMS_MASK 7:6 (BDW_GMCH_GGMS layout)
constexpr uint32_t kGgcGgmsMask = 0x3;
constexpr uint32_t kRegGmdGt = 0xd8c;          // GMD_ID, drivers/GPU GpuRegisters.cpp:8
constexpr uint32_t kMediaBase = 0x380000;
constexpr uint32_t kRegAckGt = 0xdfc;          // FORCEWAKE_ACK_GT_MTL, 6.14 regs/xe_gt_regs.h:43
constexpr uint32_t kRegAckRender = 0xd84;      // FORCEWAKE_ACK_RENDER, :35
constexpr uint32_t kRegAckVdbox0 = 0xd50;      // FORCEWAKE_ACK_MEDIA_VDBOX(0), :33 (media GT)
constexpr uint32_t kRegAckVebox0 = 0xd70;      // FORCEWAKE_ACK_MEDIA_VEBOX(0), :34 (media GT)
constexpr uint32_t kRegAckGsc = 0xdf8;         // FORCEWAKE_ACK_GSC, :42 (media GT)
constexpr uint32_t kRegMasterIrq = 0x190008;   // DG1_MSTR_TILE_INTR, 6.14 regs/xe_irq_regs.h:14
constexpr uint32_t kMasterIrqEnable = 1u << 31;
constexpr uint32_t kRegGucStatus = 0xc000;     // GUC_STATUS, 6.14 regs/xe_guc_regs.h:29
constexpr uint32_t kGucUkernelShift = 8;       // GS_UKERNEL_MASK 15:8; READY = 0xf0 (abi/guc_errors_abi.h:72)
constexpr uint32_t kGucReady = 0xf0;
constexpr uint32_t kGucMiaInReset = 1u;        // GS_MIA_IN_RESET
constexpr unsigned kPatEntries = 4;            // GGTT PTEs carry a 2-bit PAT index (6.14 regs/xe_gtt_defs.h:9-10)
constexpr unsigned kPtePatShift = 52;
// xe2_pat_table[0..3] values (6.14 xe_pat.c:28-33,108-124): what xe_pat_init will program at those indices.
constexpr uint32_t kXe2PatTable[kPatEntries] = {0x0c, 0x0e, 0x0f, 0x3c};
// GGTT PTE bits (6.14 regs/xe_gtt_defs.h:27,34; address bits 51:12 as drivers/GPU GpuMemory.cpp:16-27 encodes them).
constexpr uint64_t kPtePresent = 1ull << 0;    // XE_PAGE_PRESENT
constexpr uint64_t kPteDm = 1ull << 1;         // XE_GGTT_PTE_DM: device (stolen) memory
constexpr uint64_t kPteAddrMask = 0x000ffffffffff000ull;
constexpr uint32_t kIrqTypeMessaged = 0x00010000;  // kIOInterruptTypePCIMessaged (IOPCIDevice.h:219)
constexpr unsigned kIrqTypesMax = 16;
// PLAN.md §6.3: MMIO loops are timed in blocks of 4096 accesses; a block whose worst access took 1 ms or more is
// logged (ev=step what=mmio-slow), at most kSlowLogMax lines per loop (the rest are counted).
constexpr unsigned kMmioBlock = 4096;
constexpr uint64_t kMmioSlowUs = 1000;
constexpr unsigned kSlowLogMax = 8;
constexpr unsigned kScrubBarrierEvery = 63;    // Wa_22019338487, drivers/GPU GpuMemory.hpp:73-74

// ---- seams --------------------------------------------------------------------------------------------------

// One BAR0 access per call through the probe's own UC mapping. 0 or a negative rc.
class ProbeHw {
public:
    // Raw register read with Wa_15015404425 (four dummy writes to 0x130030 first). Needs no forcewake: used for
    // display, ack, GMD and interrupt registers. An all-ones value is a fault (-kEIO).
    virtual int read32(uint32_t offset, uint32_t &value) = 0;
    // GSM entry `index` (BAR0 + 8 MiB + 8 * index) with the same discipline; all-ones is a fault (-kEIO).
    virtual int readPte(uint64_t index, uint64_t &pte) = 0;
    // Plain 64-bit store to GSM entry `index`. Only the stage-6 scrub calls this, with pte 0, while awake.
    virtual int writePte(uint64_t index, uint64_t pte) = 0;
    // LnlRegisters::qualify (GMD_ID 20.04/20.00 and both kernel forcewake acks clear): 0, kRcForcewakeBusy,
    // kRcProbeIdentity, -kEBUSY (already qualified on this object) or -kEIO.
    virtual int qualify() = 0;
    // Both GT forcewake leases (LnlRegisters::acquire/release). Requires qualify().
    virtual int wake(bool on) = 0;
    // PAT entry `index` (< kPatEntries) of the primary GT (MCR semaphore steering as GpuRegisters.cpp:86-120) and
    // of the media GT. Requires wake(true). -kEBUSY when the steering semaphore is held by someone else.
    virtual int readPat(unsigned index, uint32_t &gt, uint32_t &media) = 0;
    // LnlRegisters::read32 (requires wake(true)).
    virtual int readAwake32(uint32_t offset, uint32_t &value) = 0;
    virtual int mediaBarrier() = 0;  // LnlRegisters::mediaWriteBarrier
    virtual int flushGgtt() = 0;     // LnlRegisters::flushGgttWrites (posting read, not a TLB claim)
    virtual uint64_t nowUs() = 0;

protected:
    ~ProbeHw() = default;
};

// Identity of GFX0 from IORegistry properties and IOKit's assigned ranges only (PLAN.md §6.3); no config cycle.
struct Gfx0Facts {
    uint16_t vendor, device, subvendor, subdevice;
    uint8_t revision;
    uint32_t classCode;
    uint64_t bar0Base, bar0Bytes;
    uint64_t bar2Base, bar2Bytes;  // recorded, never mapped (#36)
};

// What pciBind saw (glue/xnu/platform GfxIdentity subset).
struct BindFacts {
    bool ggcFromMmio;
    uint32_t ggc;      // BAR0 MMIO 0x108040 mirror (PLAN.md §6.3 "GGC by MMIO")
    uint16_t command;  // COMMAND, read once (timed) at bind
    unsigned barsFromRegistry;
};

// #102: what drivers/Display EarlyService.cpp publish()/publishContract() left on its BigSurfDisplayEarly nub (a
// service-plane child of GFX0). Strings are empty and numbers 0 where a property is missing.
constexpr size_t kRamTextMax = 32;
struct RamScanoutFacts {
    char state[kRamTextMax];         // BigSurfRamScanout: redirected, refused-<why>, refused, rolled-back, ...
    char step[kRamTextMax];          // BigSurfRamScanoutStep ("done" after a redirect)
    char providerOpen[kRamTextMax];  // BigSurfRamScanoutProviderOpen: yielded | held
    uint32_t contract;               // BigSurfRamScanoutContract (1)
    bool powerIdle;                  // BigSurfRamScanoutPowerIdle
    uint32_t patIndex;               // BigSurfRamScanoutPatIndex
    uint64_t gpu, physical, bytes;   // BigSurfRamScanoutGpu / Physical / Bytes
    uint64_t alias;                  // BigSurfRamScanoutAlias (0 when absent)
    uint64_t windowBase, windowBytes;  // BigSurfRamScanoutWindowBase / Bytes
    uint64_t inheritedSurface;       // BigSurfRamScanoutInheritedSurface (the GOP plane's GGTT address)
};

// Absent: no nub, or a boot-arg refusal (state "refused-*": EarlyService.cpp start() returns before any hardware
// access, as in every D1 boot that has DisplayEarly installed). Redirected: state "redirected". Other: armed
// and then refused, rolled back, retained or unfinished; never admitted.
enum class RamMode : uint8_t { Absent, Redirected, Other };
RamMode ramMode(bool found, const RamScanoutFacts &f);

// #44: whether one BigSurfFramebuffer counts as a GFX0 owner for stage 2 (kRcOwner). The adopting framebuffer
// (drivers/Display BigSurfFramebuffer.cpp start(): BigSurfDisplayCapability "adopted-early-ram" on itself and
// BigSurfFramebufferAdopt "adopted" on GFX0) holds no IOPCIDevice open, MMIO, FORCEWAKE or lease: it only exports
// DisplayEarly's RAM range. Every other BigSurfFramebuffer (missing or other values) still owns GFX0.
// Null pointers mean the property is absent or not a string.
bool framebufferOwnsGfx0(const char *capability, const char *gfx0Adopt);

class ProbePlatform {
public:
    // pciFindGfx0 + pciIsGfx0: false when no IOPCIDevice passes the registry identity test.
    virtual bool findGfx0(Gfx0Facts &out) = 0;
    // A BigSurfFramebuffer instance exists in the registry (glue-plan §1.5 step 2).
    virtual bool framebufferOwnerPresent() = 0;
    // pci->open(client) inside BSXE_TIMED_PCI (D24, A23). closeGfx0 undoes a successful open.
    virtual bool openGfx0() = 0;
    virtual void closeGfx0() = 0;
    // GFX0's service-plane children, "Name/Name/..." (registry, read only; A40 (1) gfx0-holders).
    virtual void describeHolders(Text &out) = 0;
    // pciBind (before shim attach, A23): 0, kEINVAL, kEBUSY, kEIO. unbind = pciUnbind.
    virtual int bind(BindFacts &out) = 0;
    virtual void unbind() = 0;
    // dmaQualifyAndSet(gfx, DmaForce::Auto) (A23); refuseDma = bsxe_dma_set_policy(0).
    virtual DmaDecision qualifyDma() = 0;
    virtual void refuseDma() = 0;
    // getInterruptType(i) for i = 0.. until it fails, each inside BSXE_TIMED_PCI (A22). Returns the count.
    virtual unsigned interruptTypes(uint32_t *types, unsigned cap) = 0;
    // The probe's own UC BAR0 mapping (16 MiB, never BAR2). hw() is the transport over it for this call, or null.
    virtual bool mapBar0() = 0;
    virtual void unmapBar0() = 0;
    virtual ProbeHw *hw() = 0;
    // bigsurf-ggtt-start / bigsurf-ggtt-bytes boot-args (drivers/Display RamScanoutActivation.cpp:16-23 format).
    virtual bool bootArgWindow(GgttRange &out) = 0;
    // #102: the BigSurfDisplayEarly child of GFX0 and its BigSurfRamScanout* properties (registry reads only).
    // False when there is no such child or it carries no BigSurfRamScanout state. Requires findGfx0.
    virtual bool ramScanout(RamScanoutFacts &out) = 0;
    // tlbto_us=0 in the boot-args (XNU osfmk/i386/machine_routines.c: no TLB-flush timeout panic; #36 guard).
    virtual bool bootArgTlbtoZero() = 0;
    // #108: xe display owns the head (display::owns, glue/xnu/display; false outside build profile disp).
    virtual bool displayOwned() = 0;
    // bsxe_ggtt_publish / bsxe_pat_publish (glue/xe, X5): 0 or a negative BSXE_E* value.
    virtual int publishGgtt(const GgttRange *ranges, unsigned count) = 0;
    virtual int publishPat(bool published, unsigned index, uint32_t gt, uint32_t media) = 0;
    virtual void sleepMs(unsigned ms) = 0;

protected:
    ~ProbePlatform() = default;
};

class ProbeSink {
public:
    virtual int number(const char *key, int64_t value) = 0;     // serviceRecordNumber
    virtual int string(const char *key, const char *value) = 0; // serviceRecordString
    // bsxe_log_v1: `ev` is a core event name; pairs are "k=v k=v".
    virtual void log(const char *ev, int32_t rc, const char *pairs) = 0;
    virtual void step(unsigned step) = 0;                        // serviceStep

protected:
    ~ProbeSink() = default;
};

// ---- API data types (also used by bsxe_probe.hpp) -------------------------------------------------------------

struct ProbeOptions {
    // PLAN-ADDENDA A40 (2): false scans [wopcm, max(fb end, boot-arg window end) + 64 MiB) clamped to the GGTT;
    // true (sysctl debug.bigsurfxe_ggtt_scan_full=1) scans [wopcm, GGTT end). Without a lit plane and without a
    // boot-arg window the probe scans the full range (nothing tells it where firmware mappings end). With
    // DisplayEarly's RAM scanout the scan is always full (#102 D-d: the GOP's firmware entries stay ballooned).
    bool scanFull;
};

// xe->info as X13 reads it at G2 (xe_device.h accessors).
struct XeInfoObserved {
    uint32_t graphicsVerx100, mediaVerx100;
    uint32_t dmaBits;
    uint32_t tiles, gts;
    uint64_t ggttBytes;  // tile 0 ggtt->size
};

struct HandbackOptions {
    // True once stage 3 began (xe_ggtt_init's initial clear, xe_uc BOs): only then is there anything of xe's in
    // the GGTT. False skips the scrub (an abort at G2 leaves the firmware's entries above the scan window alone).
    bool xeTouchedGgtt;
};

struct HandbackReport {
    bool ran;               // a probe session existed
    bool forcewakeIdle;     // every ack below has bit 0 clear and a fresh LnlRegisters::qualify() passed
    uint32_t acks[6];       // GT, RENDER, media GT, VDBOX0, VEBOX0, GSC (kAckRegs order in ProbeCore.cpp)
    bool masterIrqOff;      // DG1_MSTR_TILE_INTR bit 31 clear
    uint32_t gucStatus;     // GUC_STATUS (0 when not read)
    bool gucRunning;        // ukernel == READY and not in reset
    bool scrubbed;
    uint64_t scrubbedEntries;
    bool balloonHashOk;
    int32_t scanoutRc;
    // #102 C-2: PAT entry patIndex on both GTs, read under the probe's own wake (with GUC_STATUS). Held = both equal
    // xe2's table there (the stage-2a baseline when xe never began stage 3). Fails the handback only on RAM facts.
    bool patRead, patHeld;
    uint32_t patGt, patMedia;
    int32_t rc;
};

// ---- session state (one probe per boot; PLAN.md decisions) ------------------------------------------------

struct ProbeSession {
    bool active;     // stage 2a passed; data published
    bool opened, bound, dmaSet, mapped;
    Gfx0Facts gfx;
    BindFacts bind;
    uint64_t ggttBytes;
    uint64_t scanStart, scanEnd;
    bool scanFull;
    GgttRange balloons[kBalloonMax + 1];
    unsigned balloonCount;
    uint8_t balloonHash[32];
    ScanoutSample baseline;
    unsigned litMask;
    bool patPublished;
    unsigned patIndex;
    uint32_t patGt[kPatEntries], patMedia[kPatEntries];
    bool ram;        // #102: admitted on DisplayEarly's RAM scanout (tlbto-guard=ram)
    RamScanoutFacts ramFacts;  // immutable facts admitted before S2 balloon hashing

    void reset() { byteZero(this, sizeof *this); }
};

// GGTT bytes from GGC (6.14 xe_ggtt.c:100-107,215-233): GSM = 1 MiB << GGMS, size = GSM / 8 * 4 KiB, clamped to
// GUC_GGTT_TOP. 0 when GGMS is 0 (xe: "Hardware reported no preallocated GSM").
uint64_t ggttBytesFromGgc(uint32_t ggc, uint64_t *gsmBytes);

// The A40 (2) scan window [kWopcmBytes, end). `surfaceEnd` 0 = no lit plane; `window` may be empty.
void scanWindow(uint64_t ggttBytes, bool full, uint64_t surfaceEnd, const GgttRange &window, uint64_t &start,
                uint64_t &end, bool &fullOut);

class Prober {
public:
    Prober(ProbeSession &session, ProbePlatform &platform, ProbeSink &sink)
        : s_(session), p_(platform), k_(sink), hw_(nullptr), awake_(false) {}

    // Stage 2a (glue-plan §1.5 with D24/D25, A23, A40). 0 on success with both baselines published; otherwise
    // the failure rc after releasing everything it took (no publication; the session stays inactive).
    int32_t stage2a(const ProbeOptions &opt);
    // G2 pass check: xe->info against the expectations and the probe's GGTT size, then the scanout check.
    int32_t gateCheck2(const XeInfoObserved &xe);
    // Scanout-intact check against the stage-2a baseline (glue-plan §2.6): 0 or kRcPteHash/kRcPlaneRegs/
    // kRcFrameStopped, -kEIO on an MMIO fault, -kEINVAL without a session.
    int32_t scanoutCheck(int afterStage, const bool *balloonHashOk = nullptr);
    // Stage 6 steps 5.1-5.3, 6, 7 (glue-plan §7.3), after the shim detached xe. Fills `out`.
    int32_t handback(const HandbackOptions &opt, HandbackReport &out);
    // Stage 6 step 8: unmap, refuse DMA, unbind, close GFX0. 0; the session is reset.
    int32_t release();

private:
    struct LoopTimer;
    int32_t fail(int32_t rc, const char *what, const char *extra = nullptr);
    int32_t ramAdmit(RamMode mode, const RamScanoutFacts &f);
    int32_t ramCheckScanout(const RamScanoutFacts &f, const GgttRange &window, DmaMode dma);
    void cleanup();
    int32_t sample(ScanoutSample &out, unsigned &litMask);
    int32_t scan(const GgttRange *extras, unsigned extraCount);
    int32_t hashBalloons(uint8_t out[32]);
    uint64_t balloonBytes() const;
    int32_t readPats();
    int32_t scrub(uint64_t &entries);
    void record(const char *key, int64_t value);
    void recordStr(const char *key, const char *value);
    void log(const char *ev, int32_t rc, const char *pairs);

    ProbeSession &s_;
    ProbePlatform &p_;
    ProbeSink &k_;
    ProbeHw *hw_;
    bool awake_;  // this object holds both GT forcewake leases (between wake(true) and wake(false))
};

const char *scanoutVerdictName(const ScanoutResult &r);

}  // namespace bsxe

#endif
