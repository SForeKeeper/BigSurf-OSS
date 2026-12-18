// SPDX-License-Identifier: MIT
#pragma once
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include "KmsHead.hpp"
#include "ScanoutFormat.hpp"
#include "GammaTable.hpp"
#include "HardwareCursor.hpp"

class BigSurfIntelFramebuffer;

// Framebuffer slots 1..3 (DP-1..3), created by slot 0 (BigSurfIntelFramebuffer::createHeads) on GFX0: all three
// by default, or bigsurf-heads=2..4.
// Offline until BigSurfAccel binds BigSurfXe's nub and the nub answers
// bsxeKmsBind; online heads scan a per-mode head buffer (pitch = width x 4
// rounded to 64) that the bridge wraps. bigsurf-head-test=1 makes every head
// S2v's test head: a local backend with one 1920x1080 60 Hz mode, a fixed EDID
// and timer vblank, never bound to the nub (flips answer Unsupported: copy).
class BigSurfHeadFramebuffer final : public IOFramebuffer {
    OSDeclareDefaultStructors(BigSurfHeadFramebuffer);
    using super = IOFramebuffer;
    uint32_t slot_ = 0;
    uint64_t dependent_ = 0;
    IOLock *ownerLock_ = nullptr;                // guards owner_ across independent sibling/slot-0 teardown (#626)
    BigSurfIntelFramebuffer *owner_ = nullptr;   // slot 0, retained around externalOnlineChanged() outside gate_ (#626)
    void notifyOwnerOnlineChanged();
    bool started_ = false, kmsEnabled_ = false, kmsLive_ = false; // kmsLive_: vblankEnable allowed (procs_ lock)
    BigSurfDisplay::KmsHead kms_;
    BigSurfDisplay::HardwareCursor cursor_;   // gate_; bridge owns imported-image lifetime
    void publishCursor();   // image/visibility changes and info reads, never each pointer move
    BigSurfDisplay::KmsProcs procs_;
    IOWorkLoop *gate_ = nullptr;                 // bind, latch, modes, flips and the copy
    IOBufferMemoryDescriptor *buffer_ = nullptr; // the current mode's head buffer, the aperture
    // #559: the aperture while offline with no head buffer, one page from start (getApertureRange).
    IOBufferMemoryDescriptor *offlineAperture_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    uint64_t pitch_ = 0;
    // S2v test head.
    bool test_ = false, testCurrent_ = false, testVbl_ = false;
    bool edid_ = false; // #125: bigsurf-edid 1 or 2, IODisplay reads the sink's EDID
    BsxeKmsEvents testEvents_{};
    uint64_t testCount_ = 0, testPeriod_ = 0;
    uint32_t testIndex_ = 0;   // the mode testSetMode lit
    // #128 X5a/X6 experiments, test head only:
    // bigsurf-depth10-test=1 offers depth 1 as kIO30BitDirectPixels and serves a
    // 10-bpc EDID; bigsurf-hdr-test=1 adds the HDR10 sink (IOFBTimingRange,
    // CTA HDR static metadata, each mode with an HDR10 twin). Both record every
    // mode set and every attribute the head does not handle in properties.
    // bigsurf-hdr-test=2 is the same sink under the Studio Display XDR's identity (Apple's EDR route).
    bool depth10_ = false, hdr_ = false, appleXdr_ = false;
    uint16_t edrVsdbNits_ = 0;   // legacy type-1 request; native SDP declarations remain authoritative
    IOIndex depth_ = 0;        // gate_: the depth of the last successful mode set
    // #128 X5b-2: bigsurf-depth10=<slot mask> (bit n = slot n) on a real head: depth 1 is a real 'l10r' head buffer
    // through a version-5 bridge (a deep bind); an older bridge leaves one depth.
    bool depthReal_ = false, depthLogged_ = false;
    bool hdr10Real_ = false;   // bigsurf-hdr10 names this slot (start) (#1028)
    uint32_t connectFlagsCalls_ = 0;         // #595: connectFlags calls (atomic), published as BigSurfConnectFlags
    uint32_t format_ = kBsxeKmsFormatBGRA;   // gate_: the head buffer's format
    uint32_t depthSets_ = 0;                 // gate_: successful mode sets that changed format_
    bool probing() const { return depth10_ || depthReal_; }   // the attribute and mode-set record
    uint32_t depthFormat(IOIndex depth) const { return depthReal_ && depth == 1 ? kBsxeKmsFormatL10R : kBsxeKmsFormatBGRA; }
    bool flipFormatOk(const void *pin, uint32_t format) const;
    void publishDepth();
    struct ProbeRecord { uint32_t kind; IOSelect code; uint32_t count; uint64_t last; };
    static constexpr unsigned probeMax = 24, modeSetMax = 8;
    ProbeRecord probe_[probeMax]{};
    unsigned probeCount_ = 0;
    uint32_t probeDropped_ = 0;
    struct ModeSet { IODisplayModeID mode; IOIndex depth; IOReturn rc; };
    ModeSet modeSets_[modeSetMax]{};
    uint32_t modeSetCount_ = 0;
    IOLock *probeLock_ = nullptr;   // probe_, modeSets_ and the text below
    char probeText_[1600]{};
    // #128 X5b-3: a real head's depth 1 needs a mode Linux plans at 30 bpp or more (the bridge forces DSC for it).
    IOIndex maxDepth(IODisplayModeID mode) const {
        if (depth10_) return 1;
        return depthReal_ && kms_.version() >= 5 && kms_.modePipeBpp(mode) >= 30 ? 1 : 0;
    }
    // #719: bsaccel::kScanoutL10rKey, which the accelerator's AGDC 0x711 reads at each query. A bigsurf-depth10 head
    // lists 'l10r' only while its current mode runs a 30 bpp pipe; the test head and bigsurf-edr-l10r list it always.
    // publishL10r (gate_) recomputes it wherever the current mode or the latched plans change: bind, unbind, latch
    // and mode set, the same points as publishTiming. l10rChanges_ counts changes after the first bind, published
    // as "BigSurfScanoutL10rChanges" (0 from the first bind), so an ioreg reading tells whether BigSurfAGDCPlaneFormats predates one.
    bool listsL10r() const { return depth10_ || edrL10r_ || maxDepth(BigSurfDisplay::KmsHead::currentAlias) == 1; }
    void publishL10r();
    bool l10rListed_ = false, l10rBound_ = false;   // gate_
    uint32_t l10rChanges_ = 0;                      // gate_
    bool copyFormatOk(uint32_t format) const;
    // #128 X5b/X6b: bigsurf-edr-l10r=<slot mask> (ScanoutFormat.hpp) on a real head: 'l10r' pins flip at any depth,
    // and at depth 0 the head buffer follows the format copied into it through a second buffer (spare_, the
    // current geometry, allocated at the first switch, dropped at the next mode set).
    bool edrL10r_ = false;
    IOBufferMemoryDescriptor *spare_ = nullptr;   // gate_
    uint32_t formatSwitches_ = 0, switchFailures_ = 0;   // gate_
    IOReturn copySwitch(const bsaccel::CopyRequest &);
    void dropSpare() { if (spare_) { spare_->release(); spare_ = nullptr; } }
    void publishHeadFormat();
    // #604: bigsurf-gamma=1 publishes IOFBGammaWidth 16 / IOFBGammaCount 1024, binds contract 6 and takes
    // IOGraphics' tables (setGammaTable) and the accelerator's (bsaccel::kGammaSelector) to the bridge on gate_.
    bool gamma_ = false;
    BigSurfDisplay::GammaState gammaState_;   // gate_
    IOReturn gammaGated(UInt32 channels, UInt32 count, UInt32 width, const void *data);
    void publishGamma();
    void probeAttribute(uint32_t kind, IOSelect code, uint64_t value);
    void probeModeSet(IODisplayModeID, IOIndex, IOReturn);
    void probeMetadata(uintptr_t value);
    IOWorkLoop *testLoop_ = nullptr;
    IOTimerEventSource *testTimer_ = nullptr;
    // #107 ext2 display power, as slot 0's under xe display (#119): IONDRV's
    // three states (0 sleep, 1 doze, 2 wake) registered once from
    // enableController; kIOPowerAttribute turns the head's CRTC off and on
    // through the bridge's power op and never reaches the base. The floor is 2
    // while no head is bound, 1 while one is. No dark timer, no boot hold.
    static constexpr unsigned powerStates = 3;
    bool pmInit_ = false;       // enableController
    bool pmRegistered_ = false; // gate_
    unsigned pmFloor_ = 0;      // gate_: the last changePowerStateTo (0: none yet)
    unsigned pmState_ = 2;      // the family's power thread
    bool wantOn_ = true;        // gate_: the bridge's request as the framebuffer last left it
    void applyPowerFloor();
    IOReturn kmsPower(bool on);
    static IOReturn powerRegisteredAction(OSObject *, void *, void *, void *, void *);
    void releaseAll();
    void endVBL();
    void updateVBLLocked();
    void publishTiming();
    IOReturn bindGpu(IOService *);
    IOReturn setModeGated(IODisplayModeID, IOIndex);
    static IOReturn gateAction(OSObject *, void *, void *, void *, void *);
    static void kmsConnect(void *);
    void raiseConnect();   // #559: procs_.raiseConnect and BigSurfConnectRaises
    void publishRaises();  // #559 BigSurfConnectRaises from procs_'s counts
    static void kmsVBL(void *, uint64_t);
    static void kmsDead(void *, int32_t);
    static void kmsBound(void *);
    static int testBind(void *, BsxeKmsBind *);
    static void testUnbind(void *, void *);
    static void testTick(OSObject *, IOTimerEventSource *);
    static int testSnapshot(void *, BsxeKmsSnapshot *);
    static int testSetMode(void *, uint32_t, uint32_t, void *, uint64_t);
    static int testDisable(void *);
    static int testPower(void *, uint32_t);
    static int testFlip(void *, const BsxeKmsFlip *);
    static int testVblankEnable(void *, uint32_t);
    static int testBacklight(void *, uint32_t, uint32_t *, uint32_t *);
    static const BsxeKmsHeadOps testOps;
public:
    using super::callPlatformFunction;
    using super::unregisterInterrupt;
    void configure(uint32_t slot, uint64_t dependentID, BigSurfIntelFramebuffer *owner = nullptr) {
        slot_ = slot; dependent_ = dependentID; owner_ = owner;
    }
    void detachOwner();
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    IOReturn registerForInterruptType(IOSelect, IOFBInterruptProc, OSObject *, void *, void **) override;
    IOReturn unregisterInterrupt(void *) override;
    IOReturn setInterruptState(void *, UInt32) override;
    IOReturn enableController() override;
    bool isConsoleDevice() override;
    IODeviceMemory *getApertureRange(IOPixelAperture) override;
    IODeviceMemory *getVRAMRange() override;
    const char *getPixelFormats() override;
    IOItemCount getDisplayModeCount() override;
    IOReturn getDisplayModes(IODisplayModeID *) override;
    IOReturn getInformationForDisplayMode(IODisplayModeID, IODisplayModeInformation *) override;
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override;
    IOReturn getPixelInformation(IODisplayModeID, IOIndex, IOPixelAperture, IOPixelInformation *) override;
    IOReturn getCurrentDisplayMode(IODisplayModeID *, IOIndex *) override;
    IOReturn getStartupDisplayMode(IODisplayModeID *, IOIndex *) override;
    IOReturn setDisplayMode(IODisplayModeID, IOIndex) override;
    IOReturn setCursorImage(void *) override;
    IOReturn setCursorState(SInt32, SInt32, bool) override;
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override;
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override;
    IOItemCount getConnectionCount() override;
    IOReturn getAttributeForConnection(IOIndex, IOSelect, uintptr_t *) override;
    IOReturn setAttributeForConnection(IOIndex, IOSelect, uintptr_t) override;
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID, IOTimingInformation *) override;
    bool hasDDCConnect(IOIndex) override;
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *) override;   // #595
    IOReturn getDDCBlock(IOIndex, UInt32, IOSelect, IOOptionBits, UInt8 *, IOByteCount *) override;
    IOReturn setAttribute(IOSelect, uintptr_t) override;
    IOReturn getAttribute(IOSelect, uintptr_t *) override;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
    unsigned long powerStateForDomainState(IOPMPowerFlags) override;
};
