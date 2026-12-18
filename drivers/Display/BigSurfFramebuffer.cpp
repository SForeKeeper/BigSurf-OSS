// SPDX-License-Identifier: MIT
#include "BigSurfFramebuffer.hpp"
#include "BigSurfHeadFramebuffer.hpp"
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <ScanoutCopy.hpp>
#include <ScanoutFlip.hpp>
#include "KmsFlip.hpp"
#include <nvrm_vram_abi.h>
#include <pexpert/pexpert.h>

using namespace BigSurfDisplay;
OSDefineMetaClassAndStructors(BigSurfIntelFramebuffer, IOFramebuffer);
// Exact 25G241 RELEASE_X86_64 dSYM, UUID 74AA6483-8AB4-3A94-8143-5E306C16D7DA.
// These assertions intentionally prevent accidentally building against old layouts.
static_assert(sizeof(IOGraphicsDevice) == 0x88, "25G241 IOGraphicsDevice ABI");
static_assert(sizeof(IOFramebuffer) == 0x1d0, "25G241 IOFramebuffer ABI");
static_assert(sizeof(PE_Video) == 0x90, "25G241 console accessor ABI");

namespace {
// BigSurfDisplayEarly (org.bigsurf.DisplayEarly) is matched by its registry and
// metaclass names: this bundle has no link dependency on the early one.
constexpr char earlyClass[] = "BigSurfDisplayEarly";
// drm_vblank.c: DRM_TIMESTAMP_MAXRETRIES, drm_timestamp_precision (20 us).
constexpr unsigned maxRanges = 16;
const UInt8 barRegisters[] = {kIOPCIConfigBaseAddress0, kIOPCIConfigBaseAddress1, kIOPCIConfigBaseAddress2,
                              kIOPCIConfigBaseAddress3, kIOPCIConfigBaseAddress4, kIOPCIConfigBaseAddress5};
bool isEarly(const char *name) { return name && !strncmp(name, earlyClass, sizeof(earlyClass)); }
int bootArg(const char *name) {
    int value = 0;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : 0;
}
Range extent(IOMemoryDescriptor *memory) {
    if (!memory) return {};
    IOByteCount run = 0;
    return {memory->getPhysicalSegment(0, &run, kIOMemoryMapperNone), memory->getLength()};
}
// Holds the copied early properties until the rule has read their strings.
struct EarlyProperties {
    OSObject *objects[11] = {};
    ~EarlyProperties() { for (auto object : objects) if (object) object->release(); }
};
const char *copyString(IORegistryEntry *entry, const char *key, OSObject *&holder) {
    holder = entry->copyProperty(key);
    auto string = OSDynamicCast(OSString, holder);
    return string ? string->getCStringNoCopy() : nullptr;
}
bool copyNumber(IORegistryEntry *entry, const char *key, OSObject *&holder, uint64_t &value) {
    holder = entry->copyProperty(key);
    auto number = OSDynamicCast(OSNumber, holder);
    if (number) value = number->unsigned64BitValue();
    return number != nullptr;
}
}

