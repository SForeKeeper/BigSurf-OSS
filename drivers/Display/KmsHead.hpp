// SPDX-License-Identifier: MIT
#pragma once
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/IOLocks.h>
#include <stdint.h>
#include "PanelFacts.hpp"

// #107 S2 B2: a framebuffer head driven by BigSurfXe's KMS bridge. Mirror of
// kexts/BigSurfXe/glue/include/bsxe_kms.h, contract version 11 (#1028: the HDR10 mode flags; #626: `reclaim`; #1043: `setModeSource`; #841: the flip's `vrr` request; #761/#762: `cursor`; #604: `gamma`; #128 X5b-1: `setModeFormat`,
// bind `format`/`deep`, BsxeKmsMode.pipeBpp; #128 X6e: `sdp`; #47 I2: `dead`,
// `check`, `backlightInfo` appended; #121 B2: setMode answers 1 when only the
// rate changed and the plane kept its surface); the sizes are asserted below
// and the layouts against the header itself in tests/KmsHeadTests.hpp.
constexpr uint32_t kBsxeKmsVersion = 11;   // #1028 HDR10 flags; #626 reclaim; #1043 scaled source; #841 present request; #762 cursor; gamma remains separately opt-in
// #604/#762: try 7 for cursor support; skip fallback version 6 when gamma is off (then try 5).
// Tried in turn while the bridge refuses the version: one without #1028's HDR10 refuses 11, one without #626 refuses 10, one without #1043 refuses 9, one without #841 refuses 8, one without #762 refuses 7, one without #604 refuses 6, one without #128 X5b-1 refuses 5,
// one without #128 X6e refuses 4, one without #121 B2 refuses 3.
constexpr uint32_t kBsxeKmsVersionsPrevious[] = {10, 9, 8, 7, 6, 5, 4, 3, 2};
// Version 6: entries per channel of the gamma table (3 channels of 16-bit entries, red first).
constexpr uint32_t kBsxeKmsGammaEntries = 1024;
// Version 5: the scanout formats, macOS FourCCs ('BGRA' is every version-1..4 head's only format).
constexpr uint32_t kBsxeKmsFormatBGRA = 0x42475241, kBsxeKmsFormatL10R = 0x6c313072, kBsxeKmsFormatRGhA = 0x52476841;
constexpr uint32_t kBsxeKmsSdpBytes = 36;
constexpr uint32_t kBsxeKmsSlots = 4;          // 0 eDP-1, 1..3 DP-1..3
constexpr uint32_t kBsxeKmsMaxModes = 64;
constexpr uint32_t kBsxeKmsEdidMax = 1024;     // 8 blocks
constexpr uint32_t kBsxeKmsSyncHPos = 1u << 0, kBsxeKmsSyncVPos = 1u << 1;
constexpr uint32_t kBsxeKmsModePreferred = 1u << 0, kBsxeKmsModeCurrent = 1u << 1;
constexpr uint32_t kBsxeKmsModeDefault = 1u << 2;   // #120: the mode the bridge's claim lit
// #838: a mode Linux would drive on joined pipes (#968: with VRR too); setMode's request bit for the mode's VRR twin; the
// snapshot's vrr word (capable, EDID minimum and maximum in Hz). Both filled only under the bridge's bigsurf-vrr=1.
constexpr uint32_t kBsxeKmsModeJoined = 1u << 3, kBsxeKmsModeVrr = 1u << 31, kBsxeKmsVrrCapable = 1u << 31;
// Version 11: a snapshot mode the bridge can set with HDR10 (its sink takes ST 2084 and BT.2020 colorimetry and the
// pipe runs 30 bpp or more), and setMode's mode index with HDR10 signalled (beside kBsxeKmsModeVrr).
constexpr uint32_t kBsxeKmsModeHdr10Capable = 1u << 4, kBsxeKmsModeHdr10 = 1u << 30;
constexpr uint32_t bsxeKmsVrrMinHz(uint32_t v) { return v & 0xfff; }
constexpr uint32_t bsxeKmsVrrMaxHz(uint32_t v) { return (v >> 12) & 0xfff; }
// kIORangeSupportsVRR (supportedSyncFlags bit 4; not in the SDK header): _IODisplayInstallTimings takes VRR from it.
constexpr uint32_t kBsRangeSupportsVRR = 0x10;
constexpr uint32_t kBsxeKmsBacklightNone = 0, kBsxeKmsBacklightPwm = 1, kBsxeKmsBacklightVesaAux = 2,
                   kBsxeKmsBacklightIntelAux = 3, kBsxeKmsBacklightOther = 4;
