// SPDX-License-Identifier: MIT
#pragma once
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOLocks.h>
#include "EarlyAdoption.hpp"
#include "BootStartupOutcome.hpp"
#include "PanelFacts.hpp"
#include "KmsHead.hpp"
#include "GammaTable.hpp"
#include "HardwareCursor.hpp"
#include "ScanoutFormat.hpp"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include "BacklightParameters.hpp"

class BigSurfHeadFramebuffer;

// The Auxiliary-KC IOFramebuffer for GFX0 adopts BigSurfDisplayEarly's RAM scanout and exposes it as the system
// aperture until BigSurfXe binds its KMS head. The fallback has one inherited mode and timer vblank; modes, flips,
// brightness, power and connector events use the xe bridge once it binds. The framebuffer never opens GFX0 or maps
// display MMIO.
class BigSurfIntelFramebuffer final : public IOFramebuffer {
    OSDeclareDefaultStructors(BigSurfIntelFramebuffer);
    using super = IOFramebuffer;
    IODeviceMemory *aperture_ = nullptr; // GFX0's DisplayEarly range, retained
    BigSurfDisplay::Scanout scanout_{};
    bool ready_ = false;
    static constexpr IODisplayModeID currentModeAlias = 0; // kDisplayModeIDCurrent in IOMacOSVideo.h
    static constexpr IODisplayModeID inheritedMode = 1;
    static unsigned otherFramebuffers(const IOService *self);
    BigSurfDisplay::Adoption adopt(IOPCIDevice *);
    void releaseResources();
    IOWorkLoop *copyLoop_ = nullptr;
    IOMemoryMap *copyMap_ = nullptr;
    void openCopyEndpoint();
    void closeCopyEndpoint();
    IOReturn setModeGated(IODisplayModeID, IOIndex);
    bool modeIndex(IODisplayModeID, unsigned &) const;
    static IOReturn copyAction(OSObject *, void *, void *, void *, void *);
    static IOReturn modeAction(OSObject *, void *, void *, void *, void *);
    static IOReturn closeCopyAction(OSObject *, void *, void *, void *, void *);
    IOTimerEventSource *bootHoldTimer_ = nullptr;
    IONotifier *clamshellNotifier_ = nullptr;   // #572
    // Up to four IOFramebuffer vblank registrations. The timer serves the inherited RAM fallback; after KMS binds,
    // xe's CRTC vblank worker is the source. The recursive lock permits a callback to unregister itself.
    struct VBLSlot { IOFBInterruptProc proc; OSObject *target; void *ref; bool enabled; };
    static constexpr unsigned maxVBL = 4;
    enum class VBLSource : uint8_t { Timer, Kms };
    VBLSlot vbl_[maxVBL]{};
    IORecursiveLock *vblLock_ = nullptr;
    IOWorkLoop *vblLoop_ = nullptr;
    IOTimerEventSource *vblTimer_ = nullptr;
    VBLSource vblSource_ = VBLSource::Timer;
    bool vblArmed_ = false, vblReported_ = false;
    uint64_t vblPeriod_ = 0, vblDeadline_ = 0;
    bool vblWanted() const;
    void updateVBLSourceLocked();
    void publishVBLLocked();
    void dispatchVBL(uint64_t tick);
    static void vblTick(OSObject *, IOTimerEventSource *);
    IOReturn bindGpu(IOService *);
    IOReturn flipScanout(void *, void *);
    static IOReturn flipAction(OSObject *, void *, void *, void *, void *);
    void openVBL();
    bool vblTimerLocked();
    void stopVBL();
    // #107 S2 B2: the KMS backend (KmsHead) once BigSurfXe's nub answers
    // bsxeKmsBind; flips, modes and vblank then go to the bridge. Slots 1..N-1
    // (createHeads) are BigSurfHeadFramebuffer siblings created in start.
    BigSurfDisplay::KmsHead kms_;
    bool kmsEnabled_ = false;
    bool panelEdid_ = false; // #125: bigsurf-edid=2, IODisplay reads the panel's EDID (the bound head's snapshot)
    // #128 X5b/X6b: bigsurf-edr-l10r with bit 0 (ScanoutFormat.hpp), KMS bound with contract 5: 'l10r' pins flip, and
    // the head buffer follows the format copied into it: the RAM block (aperture_) holds 'BGRA' frames, l10r_ (the
    // current geometry, allocated at the first 'l10r' copy) 'l10r' frames; the one on the plane is headFormat_'s.
    bool edrL10r_ = false;
    IOBufferMemoryDescriptor *l10r_ = nullptr;   // copyLoop_
    uint32_t l10rWidth_ = 0, l10rHeight_ = 0; uint64_t l10rPitch_ = 0;   // copyLoop_: the geometry of its frame
    uint32_t headFormat_ = kBsxeKmsFormatBGRA;   // copyLoop_
    uint32_t formatSwitches_ = 0, switchFailures_ = 0;   // copyLoop_
    IOReturn copySwitch(const bsaccel::CopyRequest &, uint32_t width, uint32_t height, uint64_t pitch);
    void dropL10r() { if (l10r_) { l10r_->release(); l10r_ = nullptr; } headFormat_ = kBsxeKmsFormatBGRA; }
    void publishHeadFormat();
    // #1043, copyLoop_: the 'BGRA' head buffer of the scaled mode that is current (KmsHead.hpp), null under a listed
    // mode. The RAM block holds the panel's own size only, so a scaled mode gets its own buffer of its size; it is
    // then the aperture IOFramebuffer maps and the copy path's destination. The bridge holds its own reference
    // while a plane scans it.
    IOBufferMemoryDescriptor *scaled_ = nullptr;
    uint32_t scaledWidth_ = 0, scaledHeight_ = 0; uint64_t scaledPitch_ = 0;
    void dropScaled() { if (scaled_) { scaled_->release(); scaled_ = nullptr; } scaledWidth_ = scaledHeight_ = 0; scaledPitch_ = 0; }
    IOReturn setModeScaled(IODisplayModeID, uint32_t epoch, uint32_t width, uint32_t height, uint64_t pitch, bool *kept);
    // #604: bigsurf-gamma=1 under xe display, as a head's (BigSurfHeadFramebuffer.hpp), plus "BigSurfPostGamma" for
    // the accelerator's AGDC 0x711 type 2: CoreDisplay drives this framebuffer's gamma through IOPresentment.
    bool gamma_ = false;
    BigSurfDisplay::GammaState gammaState_;   // copyLoop_
    BigSurfDisplay::HardwareCursor cursor_;   // copyLoop_; immutable image imported by bridge
    static IOReturn cursorAction(OSObject *, void *, void *, void *, void *);
    void publishCursor();
    static IOReturn gammaAction(OSObject *, void *, void *, void *, void *);
    void publishGamma();
    VBLSlot connect_{};                 // kIOFBConnectInterruptType from the KMS backend
    uint32_t connectsHanded_ = 0, connectsDropped_ = 0;   // #559 BigSurfConnectRaises, under vblLock_
    IOLock *headsLock_ = nullptr;       // leaf lock guarding heads_[] across stopHeads() and externalsOnline() (#626)
    BigSurfHeadFramebuffer *heads_[kBsxeKmsSlots - 1]{};
    void createHeads(IOPCIDevice *);
    void stopHeads();
    void unbindKms(bool notify);
    void publishKmsTiming();
    IOReturn setModeKms(IODisplayModeID, IOIndex);
    static IOReturn kmsAction(OSObject *, void *, void *, void *, void *);
    IOReturn kmsPower(bool on);
    static void kmsConnect(void *);
    static void kmsVBL(void *, uint64_t);
    // #45/#47 I8, slot 0 bound to KMS only: the bridge's `dead` reports the
    // head dark (BigSurfKmsHead), and the panel's brightness parameter handler
    // lives under this framebuffer while the bridge reports a backlight.
    static void kmsDead(void *, int32_t);
    static void kmsBound(void *);
    // #572: kIOFBNotifyClamshellChange (info kOSBooleanTrue: closed) to the KMS head. IOFramebuffer's own clamshell
    // offline (clamshellOfflineShouldChange) skips this panel: fBuiltInPanel is set only by an IOBacklightDisplay
    // (IOFramebuffer.cpp:8146, 9505), and before #649 the panel's IODisplay was AppleDisplay. So the panel applies
    // that rule itself: lid closed with an external head connected reports the connection disabled. As an
    // AppleBacklightDisplay (#649) IOFramebuffer also raises the connect change; the answer is still this rule's.
    static IOReturn clamshellChanged(OSObject *, void *, IOFramebuffer *, IOIndex, void *);
    void clamshellUpdate(uintptr_t op);   // op 0 external change, 1 lid closed, 2 lid opened (#626)
    uint32_t externalsOnline();   // heads whose kConnectionCheckEnable is 1 (IOFramebuffer::globalExtConnectionCount)
    bool lidOffline();            // lid closed and at least one external online
    IOLock *clamshellLock_ = nullptr;     // serializes lid/external transitions without blocking copyLoop_ (#626)
    bool lidOffline_ = false;             // clamshellLock_: latest clamshell-disabled decision (#626)
    bool lastReclaimedOffline_ = false;   // copyLoop_: last lidOffline_ state delivered to kms_.reclaim (#626)
    static IOReturn backlightPortOp(void *, bool, uint32_t &, uint32_t &);
    static IOReturn backlightPortInfo(void *, BigSurfDisplay::BacklightInfo &);
    void detachBacklight();
    // #649: the "backlight" service gIOFBHaveBacklight needs, and the LCD type
    // AppleBacklightDisplay::probe takes (IOMacOSVideo.h kGenericLCD).
    void publishBacklightNub();
    void dropBacklightNub();
    IOService *backlightNub_ = nullptr;
    static constexpr UInt32 kBacklightDisplayType = 20;
    BigSurfDisplay::BacklightParameters backlight_;
    BigSurfBacklight *backlightHandler_ = nullptr;
    // #45 P: a committed level reaches NVRAM from copyLoop_'s own thread (a
    // kernel thread; the commit arrives on WindowServer's or corebrightnessd's),
    // through a timer made at the first save, as AppleBacklightParameterHandler's
    // extNVRAMTimer does.
    static void backlightPersist(void *, const BigSurfDisplay::StoredLevel &);
    static void backlightSave(OSObject *, IOTimerEventSource *);
    static IOReturn backlightSaveStopAction(OSObject *, void *, void *, void *, void *);
    void stopBacklightSave();
    IOTimerEventSource *backlightSaveTimer_ = nullptr;
    BigSurfDisplay::StoredLevel backlightPending_{};
    // #529: WindowServer's startup mode (setStartupDisplayMode after a permanent set) goes to NVRAM the same way, and
    // the next bind lights it, a rate change at the size the claim lit, before IOFramebuffer hears of the head; it is
    // then Default and the startup mode, so WindowServer finds its stored mode running (CoreDisplay starts from the
    // current mode; a 60 Hz claim, bigsurf-xe-display-hz=60, otherwise stays at 60 Hz after login).
    static IOReturn startupAction(OSObject *, void *, void *, void *, void *);
    static void startupSave(OSObject *, IOTimerEventSource *);
    void applyStartupMode();
    IOTimerEventSource *startupSaveTimer_ = nullptr;
    BigSurfDisplay::StoredStartup startupPending_{}, startupStored_{};
    bool startupKnown_ = false;
    // Panel facts from DisplayEarly (PanelFacts.hpp); absent: today's answers.
    BigSurfDisplay::PanelTiming panel_{};
    bool panelKnown_ = false;
    bool bootHeld_ = false;
    BigSurfBoot::Outcome bootOutcome_{};
    uint64_t bootStarted_ = 0;
    void startBootHold();
    void stopBootHold();
    static IOReturn bootFinishAction(OSObject *, void *, void *, void *, void *);
    static void bootHoldExpired(OSObject *, IOTimerEventSource *);
    static IOReturn bootHoldAction(OSObject *, void *, void *, void *, void *);
    // IONDRVFramebuffer's three display-power states
    // (0 sleep, 1 doze, 2 wake), registered once from enableController.
    // kIOPowerAttribute (the base's re-dispatch of checkPowerWork's 'pwrs') is
    // handled here and never reaches the base, where 'powr' starts the mux path.
    // The framebuffer's own request (the floor) is 2 while no KMS head is
    // bound, so it never dozes, and 1 while one is.
    static constexpr unsigned powerStates = 3, powerLogEntries = 16, powerLogBytes = 112;
    bool pmInit_ = false;               // enableController, under the controller gate
    bool pmRegistered_ = false;         // copyLoop_
    unsigned pmFloor_ = 0;              // copyLoop_: the last changePowerStateTo (0: none yet)
    unsigned pmState_ = 2;              // the family's power thread (checkPowerWork)
    // copyLoop_: the bridge's request flag as the framebuffer last left it.
    // True after a bind, a wake, and a failed off or wake (the bridge then
    // records "wanted on", X/glue/xe/bsxe_kms_bridge.c:801-807).
    bool kmsWantOn_ = true;
    uint32_t flipRequests_ = 0;         // copyLoop_ (flipAction); read for the power record
    unsigned powerSeq_ = 0;             // PM's thread order: will, attribute, did, one change at a time
    char powerLog_[powerLogEntries][powerLogBytes]{};
    void initForPM();
    void applyPowerFloor();
    static IOReturn powerRegisteredAction(OSObject *, void *, void *, void *, void *);
    void recordPower(const char *event, unsigned long state);
public:
    using super::callPlatformFunction;
    using super::unregisterInterrupt;
    void externalOnlineChanged();
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOService *probe(IOService *, SInt32 *) override;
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
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override;
    IOReturn setDisplayMode(IODisplayModeID, IOIndex) override;
    IOReturn getAttribute(IOSelect, uintptr_t *) override;
    IOReturn setCursorImage(void *) override;
    IOReturn setCursorState(SInt32, SInt32, bool) override;
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override;
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override;
    IOItemCount getConnectionCount() override;
    IOReturn getAttributeForConnection(IOIndex, IOSelect, uintptr_t *) override;
    IOReturn getAppleSense(IOIndex, UInt32 *, UInt32 *, UInt32 *, UInt32 *) override;
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID, IOTimingInformation *) override;
    // #1043: IOFramebuffer's user client calls these for CoreDisplay (extValidateDetailedTiming, and extSetProperties
    // with IOFBConfig's IOFBDetailedTimings) on the framebuffer's work loop; neither blocks or touches the head.
    // Both can arrive before the KMS bind and after the unbind, where every timing is Unsupported and nothing is kept.
    IOReturn validateDetailedTiming(void *description, IOByteCount size) override;
    IOReturn setDetailedTimings(OSArray *timings) override;
    bool hasDDCConnect(IOIndex) override;
    IOReturn getDDCBlock(IOIndex, UInt32, IOSelect, IOOptionBits, UInt8 *, IOByteCount *) override;
    IOReturn setAttributeForConnection(IOIndex, IOSelect, uintptr_t) override;
    IOReturn setAttribute(IOSelect, uintptr_t) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) override;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
    unsigned long powerStateForDomainState(IOPMPowerFlags) override;
};