IOService *BigSurfIntelFramebuffer::probe(IOService *provider, SInt32 *score) {
    // #44 adopt token, and DisplayEarly's redirect armed in the same boot.
    if (bootArg("bigsurf-display") != 2 || bootArg("bigsurf-ram") != 3) return nullptr;
    if (!OSDynamicCast(IOPCIDevice, provider)) return nullptr;
    return super::probe(provider, score);
}
unsigned BigSurfIntelFramebuffer::otherFramebuffers(const IOService *self) {
    IORegistryIterator *iterator = IORegistryIterator::iterateOver(IORegistryEntry::getRegistryRoot(),
                                                                   gIOServicePlane, kIORegistryIterateRecursively);
    if (!iterator) return 1; // failure to prove exclusivity is not ownership
    unsigned found = 0;
    while (IORegistryEntry *entry = iterator->getNextObject())
        if (entry != self && OSDynamicCast(IOFramebuffer, entry) && !OSDynamicCast(BigSurfHeadFramebuffer, entry)) ++found;
    iterator->release();
    return found;
}
// Gathers the adopt rule's facts (registry and descriptor reads only: no PCI
// open, config cycle or MMIO) and, on success, retains the nub's range.
Adoption BigSurfIntelFramebuffer::adopt(IOPCIDevice *pci) {
    AdoptInput in{};
    in.framebuffers = otherFramebuffers(this);
    IORegistryEntry *early = nullptr;
    if (IORegistryIterator *children = IORegistryIterator::iterateOver(pci, gIOServicePlane)) {
        while (IORegistryEntry *entry = children->getNextObject()) {
            const OSMetaClass *meta = entry->getMetaClass();
            if (!meta || !isEarly(entry->getName()) || !isEarly(meta->getClassName())) continue;
            if (!in.early.services++) { early = entry; early->retain(); }
        }
        children->release();
    }
    EarlyProperties held;
    if (early) {
        in.early.state = copyString(early, "BigSurfRamScanout", held.objects[0]);
        in.early.step = copyString(early, "BigSurfRamScanoutStep", held.objects[1]);
        in.early.havePhysical = copyNumber(early, "BigSurfRamScanoutPhysical", held.objects[2], in.early.physical);
        in.early.haveBytes = copyNumber(early, "BigSurfRamScanoutBytes", held.objects[3], in.early.bytes);
        in.early.haveIndex = copyNumber(early, "BigSurfRamScanoutDeviceMemoryIndex", held.objects[4],
                                        in.early.index);
        // The inherited panel timing lets the timer fallback report the firmware mode.
        held.objects[5] = early->copyProperty("BigSurfPanelTiming");
        if (auto list = OSDynamicCast(OSArray, held.objects[5])) {
            PanelTiming timing{};
            bool numbers = list->getCount() == PanelTimingFields;
            for (unsigned i = 0; numbers && i < PanelTimingFields; ++i) {
                auto n = OSDynamicCast(OSNumber, list->getObject(i));
                numbers = n != nullptr;
                if (n) timing.field[i] = n->unsigned64BitValue();
            }
            if (numbers && panelTimingValid(timing)) { panel_ = timing; panelKnown_ = true; }
        }
    }
    PE_Video video{};
    IOPlatformExpert *platform = getPlatform();
    in.haveConsole = platform && platform->getConsoleInfo(&video) == kIOReturnSuccess;
    in.console = {video.v_baseAddr, video.v_rowBytes, video.v_width, video.v_height,
                  video.v_depth, video.v_display, video.v_offset, video.v_length, video.v_rotate};
    in.bar0 = extent(pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0));
    in.bar2 = extent(pci->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2));
    NubRange ranges[maxRanges]{};
    IODeviceMemory *objects[maxRanges]{};
    const unsigned count = pci->getDeviceMemoryCount();
    if (count <= maxRanges) {
        for (unsigned i = 0; i < count; ++i) {
            objects[i] = pci->getDeviceMemoryWithIndex(i);
            const Range r = extent(objects[i]);
            ranges[i].physical = r.base; ranges[i].length = r.length;
            for (UInt8 reg : barRegisters)
                if (objects[i] && pci->getDeviceMemoryWithRegister(reg) == objects[i]) ranges[i].bar = true;
        }
        in.ranges = ranges; in.rangeCount = count;
    }
    const Adoption adoption = adoptEarlyScanout(in);
    if (adoption.refusal == AdoptRefusal::None) {
        aperture_ = objects[adoption.rangeIndex];
        if (aperture_) aperture_->retain();
    }
    if (early) early->release();
    return adoption;
}
bool BigSurfIntelFramebuffer::start(IOService *provider) {
    // Protected declarations in the pinned SDK, checked against exact release DWARF.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    static_assert(__builtin_offsetof(BigSurfIntelFramebuffer, fFrameBuffer) == 0x140, "25G241 fFrameBuffer ABI");
    static_assert(__builtin_offsetof(BigSurfIntelFramebuffer, fVramMap) == 0x158, "25G241 fVramMap ABI");
    static_assert(__builtin_offsetof(BigSurfIntelFramebuffer, fVramMapOffset) == 0x160, "25G241 fVramMapOffset ABI");
#pragma clang diagnostic pop
    auto pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || ready_ || aperture_) return false;
    // Every fact is read before super::start publishes IOFramebuffer machinery.
    const Adoption adoption = adopt(pci);
    const char *verdict = adoption.refusal != AdoptRefusal::None ? adoptRefusalName(adoption.refusal) :
                          aperture_ ? adoptRefusalName(AdoptRefusal::None) : "refused-range-missing";
    // On GFX0: a refused start detaches this object, and its properties with it.
    provider->setProperty("BigSurfFramebufferAdopt", verdict);
    if (!aperture_) {
        IOLog("BigSurfFramebuffer: %s; IONDRV keeps GFX0\n", verdict);
        return false;
    }
    scanout_ = adoption.scanout;
    ready_ = true;
    setProperty("BigSurfFramebufferModes", uint64_t(1), 32);
    setProperty("BigSurfFramebufferCurrentMode", uint64_t(1), 32);
    setProperty("BigSurfDisplayCapability", "adopted-early-ram");
    setProperty("BigSurfFramebufferAperture", adoption.aperture.base, 64);
    setProperty("BigSurfFramebufferApertureBytes", adoption.aperture.length, 64);
    setProperty("BigSurfFramebufferRangeIndex", uint64_t(adoption.rangeIndex), 32);
    setProperty("IOFBMemorySize", adoption.aperture.length, 64);
    setProperty("IOFBDependentIndex", uint64_t(0), 32);
    // Without DisplayEarly's timing the refresh is unknown; never report a fabricated 60 Hz.
    if (!panelKnown_) setProperty("IOFB0Hz", true);
    panelEdid_ = bootArg("bigsurf-edid") == 2;
    kms_.setVrrOffer(bootArg("bigsurf-vrr") == 1);   // #838 VRR6
    kms_.setScalerOffer(true);   // #1043: the built-in panel takes scaled modes; an external head does not
    // #128 X5b/X6b: the AGDC lists 'l10r' for the panel only under bigsurf-edr-l10r bit 0 (ScanoutFormat.hpp).
    edrL10r_ = BigSurfDisplay::edrL10rSlot(bootArg("bigsurf-edr-l10r"), 0);
    setProperty(bsaccel::kScanoutL10rKey, edrL10r_);
    // #604: IOFramebuffer::open reads the gamma format before the first table (GammaTable.hpp).
    gamma_ = BigSurfDisplay::gammaEnabled(bootArg(bsaccel::kGammaBootArg));
    kms_.allowGamma(gamma_);
    if (gamma_) {
        setProperty(kIOFBGammaWidthKey, uint64_t(BigSurfDisplay::kGammaWidth), 32);
        setProperty(kIOFBGammaCountKey, uint64_t(kBsxeKmsGammaEntries), 32);
        setProperty("BigSurfPostGamma", true);
    }
    kms_.init({this, &BigSurfIntelFramebuffer::kmsConnect, &BigSurfIntelFramebuffer::kmsVBL,
               &BigSurfIntelFramebuffer::kmsDead, &BigSurfIntelFramebuffer::kmsBound});
    openCopyEndpoint();
    openVBL();
    startBootHold();
    publishBacklightNub();
    if (!super::start(provider)) {
        dropBacklightNub();
        stopVBL();
        stopBootHold();
        closeCopyEndpoint();
        setProperty("BigSurfBootHold", "start-failed");
        releaseResources();
        provider->setProperty("BigSurfFramebufferAdopt", "refused-superclass-start");
        IOLog("BigSurfFramebuffer: refused-superclass-start; IONDRV keeps GFX0\n");
        return false;
    }
    // #572: IOFramebuffer tells every framebuffer the lid state before its clamshell connect change
    // (IOFramebuffer.cpp:7013-7027, then 9488-9590); the KMS head lists the offline mode while it is closed.
    clamshellLock_ = IOLockAlloc();
    headsLock_ = IOLockAlloc();
    clamshellNotifier_ = addFramebufferNotification(&BigSurfIntelFramebuffer::clamshellChanged, this, nullptr);
    createHeads(pci);
    registerService();
    return true;
}
// #107 S2 B2: slots 1..N-1 are siblings on GFX0, with one IOFBDependentID
// (GFX0's registry ID) and IOFBDependentIndex = slot (nvrm-fb.cpp:1046-1047).
// Indices stay dense: the first head that fails to start ends the list.
// The default is a head for every bridge slot
// (eDP-1 and DP-1..3, bsxe_kms_map_slots), each bound to its own connector as
// Linux's connectors are: a sink on any Type-C port, or a Thunderbolt tunnel
// from any DP IN adapter, reaches macOS. A head without a sink is offline (one
// offline mode, kConnectionCheckEnable 0) and holds no CRTC. bigsurf-heads=1..4
// overrides the count for debugging. N = 1 sets no IOFBDependentID.
void BigSurfIntelFramebuffer::createHeads(IOPCIDevice *pci) {
    const int arg = bootArg("bigsurf-heads");
    const int wanted = arg > 0 ? arg : int(kBsxeKmsSlots);
    if (wanted < 2) return;
    const unsigned heads = unsigned(wanted) < kBsxeKmsSlots ? unsigned(wanted) : kBsxeKmsSlots;
    const uint64_t dependent = pci->getRegistryEntryID();
    setProperty("IOFBDependentID", dependent, 64);
    unsigned started = 1;
    for (unsigned slot = 1; slot < heads; ++slot) {
        BigSurfHeadFramebuffer *head = OSTypeAlloc(BigSurfHeadFramebuffer);
        if (head && !head->init()) { head->release(); head = nullptr; }
        if (!head) break;
        head->configure(slot, dependent, this);
        if (!head->attach(pci)) { head->release(); break; }
        if (!head->start(pci)) { head->detach(pci); head->release(); break; }
        if (headsLock_) IOLockLock(headsLock_);
        heads_[slot - 1] = head;
        if (headsLock_) IOLockUnlock(headsLock_);
        ++started;
    }
    setProperty("BigSurfHeads", uint64_t(started), 32);
}
void BigSurfIntelFramebuffer::stopHeads() {
    BigSurfHeadFramebuffer *local[kBsxeKmsSlots - 1]{};
    if (headsLock_) IOLockLock(headsLock_);
    for (unsigned i = 0; i < kBsxeKmsSlots - 1; ++i) { local[i] = heads_[i]; heads_[i] = nullptr; }
    if (headsLock_) IOLockUnlock(headsLock_);
    for (auto *head : local) {
        if (!head) continue;
        head->detachOwner();
        head->terminate(0);
        head->release();
    }
}
void BigSurfIntelFramebuffer::releaseResources() {
    // The RAM, its memory service and the display leases are DisplayEarly's.
    if (!copyLoop_) ready_ = false;
    if (aperture_) { aperture_->release(); aperture_ = nullptr; }
    dropL10r();
    dropScaled();
}
void BigSurfIntelFramebuffer::startBootHold() {
    if (bootArg("bigsurf-accel-boot") != 1 || bootArg("bigsurfxe") != 1) return;
    if (!copyLoop_) { setProperty("BigSurfBootHold", "resource-failure"); return; }
    bootHoldTimer_ = IOTimerEventSource::timerEventSource(this, &BigSurfIntelFramebuffer::bootHoldExpired);
    if (!bootHoldTimer_) { setProperty("BigSurfBootHold", "resource-failure"); return; }
    if (copyLoop_->addEventSource(bootHoldTimer_) != kIOReturnSuccess) {
        bootHoldTimer_->release(); bootHoldTimer_ = nullptr;
        setProperty("BigSurfBootHold", "resource-failure"); return;
    }
    IOTimerEventSource *unused = nullptr;
    copyLoop_->runAction(&BigSurfIntelFramebuffer::bootHoldAction, this,
                         reinterpret_cast<void *>(uintptr_t(1)), &unused);
}
IOReturn BigSurfIntelFramebuffer::bootHoldAction(OSObject *owner, void *reason, void *outTimer, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    auto timer = static_cast<IOTimerEventSource **>(outTimer);
    *timer = nullptr;
    if (reason) {
        self->bootHeld_ = true;
        self->bootStarted_ = mach_absolute_time();
        uint64_t interval = 0;
        clock_interval_to_absolutetime_interval(15000, 1000000, &interval);
        self->bootOutcome_ = {BigSurfBoot::version, sizeof(BigSurfBoot::Outcome),
                              self->bootStarted_ + interval, uint32_t(BigSurfBoot::State::Pending)};
        self->setProperty("BigSurfBootHoldStarted", self->bootStarted_, 64);
        self->setProperty("BigSurfBootHoldDeadline", self->bootOutcome_.deadline, 64);
        self->setProperty("BigSurfBootHold", "holding");
        self->adjustBusy(1);
        self->bootHoldTimer_->setTimeoutMS(15000);
        return kIOReturnSuccess;
    }
    *timer = self->bootHoldTimer_;
    self->bootHoldTimer_ = nullptr;
    if (*timer) (*timer)->cancelTimeout();
    const bool held = self->bootHeld_;
    if (held) {
        self->bootHeld_ = false;
        self->setProperty("BigSurfBootHold", "stopped");
    }
    if (self->bootOutcome_.version) {
        if (!BigSurfBoot::decide(&self->bootOutcome_, BigSurfBoot::State::Pending, BigSurfBoot::State::Stopped))
            BigSurfBoot::decide(&self->bootOutcome_, BigSurfBoot::State::Ready, BigSurfBoot::State::Stopped);
        self->messageClients(BigSurfBoot::changedMessage);
    }
    if (held) self->adjustBusy(-1);
    return kIOReturnSuccess;
}
void BigSurfIntelFramebuffer::bootHoldExpired(OSObject *owner, IOTimerEventSource *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    self->retain(); // a synchronous busy notifier may stop and detach this framebuffer
    if (self->bootHeld_) {
        BigSurfBoot::decide(&self->bootOutcome_, BigSurfBoot::State::Pending, BigSurfBoot::State::Fallback);
        self->setProperty("BigSurfBootHoldDecision", mach_absolute_time(), 64);
        self->bootHeld_ = false;
        self->setProperty("BigSurfBootHold", "timeout");
        self->messageClients(BigSurfBoot::changedMessage);
        self->adjustBusy(-1);
    }
    self->release();
}
IOReturn BigSurfIntelFramebuffer::bootFinishAction(OSObject *owner, void *failed, void *, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    if (!self->bootHeld_) return kIOReturnNotReady;
    const uint64_t now = mach_absolute_time();
    const bool fallback = failed || now >= self->bootOutcome_.deadline;
    if (!BigSurfBoot::decide(&self->bootOutcome_, BigSurfBoot::State::Pending,
                             fallback ? BigSurfBoot::State::Fallback : BigSurfBoot::State::Ready) &&
        !(fallback && (BigSurfBoot::load(&self->bootOutcome_) == BigSurfBoot::State::Fallback ||
                       BigSurfBoot::load(&self->bootOutcome_) == BigSurfBoot::State::Stopped)))
        return kIOReturnNotReady;
    self->retain();
    self->bootHeld_ = false;
    self->bootHoldTimer_->cancelTimeout();
    self->setProperty("BigSurfBootHoldDecision", now, 64);
    self->setProperty("BigSurfBootHold", fallback ? "fallback" : "ready");
    self->messageClients(BigSurfBoot::changedMessage);
    self->adjustBusy(-1);
    self->release();
    return fallback ? kIOReturnNotReady : kIOReturnSuccess;
}
void BigSurfIntelFramebuffer::stopBootHold() {
    if (!copyLoop_) return;
    IOTimerEventSource *timer = nullptr;
    copyLoop_->runAction(&BigSurfIntelFramebuffer::bootHoldAction, this, nullptr, &timer);
    if (timer) { copyLoop_->removeEventSource(timer); timer->release(); }
}
IOReturn BigSurfIntelFramebuffer::clamshellChanged(OSObject *target, void *, IOFramebuffer *, IOIndex event, void *info) {
    if (event != kIOFBNotifyClamshellChange) return kIOReturnSuccess;
    auto self = static_cast<BigSurfIntelFramebuffer *>(target);
    self->clamshellUpdate(info == kOSBooleanTrue ? 1u : 2u);
    return kIOReturnSuccess;
}
// Called by a sibling BigSurfHeadFramebuffer outside its gate when its online() state flips (bind, unbind, stop, or
// latch). IOFramebuffer::asyncWork (IOFramebuffer.cpp:1697-1700, 25G241) processes framebuffers in slot order, so
// slot 0 runs before slots 1..3 latch a hotplug snapshot. clamshellLock_ serializes lid and external state without
// blocking copyLoop_ when no reclaim transition occurs, and kmsAction case 4 reads the latest lidOffline_ under
// clamshellLock_ so out-of-order entry into copyLoop_ never delivers a stale reclaim (#626).
void BigSurfIntelFramebuffer::externalOnlineChanged() { clamshellUpdate(0); }
void BigSurfIntelFramebuffer::clamshellUpdate(uintptr_t op) {
    const uint32_t externals = externalsOnline();
    if (clamshellLock_) IOLockLock(clamshellLock_);
    if (op == 1) kms_.setClamshell(true);
    else if (op == 2) kms_.setClamshell(false);
    const bool closed = kms_.clamshell();
    const bool before = lidOffline_, after = closed && externals > 0;
    lidOffline_ = after;
    char line[48];
    snprintf(line, sizeof(line), "%s externals %u", closed ? "closed" : "open", unsigned(externals));
    setProperty("BigSurfKmsLid", line);
    if (clamshellLock_) IOLockUnlock(clamshellLock_);
    if (before == after) return;
    if (copyLoop_)
        copyLoop_->runAction(&BigSurfIntelFramebuffer::kmsAction, this, reinterpret_cast<void *>(uintptr_t(4)), nullptr);
    else {
        lastReclaimedOffline_ = after;
        kms_.reclaim(!after);
    }
    if (kms_.online()) kmsConnect(this);
}
uint32_t BigSurfIntelFramebuffer::externalsOnline() {
    BigSurfHeadFramebuffer *local[kBsxeKmsSlots - 1]{};
    if (headsLock_) IOLockLock(headsLock_);
    for (unsigned i = 0; i < kBsxeKmsSlots - 1; ++i) {
        local[i] = heads_[i];
        if (local[i]) local[i]->retain();
    }
    if (headsLock_) IOLockUnlock(headsLock_);
    uint32_t count = 0;
    for (BigSurfHeadFramebuffer *head : local) {
        if (!head) continue;
        uintptr_t enabled = 0;
        if (head->getAttributeForConnection(0, kConnectionCheckEnable, &enabled) == kIOReturnSuccess && enabled) ++count;
        head->release();
    }
    return count;
}
bool BigSurfIntelFramebuffer::lidOffline() { return kms_.clamshell() && externalsOnline() > 0; }
void BigSurfIntelFramebuffer::stop(IOService *provider) {
    if (clamshellNotifier_) { clamshellNotifier_->remove(); clamshellNotifier_ = nullptr; }
    dropBacklightNub();
    stopHeads(); stopVBL(); stopBootHold(); stopBacklightSave(); closeCopyEndpoint(); super::stop(provider); releaseResources();
}
void BigSurfIntelFramebuffer::free() {
    stopVBL();
    stopBootHold();
    stopBacklightSave();
    closeCopyEndpoint();
    releaseResources();
    if (copyLoop_) { copyLoop_->release(); copyLoop_ = nullptr; }
    if (vblLoop_) { vblLoop_->release(); vblLoop_ = nullptr; }
    if (vblLock_) { IORecursiveLockFree(vblLock_); vblLock_ = nullptr; }
    stopHeads();
    if (headsLock_) { IOLockFree(headsLock_); headsLock_ = nullptr; }
    if (clamshellLock_) { IOLockFree(clamshellLock_); clamshellLock_ = nullptr; }
    detachBacklight();
    kms_.free();
    super::free();
}
// The adopted descriptor is the DisplayEarly RAM range, not a BAR mapping.
void BigSurfIntelFramebuffer::openCopyEndpoint() {
    copyLoop_ = IOWorkLoop::workLoop();
    if (!copyLoop_) return;
    IOMemoryMap *map = aperture_->map(kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!map) return;
    copyMap_ = map;
    setProperty("BigSurfCopyReady", kOSBooleanTrue);
}
// D4b: the vblank lock, and the timer on its own loop (a copy no longer
// delays a tick). Period: the panel's frame when DisplayEarly published it.
void BigSurfIntelFramebuffer::openVBL() {
    const uint64_t frameNs = panelKnown_ ? panelFrameNs(panel_) : 0;
    clock_interval_to_absolutetime_interval(uint32_t(frameNs ? frameNs : 16666667), 1, &vblPeriod_);
    vblLock_ = IORecursiveLockAlloc();
    vblLoop_ = vblLock_ ? IOWorkLoop::workLoop() : nullptr;
    if (!vblLoop_) return;
    IORecursiveLockLock(vblLock_); publishVBLLocked(); IORecursiveLockUnlock(vblLock_);
}
// The timer, created on first use (a registration or a flip), kept until stop.
bool BigSurfIntelFramebuffer::vblTimerLocked() {
    if (vblTimer_) return true;
    if (!vblLoop_) return false;
    auto timer = IOTimerEventSource::timerEventSource(this, &BigSurfIntelFramebuffer::vblTick);
    if (!timer) return false;
    if (vblLoop_->addEventSource(timer) != kIOReturnSuccess) { timer->release(); return false; }
    vblTimer_ = timer;
    return true;
}
IOReturn BigSurfIntelFramebuffer::closeCopyAction(OSObject *owner, void *, void *, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    self->removeProperty("BigSurfCopyReady");
    self->ready_ = false;
    if (self->copyMap_) { self->copyMap_->release(); self->copyMap_ = nullptr; }
    return kIOReturnSuccess;
}
void BigSurfIntelFramebuffer::closeCopyEndpoint() {
    if (copyLoop_) copyLoop_->runAction(&BigSurfIntelFramebuffer::closeCopyAction, this);
}
IOReturn BigSurfIntelFramebuffer::copyAction(OSObject *owner, void *arg, void *which, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    if (!self->copyMap_) return kIOReturnNotReady;
    uint32_t width = self->scanout_.width;
    uint32_t height = self->scanout_.height;
    uint64_t pitch = self->scanout_.rowBytes;
    // KMS: the RAM block holds the current KMS mode at its pitch.
    if (self->kms_.bound() && !self->kms_.currentGeometry(width, height, pitch)) return kIOReturnNotReady;
    // #1043: under a scaled mode the frame lives in scaled_, which has the current geometry; else in the RAM block.
    void *base = reinterpret_cast<void *>(self->copyMap_->getVirtualAddress());
    uint64_t length = self->copyMap_->getLength();
    if (self->scaled_ && self->kms_.scaledCurrent()) {
        if (width != self->scaledWidth_ || height != self->scaledHeight_ || pitch != self->scaledPitch_) return kIOReturnNotReady;
        base = self->scaled_->getBytesNoCopy(); length = self->scaled_->getLength();
    }
    if (which) {
        self->publishCursor();   // no registry allocation on pointer-only motion
        auto request = static_cast<NVRMVramRequest *>(arg);
        request->actualSize = length;
        request->kva = base;
        request->width = uint32_t(width); request->height = uint32_t(height); request->pitch = uint32_t(pitch);
        return kIOReturnSuccess;
    }
    auto request = static_cast<bsaccel::CopyRequest *>(arg);
    uint32_t format = bsaccel::kBGRA;
    // #128 X5b/X6b: into the buffer the plane shows in its format, or a switch of the head buffer's format.
    if (self->edrL10r_ && self->kms_.bound()) {
        using BigSurfDisplay::CopyRoute;
        const CopyRoute route = BigSurfDisplay::copyRoute(request->format, self->headFormat_, self->kms_.version() >= 5);
        if (route == CopyRoute::Refuse) return kIOReturnUnsupported;
        // #1043: a scaled mode's head buffer is 'BGRA' only; a copy in another format is refused (a dropped frame)
        if (route == CopyRoute::Switch && self->kms_.scaledCurrent()) return kIOReturnUnsupported;
        if (route == CopyRoute::Switch) return self->copySwitch(*request, width, height, pitch);
        format = self->headFormat_;
        if (format == bsaccel::kL10R) { base = self->l10r_->getBytesNoCopy(); length = self->l10r_->getLength(); }
    } else if (request->format != bsaccel::kBGRA) return kIOReturnUnsupported;
    bsaccel::CopyDestination dst{base, length, width, height, pitch, format};
    if (!bsaccel::copyScanout(*request, dst)) return kIOReturnBadArgument;
    return kIOReturnSuccess;
}
// #128 X5b/X6b, on copyLoop_ (ScanoutFormat.hpp CopyRoute::Switch): the copy goes into the other buffer (the RAM block
// for 'BGRA', l10r_ for 'l10r'), which is off the plane, and one blocking setMode of the current mode puts it on the
// plane in the copy's format: Linux commits a plane update (same mode and connector), so the plane shows the old
// frame in the old format until that commit latches and the new frame in the new format after it. A refused commit
// leaves the head as it was and the copy refused (a dropped frame).
IOReturn BigSurfIntelFramebuffer::copySwitch(const bsaccel::CopyRequest &request, uint32_t width, uint32_t height,
                                             uint64_t pitch) {
    IODisplayModeID mode = 0;
    uint32_t w = 0, h = 0, epoch = 0; uint64_t p = 0;
    if (kms_.currentMode(&mode) != kIOReturnSuccess || mode == KmsHead::offlineMode || !kms_.geometry(mode, w, h, p, epoch) ||
        w != width || h != height || p != pitch)
        return kIOReturnNotReady;
    void *memory = aperture_;
    void *base = reinterpret_cast<void *>(copyMap_->getVirtualAddress());
    uint64_t length = copyMap_->getLength();
    if (request.format == bsaccel::kL10R) {
        const uint64_t bytes = (pitch * height + 4095) & ~4095ULL;
        if (l10r_ && l10r_->getLength() < bytes) { l10r_->release(); l10r_ = nullptr; }
        if (!l10r_ && !(l10r_ = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, bytes, 4096))) return kIOReturnNoMemory;
        memory = l10r_; base = l10r_->getBytesNoCopy(); length = l10r_->getLength();
        l10rWidth_ = width; l10rHeight_ = height; l10rPitch_ = pitch;   // the frame it holds
    }
    bsaccel::CopyDestination dst{base, length, width, height, pitch, request.format};
    if (!bsaccel::copyScanout(request, dst)) return kIOReturnBadArgument;
    bool kept = false;
    const IOReturn result = kms_.setMode(epoch, mode, memory, pitch, &kept, request.format);
    if (result != kIOReturnSuccess) { ++switchFailures_; publishHeadFormat(); return result; }
    headFormat_ = request.format; ++formatSwitches_;
    publishHeadFormat();
    return kIOReturnSuccess;
}
// "BigSurfHeadFormat" (bigsurf-edr-l10r bit 0): the head buffer's format, its format switches and refused switches.
// #604: arg a GammaRequest (which null) or GammaArgs (which non-null), on copyLoop_ like every other bridge call.
IOReturn BigSurfIntelFramebuffer::cursorAction(OSObject *owner, void *arg, void *state, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    if (!state) {
        const IOReturn result = self->cursor_.setImage(*self, self->kms_, arg);
        self->publishCursor();
        return result;
    }
    const auto *position = static_cast<const BigSurfDisplay::CursorPosition *>(arg);
    const bool wasVisible = self->cursor_.visible;
    const IOReturn result = self->cursor_.setState(self->kms_, position->x, position->y, position->visible);
    if (wasVisible != self->cursor_.visible || result != kIOReturnSuccess) self->publishCursor();
    return result;
}
IOReturn BigSurfIntelFramebuffer::setCursorImage(void *image) {
    return copyLoop_ ? copyLoop_->runAction(&BigSurfIntelFramebuffer::cursorAction, this, image)
                     : kIOReturnUnsupported;
}
IOReturn BigSurfIntelFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    BigSurfDisplay::CursorPosition position{x, y, visible};
    return copyLoop_ ? copyLoop_->runAction(&BigSurfIntelFramebuffer::cursorAction, this, &position, this)
                     : kIOReturnUnsupported;
}
IOReturn BigSurfIntelFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
    if (attribute == kIOHardwareCursorAttribute && value) {
        *value = kms_.hardwareCursor() ? 1 : 0;
        return kIOReturnSuccess;
    }
    return super::getAttribute(attribute, value);
}
void BigSurfIntelFramebuffer::publishCursor() {
    char text[256]; cursor_.text(text, sizeof(text)); setProperty("BigSurfCursor", text);
}