constexpr int32_t kBsxeKmsDeadLink = 1;        // link status BAD after the bridge's one recommit
constexpr const char *kBsxeKmsBindSelector = "bsxeKmsBind";     // a = BsxeKmsBind *
constexpr const char *kBsxeKmsUnbindSelector = "bsxeKmsUnbind"; // a = BsxeKmsBind.head
struct BsxeKmsMode {
    uint64_t clockHz;
    uint32_t hActive, hTotal, hSyncStart, hSyncEnd, vActive, vTotal, vSyncStart, vSyncEnd;
    uint32_t sync, flags, refreshMilliHz;
    uint32_t pipeBpp;   // version 5, deep head: Linux's pipe bpp for the mode, 0 not planned
};
struct BsxeKmsSnapshot {
    uint32_t version, epoch, connected, modeCount, edidBytes, widthMm, heightMm, vrr;
    BsxeKmsMode modes[kBsxeKmsMaxModes];
    uint8_t edid[kBsxeKmsEdidMax];
};
// Version 8 (#841): one flip's present request and what the bridge made of it (bsxe_kms.h BsxeKmsFlipVrr).
struct BsxeKmsFlipVrr {
    uint64_t present; uint32_t minLines, maxLines, limits;   // in
    uint32_t vrr, outcome, sequence; uint64_t minFrame, maxFrame, target;   // sequence in; others out
};
constexpr uint32_t kBsxeKmsPresentNone = 0;   // BsxeKmsFlipVrr.outcome 0: not on the VRR twin
struct BsxeKmsFlip {
    void *pin; uint32_t width, height; uint64_t pitch; void (*done)(void *ctx, uint64_t tick); void *ctx;
    uint32_t format, reserved;   // version 5: the format of pin (of the head buffer for pin null)
    BsxeKmsFlipVrr *vrr;         // version 8: null without a request
};
struct BsxeKmsEvents {
    void *ctx;
    void (*connect)(void *ctx, uint32_t epoch);               // hotplug work thread
    void (*vblank)(void *ctx, uint64_t tick, uint64_t count); // vblank worker
};
struct BsxeKmsPlan { uint32_t portClockKHz, lanes, pipeBpp, dsc, cdclkKHz, modeset; };
struct BsxeKmsBacklight { uint32_t level, max, enabled, kind; };
// Version-7 cursor request (#761/#762); IOFramebuffer supplies already hotspot-adjusted x/y.
struct BsxeKmsCursor { void *memory; uint32_t size; int32_t x, y; uint32_t visible; };
struct BsxeKmsHeadOps {
    int (*snapshot)(void *head, BsxeKmsSnapshot *out);
    int (*setMode)(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch);
    int (*disable)(void *head);
    int (*power)(void *head, uint32_t on);
    int (*flip)(void *head, const BsxeKmsFlip *request);
    int (*vblankEnable)(void *head, uint32_t on);
    int (*backlight)(void *head, uint32_t set, uint32_t *level, uint32_t *max);
    // version 2; a framebuffer-local backend may leave them null
    int (*check)(void *head, uint32_t epoch, uint32_t mode, BsxeKmsPlan *out);
    int (*backlightInfo)(void *head, BsxeKmsBacklight *out);   // slot 0; -ENODEV without a backlight
    // version 4: 36 bytes keep and send the EDR SDP (now when lit, after each modeset); 0 bytes forget it
    int (*sdp)(void *head, const uint8_t *packet, uint32_t bytes);
    // version 5: setMode with the format of memory; -EINVAL another
    int (*setModeFormat)(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format);
    // version 6 (#604): 3 x 1024 16-bit entries as the CRTC's post-CSC gamma (10-bit mode); entries 0: gamma off
    int (*gamma)(void *head, const uint16_t *lut, uint32_t entries);
    int (*cursor)(void *head, const BsxeKmsCursor *request);   // version 7; cursor-only plane operation
    // version 9 (#1043): setModeFormat for memory of width x height pixels, which the primary plane scales to the mode
    int (*setModeSource)(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format,
                         uint32_t width, uint32_t height);
    // version 10 (#626): want 1, the head `disable` turned off with its sink connected is wanted lit again; 1: held
    // disconnected until another head's joined mode releases a pipe, then `connect`. want 0, the unlit head is not
    // wanted: left out of the pipes' share as after `disable`
    int (*reclaim)(void *head, uint32_t want);
};
struct BsxeKmsBind {
    uint32_t version, slot;
    BsxeKmsEvents events;
    void *memory; uint64_t pitch;
    const BsxeKmsHeadOps *ops; void *head;
    void (*dead)(void *ctx, int32_t reason);   // version 2, in: events.ctx, hotplug work thread
    uint32_t format, deep;   // version 5, in: the format of memory; deep 1: the head offers a depth above 8 bits
};
static_assert(sizeof(BsxeKmsMode) == 56, "BsxeKmsMode layout");
static_assert(sizeof(BsxeKmsSnapshot) == 4640, "BsxeKmsSnapshot layout");
static_assert(sizeof(BsxeKmsFlip) == 56, "BsxeKmsFlip layout");
static_assert(sizeof(BsxeKmsFlipVrr) == 56, "BsxeKmsFlipVrr layout");
static_assert(sizeof(BsxeKmsEvents) == 24, "BsxeKmsEvents layout");
static_assert(sizeof(BsxeKmsCursor) == 24, "BsxeKmsCursor layout");
static_assert(sizeof(BsxeKmsHeadOps) == 120, "BsxeKmsHeadOps layout");
static_assert(sizeof(BsxeKmsBind) == 80, "BsxeKmsBind layout");
static_assert(sizeof(BsxeKmsPlan) == 24, "BsxeKmsPlan layout");
static_assert(sizeof(BsxeKmsBacklight) == 16, "BsxeKmsBacklight layout");