IOReturn BigSurfIntelFramebuffer::gammaAction(OSObject *owner, void *arg, void *which, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    IOReturn result;
    if (which) {
        auto args = static_cast<const BigSurfDisplay::GammaArgs *>(arg);
        result = BigSurfDisplay::setGammaTable(self->kms_, self->gammaState_, args->channels, args->count, args->width,
                                               args->data);
    } else {
        result = BigSurfDisplay::setGammaRequest(self->kms_, self->gammaState_,
                                                 static_cast<const bsaccel::GammaRequest *>(arg));
    }
    self->publishGamma();
    return result;
}
IOReturn BigSurfIntelFramebuffer::setGammaTable(UInt32 channels, UInt32 count, UInt32 width, void *data) {
    if (!gamma_) return super::setGammaTable(channels, count, width, data);   // as without the switch
    return setGammaTable(channels, count, width, data, true);
}
IOReturn BigSurfIntelFramebuffer::setGammaTable(UInt32 channels, UInt32 count, UInt32 width, void *data, bool sync) {
    if (!gamma_) return super::setGammaTable(channels, count, width, data, sync);
    if (!copyLoop_) return kIOReturnNotReady;
    BigSurfDisplay::GammaArgs args{channels, count, width, data};
    return copyLoop_->runAction(&BigSurfIntelFramebuffer::gammaAction, this, &args, this);
}
void BigSurfIntelFramebuffer::publishGamma() {
    char text[192];
    BigSurfDisplay::gammaText(gammaState_, text, sizeof(text));
    setProperty("BigSurfGamma", text);
}
void BigSurfIntelFramebuffer::publishHeadFormat() {
    char text[64];
    const uint32_t f = headFormat_;
    snprintf(text, sizeof text, "format=%c%c%c%c switches=%u failed=%u", char(f >> 24), char(f >> 16), char(f >> 8),
             char(f), unsigned(formatSwitches_), unsigned(switchFailures_));
    setProperty("BigSurfHeadFormat", text);
}
IOReturn BigSurfIntelFramebuffer::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo(BigSurfBoot::getOutcome)) {
        if (!p1) return kIOReturnBadArgument;
        *static_cast<BigSurfBoot::Outcome **>(p1) = bootOutcome_.version ? &bootOutcome_ : nullptr;
        return bootOutcome_.version ? kIOReturnSuccess : kIOReturnNotReady;
    }
    if (name && (name->isEqualTo(BigSurfBoot::finishOutcome) || name->isEqualTo(BigSurfBoot::failOutcome))) {
        if (!copyLoop_) return kIOReturnNotReady;
        return copyLoop_->runAction(&BigSurfIntelFramebuffer::bootFinishAction, this,
                                    name->isEqualTo(BigSurfBoot::failOutcome) ? this : nullptr);
    }
    if (name && name->isEqualTo(bsaccel::kFlipSelector)) return flipScanout(p1, p2);
    if (name && name->isEqualTo(bsaccel::kBindGpuSelector)) return bindGpu(static_cast<IOService *>(p1));
    if (name && name->isEqualTo(bsaccel::kGammaSelector)) {   // #604: BigSurfDisplayPipe's post-gamma table
        if (!gamma_) return kIOReturnUnsupported;
        if (!BigSurfDisplay::gammaRequestOk(static_cast<const bsaccel::GammaRequest *>(p1))) return kIOReturnBadArgument;
        if (!copyLoop_) return kIOReturnNotReady;
        return copyLoop_->runAction(&BigSurfIntelFramebuffer::gammaAction, this, p1);
    }
    const bool info = name && name->isEqualTo(NVRM_VRAM_FN_SCANOUT);
    const bool copy = name && name->isEqualTo(bsaccel::kCopySelector);
    if (name && (name->isEqualTo(NVRM_VRAM_FN_ALLOC) || name->isEqualTo(NVRM_VRAM_FN_FREE))) return kIOReturnUnsupported;
    if (!info && !copy) return super::callPlatformFunction(name, wait, p1, p2, p3, p4);
    if (!p1) return kIOReturnBadArgument;
    if (info) {
        auto request = static_cast<NVRMVramRequest *>(p1);
        if (request->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
        *request = NVRMVramRequest{};
        request->version = NVRM_VRAM_ABI_VERSION;
    } else {
        auto request = static_cast<bsaccel::CopyRequest *>(p1);
        if (request->version != bsaccel::kCopyVersion || !request->source) return kIOReturnBadArgument;
        if (request->format != bsaccel::kBGRA && !(edrL10r_ && request->format == bsaccel::kL10R)) return kIOReturnUnsupported;
    }
    if (!copyLoop_) return kIOReturnNotReady;
    return copyLoop_->runAction(&BigSurfIntelFramebuffer::copyAction, this, p1,
                                info ? reinterpret_cast<void *>(uintptr_t(1)) : nullptr);
}
static_assert(sizeof(NVRMVramRequest) == 80 && __builtin_offsetof(NVRMVramRequest, version) == 0 &&
    __builtin_offsetof(NVRMVramRequest, flags) == 4 && __builtin_offsetof(NVRMVramRequest, size) == 8 &&
    __builtin_offsetof(NVRMVramRequest, actualSize) == 16 && __builtin_offsetof(NVRMVramRequest, phys) == 24 &&
    __builtin_offsetof(NVRMVramRequest, kva) == 32 && __builtin_offsetof(NVRMVramRequest, handle) == 40 &&
    __builtin_offsetof(NVRMVramRequest, mappedTotal) == 48 && __builtin_offsetof(NVRMVramRequest, width) == 56 &&
    __builtin_offsetof(NVRMVramRequest, height) == 60 && __builtin_offsetof(NVRMVramRequest, pitch) == 64 &&
    __builtin_offsetof(NVRMVramRequest, allocationCookie) == 72, "v2 scanout ABI layout");