namespace BigSurfDisplay {
// The interrupt registrations of a head (IOFramebuffer and the family's display
// pipe): up to four vblank procs and the connect proc. The lock is recursive (a
// proc may unregister) and is a leaf for the bridge: done never takes it, so
// vblankEnable may be called under it (bsxe_kms.h locking rule).
class KmsProcs {
public:
    struct Slot { IOFBInterruptProc proc; OSObject *target; void *ref; bool enabled; };
    static constexpr unsigned maxVBL = 4;
    bool init();
    void free();
    IOReturn add(IOSelect type, IOFBInterruptProc, OSObject *, void *, void **handle);
    IOReturn remove(void *handle);
    IOReturn setState(void *handle, UInt32 state);
    void clear();
    bool vblWanted() const;     // under lock()
    void dispatchVBL();         // under lock()
    // Takes the lock. #559: counts a raise handed to IOFramebuffer's connect proc, or dropped (none, or disabled);
    // #595: a dropped raise is handed when the proc is registered or enabled (one change, however many dropped).
    void raiseConnect();
    uint32_t connectsHanded() const { return handed_; }
    uint32_t connectsDropped() const { return dropped_; }
    void lock() { IORecursiveLockLock(lock_); }
    void unlock() { IORecursiveLockUnlock(lock_); }
    bool ready() const { return lock_ != nullptr; }
private:
    Slot *slotOf(void *handle);
    void handPending();   // under lock_
    IORecursiveLock *lock_ = nullptr;
    Slot vbl_[maxVBL]{};
    Slot connect_{};
    uint32_t handed_ = 0, dropped_ = 0;   // under lock_
    bool pending_ = false;                // under lock_: a dropped raise not yet handed
};
// #559 "BigSurfConnectRaises": "handed N dropped M", the connect raises of one framebuffer.
void publishConnectRaises(IORegistryEntry *, uint32_t handed, uint32_t dropped);

// State Unbound / Offline / Online, the latched snapshot and its epoch, mode
// IDs (#969: stableId of the mode, mapped to its index for the latched epoch; offlineMode while
// offline), timing and EDID, the connect latch, flip forwarding and the vblank
// event. Callers serialize bind, unbind, latch, setMode, disable and flip on one
// gate (the framebuffer's copy loop); the getters may run on any thread
// (stateLock_, a leaf). No KmsHead lock is held across a bridge op.
class KmsHead {
public:
    struct Client {             // called without KmsHead locks
        void *ctx;
        void (*connect)(void *ctx);
        void (*vblank)(void *ctx, uint64_t tick);
        // The bridge's `dead`: the head cannot show a picture any more (plan
        // §5.2: report `dark`). Optional.
        void (*dead)(void *ctx, int32_t reason) = nullptr;
        // #45 I8: a successful bind, on the bind caller's gate after the first
        // latch and before its connect (BigSurfBacklight attaches here, so the
        // IODisplay the connect rebuilds finds it). Optional.
        void (*bound)(void *ctx) = nullptr;
    };
    static constexpr IODisplayModeID offlineMode = 0x0fff;
    // #969: a listed mode's ID names the mode, not its list position, so a display preference macOS stored for it
    // names the same mode after a kext update, a withheld joined mode or a boot-arg that drops modes:
    // idBase | (twin ? idTwin : 0) | (joined ? idJoined : 0) | hash27, hash27 the 27-bit xor-fold of FNV-1a 32 over
    // hActive, vActive and refreshMilliHz (little-endian uint32 each). 0x20000000-0x3fffffff holds no ID IOGraphics
    // reserves (kIODisplayModeIDCurrent 0, kIODisplayModeIDAliasBase bit 0x40000000, kIODisplayModeIDReservedBase
    // 0x80000000 and up). #838: a listed mode's variable-refresh twin is its ID | idTwin (see setVrrOffer). The old
    // position IDs (0x1000 + index, 0x2000 + index) are unknown IDs.
    // A mode's HDR10 twin has an ID of the same form and range, so idTwin and idJoined read the same in it.
    // The form has no bit left to mark it (bits 30 and 31 belong to IOGraphics, and a bit taken from the hash would
    // move every stored ID), so the mark is in the hash: hash27 over the same three words and a fourth, the
    // dynamic range (kIODynamicRangeHDR10). Which listed ID is an HDR10 one is known from the latched tables
    // (ids_, hdrIds_), never from the ID's bits. listIds gives the SDR IDs first, exactly as without HDR10, and an
    // HDR10 ID that meets an SDR ID or an earlier HDR10 ID takes the next free hash value.
    static constexpr IODisplayModeID idBase = 0x20000000, idTwin = 0x10000000, idJoined = 0x08000000;
    static constexpr uint32_t idHashMask = 0x07ffffff;
    // The ID of a mode before collisions: listed modes with the same (size, mHz, pipe class) or the same hash take
    // the next free values in their timing order (latch); modes() and the other getters give the listed IDs.
    static IODisplayModeID stableId(const BsxeKmsMode &, bool twin, bool hdr10 = false);
    // The fixed IDs of a snapshot's modes (at most kBsxeKmsMaxModes), as latch() assigns them; ids[i] | idTwin is
    // mode i's twin. hdrIds (may be null): the ID of each mode's HDR10 twin, hdrIds[i] | idTwin that twin with
    // variable refresh; every mode gets one, and modes() lists those the head offers.
    static void listIds(const BsxeKmsMode *modes, unsigned count, IODisplayModeID *ids, IODisplayModeID *hdrIds = nullptr);
    // The most IDs modes() lists: each mode, its VRR twin, its HDR10 twin and that twin's VRR twin, and offlineMode.
    static constexpr IOItemCount maxListed = 4 * kBsxeKmsMaxModes + 1;
    // kDisplayModeIDCurrent (IOMacOSVideo.h): "the current mode". WindowServer without an accelerator asks for
    // its information and sets it (#108 R2 kit 8: `Setting mode 0x0 ... Failed to obtain mode info`, then abort).
    static constexpr IODisplayModeID currentAlias = 0;
    bool init(const Client &);
    void free();
    // "bsxeKmsBind" on the nub: Success binds and latches the first snapshot.
    // #128 X5b-2: deep asks a version-5 bridge for a depth above 8 bits (the head buffer starts 'BGRA').
    IOReturn bind(IOService *nub, uint32_t slot, void *memory, uint64_t pitch, bool deep = false);
    // The same with a framebuffer-local backend (the S2v test head).
    IOReturn bindLocal(int (*bindFn)(void *, BsxeKmsBind *), void (*unbindFn)(void *, void *head), void *ctx,
                       uint32_t slot, void *memory, uint64_t pitch);
    // "bsxeKmsUnbind"; returns after the last event. A flip still armed then
    // completes here, once (the bridge parks the head and normally sent it).
    void unbind();
    bool bound() const;
    bool online() const;
    bool hardwareCursor() const;   // bound version-7 provider with a cursor operation
    // Serialized by the framebuffer's workloop gate. x/y are in head-buffer pixels, as IOFramebuffer gives them;
    // over a scaled head buffer (#1043) they are converted to the mode's pixels here (cursorScale).
    IOReturn cursor(const BsxeKmsCursor &);
    // #1043: what a cursor in head-buffer pixels is multiplied by to land on the cursor plane while a scaled mode
    // is lit: width / sourceWidth across, height / sourceHeight down (the mode's active size over the buffer's).
    // The primary plane's scaler fits the buffer to the mode, but the cursor plane has no scaler and is placed in
    // the mode's pixels (Linux intel_check_cursor: DRM_PLANE_NO_SCALING, CURPOS from uapi.dst), so its position is
    // converted in cursor() and HardwareCursor resamples its image by the same ratio. False for an unscaled buffer.
    struct CursorScale { uint32_t width, sourceWidth, height, sourceHeight; };
    bool cursorScale(CursorScale &) const;
    uint32_t epoch() const;
    IOReturn latch();           // kConnectionChanged: one snapshot op
    IOItemCount modeCount() const;
    IOReturn modes(IODisplayModeID *) const;
    IOReturn information(IODisplayModeID, IODisplayModeInformation *) const;
    IOReturn pixelInformation(IODisplayModeID, IOPixelInformation *) const;
    IOReturn timing(IODisplayModeID, IOTimingInformation *) const;
    IOReturn currentMode(IODisplayModeID *) const;
    IOReturn startupMode(IODisplayModeID *) const;
    // #595: IOFramebuffer::connectFlags for a listed mode: Valid|Safe, and Default for the startup mode.
    IOReturn connectFlags(IODisplayModeID, IOOptionBits *) const;
    // #529: the listed mode the framebuffer lit right after the bind (WindowServer's stored startup mode) is
    // Default and the startup mode from then on, as the claim's mode is otherwise; kept by its timing until the unbind.
    void setDefaultMode(IODisplayModeID);
    // #969: the latched snapshot's index of a listed ID (twin: its VRR twin; hdr10: an HDR10 twin, #1028); false for
    // an unknown ID.
    bool modeIndex(IODisplayModeID, unsigned &index, bool *twin = nullptr, bool *hdr10 = nullptr) const;
    // A listed or scaled (#1043) mode's head-buffer geometry and the epoch its ID belongs to.
    bool geometry(IODisplayModeID, uint32_t &width, uint32_t &height, uint64_t &pitch, uint32_t &epoch) const;
    bool currentGeometry(uint32_t &width, uint32_t &height, uint64_t &pitch) const;
    bool currentTiming(PanelTiming &) const;
    // planeKept (may be null): true when the bridge changed only the rate and
    // the plane kept the surface it showed (version 3), false after a modeset
    // that put `memory` on the plane.
    // #128 X5b-2: format is memory's; another than 'BGRA' needs version 5 (Unsupported below).
    IOReturn setMode(uint32_t epoch, IODisplayModeID, void *memory, uint64_t pitch, bool *planeKept = nullptr,
                     uint32_t format = kBsxeKmsFormatBGRA);
    // #128 X5b-3: Linux's pipe bpp for a listed mode (or currentAlias) of a version-5 deep head (0: not planned or
    // not deep), as the latched snapshot carries it.
    uint32_t modePipeBpp(IODisplayModeID) const;
    uint32_t version() const { return version_; }   // the contract version the bridge took
    uint32_t staleTaken() const { return staleTaken_; }   // #570: on the gate
    IOReturn disable();
    // Tells the bridge, which cannot see the lid, whether the panel is wanted while it is unlit with its sink
    // connected (version 10 `reclaim`), before the caller raises its connect change. On the framebuffer's work loop;
    // waits for a modeset or hotplug pass on the head, commits nothing.
    // want true: the lid opened on a panel that disable() turned off beside an external monitor. While the panel was
    // off a monitor may have taken every pipe for a mode on joined pipes. true: the bridge holds the head
    // disconnected (its newest snapshot says so; the caller's connect change makes IOFramebuffer latch it) and raises
    // connect itself once that monitor has left its joined mode. false: a pipe is free, the head is lit, or the
    // bridge predates version 10 (the next setMode then fails with kIOReturnIOError while every pipe is taken).
    // want false: the lid closed beside an external monitor. For a lit panel the bridge changes nothing (disable()
    // follows from IOFramebuffer's offline mode set). For a panel the lid closed on before it was lit again, the
    // bridge stops keeping a pipe for it, so the monitor gets its joined mode back; disable() does not tell the
    // bridge that, because the offline set also reaches a panel that is latched disconnected with the lid open.
    // Returns false.
    bool reclaim(bool want);
    // #572: the lid (IOFramebuffer's kIOFBNotifyClamshellChange). While closed a connected head also lists
    // offlineMode with the Apple offline timing, so IOFramebuffer's clamshell connect change finds the mode it
    // sets to turn the built-in panel off (IOFramebuffer.cpp:7790-7832, 7722-7741); online() stays the connector.
    void setClamshell(bool closed);
    bool clamshell() const;
    IOReturn power(bool on);
    IOReturn vblankEnable(bool on);
    // #45 I4: the bridge's backlight op (set=false reads level and max).
    IOReturn backlight(bool set, uint32_t &level, uint32_t &max);
    // Version 2: level, max, enabled and kind as Linux installed them
    // (kIOReturnNotReady: no backlight); Unsupported from a backend without it.
    IOReturn backlightInfo(BsxeKmsBacklight &);
    // Version 2: Linux's atomic check of a listed mode; nothing is committed.
    IOReturn check(uint32_t epoch, IODisplayModeID, BsxeKmsPlan &);
    // Version 4 sends the Intel type-1 EDR SDP through the bridge. The framebuffer first verifies that the EDID it
    // serves declares type 1; this lower ABI only reports bridge availability and whether the lit head took the packet.
    IOReturn sdp(const uint8_t (&packet)[kBsxeKmsSdpBytes]);
    // #604, version 6: before the bind, on: bind version 6 (else 5 first, as before #604).
    void allowGamma(bool on) { gammaAllowed_ = on; }
    // #604, version 6: lut = 3 x kBsxeKmsGammaEntries entries (entries kBsxeKmsGammaEntries) or null (entries 0, off).
    // Unsupported below version 6; BadArgument another count; NotReady unbound; Success: kept (committed within a
    // frame when lit, else with the head's next modeset).
    IOReturn gamma(const uint16_t *lut, uint32_t entries);
    // The last dead reason since the bind or the last successful setMode; 0 live.
    int32_t deadReason() const;
    // Runs fn(ctx) under stateLock_ only while the head is bound and has no pending dead reason, so publishing
    // "bound" cannot overwrite a concurrent onDead callback or outlive unbind (#675).
    void ifLive(void (*fn)(void *ctx), void *ctx) const;
    // BigSurfFlipScanout's request: pin null = the head buffer; gpuAddress ignored.
    // #128 X5b-2: format is pin's (the head buffer's for pin null); another than 'BGRA' needs version 5.
    // #841 VRR9: vrr (may be null) is WindowServer's present request for a version-8 bridge, which acts on it only on
    // the VRR twin; its out fields say what the bridge made of it (vrr 0 otherwise, and from an older bridge).
    IOReturn flip(void *pin, uint32_t width, uint32_t height, uint64_t pitch, void (*done)(void *, uint64_t), void *ctx,
                  uint32_t format = kBsxeKmsFormatBGRA, BsxeKmsFlipVrr *vrr = nullptr);
    bool hasEdid() const;
    IOReturn edidBlock(UInt32 block, UInt8 *data, IOByteCount *length) const;
    // Before bind, requests a legacy type-1 DisplayID block with this cd/m2 ceiling. A native Apple SDP declaration
    // remains byte-for-byte intact. Zero disables injection; the served declaration is available after each latch.
    void setEdrVsdb(uint16_t maxNits) { edrVsdbNits_ = maxNits; }
    uint8_t edrSdpType() const;
    // #838 VRR6, bigsurf-vrr=1, before the bind: on a VRR-capable sink (the latched snapshot's vrr word), the highest
    // rate at each size that is not above the sink's maximum, among the joined and among the one-pipe modes (mode
    // flags, #968), is listed a second time as its ID | idTwin (#843: the XDR's 2560x1440@120 and 5K69 beside the
    // panel's 120 Hz mode; #968: the XDR's joined 5K120).
    // The twin's timing carries verticalBlankingExtension = floor(clock / (htotal x minimum)) - vtotal (CoreDisplay's
    // CalculateRefreshLines) with SDR dynamic range; selecting it asks the bridge for VRR (setMode kBsxeKmsModeVrr),
    // and a fixed mode turns VRR off. The listed fixed modes are unchanged.
    void setVrrOffer(bool on) { vrrOffer_ = on; }
    // The IOFBTimingRange over the offered twins (kBsRangeSupportsVRR, minimum to maximum refresh, SDR 8 bpc, each
    // timing field from the smallest to the largest twin's); false without a twin.
    bool vrrRange(IODisplayTimingRangeV2 &) const;
    // HDR10 on a real head. setHdr10Offer, before the bind: the head lists an HDR10 twin of every mode a
    // version-11 bridge flags kBsxeKmsModeHdr10Capable, and of that mode's VRR twin. The twin's timing is the
    // mode's with dynamicRange HDR10 and colorimetry BT.2020; both carry RGB 4:4:4 and 10 bits per colour, because
    // CoreDisplay's FindIOModeIDForIODynamicRange (25G241) takes as a mode's HDR10 twin the mode whose timing
    // equals it in everything but colorimetry and dynamic range. Setting a twin asks the bridge for HDR10
    // (kBsxeKmsModeHdr10); pixels are then WindowServer's ST 2084 BT.2020 surfaces, scanned out unchanged.
    // The HDR10 twin of a VRR twin is listed with the blanking extension so that lookup finds it from the VRR
    // twin, and is set without kBsxeKmsModeVrr: to WindowServer a mode with HDR10 dynamic range is a fixed-rate
    // mode (setMode). No HDR10 twin carries the Native or Default flag.
    // The offer also changes the identity in the EDID served to macOS when the sink is the Studio Display XDR
    // (XdrAlias.hpp), whatever the bridge flags, so the display is one display to macOS across link changes.
    void setHdr10Offer(bool on) { hdr10Offer_ = on; }
    bool hdr10Aliased() const;    // the latched EDID is served under the alias product ID
    bool hdr10Current() const;    // the current mode was set through an HDR10 twin
    bool twinCurrent() const;     // the current mode was set through a VRR twin
    bool hasCurrentMode() const;  // the latched snapshot is connected and flags a lit current mode
    unsigned hdr10Modes() const;  // HDR10 twins listed (their VRR twins not counted)
    // The IOFBTimingRange of a head with HDR10 twins: over the VRR twins and the HDR10-capable modes, as vrrRange
    // (VRR flag and blanking extension only from the VRR twins), with HDR10 and BT.2020 among the supported dynamic
    // ranges and colorimetries and 10 beside 8 bits per colour, which CoreDisplay's Display::SupportsHDRMode reads
    // (25G241: supportedDynamicRangeModes, byte 0xea). Without an HDR10 twin it is vrrRange.
    bool timingRange(IODisplayTimingRangeV2 &) const;
    // #1043: scaled modes, the Mac mechanism behind the sizes System Settings > Displays offers. A framebuffer
    // that publishes IOFBScalerInfo is sent one detailed timing per size CoreDisplay wants: a listed timing with
    // horizontalScaled x verticalScaled as the size of the buffer to scan out (CoreDisplay IOFBBuildModeList,
    // 25G241, skips a display override's scale-resolutions without that property). CoreDisplay preflights each
    // through validateDetailedTiming, hands the accepted ones over with setDetailedTimings, each carrying the mode
    // ID it chose (0x80000000 and up, IOGraphicsTypesPrivate.h detailedTimingModeID), and from then on uses those
    // IDs like listed ones. Such a mode is the listed timing on a head buffer of the scaled size, which the
    // bridge's plane scaler fits to the panel (version 9 setModeSource).
    //
    // setScalerOffer, before the bind: this head takes scaled modes (the built-in panel only). scalerInfo is then
    // the IOFBScalerInfo to publish once a version-9 bridge is bound (false: none). The limit is 3840x2560, the
    // 1920x1280 HiDPI size: 4/3 of the panel, inside Linux's plane scaler limits for display version 14 and up
    // (skl_scaler.c: MTL_MAX_SRC_W 4096, and a downscale factor below 3 on the pipe's first scaler).
    // CDCLK binds before this limit at the panel's 715.2 MHz dot clock: current Linux's plane rule
    // (refs/linux intel_plane.c hscale_cdclk, which doubles the fractional part of the horizontal downscale for
    // 2 pixels per clock) needs more than the 652.8 MHz maximum (intel_cdclk.c) above 1782 HiDPI points at the
    // panel's aspect. The vendored tree's intel_adjusted_rate lacks that doubling and passes up to 1945 points.
    // The panel override stops at 1760, a size within both rules, but the CDCLK the bridge picks still follows the
    // vendored rule: 556.8 MHz at 1760 where current Linux would run 652.8 MHz (1680 likewise, 487.2 for 556.8).
    static constexpr uint32_t scalerMaxWidth = 3840, scalerMaxHeight = 2560;
    // The scaled modes kept. CoreDisplay (25G241) sends one timing per size per listed base timing: on the panel
    // three bases (60 Hz, 120 Hz and its VRR twin), each with a 1440x960 buffer (half the panel), every size of
    // the display override's scale-resolutions and CoreDisplay's own seven sizes (800x534 to 2048x1366). A five-size
    // override is 3 x 13 = 39 timings. An entry past the limit stays in IOFBDetailedTimings but resolves to
    // nothing, and CoreDisplay leaves its size out of the mode list; scaledTally counts those entries.
    static constexpr unsigned maxScaled = 64;
    void setScalerOffer(bool offered) { scalerOffer_ = offered; }
    bool scalerInfo(IODisplayScalerInformation &) const;
    // IOFramebuffer::validateDetailedTiming and setDetailedTimings, as IONDRVFramebuffer answers them (IOGraphics
    // IONDRVFramebuffer.cpp): the description is an IODetailedTimingInformationV2 or an IOFBDisplayModeDescription,
    // whose info is filled for an accepted timing. Accepted (Success) is a listed timing of the latched snapshot
    // (its twin with the twin's blanking extension) with a scaled size that differs from the active size, fits
    // the limit, keeps the panel's aspect ratio to the line, and asks for no inset or rotation; anything else is
    // Unsupported, which is also what IOFramebuffer answers for every timing without these overrides.
    // setDetailedTimings replaces the kept modes with the array's accepted entries (null: none).
    IOReturn validateDetailedTiming(void *description, IOByteCount size) const;
    IOReturn setDetailedTimings(OSArray *timings);
    // The last setDetailedTimings array: its entry count, the entries kept, and the accepted entries left out
    // because maxScaled were already kept. sent - kept - capped entries were refused. All 0 after an unbind.
    struct ScaledTally { unsigned sent, kept, capped; };
    ScaledTally scaledTally() const;
    // The head buffer is a scaled source.
    bool scaledCurrent() const;
    bool scaledMode(IODisplayModeID) const;   // the ID is a kept scaled mode whose timing is listed
    bool edrVsdbAdded() const;           // the latched EDID carries the added block
    static uint64_t pitchFor(uint32_t width, uint32_t bytesPerPixel = 4) {
        return (uint64_t(width) * bytesPerPixel + 63) & ~63ULL;
    }
    static IOReturn result(int error);
private:
    struct Record { bool armed; void (*done)(void *, uint64_t); void *ctx; KmsHead *owner; };
    IOReturn finishBind(IOReturn, const BsxeKmsBind &);
    template <class Bind> IOReturn bindVersions(Bind bindOnce, BsxeKmsBind &request);
    // under stateLock_, through ids_ and hdrIds_ (*hdr10: the ID is an HDR10 twin's)
    bool indexOf(IODisplayModeID, unsigned &, bool *twin = nullptr, bool *hdr10 = nullptr) const;
    bool hdr10Offered(unsigned index) const;           // under stateLock_ (#1028): the mode lists an HDR10 twin
    static void assign(const BsxeKmsMode *modes, unsigned n, IODisplayModeID *ids, bool hdr10, const IODisplayModeID *reserved);
    bool rangeOver(IODisplayTimingRangeV2 &, bool hdr10) const;   // vrrRange (false) and timingRange (true)
    // #1043. base: the listed ID of the timing (a twin's with idTwin); width x height: the head buffer.
    struct ScaledMode { IODisplayModeID id, base; uint32_t width, height, scalerFlags; };
    // Under stateLock_: indexOf for a listed ID (the buffer is the mode's active size, *scaled null), else the
    // kept scaled mode with that ID whose timing the latched snapshot still lists (*scaled the entry).
    bool resolve(IODisplayModeID, unsigned &index, bool *twin, uint32_t &width, uint32_t &height,
                 const ScaledMode **scaled = nullptr, bool *hdr10 = nullptr) const;
    // Under stateLock_: the detailed timing is one this head takes as a scaled mode; index/twin of its timing.
    bool scaledTiming(const IODetailedTimingInformationV2 &, unsigned &index, bool &twin) const;
    void fillTiming(const BsxeKmsMode &, unsigned index, bool twin, bool hdr10, IOTimingInformation *) const;   // under stateLock_
    bool scalerReady() const { return scalerOffer_ && bound_ && version_ >= 9 && ops_ && ops_->setModeSource; }
    IODisplayModeID idAt(unsigned index, bool twin, bool hdr10 = false) const {   // stateLock_
        return (hdr10 ? hdrIds_[index] : ids_[index]) | (twin ? idTwin : 0);
    }
    bool twinOffered(unsigned index) const;            // under stateLock_ (#838)
    bool twinEligible(unsigned index) const;           // under stateLock_ (#843): Linux can run it variable
    uint32_t extensionOf(unsigned index) const;        // under stateLock_ (#838): 0 none
    unsigned twinCount() const;                        // under stateLock_ (#838)
    bool live() const { return bound_ && cur_.connected && cur_.modeCount; }   // under stateLock_
    bool offlineListed() const { return !live() || clamshell_; }              // under stateLock_
    unsigned defaultIndex() const;                     // under stateLock_
    struct DefaultPin { bool set; uint32_t hActive, vActive, refreshMilliHz; };
    DefaultPin defaultPin_{};                          // #529, under stateLock_
    static void onConnect(void *, uint32_t);
    static void onVblank(void *, uint64_t, uint64_t);
    static void onDead(void *, int32_t);
    static void flipDone(void *, uint64_t);
    void endRecords(uint64_t tick);
    Client client_{};
    IOLock *stateLock_ = nullptr;
    IOSimpleLock *flipLock_ = nullptr;   // the two flip records; taken by done
    IOService *nub_ = nullptr;           // retained while bound through a nub
    void (*unbindLocal_)(void *, void *) = nullptr;
    void *localCtx_ = nullptr;
    const BsxeKmsHeadOps *ops_ = nullptr;
    void *head_ = nullptr;
    bool bound_ = false;
    uint32_t version_ = 0;               // set by the bind
    bool gammaAllowed_ = false;          // #604: allowGamma
    unsigned current_ = kBsxeKmsMaxModes; // index into cur_.modes; none
    uint32_t raised_ = 0;                // last epoch raised as a connect
    int32_t dead_ = 0;                   // stateLock_
    Record records_[2]{};
    BsxeKmsSnapshot cur_{};              // latched (stateLock_)
    IODisplayModeID ids_[kBsxeKmsMaxModes]{};   // #969: the fixed ID of each of cur_'s modes (stateLock_)
    IODisplayModeID hdrIds_[kBsxeKmsMaxModes]{};   // The ID of each mode's HDR10 twin (stateLock_) (#1028)
    BsxeKmsSnapshot next_{};             // scratch for latch, on the gate
    // #570: sameTimingNewer's copy of the latched mode and the bridge's newest snapshot, on the gate
    bool sameTimingNewer(uint32_t epoch, uint32_t index, uint32_t &newer);
    BsxeKmsMode stale_{};
    BsxeKmsSnapshot retry_{};
    uint32_t staleTaken_ = 0;            // #570: requests of the latched epoch the newer epoch took
    uint16_t edrVsdbNits_ = 0;
    bool edrVsdbAdded_ = false;          // stateLock_
    uint8_t edrSdpType_ = 0;             // stateLock_; kConflictingSdpTypes refuses transmission
    bool clamshell_ = false;             // stateLock_ (#572)
    bool vrrOffer_ = false;              // #838: setVrrOffer
    bool twinCurrent_ = false;           // stateLock_ (#838): current_ was set through its twin
    bool hdr10Offer_ = false;            // setHdr10Offer (#1028)
    bool hdr10Current_ = false;          // stateLock_ (#1028): current_ was set through an HDR10 twin
    bool hdr10Aliased_ = false;          // stateLock_ (#1028): cur_.edid carries the alias product ID
    bool scalerOffer_ = false;           // #1043: setScalerOffer
    ScaledMode scaled_[maxScaled]{};     // stateLock_ (#1043): the modes setDetailedTimings kept
    unsigned scaledCount_ = 0;           // stateLock_
    unsigned scaledSent_ = 0, scaledCapped_ = 0;   // stateLock_: scaledTally's sent and capped
    // stateLock_ (#1043): the scaled mode the head buffer was set with (id 0: the buffer has the mode's active
    // size). Kept by value: CoreDisplay may send a new list while the mode is lit, and the buffer stays what it is.
    ScaledMode scaledNow_{};
    // stateLock_ (#1043): the active size of the timing scaledNow_ was set on, for cursorScale. Kept apart from
    // the snapshot because the lit timing stays what it was when a newer snapshot lists other modes.
    uint32_t scaledActiveWidth_ = 0, scaledActiveHeight_ = 0;
};
}