// D4b vblank delivery. Every entry takes vblLock_; a dispatch holds it while it
// calls the procs, so unregister/stop on another thread wait for a running
// callback, and a proc may unregister (the lock is recursive).
bool BigSurfIntelFramebuffer::vblWanted() const {
    for (const auto &slot : vbl_) if (slot.proc && slot.enabled) return true;
    return false;
}
void BigSurfIntelFramebuffer::publishVBLLocked() {
    unsigned registrations = 0;
    for (const auto &slot : vbl_) registrations += slot.proc != nullptr;
    setProperty("BigSurfVBLRegistrations", uint64_t(registrations), 32);
    setProperty("BigSurfVBLSource", vblSource_ == VBLSource::Kms ? "kms" : "timer");
}
// KMS owns its vblank interrupt. The inherited RAM fallback uses only the periodic timer.
void BigSurfIntelFramebuffer::updateVBLSourceLocked() {
    const bool want = vblWanted();
    if (vblSource_ == VBLSource::Kms) { // the CRTC's vblank worker; no timer behind it
        if (want != kmsEnabled_) { kmsEnabled_ = want; kms_.vblankEnable(want); }
        return;
    }
    if (!vblTimer_) return;
    if (!want) { if (vblArmed_) { vblArmed_ = false; vblTimer_->cancelTimeout(); } return; }
    const uint64_t now = mach_absolute_time();
    if (vblArmed_) return;
    vblArmed_ = true;
    if (vblDeadline_ <= now) vblDeadline_ = now + vblPeriod_;
    vblTimer_->wakeAtTime(vblDeadline_);
}
void BigSurfIntelFramebuffer::dispatchVBL(uint64_t) {
    for (auto &slot : vbl_) if (slot.proc && slot.enabled) slot.proc(slot.target, slot.ref);
    if (!vblReported_) { vblReported_ = true; setProperty("BigSurfVBLDelivered", true); }
    updateVBLSourceLocked();
}
void BigSurfIntelFramebuffer::vblTick(OSObject *owner, IOTimerEventSource *timer) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    IORecursiveLockLock(self->vblLock_);
    if (self->vblTimer_ == timer && self->vblArmed_) {
        self->vblArmed_ = false;
        const uint64_t now = mach_absolute_time();
        if (self->vblDeadline_ <= now)
            self->vblDeadline_ += ((now - self->vblDeadline_) / self->vblPeriod_ + 1) * self->vblPeriod_;
        self->dispatchVBL(now);
    }
    IORecursiveLockUnlock(self->vblLock_);
}
// KMS: the vblank event (the CRTC's vblank worker), tick in mach_absolute_time
// units. A proc runs under vblLock_, which done never takes, so the
// vblankEnable a dispatch may make cannot deadlock with a flip's done.
void BigSurfIntelFramebuffer::kmsVBL(void *ctx, uint64_t tick) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(ctx);
    IORecursiveLockLock(self->vblLock_);
    if (self->vblSource_ == VBLSource::Kms) self->dispatchVBL(tick);
    IORecursiveLockUnlock(self->vblLock_);
}
// KMS: a connect event of a new epoch (hotplug work thread), or the bind.
void BigSurfIntelFramebuffer::kmsConnect(void *ctx) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(ctx);
    if (!self->vblLock_) return;
    IORecursiveLockLock(self->vblLock_);
    if (self->connect_.proc && self->connect_.enabled) {
        ++self->connectsHanded_;
        self->connect_.proc(self->connect_.target, self->connect_.ref);
    } else {
        ++self->connectsDropped_;
    }
    const uint32_t handed = self->connectsHanded_, dropped = self->connectsDropped_;
    IORecursiveLockUnlock(self->vblLock_);
    BigSurfDisplay::publishConnectRaises(self, handed, dropped);
}
// On copyLoop_ (serialized with the copy, flips and modes): p1 = 0 unbind,
// 1 bind to the nub p2, 2 latch, 3 power p2 (#119: from setAttribute),
// 4 reclaim (clamshellChanged), p2 non-null when the lid opened and the panel
// is wanted, null when it closed beside an external monitor.
IOReturn BigSurfIntelFramebuffer::kmsAction(OSObject *owner, void *op, void *nub, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    IOReturn result = kIOReturnSuccess;
    switch (uintptr_t(op)) {
    case 0: {
        self->detachBacklight(); // before the connect unbindKms raises (I5: detach, then connection change)
        const bool wasBound = self->kms_.bound();
        if (wasBound && !self->kmsWantOn_) self->kms_.power(true); // before unbind: nothing can light the panel after it
        self->kms_.unbind();
        if (wasBound) self->removeProperty("BigSurfKmsHead");      // after unbind drains callbacks (#675)
        self->cursor_.reset(); self->publishCursor();
        self->dropL10r();   // the bridge holds its own reference while a plane scans it
        self->dropScaled();
        break;
    }
    case 1: {
        if (!self->ready_ || !self->aperture_) return kIOReturnNotReady;
        const uint64_t pitch = self->scanout_.rowBytes;
        result = self->kms_.bind(static_cast<IOService *>(nub), 0, self->aperture_, pitch);
        if (result == kIOReturnSuccess) self->kmsWantOn_ = true; // the claim lights the head (bsxe_kms_bridge.c:1201)
        if (result == kIOReturnSuccess && self->gamma_) { self->gammaState_.resend(self->kms_); self->publishGamma(); }
        if (result == kIOReturnSuccess && self->edrL10r_) {   // the bind's head buffer is the RAM block, 'BGRA'
            if (self->kms_.version() < 5)
                IOLog("BigSurfFramebuffer: bigsurf-edr-l10r needs bridge contract 5, bound %u: 'BGRA' only\n",
                      unsigned(self->kms_.version()));
            self->dropL10r();
            self->publishHeadFormat();
        }
        break;
    }
    case 2: result = self->kms_.latch(); break;
    case 4: {
        if (self->clamshellLock_) IOLockLock(self->clamshellLock_);
        const bool offline = self->lidOffline_;
        if (self->clamshellLock_) IOLockUnlock(self->clamshellLock_);
        if (offline != self->lastReclaimedOffline_) {
            self->lastReclaimedOffline_ = offline;
            self->kms_.reclaim(!offline);
        }
        return kIOReturnSuccess;
    }
    default: return self->kmsPower(nub != nullptr);
    }
    self->publishKmsTiming();
    self->applyPowerFloor(); // #119: a bind lowers the floor to 1, an unbind raises it to 2
    return result;
}
// #119, op 3 on copyLoop_: one blocking commit of crtc_state->active through
// the bridge, which serializes it with flips, mode sets and the hotplug pass
// (its head mutex). A flip armed before an off completes first (a blocking
// commit waits for it); flips while off are refused (-ENODEV) and BigSurfAccel
// copies; a mode set while off commits the CRTC inactive. A failure is not
// retried here (decision 5): kmsWantOn_ stays true, so the next off and wake
// run again, and a wake that leaves the CRTC dark is the dark timer's (90 s).
//
// #479, #485: AppleBacklightDisplay sets dsyp Off before the framebuffer leaves 2
// (its display drops first) and On only after the wake, so Linux holds level 0
// here; the wake's commit enables the backlight at Linux's level
// (__intel_backlight_enable), so the kept level goes back first, one set op
// that only stores it while the CRTC is inactive (intel_backlight_set_acpi:
// backlight.enabled is false). With the lid still closed, AppleBacklightDisplay's
// dsyp Off follows the wake (fClamshellSlept, IOBacklightDisplay.cpp:829).
IOReturn BigSurfIntelFramebuffer::kmsPower(bool on) {
    if (!kms_.bound() || on == kmsWantOn_) return kIOReturnSuccess;
    if (on && backlight_.dark()) backlight_.setPower(true);
    const uint64_t start = mach_absolute_time();
    const IOReturn rc = kms_.power(on);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
    kmsWantOn_ = on || rc != kIOReturnSuccess;
    setProperty("BigSurfKmsPower", rc == kIOReturnSuccess ? (on ? "on" : "off") : (on ? "wake-failed" : "off-failed"));
    IOLog("BigSurfFramebuffer: KMS power %u -> %u rc 0x%x us %llu\n", pmState_, unsigned(on), unsigned(rc),
          (unsigned long long)(ns / 1000));
    return rc;
}
// Hotplug work thread, once per failure (bsxe_kms.h): link status BAD after
// the bridge's one recommit. The panel shows no picture; plan §5.2 reports it
// dark (BigSurfXe's dark timer and guard recover). A successful setMode or a
// new bind reports it bound again.
void BigSurfIntelFramebuffer::kmsDead(void *ctx, int32_t reason) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(ctx);
    self->setProperty("BigSurfKmsHead", "dark");
    IOLog("BigSurfFramebuffer: KMS head dark reason=%d\n", int(reason));
}
// In kmsAction (copyLoop_), inside KmsHead::bind before its connect.
void BigSurfIntelFramebuffer::kmsBound(void *ctx) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(ctx);
    self->kms_.ifLive([](void *p) { static_cast<BigSurfIntelFramebuffer *>(p)->setProperty("BigSurfKmsHead", "bound"); }, self);
    if (self->clamshellLock_) IOLockLock(self->clamshellLock_);
    const bool offline = self->lidOffline_;
    if (self->clamshellLock_) IOLockUnlock(self->clamshellLock_);
    self->lastReclaimedOffline_ = offline;
    if (offline) self->kms_.reclaim(false);
    self->applyStartupMode();
    self->backlight_.bind({self, &BigSurfIntelFramebuffer::backlightPortOp, &BigSurfIntelFramebuffer::backlightPortInfo,
                           &BigSurfIntelFramebuffer::backlightPersist});
    if (self->backlight_.refresh() != kIOReturnSuccess || !self->backlight_.present() || !self->copyLoop_) {
        self->backlight_.unbind();
        return;
    }
    // #45 P: the level saved at the last commit, before IODisplay and
    // WindowServer read the parameter (CoreDisplay takes the level it finds).
    BigSurfDisplay::StoredLevel stored{};
    IOReturn rc = kIOReturnSuccess;
    const bool found = BigSurfDisplay::loadStoredLevel(stored);
    const auto from = self->backlight_.restore(found, stored, rc);
    char line[96];
    const unsigned level = self->backlight_.level(), max = self->backlight_.maximum();
    if (from == BigSurfDisplay::Restored::Nvram && rc == kIOReturnSuccess)
        snprintf(line, sizeof line, "level %u/%u from nvram", level, max);
    else if (from == BigSurfDisplay::Restored::Nvram)
        snprintf(line, sizeof line, "level %u/%u from linux (nvram %u/%u set rc 0x%x)", level, max, stored.level,
                 stored.max, unsigned(rc));
    else if (from == BigSurfDisplay::Restored::Unusable)
        snprintf(line, sizeof line, "level %u/%u from linux (nvram %u/%u unusable)", level, max, stored.level, stored.max);
    else
        snprintf(line, sizeof line, "level %u/%u from linux (nvram absent)", level, max);
    self->setProperty("BigSurfBacklightRestore", line);
    IOLog("BigSurfFramebuffer: backlight %s\n", line);
    auto handler = BigSurfBacklight::withParameters(&self->backlight_, self->copyLoop_);
    if (handler && handler->attach(self)) self->backlightHandler_ = handler;
    else { if (handler) handler->release(); self->backlight_.unbind(); }
}
IOReturn BigSurfIntelFramebuffer::backlightPortOp(void *ctx, bool set, uint32_t &level, uint32_t &max) {
    return static_cast<BigSurfIntelFramebuffer *>(ctx)->kms_.backlight(set, level, max);
}
IOReturn BigSurfIntelFramebuffer::backlightPortInfo(void *ctx, BacklightInfo &out) {
    BsxeKmsBacklight b{};
    const IOReturn status = static_cast<BigSurfIntelFramebuffer *>(ctx)->kms_.backlightInfo(b);
    if (status == kIOReturnSuccess) out = BacklightInfo{b.level, b.max, b.enabled, b.kind};
    return status;
}
// On copyLoop_ (the commit's runAction). A save not yet run takes the newer level.
void BigSurfIntelFramebuffer::backlightPersist(void *ctx, const BigSurfDisplay::StoredLevel &level) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(ctx);
    self->backlightPending_ = level;
    if (!self->backlightSaveTimer_) {
        auto timer = IOTimerEventSource::timerEventSource(self, &BigSurfIntelFramebuffer::backlightSave);
        if (timer && self->copyLoop_->addEventSource(timer) == kIOReturnSuccess) self->backlightSaveTimer_ = timer;
        else {
            if (timer) timer->release();
            self->setProperty("BigSurfBacklightStored", "resource-failure");
            return;
        }
    }
    self->backlightSaveTimer_->setTimeoutMS(0);
}
// copyLoop_'s thread: one NVRAM write and commit (EFI SetVariable), at most once per commit that changed the level.
void BigSurfIntelFramebuffer::backlightSave(OSObject *owner, IOTimerEventSource *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    const BigSurfDisplay::StoredLevel level = self->backlightPending_;
    char line[48];
    snprintf(line, sizeof line, "%u/%u %s", level.level, level.max,
             BigSurfDisplay::saveStoredLevel(level) ? "saved" : "failed");
    self->setProperty("BigSurfBacklightStored", line);
}
// Both NVRAM timers (#45 P level, #529 startup mode).
IOReturn BigSurfIntelFramebuffer::backlightSaveStopAction(OSObject *owner, void *outTimers, void *, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    auto timers = static_cast<IOTimerEventSource **>(outTimers);
    timers[0] = self->backlightSaveTimer_; timers[1] = self->startupSaveTimer_;
    self->backlightSaveTimer_ = self->startupSaveTimer_ = nullptr;
    for (int i = 0; i < 2; ++i) if (timers[i]) timers[i]->cancelTimeout();
    return kIOReturnSuccess;
}
// As stopBootHold: taken off under the gate, removed outside it.
void BigSurfIntelFramebuffer::stopBacklightSave() {
    if (!copyLoop_) return;
    IOTimerEventSource *timers[2] = {nullptr, nullptr};
    copyLoop_->runAction(&BigSurfIntelFramebuffer::backlightSaveStopAction, this, timers);
    for (IOTimerEventSource *timer : timers) if (timer) { copyLoop_->removeEventSource(timer); timer->release(); }
}
namespace {
void startupText(char *out, size_t cap, const BigSurfDisplay::StoredStartup &m, const char *what) {
    const uint32_t mhz = uint32_t((uint64_t(m.refresh) * 1000 + 0x8000) >> 16);
    snprintf(out, cap, "%ux%u@%u.%03u %s", m.width, m.height, mhz / 1000, mhz % 1000, what);
}
}
// #529, from IOFramebuffer::extSetStartupDisplayMode (WindowServer's task: IODTNVRAM refuses its write, so the
// save runs on copyLoop_'s thread). The inherited path keeps IOFramebuffer's answer (unsupported).
IOReturn BigSurfIntelFramebuffer::setStartupDisplayMode(IODisplayModeID mode, IOIndex depth) {
    if (!ready_ || !kms_.bound() || !copyLoop_) return super::setStartupDisplayMode(mode, depth);
    if (depth) return kIOReturnUnsupported;
    if (mode == KmsHead::currentAlias && kms_.currentMode(&mode) != kIOReturnSuccess) return kIOReturnNotReady;
    IODisplayModeInformation info{};
    if (mode == KmsHead::offlineMode || kms_.information(mode, &info) != kIOReturnSuccess) return kIOReturnBadArgument;
    BigSurfDisplay::StoredStartup m{info.nominalWidth, info.nominalHeight, info.refreshRate};
    return copyLoop_->runAction(&BigSurfIntelFramebuffer::startupAction, this, &m);
}
IOReturn BigSurfIntelFramebuffer::startupAction(OSObject *owner, void *arg, void *, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    const auto &m = *static_cast<const BigSurfDisplay::StoredStartup *>(arg);
    if (self->startupKnown_ && !memcmp(&m, &self->startupStored_, sizeof m)) return kIOReturnSuccess;
    self->startupPending_ = m;
    if (!self->startupSaveTimer_) {
        auto timer = IOTimerEventSource::timerEventSource(self, &BigSurfIntelFramebuffer::startupSave);
        if (timer && self->copyLoop_->addEventSource(timer) == kIOReturnSuccess) self->startupSaveTimer_ = timer;
        else {
            if (timer) timer->release();
            self->setProperty("BigSurfKmsStartup", "resource-failure");
            return kIOReturnNoResources;
        }
    }
    self->startupSaveTimer_->setTimeoutMS(0);
    return kIOReturnSuccess;
}
// copyLoop_'s thread: one NVRAM write and commit per changed startup mode.
void BigSurfIntelFramebuffer::startupSave(OSObject *owner, IOTimerEventSource *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    const BigSurfDisplay::StoredStartup m = self->startupPending_;
    const bool saved = BigSurfDisplay::saveStoredStartup(m);
    if (saved) { self->startupStored_ = m; self->startupKnown_ = true; }
    char line[64];
    startupText(line, sizeof line, m, saved ? "saved" : "save-failed");
    self->setProperty("BigSurfKmsStartup", line);
}
// kmsBound (copyLoop_, inside KmsHead::bind before its connect): the stored startup mode, when it is listed at the
// size the claim lit and is not the mode running, is set the way WindowServer's set would (a rate-only fastset).
void BigSurfIntelFramebuffer::applyStartupMode() {
    BigSurfDisplay::StoredStartup m{};
    startupKnown_ = BigSurfDisplay::loadStoredStartup(m) && m.width && m.height && m.refresh;
    if (!startupKnown_) { setProperty("BigSurfKmsStartup", "none"); return; }
    startupStored_ = m;
    char line[64];
    IODisplayModeID current = 0, ids[KmsHead::maxListed] = {};
    IODisplayModeInformation now{};
    if (kms_.currentMode(&current) != kIOReturnSuccess || current == KmsHead::offlineMode ||
        kms_.information(current, &now) != kIOReturnSuccess) {
        startupText(line, sizeof line, m, "offline"); setProperty("BigSurfKmsStartup", line); return;
    }
    if (now.nominalWidth != m.width || now.nominalHeight != m.height) {
        startupText(line, sizeof line, m, "other-size"); setProperty("BigSurfKmsStartup", line); return;
    }
    if (now.refreshRate == m.refresh) {
        startupText(line, sizeof line, m, "running"); setProperty("BigSurfKmsStartup", line); return;
    }
    const IOItemCount count = kms_.modeCount();
    IODisplayModeID wanted = KmsHead::offlineMode;
    if (count <= KmsHead::maxListed && kms_.modes(ids) == kIOReturnSuccess) {
        for (IOItemCount i = 0; i < count && wanted == KmsHead::offlineMode; ++i) {
            IODisplayModeInformation info{};
            if (ids[i] != KmsHead::offlineMode && kms_.information(ids[i], &info) == kIOReturnSuccess &&
                info.nominalWidth == m.width && info.nominalHeight == m.height && info.refreshRate == m.refresh)
                wanted = ids[i];
        }
    }
    if (wanted == KmsHead::offlineMode) {
        startupText(line, sizeof line, m, "not-listed"); setProperty("BigSurfKmsStartup", line); return;
    }
    const IOReturn rc = setModeKms(wanted, 0);
    if (rc == kIOReturnSuccess) kms_.setDefaultMode(wanted);
    char what[24];
    snprintf(what, sizeof what, "set rc 0x%x", unsigned(rc));
    startupText(line, sizeof line, m, what);
    setProperty("BigSurfKmsStartup", line);
    IOLog("BigSurfFramebuffer: startup mode %s\n", line);
}
// #649: IOFramebuffer::open (first framebuffer opened, IOFramebuffer.cpp:8983-8998)
// sets gIOFBHaveBacklight from a registered service named "backlight" (on a Mac,
// the ACPI PNLF device); AppleBacklightDisplay::probe refuses every panel without
// it. Published before super::start, so before any open; the Apple personalities
// that match the name (AppleBacklight, AppleMCCSControl, AGDCBacklightControl)
// take an IOACPIPlatformDevice provider only.
void BigSurfIntelFramebuffer::publishBacklightNub() {
    if (backlightNub_) return;
    IOService *nub = new IOService;
    if (!nub || !nub->init()) { if (nub) nub->release(); return; }
    nub->setName("backlight");
    if (!nub->attach(this)) { nub->release(); return; }
    nub->registerService(kIOServiceSynchronous);
    backlightNub_ = nub;
}
void BigSurfIntelFramebuffer::dropBacklightNub() {
    if (!backlightNub_) return;
    backlightNub_->terminate();
    backlightNub_->release();
    backlightNub_ = nullptr;
}
// #649: AppleBacklightDisplay::probe (25G241 IOGraphicsFamily) takes a connection
// with kIOConnectionBuiltIn and displayType kPanelTFTConnect, 14 or kGenericLCD;
// only it asks (IODisplay reads AppleSense after kConnectionSupportsAppleSense,
// which stays unsupported). The panel answers while its brightness handler is
// attached (kmsBound, before the connect that probes the display).
IOReturn BigSurfIntelFramebuffer::getAppleSense(IOIndex index, UInt32 *senseType, UInt32 *primary, UInt32 *extended,
                                                UInt32 *displayType) {
    if (index || !ready_ || !backlightHandler_) return kIOReturnUnsupported;
    if (senseType) *senseType = 0;
    if (primary) *primary = 0;
    if (extended) *extended = 0;
    if (displayType) *displayType = kBacklightDisplayType;
    return kIOReturnSuccess;
}
// On copyLoop_ (or the stop path after it): the handler leaves the service
// plane; the IODisplay that still holds it sees no parameter (present false).
void BigSurfIntelFramebuffer::detachBacklight() {
    if (backlight_.dark()) backlight_.setPower(true); // #479: nothing lights it after the unbind
    backlight_.unbind();
    if (!backlightHandler_) return;
    backlightHandler_->detach(this);
    backlightHandler_->release();
    backlightHandler_ = nullptr;
}
// BigSurfPanelTiming of the current KMS mode on this framebuffer (AGDC reads
// it first); absent while unbound, as before.
void BigSurfIntelFramebuffer::publishKmsTiming() {
    // #838: the VRR twin's IOFBTimingRange (kIORangeSupportsVRR), as Apple's updateTimingRange; none without a twin
    IODisplayTimingRangeV2 range;
    if (kms_.vrrRange(range)) {
        if (OSData *data = OSData::withBytes(&range, sizeof(range))) { setProperty(kIOFBTimingRangeKey, data); data->release(); }
    } else {
        removeProperty(kIOFBTimingRangeKey);
    }
    // #1043: IOFBScalerInfo while a bridge that scales is bound, as IONDRVFramebuffer publishes its driver's
    // (IONDRVFramebuffer.cpp, cscGetScalerInfo). CoreDisplay reads it when it builds the mode list after a
    // connect change, and only then installs a display override's scale-resolutions.
    IODisplayScalerInformation scaler;
    if (kms_.scalerInfo(scaler)) {
        if (OSData *data = OSData::withBytes(&scaler, sizeof(scaler))) { setProperty(kIOFBScalerInfoKey, data); data->release(); }
    } else {
        removeProperty(kIOFBScalerInfoKey);
    }
    // #906: on the KMS path the list is the bridge's (getDisplayModes), not the adopted early modes; the current
    // mode's 1-based position in it (0: not listed). Unbound, the early adoption's count and index again.
    if (kms_.bound()) {
        IODisplayModeID ids[KmsHead::maxListed]{}, current = KmsHead::offlineMode;
        const IOItemCount count = kms_.modeCount();
        unsigned at = 0;
        if (count <= KmsHead::maxListed && kms_.modes(ids) == kIOReturnSuccess &&
            kms_.currentMode(&current) == kIOReturnSuccess)
            for (IOItemCount i = 0; i < count && !at; ++i) if (ids[i] == current) at = unsigned(i + 1);
        setProperty("BigSurfFramebufferModes", uint64_t(count), 32);
        setProperty("BigSurfFramebufferCurrentMode", uint64_t(at), 32);
    } else {
        setProperty("BigSurfFramebufferModes", uint64_t(1), 32);
        setProperty("BigSurfFramebufferCurrentMode", uint64_t(1), 32);
    }
    PanelTiming timing{};
    if (!kms_.currentTiming(timing)) { removeProperty("BigSurfPanelTiming"); return; }
    auto list = OSArray::withCapacity(PanelTimingFields);
    if (!list) return;
    for (unsigned i = 0; i < PanelTimingFields; ++i) {
        auto n = OSNumber::withNumber(timing.field[i], 64);
        if (n) { list->setObject(n); n->release(); }
    }
    setProperty("BigSurfPanelTiming", list); list->release();
}
void BigSurfIntelFramebuffer::unbindKms(bool notify) {
    if (!kms_.bound()) return;
    // The vblank event ends before the unbind: no vblankEnable reaches an unbound head.
    IORecursiveLockLock(vblLock_);
    if (vblSource_ == VBLSource::Kms) {
        if (kmsEnabled_) { kmsEnabled_ = false; kms_.vblankEnable(false); }
        vblSource_ = VBLSource::Timer; vblDeadline_ = 0;
    }
    IORecursiveLockUnlock(vblLock_);
    if (copyLoop_) copyLoop_->runAction(&BigSurfIntelFramebuffer::kmsAction, this, nullptr);
    else kmsAction(this, nullptr, nullptr, nullptr, nullptr);
    IORecursiveLockLock(vblLock_);
    updateVBLSourceLocked(); publishVBLLocked();
    IORecursiveLockUnlock(vblLock_);
    if (notify) kmsConnect(this);
}
// "BigSurfDisplayBindGpu": bind the xe KMS head; null returns vblank delivery to the inherited timer.
IOReturn BigSurfIntelFramebuffer::bindGpu(IOService *nub) {
    if (!vblLock_) return kIOReturnNotReady;
    unbindKms(true);
    if (!nub || !copyLoop_) {
        IORecursiveLockLock(vblLock_);
        vblSource_ = VBLSource::Timer; vblDeadline_ = 0;
        updateVBLSourceLocked(); publishVBLLocked();
        IORecursiveLockUnlock(vblLock_);
        return kIOReturnSuccess;
    }
    const IOReturn result = copyLoop_->runAction(&BigSurfIntelFramebuffer::kmsAction, this,
                                                  reinterpret_cast<void *>(uintptr_t(1)), nub);
    if (result == kIOReturnSuccess) {
        IORecursiveLockLock(vblLock_);
        vblSource_ = VBLSource::Kms; kmsEnabled_ = false;
        if (vblArmed_ && vblTimer_) { vblArmed_ = false; vblTimer_->cancelTimeout(); }
        updateVBLSourceLocked(); publishVBLLocked();
        IORecursiveLockUnlock(vblLock_);
    }
    return result;
}
IOReturn BigSurfIntelFramebuffer::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **handle) {
    if (type == kIOFBConnectInterruptType) { // raised only by the KMS backend
        if (!proc || !handle) return kIOReturnBadArgument;
        if (!vblLock_) return kIOReturnNotReady;
        IORecursiveLockLock(vblLock_);
        const bool free = !connect_.proc;
        if (free) { connect_ = VBLSlot{proc, target, ref, true}; *handle = &connect_; }
        IORecursiveLockUnlock(vblLock_);
        return free ? kIOReturnSuccess : kIOReturnNoResources;
    }
    if (type != kIOFBVBLInterruptType) return kIOReturnUnsupported;
    if (!proc || !handle) return kIOReturnBadArgument;
    if (!vblLock_) return kIOReturnNotReady;
    IORecursiveLockLock(vblLock_);
    IOReturn result = kIOReturnNotReady;
    if (ready_) {
        result = kIOReturnNoResources;
        if (vblTimerLocked()) for (auto &slot : vbl_) if (!slot.proc) {
            slot = VBLSlot{proc, target, ref, true}; *handle = &slot; result = kIOReturnSuccess;
            updateVBLSourceLocked(); publishVBLLocked(); break;
        }
    }
    IORecursiveLockUnlock(vblLock_);
    return result;
}
namespace {
template <class Slot, unsigned N> Slot *slotOf(Slot (&table)[N], void *handle) {
    for (auto &slot : table) if (&slot == handle && slot.proc) return &slot;
    return nullptr;
}
}
IOReturn BigSurfIntelFramebuffer::unregisterInterrupt(void *handle) {
    if (!vblLock_) return kIOReturnNotReady;
    IORecursiveLockLock(vblLock_);
    auto slot = slotOf(vbl_, handle);
    if (slot) { *slot = VBLSlot{}; updateVBLSourceLocked(); publishVBLLocked(); }
    else if (handle == &connect_ && connect_.proc) { connect_ = VBLSlot{}; slot = &connect_; }
    IORecursiveLockUnlock(vblLock_);
    return slot ? kIOReturnSuccess : kIOReturnBadArgument;
}
IOReturn BigSurfIntelFramebuffer::setInterruptState(void *handle, UInt32 state) {
    if (!vblLock_) return kIOReturnNotReady;
    if (state > 1) return kIOReturnBadArgument;
    IORecursiveLockLock(vblLock_);
    auto slot = slotOf(vbl_, handle);
    if (slot) { slot->enabled = state != 0; updateVBLSourceLocked(); }
    else if (handle == &connect_ && connect_.proc) { connect_.enabled = state != 0; slot = &connect_; }
    IORecursiveLockUnlock(vblLock_);
    return slot ? kIOReturnSuccess : kIOReturnBadArgument;
}
// Registrations end and a pending flip ends with its done; the nub is
// unbound. Waits for a running callback (vblLock_) and the timer's loop.
void BigSurfIntelFramebuffer::stopVBL() {
    if (!vblLock_) return;
    unbindKms(false);
    bindGpu(nullptr);
    IORecursiveLockLock(vblLock_);
    for (auto &slot : vbl_) slot = VBLSlot{};
    connect_ = VBLSlot{};
    IOTimerEventSource *timer = vblTimer_;
    vblTimer_ = nullptr; vblArmed_ = false;
    if (timer) timer->cancelTimeout();
    IORecursiveLockUnlock(vblLock_);
    if (timer) { vblLoop_->removeEventSource(timer); timer->release(); }
}
// "BigSurfFlipScanout" on copyLoop_ (serialized with the copy and setModeGated).
IOReturn BigSurfIntelFramebuffer::flipAction(OSObject *owner, void *arg, void *timing, void *, void *) {
    if (timing) static_cast<bsaccel::FlipGateTicks *>(timing)->acquired = mach_absolute_time();
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    auto request = static_cast<bsaccel::FlipRequest *>(arg);
    ++self->flipRequests_;
    if (!self->ready_ || !self->copyMap_ || !self->vblLock_) return kIOReturnNotReady;
    // KMS: pin null = the RAM block, the head buffer; the bridge checks the geometry.
    // #128 X5b/X6b: a pin carries its own format ('l10r' only under bigsurf-edr-l10r, flipScanout); the head buffer
    // (pin null) is shown in the format of the buffer on the plane.
    if (!self->kms_.bound()) return kIOReturnUnsupported;
    return BigSurfDisplay::kmsFlip(self->kms_, *request, request->pin ? request->format : self->headFormat_);
}
IOReturn BigSurfIntelFramebuffer::flipScanout(void *arg, void *timing) {
    auto request = static_cast<bsaccel::FlipRequest *>(arg);
    if (!request || !BigSurfDisplay::flipVersionOk(request->version) || !request->done) return kIOReturnBadArgument;
    if (request->format != bsaccel::kBGRA && !(edrL10r_ && request->format == bsaccel::kL10R)) return kIOReturnUnsupported;
    if (!copyLoop_) return kIOReturnNotReady;
    if (timing) static_cast<bsaccel::FlipGateTicks *>(timing)->enter = mach_absolute_time();
    return copyLoop_->runAction(&BigSurfIntelFramebuffer::flipAction, this, arg, timing);
}
IOReturn BigSurfIntelFramebuffer::enableController() {
    // Nothing to program: the plane already scans the adopted RAM.
    if (!ready_ || otherFramebuffers(this)) return kIOReturnNotReady;
    // #119: where IONDRVFramebuffer registers (open, after isUsable and the
    // controller index); once, since open runs again after a WindowServer restart.
    if (copyLoop_ && !pmInit_) { pmInit_ = true; initForPM(); }
    return kIOReturnSuccess;
}
bool BigSurfIntelFramebuffer::isConsoleDevice() { return ready_; }
IODeviceMemory *BigSurfIntelFramebuffer::getApertureRange(IOPixelAperture aperture) {
    if (!ready_ || aperture != kIOFBSystemAperture || !aperture_) return nullptr;
    // #1043: the scaled mode's head buffer, as a head gives its own (BigSurfHeadFramebuffer::getApertureRange: an
    // IODeviceMemory is a cast of an IOMemoryDescriptor). IOFramebuffer asks again in doSetup after each mode set
    // and sizes its mapping from the mode's pixel information, which the RAM block is too short for above the
    // panel's own size.
    if (scaled_ && kms_.scaledCurrent()) { scaled_->retain(); return reinterpret_cast<IODeviceMemory *>(scaled_); }
    aperture_->retain(); return aperture_;
}
IODeviceMemory *BigSurfIntelFramebuffer::getVRAMRange() { return getApertureRange(kIOFBSystemAperture); }
const char *BigSurfIntelFramebuffer::getPixelFormats() { return IO32BitDirectPixels "\0"; }
bool BigSurfIntelFramebuffer::modeIndex(IODisplayModeID mode, unsigned &index) const {
    if (mode != currentModeAlias && mode != inheritedMode) return false;
    index = 0; return true;
}
IOItemCount BigSurfIntelFramebuffer::getDisplayModeCount() {
    return ready_ ? (kms_.bound() ? kms_.modeCount() : 1) : 0;
}
IOReturn BigSurfIntelFramebuffer::getDisplayModes(IODisplayModeID *modes) {
    if (!modes) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    if (kms_.bound()) return kms_.modes(modes);
    modes[0] = inheritedMode;
    return kIOReturnSuccess;
}
IOReturn BigSurfIntelFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) {
    if (ready_ && kms_.bound()) return kms_.information(mode, info);
    unsigned index = 0;
    if (!info || !modeIndex(mode, index)) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    bzero(info, sizeof(*info));
    info->nominalWidth = scanout_.width;
    info->nominalHeight = scanout_.height;
    info->maxDepthIndex = 0;
    info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag;
    info->flags |= kDisplayModeDefaultFlag;
    if (scanout_.width == panel_.field[HActive] && scanout_.height == panel_.field[VActive])
        info->flags |= kDisplayModeNativeFlag | kDisplayModeValidForHiResFlag;
    if (panelKnown_) info->refreshRate = panelRefresh1616(panel_);
    return kIOReturnSuccess;
}
// D4b: the transcoder timing DisplayEarly read (every mode scans out through
// it; a smaller source is scaled), min = max = the pixel clock, so
// IOFramebuffer publishes IOFBCurrentPixelClock/Count.
IOReturn BigSurfIntelFramebuffer::validateDetailedTiming(void *description, IOByteCount size) {
    return ready_ && kms_.bound() ? kms_.validateDetailedTiming(description, size) : kIOReturnUnsupported;
}
// IOFramebuffer::doSetDetailedTimings calls this under the framebuffer lock (IOGraphics IOFramebuffer.cpp): from
// extSetProperties when CoreDisplay writes IOFBConfig's IOFBDetailedTimings (its whole list), and from
// matchFramebuffer, which matches a mirror's mode, with one timing. BigSurfScaledTimings then reads
// "sent=N kept=K capped=C" for that array: N - K - C entries were refused, and C > 0 means KmsHead::maxScaled is
// too small for the list.
IOReturn BigSurfIntelFramebuffer::setDetailedTimings(OSArray *timings) {
    if (!ready_ || !kms_.bound()) return kIOReturnUnsupported;
    const IOReturn rc = kms_.setDetailedTimings(timings);
    const KmsHead::ScaledTally t = kms_.scaledTally();
    char text[64];
    snprintf(text, sizeof text, "sent=%u kept=%u capped=%u", t.sent, t.kept, t.capped);
    setProperty("BigSurfScaledTimings", text);
    return rc;
}
IOReturn BigSurfIntelFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) {
    if (ready_ && kms_.bound()) return kms_.timing(mode, info);
    unsigned index = 0;
    if (!info || !modeIndex(mode, index)) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    if (!panelKnown_) return kIOReturnUnsupported;
    bzero(info, sizeof(*info));
    info->appleTimingID = kIOTimingIDInvalid;
    info->flags = kIODetailedTimingValid;
    auto &d = info->detailedInfo.v2;
    const auto *f = panel_.field;
    d.pixelClock = d.minPixelClock = d.maxPixelClock = f[PixelClockHz];
    d.horizontalActive = UInt32(f[HActive]); d.horizontalBlanking = UInt32(f[HTotal] - f[HActive]);
    d.horizontalSyncOffset = UInt32(f[HSyncStart] - f[HActive]); d.horizontalSyncPulseWidth = UInt32(f[HSyncEnd] - f[HSyncStart]);
    d.verticalActive = UInt32(f[VActive]); d.verticalBlanking = UInt32(f[VTotal] - f[VActive]);
    d.verticalSyncOffset = UInt32(f[VSyncStart] - f[VActive]); d.verticalSyncPulseWidth = UInt32(f[VSyncEnd] - f[VSyncStart]);
    d.horizontalSyncConfig = (f[SyncFlags] & 1) ? kIOSyncPositivePolarity : 0;
    d.verticalSyncConfig = (f[SyncFlags] & 2) ? kIOSyncPositivePolarity : 0;
    d.signalConfig = kIODigitalSignal;
    const uint32_t width = scanout_.width;
    const uint32_t height = scanout_.height;
    if (width != d.horizontalActive || height != d.verticalActive) {
        info->flags |= kIOScalingInfoValid; d.horizontalScaled = width; d.verticalScaled = height;
    }
    return kIOReturnSuccess;
}
bool BigSurfIntelFramebuffer::hasDDCConnect(IOIndex index) {
    return !index && ready_ && panelEdid_ && kms_.bound() && kms_.hasEdid();
}
// A bound xe head serves its snapshot EDID in 128-byte blocks when bigsurf-edid=2.
IOReturn BigSurfIntelFramebuffer::getDDCBlock(IOIndex index, UInt32 block, IOSelect type, IOOptionBits,
                                              UInt8 *data, IOByteCount *length) {
    if (index || !data || !length || type != kIODDCBlockTypeEDID) return kIOReturnBadArgument;
    if (ready_ && panelEdid_ && kms_.bound()) return kms_.edidBlock(block, data, length);
    return kIOReturnNotReady;
}
UInt64 BigSurfIntelFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) { return 0; }
IOReturn BigSurfIntelFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth,
    IOPixelAperture aperture, IOPixelInformation *info) {
    if (ready_ && kms_.bound()) return aperture == kIOFBSystemAperture && !depth ? kms_.pixelInformation(mode, info) : kIOReturnBadArgument;
    unsigned index = 0;
    if (!info || !modeIndex(mode, index) || depth || aperture != kIOFBSystemAperture) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    bzero(info, sizeof(*info));
    info->bytesPerRow = uint32_t(scanout_.rowBytes); info->bitsPerPixel = 32;
    info->pixelType = kIORGBDirectPixels; info->componentCount = 3; info->bitsPerComponent = 8;
    info->componentMasks[0] = 0x00ff0000; info->componentMasks[1] = 0x0000ff00; info->componentMasks[2] = 0x000000ff;
    strlcpy(info->pixelFormat, IO32BitDirectPixels, sizeof(info->pixelFormat));
    info->activeWidth = scanout_.width;
    info->activeHeight = scanout_.height;
    return kIOReturnSuccess;
}
IOReturn BigSurfIntelFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) {
    if (!mode || !depth) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    if (kms_.bound()) { *depth = 0; return kms_.currentMode(mode); }
    *mode = inheritedMode; *depth = 0; return kIOReturnSuccess;
}
IOReturn BigSurfIntelFramebuffer::getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) {
    const IOReturn result = getCurrentDisplayMode(mode, depth);
    if (result != kIOReturnSuccess) return result;
    if (kms_.bound()) return kms_.startupMode(mode);
    return kIOReturnSuccess;
}
struct ModeRequest { IODisplayModeID mode; IOIndex depth; };
IOReturn BigSurfIntelFramebuffer::modeAction(OSObject *owner, void *arg, void *, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    auto request = static_cast<ModeRequest *>(arg);
    return self->setModeGated(request->mode, request->depth);
}
IOReturn BigSurfIntelFramebuffer::setDisplayMode(IODisplayModeID mode, IOIndex depth) {
    ModeRequest request{mode, depth};
    const IOReturn result = copyLoop_ ? copyLoop_->runAction(&BigSurfIntelFramebuffer::modeAction, this, &request) :
                                       modeAction(this, &request, nullptr, nullptr, nullptr);
    setProperty("BigSurfFramebufferLastSwitch", uint64_t(uint32_t(result)), 32);
    return result;
}
IOReturn BigSurfIntelFramebuffer::setModeGated(IODisplayModeID mode, IOIndex depth) {
    if (!ready_) return kIOReturnNotReady;
    if (kms_.bound()) return setModeKms(mode, depth);
    unsigned index = 0;
    return !depth && modeIndex(mode, index) ? kIOReturnSuccess : kIOReturnUnsupported;
}
// KMS, on copyLoop_: a blocking modeset onto the RAM block (slot 0's head
// buffer, which the mode must fit); the offline mode disables the CRTC.
// #121 B2: a mode of the current size may be a rate-only fastset that leaves
// the plane on the surface it shows (BigSurfKmsPlane "kept"); this framebuffer
// keeps no record of the plane on the KMS path (flips are the bridge's), so
// nothing else changes here.
IOReturn BigSurfIntelFramebuffer::setModeKms(IODisplayModeID mode, IOIndex depth) {
    if (depth) return kIOReturnUnsupported;
    if (mode == KmsHead::currentAlias) return kIOReturnSuccess; // keep the current mode, as the inherited path does
    IOReturn result = kIOReturnUnsupported;
    uint32_t width = 0, height = 0, epoch = 0; uint64_t pitch = 0;
    bool kept = false;
    // #572: a closed lid's offline set turns a connected panel off too; pipe A goes back to the bridge's pool.
    const bool lidOff = mode == KmsHead::offlineMode && kms_.online() && kms_.clamshell();
    if (mode == KmsHead::offlineMode && (!kms_.online() || lidOff)) result = kms_.disable();
    else if (kms_.scaledMode(mode) && kms_.geometry(mode, width, height, pitch, epoch)) {
        result = setModeScaled(mode, epoch, width, height, pitch, &kept);
    } else if (kms_.geometry(mode, width, height, pitch, epoch)) {
        // #128 X5b/X6b: a mode of the size l10r_ holds keeps the 'l10r' head buffer (a rate change stays rate only);
        // any other goes back to the RAM block in 'BGRA'.
        const bool l10r = headFormat_ == bsaccel::kL10R && l10r_ && width == l10rWidth_ && height == l10rHeight_ &&
                          pitch == l10rPitch_;
        if (l10r) result = kms_.setMode(epoch, mode, l10r_, pitch, &kept, bsaccel::kL10R);
        else result = pitch * height > aperture_->getLength() ? kIOReturnNoMemory : kms_.setMode(epoch, mode, aperture_, pitch, &kept);
        if (result == kIOReturnSuccess && !l10r && l10r_) { dropL10r(); publishHeadFormat(); }
        if (result == kIOReturnSuccess) dropScaled();   // #1043: the plane left the scaled mode's buffer
    }
    // #1043: the hardware cursor stays in use over a scaled head buffer. IOFramebuffer has no other cursor here: it
    // reads kIOHardwareCursorAttribute once at open and then sets up no software blit (IOFramebuffer::setupCursor,
    // cursorBlitProc null while haveHWCursor), and a software cursor would be drawn into the aperture, which the
    // plane does not show while BigSurfAccel flips WindowServer's surfaces. The image on the plane is rebuilt here
    // when the set changed the buffer-to-mode ratio (HardwareCursor::modeChanged).
    if (result == kIOReturnSuccess && mode != KmsHead::offlineMode) { cursor_.modeChanged(kms_); publishCursor(); }
    if (result == kIOReturnSuccess && mode != KmsHead::offlineMode) setProperty("BigSurfKmsPlane", kept ? "kept" : "ram");
    if (result == kIOReturnSuccess && lidOff) setProperty("BigSurfKmsHead", "clamshell-off");
    if (result == kIOReturnSuccess && !lidOff)
        kms_.ifLive([](void *p) { static_cast<BigSurfIntelFramebuffer *>(p)->setProperty("BigSurfKmsHead", "bound"); }, this);
    publishKmsTiming();
    return result;
}
// #1043, on copyLoop_ from setModeKms: a scaled mode (KmsHead.hpp) on a 'BGRA' buffer of its own size, zeroed, which
// the bridge's plane scaler fits to the panel. The same size again keeps the buffer, so a rate change between two
// scaled modes of one size stays rate only. A refused mode set leaves the head and the buffers as they were.
IOReturn BigSurfIntelFramebuffer::setModeScaled(IODisplayModeID mode, uint32_t epoch, uint32_t width, uint32_t height,
                                                uint64_t pitch, bool *kept) {
    const bool same = scaled_ && width == scaledWidth_ && height == scaledHeight_ && pitch == scaledPitch_;
    IOBufferMemoryDescriptor *buffer = scaled_;
    if (!same) {
        const uint64_t bytes = (pitch * height + 4095) & ~4095ULL;
        if (!(buffer = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, bytes, 4096))) return kIOReturnNoMemory;
        bzero(buffer->getBytesNoCopy(), bytes);
    }
    const IOReturn result = kms_.setMode(epoch, mode, buffer, pitch, kept);
    if (result != kIOReturnSuccess) { if (!same) buffer->release(); return result; }
    if (!same) { dropScaled(); scaled_ = buffer; scaledWidth_ = width; scaledHeight_ = height; scaledPitch_ = pitch; }
    if (l10r_) { dropL10r(); publishHeadFormat(); }
    return kIOReturnSuccess;
}
IOItemCount BigSurfIntelFramebuffer::getConnectionCount() { return ready_ ? 1 : 0; }
IOReturn BigSurfIntelFramebuffer::getAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t *value) {
    // #125: IODisplay::readFramebufferEDID asks with a null value (IODisplay.cpp:862-864).
    if (!index && panelEdid_ && attribute == kConnectionSupportsHLDDCSense)
        return !ready_ ? kIOReturnNotReady : hasDDCConnect(0) ? kIOReturnSuccess : kIOReturnUnsupported;
    if (index || !value) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    switch (attribute) {
    case kConnectionFlags: *value = kIOConnectionBuiltIn; return kIOReturnSuccess;
    // #572: a closed lid with an external online disables the panel's connection; a head's connect change is processed
    // on every framebuffer of the controller (one IOFBDependentID), so an external leaving while closed relights it.
    case kConnectionCheckEnable: case kConnectionEnable:
        *value = kms_.bound() ? kms_.online() && !lidOffline() : 1; return kIOReturnSuccess;
    case kConnectionChanged: // KMS: latch the newest snapshot
        if (!kms_.bound() || !copyLoop_) return kIOReturnUnsupported;
        return copyLoop_->runAction(&BigSurfIntelFramebuffer::kmsAction, this, reinterpret_cast<void *>(uintptr_t(2)));
    case kConnectionSupportsHLDDCSense: return hasDDCConnect(0) ? kIOReturnSuccess : kIOReturnUnsupported;
    default: return kIOReturnUnsupported;
    }
}
IOReturn BigSurfIntelFramebuffer::setAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t value) {
    if (index) return kIOReturnBadArgument;
    if (!ready_) return kIOReturnNotReady;
    // Enabling or disabling the connection leaves the inherited scanout alone.
    if (attribute == kConnectionEnable && value <= 1) return kIOReturnSuccess;
    return kIOReturnUnsupported; // no fake DPMS/panel power acknowledgement; display power is kIOPowerAttribute (#119)
}
// #119: IONDRVFramebuffer::initForPM's table (N/IONDRVFramebuffer.cpp:3951-3957)
// with kIOPMPreventSystemSleep on all three states, as the boot NDRV has them on
// this machine (decision 2). With bigsurf-s4=1 or bigsurf-s0ix=1, register the
// table for a driver that can power off (#609 H1.2). System sleep reaches
// setAttribute as 2 -> 0 and wake as 0 -> 2, one bridge power op each.
// Then the temporary clamp and the floor, set on copyLoop_ where the bind changes it.
void BigSurfIntelFramebuffer::initForPM() {
    const bool systemSleep = bootArg("bigsurf-s4") == 1 || bootArg("bigsurf-s0ix") == 1;
    const IOPMPowerFlags hold = systemSleep ? 0 : kIOPMPreventSystemSleep;
    IOPMPowerState states[powerStates] = {
        {kIOPMPowerStateVersion1, hold, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, hold, 0, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
        {kIOPMPowerStateVersion1, IOPMDeviceUsable | hold, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
    };
    registerPowerDriver(this, states, powerStates);
    temporaryPowerClampOn();
    copyLoop_->runAction(&BigSurfIntelFramebuffer::powerRegisteredAction, this);
}
IOReturn BigSurfIntelFramebuffer::powerRegisteredAction(OSObject *owner, void *, void *, void *, void *) {
    auto self = static_cast<BigSurfIntelFramebuffer *>(owner);
    self->pmRegistered_ = true;
    self->applyPowerFloor();
    return kIOReturnSuccess;
}
// On copyLoop_: changePowerStateTo only queues a PM request, so nothing here
// waits for the family's gates.
void BigSurfIntelFramebuffer::applyPowerFloor() {
    if (!pmRegistered_) return;
    const unsigned floor = kms_.bound() ? 1 : 2;
    if (floor == pmFloor_) return;
    pmFloor_ = floor;
    changePowerStateTo(floor);
    setProperty("BigSurfPowerFloor", uint64_t(floor), 32);
}
// One line per event to the log and the last powerLogEntries to
// BigSurfPowerLog: the order against WindowServer's messages (sleep is sent
// after "will", the attribute follows its acknowledgement or 25 s; wake is
// sent after "did"). PM runs one change at a time, so the callers never overlap.
void BigSurfIntelFramebuffer::recordPower(const char *event, unsigned long state) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const unsigned slot = powerSeq_ % powerLogEntries;
    snprintf(powerLog_[slot], powerLogBytes, "n %u %s %lu pm %lu floor %u tid %llu us %llu flips %u", powerSeq_, event,
             state, (unsigned long)getPowerState(), pmFloor_, (unsigned long long)thread_tid(current_thread()),
             (unsigned long long)(ns / 1000), flipRequests_);
    IOLog("BigSurfFramebuffer: power %s\n", powerLog_[slot]);
    ++powerSeq_;
    auto list = OSArray::withCapacity(powerLogEntries);
    if (!list) return;
    const unsigned count = powerSeq_ < powerLogEntries ? powerSeq_ : powerLogEntries;
    for (unsigned i = powerSeq_ - count; i != powerSeq_; ++i) {
        auto line = OSString::withCString(powerLog_[i % powerLogEntries]);
        if (line) { list->setObject(line); line->release(); }
    }
    setProperty("BigSurfPowerLog", list); list->release();
}
// #119: checkPowerWork's 'pwrs' reaches the base, which calls this with
// kIOPowerAttribute on the family's power thread (system work loop, both
// gates held). IONDRVFramebuffer::ndrvSetPowerState's events: leaving 2
// WillPowerOff ... DidPowerOff, entering 2 WillPowerOn ... DidPowerOn,
// 1 <-> 0 nothing. The family ignores the result and acknowledges PM after it.
IOReturn BigSurfIntelFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
    if (attribute != kIOPowerAttribute || !pmInit_) return super::setAttribute(attribute, value);
    const unsigned state = value < 2 ? unsigned(value) : 2;
    recordPower("attr", state);
    if (state == pmState_) return kIOReturnSuccess;
    const bool on = state == 2;
    if (!on && pmState_ != 2) { pmState_ = state; return kIOReturnSuccess; }
    handleEvent(on ? kIOFBNotifyWillPowerOn : kIOFBNotifyWillPowerOff);
    pmState_ = state;
    // Waits for a flip, mode set or copy that holds copyLoop_, then one commit.
    // The family acknowledges PM when this returns; on a wake it tells
    // WindowServer only then (powerStateDidChangeTo), so its first flip finds
    // the CRTC active. A failure is reported as success, as IONDRV does: the
    // family ignores the result, and the dark timer guards a dark wake.
    copyLoop_->runAction(&BigSurfIntelFramebuffer::kmsAction, this, reinterpret_cast<void *>(uintptr_t(3)),
                         reinterpret_cast<void *>(uintptr_t(on)));
    handleEvent(on ? kIOFBNotifyDidPowerOn : kIOFBNotifyDidPowerOff);
    setProperty("BigSurfPowerState", uint64_t(state), 32);
    return kIOReturnSuccess;
}
IOReturn BigSurfIntelFramebuffer::powerStateWillChangeTo(IOPMPowerFlags flags, unsigned long state, IOService *who) {
    if (pmInit_) recordPower("will", state);
    return super::powerStateWillChangeTo(flags, state, who);
}
IOReturn BigSurfIntelFramebuffer::powerStateDidChangeTo(IOPMPowerFlags flags, unsigned long state, IOService *who) {
    const IOReturn result = super::powerStateDidChangeTo(flags, state, who);
    if (pmInit_) recordPower("did", state);
    return result;
}
// IONDRVFramebuffer's answers (N/IONDRVFramebuffer.cpp:4005-4064): the
// maximum while the domain has power, else sleep. PM asks only a registered driver.
unsigned long BigSurfIntelFramebuffer::maxCapabilityForDomainState(IOPMPowerFlags domain) {
    return domain & IOPMPowerOn ? powerStates - 1 : 0;
}
unsigned long BigSurfIntelFramebuffer::initialPowerStateForDomainState(IOPMPowerFlags domain) {
    return domain & IOPMPowerOn ? powerStates - 1 : 0;
}
unsigned long BigSurfIntelFramebuffer::powerStateForDomainState(IOPMPowerFlags domain) {
    return domain & IOPMPowerOn ? getPowerState() : 0;
}
