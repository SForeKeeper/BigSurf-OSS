// SPDX-License-Identifier: MIT
#include "BigSurfHeadFramebuffer.hpp"
#include "BigSurfFramebuffer.hpp"
#include "EdrVsdb.hpp"
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>
#include <ScanoutCopy.hpp>
#include <ScanoutFlip.hpp>
#include "KmsFlip.hpp"
#include <EdrSdp.hpp>
#include <nvrm_vram_abi.h>

using namespace BigSurfDisplay;
OSDefineMetaClassAndStructors(BigSurfHeadFramebuffer, IOFramebuffer);

namespace {
enum GateOp : uintptr_t { Unbind, BindNub, BindTest, Latch, SetMode, Flip, Copy, Info, Power, Sdp, Gamma, GammaRequest,
                          CursorImage, CursorState };
struct ModeArgs { IODisplayModeID mode; IOIndex depth; };
void *opArg(GateOp op) { return reinterpret_cast<void *>(uintptr_t(op)); }
int bootArg(const char *name, int fallback = 0) {
    int value = 0;
    return PE_parse_boot_argn(name, &value, sizeof(value)) ? value : fallback;
}
// The test head's sink: CEA-861 1920x1080 60 Hz, and its EDID 1.4 (DisplayPort,
// one detailed timing of that mode, name "BigSurf Test").
constexpr BsxeKmsMode testMode{148500000, 1920, 2200, 2008, 2052, 1080, 1125, 1084, 1089,
                               kBsxeKmsSyncHPos | kBsxeKmsSyncVPos, kBsxeKmsModePreferred, 60000, 0};
// #128: kind 0 the S2v EDID above; 1 (bigsurf-depth10-test) the same sink with
// 10 bits per colour and product 0x0002 (its own stored display settings); 2
// (bigsurf-hdr-test) product 0x0003 "BigSurf HDR" with a CTA-861 block: VIC 16,
// BT.2020 RGB colorimetry and HDR static metadata (EOTFs SDR and ST 2084,
// type 1, codes 0x80 / 0x60 / 0x10: 800 cd/m2 peak, 400 frame average, 0.03
// minimum), what CoreDisplay's LookExtensions
// (25G241 0x7ff805369c9e) stores as the display-side HDR flag. Returns the size.
// 3 (bigsurf-hdr-test=2): the Studio Display XDR's identity, 0610:ae42 "Studio XDR", from its EDID (b45
// x1/x1a.edid-slot1.bin) with the test head's mode: the base block with the 1080p timing as the preferred one and
// no serial, the CTA block's colorimetry and HDR static metadata blocks without its 5K timings, and the first
// DisplayID block (container ID replaced, native size 1920x1080, Apple's vendor blocks) without the tiled topology
// block; the type VII timing blocks are left out.
enum TestEdid : unsigned { EdidS2v, EdidDepth10, EdidHdr, EdidAppleXdr };
const uint8_t appleXdrEdid[384] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x06, 0x10, 0x42, 0xae, 0x00, 0x00, 0x00, 0x00,
        0x09, 0x24, 0x01, 0x04, 0xc5, 0x3c, 0x21, 0x78, 0x01, 0x0f, 0x91, 0xae, 0x52, 0x43, 0xb0, 0x26,
        0x0f, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
        0x45, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfd, 0x0c, 0x2f,
        0x78, 0x70, 0x70, 0xbf, 0x01, 0x0a, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0xfc,
        0x00, 0x53, 0x74, 0x75, 0x64, 0x69, 0x6f, 0x20, 0x58, 0x44, 0x52, 0x0a, 0x20, 0x20, 0x02, 0x96,
        0x02, 0x03, 0x0f, 0x80, 0xe3, 0x05, 0x80, 0x00, 0xe6, 0x06, 0x05, 0x01, 0xab, 0x73, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf4,
        0x70, 0x12, 0x47, 0x02, 0x00, 0x29, 0x00, 0x10, 0x42, 0x69, 0x67, 0x53, 0x75, 0x72, 0x66, 0x58,
        0x44, 0x52, 0x54, 0x65, 0x73, 0x74, 0x30, 0x31, 0x01, 0x00, 0x0c, 0x40, 0x17, 0x14, 0x0d, 0x7f,
        0x07, 0x37, 0x04, 0x10, 0x78, 0x4e, 0xbb, 0x7f, 0x81, 0x07, 0x00, 0x10, 0xfa, 0x04, 0x01, 0x00,
        0x00, 0x7e, 0x00, 0x05, 0x3a, 0x02, 0x92, 0x81, 0x00, 0x7f, 0x00, 0x06, 0x00, 0x10, 0xfa, 0x05,
        0x01, 0x02, 0x7f, 0x00, 0x07, 0x00, 0x10, 0xfa, 0x07, 0x01, 0x05, 0x01, 0xd7, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x90,
};
void blockSum(uint8_t *b) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127; ++i) sum = uint8_t(sum + b[i]);
    b[127] = uint8_t(0x100 - sum);
}
unsigned testEdid(uint8_t (&e)[384], unsigned kind) {
    if (kind == EdidAppleXdr) { memcpy(e, appleXdrEdid, sizeof(appleXdrEdid)); return sizeof(appleXdrEdid); }
    static const uint8_t base[128] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x0a, 0x66, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x01, 0x24, 0x01, 0x04, 0xa5, 0x35, 0x1e, 0x78, 0x06, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26,
        0x0f, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40, 0x58, 0x2c,
        0x45, 0x00, 0x0f, 0x28, 0x21, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfc, 0x00, 'B', 'i', 'g',
        'S', 'u', 'r', 'f', ' ', 'T', 'e', 's', 't', 0x0a, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    memset(e, 0, sizeof(e));
    memcpy(e, base, sizeof(base));
    if (kind != EdidS2v) {
        e[10] = kind == EdidHdr ? 0x03 : 0x02; // product
        e[20] = 0xb5;                           // digital, 10 bits per colour, DisplayPort
    }
    if (kind == EdidHdr) {
        static const uint8_t name[13] = {'B', 'i', 'g', 'S', 'u', 'r', 'f', ' ', 'H', 'D', 'R', 0x0a, 0x20};
        memcpy(e + 77, name, sizeof(name));
        e[126] = 1;
        static const uint8_t cta[] = {
            0x02, 0x03, 17, 0x00,
            0x41, 0x90,                                // video: VIC 16 (1080p60), native
            0xe3, 0x05, 0x80, 0x00,                    // colorimetry: BT2020RGB
            0xe6, 0x06, 0x05, 0x01, 0x80, 0x60, 0x10,  // HDR static metadata
        };
        memcpy(e + 128, cta, sizeof(cta));
        blockSum(e + 128);
    }
    blockSum(e);
    return kind == EdidHdr ? 256 : 128;
}
// The IOSurface pixel format a 30-bit head buffer takes as a 4-byte copy: CoreVideo's 'l10r' (ARGB2101010LE, the
// kIO30BitDirectPixels layout), the only 30-bit display surface CoreDisplay requests on an Intel machine
// (Display::GetActualSurfaceFormat 25G241 0x7ff805386e66, GetTargetPixelFormatSearchList 0x7ff805407bcd:
// 'RGhA' -> 'l10r' -> 'BGRA'). Every other format is refused and counted
// ('w30r', 'R10k', and 'RGhA' half float, which this 4-byte copy cannot take).
constexpr uint32_t kL10R = 0x6c313072u;
// The HDR test head's IOFBTimingRange: exactly the one test mode, with the
// supported* fields CoreDisplay's Display::SupportsHDRMode reads (byte 0xea, 25G241
// 0x7ff805398beb); IODisplayInstallTimings copies at least 0xf0 bytes of it.
void testRange(IODisplayTimingRangeV2 &r, const BsxeKmsMode &m) {
    bzero(&r, sizeof(r));
    r.version = kIOTimingRangeV2;
    r.minPixelClock = r.maxPixelClock = m.clockHz;
    r.supportedSyncFlags = kIORangeSupportsSeparateSyncs;   // no interlaced CEA timings: supportedSignalConfigs 0
    r.minFrameRate = r.maxFrameRate = m.refreshMilliHz / 1000;
    r.minLineRate = r.maxLineRate = uint32_t(m.clockHz / m.hTotal);
    r.maxHorizontalTotal = m.hTotal; r.maxVerticalTotal = m.vTotal;
    r.charSizeHorizontalActive = r.charSizeHorizontalBlanking = r.charSizeHorizontalSyncOffset = 1;
    r.charSizeHorizontalSyncPulse = r.charSizeVerticalActive = r.charSizeVerticalBlanking = 1;
    r.charSizeVerticalSyncOffset = r.charSizeVerticalSyncPulse = r.charSizeHorizontalBorderLeft = 1;
    r.charSizeHorizontalBorderRight = r.charSizeVerticalBorderTop = r.charSizeVerticalBorderBottom = 1;
    r.charSizeHorizontalTotal = r.charSizeVerticalTotal = 1;
    r.minHorizontalActiveClocks = r.maxHorizontalActiveClocks = m.hActive;
    r.minHorizontalBlankingClocks = r.maxHorizontalBlankingClocks = m.hTotal - m.hActive;
    r.minHorizontalSyncOffsetClocks = r.maxHorizontalSyncOffsetClocks = m.hSyncStart - m.hActive;
    r.minHorizontalPulseWidthClocks = r.maxHorizontalPulseWidthClocks = m.hSyncEnd - m.hSyncStart;
    r.minVerticalActiveClocks = r.maxVerticalActiveClocks = m.vActive;
    r.minVerticalBlankingClocks = r.maxVerticalBlankingClocks = m.vTotal - m.vActive;
    r.minVerticalSyncOffsetClocks = r.maxVerticalSyncOffsetClocks = m.vSyncStart - m.vActive;
    r.minVerticalPulseWidthClocks = r.maxVerticalPulseWidthClocks = m.vSyncEnd - m.vSyncStart;
    r.maxNumLinks = 1;
    r.supportedPixelEncoding = kIOPixelEncodingRGB444;
    r.supportedBitsPerColorComponent = kIOBitsPerColorComponent8 | kIOBitsPerColorComponent10;
    r.supportedColorimetryModes = kIOColorimetryNativeRGB | kIOColorimetryBT2020;
    r.supportedDynamicRangeModes = kIODynamicRangeSDR | kIODynamicRangeHDR10;
}
// A probe record's code as text: four printable characters as 'abcd', else hex.
int codeText(char *out, size_t size, uint32_t code) {
    char c[4] = {char(code >> 24), char(code >> 16), char(code >> 8), char(code)};
    bool printable = true;
    for (char ch : c) printable = printable && ch >= 0x20 && ch < 0x7f;
    if (printable) return snprintf(out, size, "'%c%c%c%c'", c[0], c[1], c[2], c[3]);
    return snprintf(out, size, "0x%x", code);
}
enum ProbeKind : uint32_t { ProbeGet, ProbeSet, ProbeConnGet, ProbeConnSet };
const char *const probeKindName[] = {"get", "set", "cget", "cset"};
}

const BsxeKmsHeadOps BigSurfHeadFramebuffer::testOps = {
    &BigSurfHeadFramebuffer::testSnapshot, &BigSurfHeadFramebuffer::testSetMode, &BigSurfHeadFramebuffer::testDisable,
    &BigSurfHeadFramebuffer::testPower, &BigSurfHeadFramebuffer::testFlip, &BigSurfHeadFramebuffer::testVblankEnable,
    &BigSurfHeadFramebuffer::testBacklight, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
// no check, backlightInfo, sdp, setModeFormat, gamma, cursor or setModeSource (KmsHead: Unsupported)

bool BigSurfHeadFramebuffer::start(IOService *provider) {
    if (started_ || !slot_ || slot_ >= kBsxeKmsSlots) return false;
    setProperty("IOFBDependentIndex", uint64_t(slot_), 32);
    setProperty("IOFBDependentID", dependent_, 64);
    setProperty("BigSurfHeadSlot", uint64_t(slot_), 32);
    test_ = bootArg("bigsurf-head-test") == 1;
    const int edid = bootArg("bigsurf-edid", 1);
    edid_ = edid == 1 || edid == 2;
    // #128: the experiments act on the test head only; each serves its EDID to IODisplay.
    const int hdr = test_ ? bootArg("bigsurf-hdr-test") : 0;
    hdr_ = hdr == 1 || hdr == 2 || hdr == 3;
    appleXdr_ = hdr == 2 || hdr == 3;
    // bigsurf-edr-vsdb requests CoreDisplay's legacy type-1 block only for an Apple sink with no native SDP type.
    // The XDR test head carries its native type-2 declaration, so the switch is a readout-only no-op for that sink.
    edrVsdbNits_ = edrvsdb::maxNitsFromSwitch(bootArg("bigsurf-edr-vsdb"));
    kms_.setVrrOffer(!test_ && bootArg("bigsurf-vrr") == 1);   // #838 VRR6
    if (hdr == 3 && !edrVsdbNits_) edrVsdbNits_ = edrvsdb::kDefaultMaxNits;
    if (hdr != 3 && test_) edrVsdbNits_ = 0;
    kms_.setEdrVsdb(edrVsdbNits_);
    depth10_ = test_ && (hdr_ || bootArg("bigsurf-depth10-test") == 1);
    if (depth10_) edid_ = true;
    // bigsurf-hdr10=<slot mask> (bit n = slot n) offers HDR10 twins on a real head (KmsHead::setHdr10Offer)
    // and serves the Studio Display XDR under its alias product ID. HDR10 needs the 30 bpp pipe and the 'l10r' depth,
    // so the bit includes what bigsurf-depth10 asks for the slot.
    hdr10Real_ = !test_ && ((unsigned(bootArg("bigsurf-hdr10")) >> slot_) & 1u);
    kms_.setHdr10Offer(hdr10Real_);
    depthReal_ = !test_ && (hdr10Real_ || ((unsigned(bootArg("bigsurf-depth10")) >> slot_) & 1u));
    edrL10r_ = !test_ && BigSurfDisplay::edrL10rSlot(bootArg("bigsurf-edr-l10r"), slot_);
    // #128 X5b/X6b: the accelerator's AGDC lists 'l10r' for this head only when it takes 'l10r' surfaces (a
    // bigsurf-edr-l10r head flips 'l10r' pins at any depth, flipFormatOk; the depth10 test head copies them at depth
    // 1); every other head lists 'BGRA' alone, so CoreDisplay converts EDR compositions to 'BGRA' for it instead of
    // flipping 'l10r' it would refuse. #719: a bigsurf-depth10 head lists it from its bind, while its current mode
    // runs a 30 bpp pipe (publishL10r); AGDC 0x711 answers no head before it has a current mode.
    l10rListed_ = listsL10r();
    setProperty(bsaccel::kScanoutL10rKey, l10rListed_);
    // #604: IOFramebuffer::open reads the gamma format before the first table (GammaTable.hpp). The test head has no
    // CRTC: it keeps the base's refusal.
    gamma_ = !test_ && BigSurfDisplay::gammaEnabled(bootArg(bsaccel::kGammaBootArg));
    kms_.allowGamma(gamma_);
    if (gamma_) {
        setProperty(kIOFBGammaWidthKey, uint64_t(BigSurfDisplay::kGammaWidth), 32);
        setProperty(kIOFBGammaCountKey, uint64_t(kBsxeKmsGammaEntries), 32);
    }
    bool ok = kms_.init({this, &BigSurfHeadFramebuffer::kmsConnect, &BigSurfHeadFramebuffer::kmsVBL,
                         &BigSurfHeadFramebuffer::kmsDead, &BigSurfHeadFramebuffer::kmsBound}) &&
              procs_.init() && (gate_ = IOWorkLoop::workLoop()) != nullptr &&
              (ownerLock_ = IOLockAlloc()) != nullptr;
    if (ok && !offlineAperture_)
        ok = (offlineAperture_ = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, 4096, 4096)) != nullptr;
    if (ok) bzero(offlineAperture_->getBytesNoCopy(), 4096);
    if (ok && probing()) ok = (probeLock_ = IOLockAlloc()) != nullptr;
    if (ok && hdr_) {
        IODisplayTimingRangeV2 range;
        testRange(range, testMode);
        OSData *data = OSData::withBytes(&range, sizeof(range));
        ok = data != nullptr;
        if (ok) { setProperty(kIOFBTimingRangeKey, data); data->release(); }
    }
    if (depth10_) setProperty("BigSurfHeadExperiment", hdr == 3 ? "apple-xdr-sdp" : appleXdr_ ? "apple-xdr" : hdr_ ? "hdr10" : "depth10");
    if (ok && test_) {
        clock_interval_to_absolutetime_interval(16666667, 1, &testPeriod_);
        testLoop_ = IOWorkLoop::workLoop();
        testTimer_ = testLoop_ ? IOTimerEventSource::timerEventSource(this, &BigSurfHeadFramebuffer::testTick) : nullptr;
        ok = testTimer_ && testLoop_->addEventSource(testTimer_) == kIOReturnSuccess;
        if (ok) ok = gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(BindTest)) == kIOReturnSuccess;
        kmsLive_ = ok;
    }
    if (!ok || !super::start(provider)) { releaseAll(); return false; }
    started_ = true;
    setProperty("BigSurfHeadBackend", test_ ? "test" : "kms");
    registerService();
    return true;
}
void BigSurfHeadFramebuffer::endVBL() {
    if (!procs_.ready()) return;
    procs_.lock();
    if (kmsEnabled_) { kmsEnabled_ = false; kms_.vblankEnable(false); }
    kmsLive_ = false;
    procs_.unlock();
}
void BigSurfHeadFramebuffer::detachOwner() {
    if (!ownerLock_) { owner_ = nullptr; return; }
    IOLockLock(ownerLock_);
    owner_ = nullptr;
    IOLockUnlock(ownerLock_);
}
void BigSurfHeadFramebuffer::notifyOwnerOnlineChanged() {
    if (test_ || !ownerLock_) return;
    IOLockLock(ownerLock_);
    BigSurfIntelFramebuffer *owner = owner_;
    if (owner) owner->retain();
    IOLockUnlock(ownerLock_);
    if (owner) {
        owner->externalOnlineChanged();
        owner->release();
    }
}
void BigSurfHeadFramebuffer::releaseAll() {
    const bool wasOnline = kms_.online();
    endVBL();
    if (gate_ && kms_.bound()) {
        gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Unbind));
        if (wasOnline && !kms_.online()) notifyOwnerOnlineChanged();
    }
    procs_.clear();
    if (testTimer_) { testTimer_->cancelTimeout(); testLoop_->removeEventSource(testTimer_); testTimer_->release(); testTimer_ = nullptr; }
    if (testLoop_) { testLoop_->release(); testLoop_ = nullptr; }
    if (buffer_) { buffer_->release(); buffer_ = nullptr; }
    dropSpare();
    width_ = height_ = 0; pitch_ = 0;
}
// Unbinds (a flip still armed completes once), ends the registrations.
void BigSurfHeadFramebuffer::stop(IOService *provider) {
    started_ = false;
    releaseAll();
    super::stop(provider);
}
void BigSurfHeadFramebuffer::free() {
    releaseAll();
    if (ownerLock_) { IOLockFree(ownerLock_); ownerLock_ = nullptr; }
    if (gate_) { gate_->release(); gate_ = nullptr; }
    kms_.free();
    procs_.free();
    if (probeLock_) { IOLockFree(probeLock_); probeLock_ = nullptr; }
    if (offlineAperture_) { offlineAperture_->release(); offlineAperture_ = nullptr; }
    super::free();
}
// Everything that calls a bridge op except power and vblankEnable runs here,
// so the latched snapshot, the head buffer and the flip records change in order.
IOReturn BigSurfHeadFramebuffer::gateAction(OSObject *owner, void *op, void *arg, void *which, void *) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(owner);
    switch (uintptr_t(op)) {
    case Unbind: {
        const bool wasBound = self->kms_.bound();
        if (wasBound && !self->wantOn_) self->kms_.power(true); // before unbind: nothing can light the head after it
        self->wantOn_ = true;
        self->kms_.unbind();
        if (wasBound) self->removeProperty("BigSurfKmsHead");   // after unbind drains callbacks (#675)
        self->depth_ = 0;
        if (self->format_ != kBsxeKmsFormatBGRA) {
            self->format_ = kBsxeKmsFormatBGRA; ++self->depthSets_;
            if (self->depthReal_) self->publishDepth();
            if (self->edrL10r_) self->publishHeadFormat();
        }
        self->cursor_.reset(); self->publishCursor();
        self->publishL10r();
        self->publishTiming();
        self->applyPowerFloor();
        return kIOReturnSuccess;
    }
    case BindNub: {
        const IOReturn result = self->kms_.bind(static_cast<IOService *>(arg), self->slot_, nullptr, 0, self->depthReal_);
        if (result == kIOReturnSuccess) self->wantOn_ = true;
        if (result == kIOReturnSuccess && self->gamma_) { self->gammaState_.resend(self->kms_); self->publishGamma(); }
        if (result == kIOReturnSuccess && self->depthReal_ && self->kms_.version() < 5 && !self->depthLogged_) {
            self->depthLogged_ = true;
            IOLog("BigSurfHeadFramebuffer: slot %u bigsurf-depth10 needs bridge contract 5, bound %u: one depth\n",
                  unsigned(self->slot_), unsigned(self->kms_.version()));
        }
        if (result == kIOReturnSuccess && self->depthReal_) self->publishDepth();
        if (result == kIOReturnSuccess && self->edrL10r_) {
            if (self->kms_.version() < 5)
                IOLog("BigSurfHeadFramebuffer: slot %u bigsurf-edr-l10r needs bridge contract 5, bound %u: 'BGRA' only\n",
                      unsigned(self->slot_), unsigned(self->kms_.version()));
            self->publishHeadFormat();
        }
        self->publishL10r();
        if (result == kIOReturnSuccess && !self->l10rBound_) {   // the first bind's listing is not a change
            self->l10rBound_ = true;
            // Published from the first bind, so a reading of 0 tells "no change yet" from a driver without the count.
            self->setProperty("BigSurfScanoutL10rChanges", uint64_t(self->l10rChanges_), 32);
        }
        self->publishTiming();
        self->applyPowerFloor();
        return result;
    }
    case BindTest: {
        const IOReturn result = self->kms_.bindLocal(&BigSurfHeadFramebuffer::testBind,
                                                     &BigSurfHeadFramebuffer::testUnbind, self, self->slot_, nullptr, 0);
        if (self->edrVsdbNits_) self->publishTiming();   // #128 X6d: BigSurfEDRVSDB of the first latch
        return result;
    }
    case CursorImage: {
        const IOReturn result = self->cursor_.setImage(*self, self->kms_, arg);
        self->publishCursor();
        return result;
    }
    case CursorState: {
        const auto *position = static_cast<const BigSurfDisplay::CursorPosition *>(arg);
        const bool wasVisible = self->cursor_.visible;
        const IOReturn result = self->cursor_.setState(self->kms_, position->x, position->y, position->visible);
        if (wasVisible != self->cursor_.visible || result != kIOReturnSuccess) self->publishCursor();
        return result;
    }
    case Sdp:
        // The packed request is Intel's type-1 layout. A native type-2 declaration selects another protocol whose
        // payload is not interchangeable, so refuse before the bridge can place these bytes in the GMP slot.
        if (self->kms_.edrSdpType() != 1) return kIOReturnUnsupported;
        return self->kms_.sdp(static_cast<const bsaccel::EdrSdpRequest *>(arg)->sdp);
    case Gamma: {
        auto args = static_cast<const BigSurfDisplay::GammaArgs *>(arg);
        const IOReturn result = BigSurfDisplay::setGammaTable(self->kms_, self->gammaState_, args->channels, args->count,
                                                              args->width, args->data);
        self->publishGamma();
        return result;
    }
    case GammaRequest: {
        const IOReturn result = BigSurfDisplay::setGammaRequest(self->kms_, self->gammaState_,
                                                                static_cast<const bsaccel::GammaRequest *>(arg));
        self->publishGamma();
        return result;
    }
    case Latch: {
        const bool hadTwin = self->kms_.twinCurrent(), hadHdr10 = self->kms_.hdr10Current();
        const IOReturn result = self->kms_.latch();
        if (result == kIOReturnSuccess && !self->test_) {
            // Keep the committed scanout buffer and bridge HDR10/VRR state aligned with the latched mode (#675):
            // when link-training fallback lowers pipeBpp from 30 to 24 or a snapshot withdraws HDR10/VRR twins,
            // recommit the current timing at its clamped depth and updated twin flags so 'BGRA' replaces 'l10r'.
            IODisplayModeID cur = KmsHead::offlineMode;
            if (self->kms_.hasCurrentMode() && self->kms_.currentMode(&cur) == kIOReturnSuccess && cur != KmsHead::offlineMode) {
                const IOIndex max = self->maxDepth(cur);
                const IOIndex nextDepth = self->depth_ <= max ? self->depth_ : max;
                if (nextDepth != self->depth_ || hadTwin != self->kms_.twinCurrent() || hadHdr10 != self->kms_.hdr10Current())
                    self->setModeGated(cur, nextDepth);
            } else {
                self->depth_ = 0;
                if (self->format_ != kBsxeKmsFormatBGRA) {
                    if (self->buffer_) bzero(self->buffer_->getBytesNoCopy(), self->buffer_->getLength());
                    self->format_ = kBsxeKmsFormatBGRA; ++self->depthSets_;
                    if (self->depthReal_) self->publishDepth();
                    if (self->edrL10r_) self->publishHeadFormat();
                }
            }
        }
        self->publishL10r();
        self->publishTiming();
        return result;
    }
    case SetMode: {
        auto args = static_cast<ModeArgs *>(arg);
        const IOReturn result = self->setModeGated(args->mode, args->depth);
        self->publishL10r();
        self->publishTiming();
        if (self->probing()) self->probeModeSet(args->mode, args->depth, result);
        return result;
    }
    case Power: return self->kmsPower(arg != nullptr);
    case Flip: {
        if (which) static_cast<bsaccel::FlipGateTicks *>(which)->acquired = mach_absolute_time();
        auto r = static_cast<bsaccel::FlipRequest *>(arg);
        if (!self->flipFormatOk(r->pin, r->format)) return kIOReturnUnsupported;
        // #128 X5b-2: a pin carries its own format; the head buffer (pin null) shows what copies put there.
        return BigSurfDisplay::kmsFlip(self->kms_, *r, r->pin ? r->format : self->format_);
    }
    case Copy: case Info: {
        if (!self->buffer_) return kIOReturnNotReady;
        void *bytes = self->buffer_->getBytesNoCopy();
        const uint64_t length = self->buffer_->getLength();
        if (uintptr_t(op) == Info) {
            self->publishCursor();   // snapshot counters without registry allocation on each motion
            auto request = static_cast<NVRMVramRequest *>(arg);
            request->actualSize = length; request->kva = bytes;
            request->width = self->width_; request->height = self->height_; request->pitch = uint32_t(self->pitch_);
            return kIOReturnSuccess;
        }
        auto request = static_cast<bsaccel::CopyRequest *>(arg);
        if (!self->test_) {   // #128 X5b/X6b: a real head's copy into its buffer, or a switch of the buffer's format
            using BigSurfDisplay::CopyRoute;
            const bool follow = self->edrL10r_ && self->depth_ == 0 && self->kms_.version() >= 5;
            const CopyRoute route = BigSurfDisplay::copyRoute(request->format, self->format_, follow);
            if (route == CopyRoute::Refuse) return kIOReturnUnsupported;
            if (route == CopyRoute::Switch) return self->copySwitch(*request);
        } else if (!self->copyFormatOk(request->format)) return kIOReturnUnsupported;
        bsaccel::CopyDestination dst{bytes, length, self->width_, self->height_, self->pitch_, self->format_};
        return bsaccel::copyScanout(*request, dst) ? kIOReturnSuccess : kIOReturnBadArgument;
    }
    default: (void)which; return kIOReturnBadArgument;
    }
}
// On the gate. A listed mode gets a new head buffer that the blocking
// modeset puts on the plane; the old one is dropped after it (the bridge holds
// its own reference while a plane scans it). The offline mode disables the CRTC.
IOReturn BigSurfHeadFramebuffer::setModeGated(IODisplayModeID mode, IOIndex depth) {
    // #128 X5a, test head: depth 1 (30-bit) has depth 0's 4-byte pixels, so the head buffer and the mode set are the
    // same. #128 X5b-2 (PLAN-x5b.md 5.4), real head under bigsurf-depth10: depth 1 is an 'l10r' head buffer, and a
    // depth change of the current mode is a new zero-filled buffer in that format set with the same mode index
    // (Linux commits a plane update; the pipe depth follows the deep bind, not the depth in use).
    if (depth < 0 || depth > maxDepth(mode)) return kIOReturnUnsupported;
    const uint32_t format = depthFormat(depth);
    if (mode == KmsHead::currentAlias) {
        // The depth in use already has this format (a bigsurf-edr-l10r head buffer may follow its copies to another).
        if (format == depthFormat(depth_) || !buffer_ || kms_.currentMode(&mode) != kIOReturnSuccess || mode == KmsHead::offlineMode) {
            depth_ = depth;
            return kIOReturnSuccess;
        }
    }
    if (mode == KmsHead::offlineMode && !kms_.online()) {
        const IOReturn result = kms_.bound() ? kms_.disable() : kIOReturnSuccess;
        if (result == kIOReturnSuccess && buffer_) { buffer_->release(); buffer_ = nullptr; width_ = height_ = 0; pitch_ = 0; }
        if (result == kIOReturnSuccess) {
            dropSpare();
            depth_ = 0;
            if (format_ != kBsxeKmsFormatBGRA) {
                format_ = kBsxeKmsFormatBGRA; ++depthSets_;
                if (depthReal_) publishDepth();
                if (edrL10r_) publishHeadFormat();
            }
        }
        return result;
    }
    // An HDR10 twin takes the 'l10r' head buffer only. Under the twin the sink reads every code as ST 2084,
    // and WindowServer's ST 2084 surfaces are 'l10r'; a 'BGRA' buffer's SDR codes would be shown as HDR luminance.
    unsigned modeAt = 0; bool hdr10 = false;
    if (kms_.modeIndex(mode, modeAt, nullptr, &hdr10) && hdr10 && format != kBsxeKmsFormatL10R) return kIOReturnUnsupported;
    uint32_t width = 0, height = 0, epoch = 0; uint64_t pitch = 0;
    if (!kms_.geometry(mode, width, height, pitch, epoch)) return kIOReturnUnsupported;
    IODisplayModeID current = 0;
    // #991: a joined mode and its VRR twin share the timing and can keep the current plane.
    const bool keepBuffer = buffer_ && format == format_ && pitch == pitch_ && width == width_ && height == height_ &&
        (mode & KmsHead::idJoined) && kms_.currentMode(&current) == kIOReturnSuccess &&
        (mode ^ current) == KmsHead::idTwin;
    IOBufferMemoryDescriptor *buffer = buffer_;
    if (!keepBuffer) {
        const uint64_t bytes = (pitch * height + 4095) & ~4095ULL;
        buffer = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, bytes, 4096);
        if (!buffer) return kIOReturnNoMemory;
        bzero(buffer->getBytesNoCopy(), bytes);
    }
    const uint32_t staleBefore = kms_.staleTaken();
    const IOReturn result = kms_.setMode(epoch, mode, buffer, pitch, nullptr, format);
    if (kms_.staleTaken() != staleBefore) {   // #570: the latched epoch's request taken with the newer epoch
        char text[48];
        snprintf(text, sizeof text, "taken %u epoch %u", unsigned(kms_.staleTaken()), unsigned(epoch));
        setProperty("BigSurfStaleModeSets", text);
    }
    if (result != kIOReturnSuccess) { if (!keepBuffer) buffer->release(); return result; }
    if (!keepBuffer && buffer_) buffer_->release();
    buffer_ = buffer; width_ = width; height_ = height; pitch_ = pitch; depth_ = depth;
    if (format != format_) { format_ = format; ++depthSets_; }
    if (!keepBuffer) dropSpare();   // the other format's buffer was of the old geometry
    if (depthReal_) publishDepth();
    if (edrL10r_) publishHeadFormat();
    if (!test_) kms_.ifLive([](void *p) { static_cast<BigSurfHeadFramebuffer *>(p)->setProperty("BigSurfKmsHead", "bound"); }, this);
    return kIOReturnSuccess;
}
// #128 X5b/X6b, on the gate (ScanoutFormat.hpp CopyRoute::Switch): the copy goes into the spare buffer, which is off
// the plane, and one blocking setModeFormat of the current mode puts it on the plane in the copy's format (Linux
// commits a plane update: same mode and connector, PLAN-x5b.md 5.4). The plane shows the old buffer in the old format
// until that commit latches and the new frame in the new format from then on; the old buffer becomes the spare. A
// refused commit leaves the head as it was and the copy refused (a dropped frame).
IOReturn BigSurfHeadFramebuffer::copySwitch(const bsaccel::CopyRequest &request) {
    IODisplayModeID mode = 0;
    uint32_t width = 0, height = 0, epoch = 0; uint64_t pitch = 0;
    if (kms_.currentMode(&mode) != kIOReturnSuccess || mode == KmsHead::offlineMode ||
        !kms_.geometry(mode, width, height, pitch, epoch) || width != width_ || height != height_ || pitch != pitch_)
        return kIOReturnNotReady;
    const uint64_t bytes = buffer_->getLength();
    if (!spare_ || spare_->getLength() < bytes) {
        dropSpare();
        if (!(spare_ = IOBufferMemoryDescriptor::withOptions(kIODirectionInOut, bytes, 4096))) return kIOReturnNoMemory;
    }
    bsaccel::CopyDestination dst{spare_->getBytesNoCopy(), spare_->getLength(), width_, height_, pitch_, request.format};
    if (!bsaccel::copyScanout(request, dst)) return kIOReturnBadArgument;
    const IOReturn result = kms_.setMode(epoch, mode, spare_, pitch_, nullptr, request.format);
    if (result != kIOReturnSuccess) { ++switchFailures_; publishHeadFormat(); return result; }
    IOBufferMemoryDescriptor *shown = spare_;
    spare_ = buffer_; buffer_ = shown;
    format_ = request.format; ++formatSwitches_;
    publishHeadFormat();
    if (!test_) kms_.ifLive([](void *p) { static_cast<BigSurfHeadFramebuffer *>(p)->setProperty("BigSurfKmsHead", "bound"); }, this);
    return kIOReturnSuccess;
}
// #762: both callbacks run on the same gate as image lifetime, modeset, power and unbind.
IOReturn BigSurfHeadFramebuffer::setCursorImage(void *image) {
    return gate_ ? gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(CursorImage), image)
                 : kIOReturnUnsupported;
}
IOReturn BigSurfHeadFramebuffer::setCursorState(SInt32 x, SInt32 y, bool visible) {
    BigSurfDisplay::CursorPosition position{x, y, visible};
    return gate_ ? gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(CursorState), &position)
                 : kIOReturnUnsupported;
}
void BigSurfHeadFramebuffer::publishCursor() {
    char text[256]; cursor_.text(text, sizeof(text)); setProperty("BigSurfCursor", text);
}

// #604: IOGraphics' table (updateGammaTable, already in the published format) to the head, one bridge call each.
IOReturn BigSurfHeadFramebuffer::gammaGated(UInt32 channels, UInt32 count, UInt32 width, const void *data) {
    if (!started_ || !gate_) return kIOReturnNotReady;
    BigSurfDisplay::GammaArgs args{channels, count, width, data};
    return gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Gamma), &args);
}
IOReturn BigSurfHeadFramebuffer::setGammaTable(UInt32 channels, UInt32 count, UInt32 width, void *data) {
    if (!gamma_) return super::setGammaTable(channels, count, width, data);   // as without the switch
    return gammaGated(channels, count, width, data);
}
IOReturn BigSurfHeadFramebuffer::setGammaTable(UInt32 channels, UInt32 count, UInt32 width, void *data, bool sync) {
    if (!gamma_) return super::setGammaTable(channels, count, width, data, sync);
    return gammaGated(channels, count, width, data);   // the bridge's commit lands at a vblank either way
}
// "BigSurfGamma" (bigsurf-gamma=1): the tables the head took, refused and failed, and the bridge's last answer.
void BigSurfHeadFramebuffer::publishGamma() {
    char text[192];
    BigSurfDisplay::gammaText(gammaState_, text, sizeof(text));
    setProperty("BigSurfGamma", text);
}
// "BigSurfHeadFormat" (bigsurf-edr-l10r heads): the head buffer's format, its format switches and refused switches.
void BigSurfHeadFramebuffer::publishHeadFormat() {
    char text[64];
    const uint32_t f = format_;
    snprintf(text, sizeof text, "format=%c%c%c%c switches=%u failed=%u", char(f >> 24), char(f >> 16), char(f >> 8),
             char(f), unsigned(formatSwitches_), unsigned(switchFailures_));
    setProperty("BigSurfHeadFormat", text);
}
void BigSurfHeadFramebuffer::publishTiming() {
    const uint8_t sdpType = kms_.edrSdpType();
    if (sdpType && sdpType != edrvsdb::kConflictingSdpTypes)
        setProperty("BigSurfEDRSDPType", uint64_t(sdpType), 32);
    else
        removeProperty("BigSurfEDRSDPType");
    if (edrVsdbNits_) {
        char text[64];
        const char *state = kms_.edrVsdbAdded() ? "added-type-1" : sdpType == 1 ? "native-type-1" :
                            sdpType == 2 ? "native-type-2" : sdpType == edrvsdb::kConflictingSdpTypes ?
                            "conflicting-types" : "not-added";
        snprintf(text, sizeof text, "%s max=%u", state, unsigned(edrVsdbNits_));
        setProperty("BigSurfEDRVSDB", text);
    } else {
        removeProperty("BigSurfEDRVSDB");
    }
    if (hdr10Real_) {
        // "BigSurfHDR10": the offer as macOS sees it. alias: the EDID is served as product 0xae40 (XdrAlias.hpp);
        // modes: HDR10 twins listed (0: the bridge flags none, see hdr10-offered in its report); current: the
        // current mode was set through one, so the bridge signals HDR10.
        char text[64];
        snprintf(text, sizeof text, "alias=%s modes=%u current=%u", kms_.hdr10Aliased() ? "ae40" : "none",
                 kms_.hdr10Modes(), unsigned(kms_.hdr10Current()));
        setProperty("BigSurfHDR10", text);
    }
    if (!hdr_) {   // #838, #1028: the IOFBTimingRange of the VRR and HDR10 twins (the HDR test head keeps its own)
        IODisplayTimingRangeV2 range;
        if (kms_.timingRange(range)) {
            if (OSData *data = OSData::withBytes(&range, sizeof(range))) { setProperty(kIOFBTimingRangeKey, data); data->release(); }
        } else {
            removeProperty(kIOFBTimingRangeKey);
        }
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
// The vblank event is enabled while a registration is (Linux
// vblank_disable_immediate); under procs_'s lock, which done never takes.
void BigSurfHeadFramebuffer::updateVBLLocked() {
    const bool want = kmsLive_ && procs_.vblWanted();
    if (want != kmsEnabled_) { kmsEnabled_ = want; kms_.vblankEnable(want); }
}
void BigSurfHeadFramebuffer::kmsVBL(void *ctx, uint64_t) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(ctx);
    self->procs_.lock();
    self->procs_.dispatchVBL();
    self->updateVBLLocked();
    self->procs_.unlock();
}
void BigSurfHeadFramebuffer::kmsConnect(void *ctx) { static_cast<BigSurfHeadFramebuffer *>(ctx)->raiseConnect(); }
// Hotplug work thread, once per failure (bsxe_kms.h): DP link status stayed bad after the bridge's one recommit
// (intel_dp_retrain_link / bsxe_kms_client_hotplug). Does not sleep or call back into the bridge (#675).
void BigSurfHeadFramebuffer::kmsDead(void *ctx, int32_t reason) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(ctx);
    self->setProperty("BigSurfKmsHead", "dark");
    IOLog("BigSurfHeadFramebuffer: slot %u KMS head dark reason=%d\n", unsigned(self->slot_), int(reason));
}
// On gate_ inside KmsHead::finishBind, after the initial latch and before its connect. Slot-0 clamshell updates run
// after gate_ releases in bindGpu so head and panel work loops never nest (#626).
void BigSurfHeadFramebuffer::kmsBound(void *ctx) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(ctx);
    if (self->test_) return;
    self->kms_.ifLive([](void *p) { static_cast<BigSurfHeadFramebuffer *>(p)->setProperty("BigSurfKmsHead", "bound"); }, self);
}
void BigSurfHeadFramebuffer::raiseConnect() {
    procs_.raiseConnect();
    publishRaises();
}
void BigSurfHeadFramebuffer::publishRaises() {
    procs_.lock();
    const uint32_t handed = procs_.connectsHanded(), dropped = procs_.connectsDropped();
    procs_.unlock();
    BigSurfDisplay::publishConnectRaises(this, handed, dropped);
}
// "BigSurfDisplayBindGpu" (BigSurfAccel, per pipe): bsxeKmsBind, or null to
// unbind. The test head keeps its local backend.
IOReturn BigSurfHeadFramebuffer::bindGpu(IOService *nub) {
    if (!started_ || !gate_) return kIOReturnNotReady;
    if (test_) return kIOReturnSuccess;
    const bool wasOnline = kms_.online();
    if (kms_.bound()) {
        endVBL(); // no vblankEnable reaches an unbound head
        gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Unbind));
        if (!nub && wasOnline != kms_.online()) notifyOwnerOnlineChanged();
        raiseConnect(); // offline now
    }
    if (!nub) return kIOReturnSuccess;
    const IOReturn result = gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(BindNub), nub);
    if (result == kIOReturnSuccess) { procs_.lock(); kmsLive_ = true; updateVBLLocked(); procs_.unlock(); }
    if (wasOnline != kms_.online()) notifyOwnerOnlineChanged();
    return result;
}
IOReturn BigSurfHeadFramebuffer::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) {
    if (name && name->isEqualTo(bsaccel::kBindGpuSelector)) return bindGpu(static_cast<IOService *>(p1));
    if (name && name->isEqualTo(bsaccel::kFlipSelector)) {
        auto request = static_cast<bsaccel::FlipRequest *>(p1);
        if (!request || !BigSurfDisplay::flipVersionOk(request->version) || !request->done) return kIOReturnBadArgument;
        if (!started_ || !gate_) return kIOReturnNotReady;
        if (p2) static_cast<bsaccel::FlipGateTicks *>(p2)->enter = mach_absolute_time();
        return gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Flip), p1, p2);
    }
    if (name && name->isEqualTo(bsaccel::kEdrSdpSelector)) {   // #128 X6e: BigSurfAGDC's 0x713, to the bridge
        auto request = static_cast<const bsaccel::EdrSdpRequest *>(p1);
        if (!request || request->version != bsaccel::kEdrSdpRequestVersion) return kIOReturnBadArgument;
        if (!started_ || !gate_) return kIOReturnNotReady;
        return gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Sdp), p1);
    }
    if (name && name->isEqualTo(bsaccel::kGammaSelector)) {   // #604
        if (!gamma_) return kIOReturnUnsupported;
        if (!BigSurfDisplay::gammaRequestOk(static_cast<const bsaccel::GammaRequest *>(p1))) return kIOReturnBadArgument;
        if (!started_ || !gate_) return kIOReturnNotReady;
        return gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(GammaRequest), p1);
    }
    if (name && (name->isEqualTo(NVRM_VRAM_FN_ALLOC) || name->isEqualTo(NVRM_VRAM_FN_FREE))) return kIOReturnUnsupported;
    const bool info = name && name->isEqualTo(NVRM_VRAM_FN_SCANOUT);
    const bool copy = name && name->isEqualTo(bsaccel::kCopySelector);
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
    }
    if (!gate_) return kIOReturnNotReady;
    return gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(info ? Info : Copy), p1);
}
IOReturn BigSurfHeadFramebuffer::registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref, void **handle) {
    const IOReturn result = procs_.add(type, proc, target, ref, handle);
    if (result == kIOReturnSuccess && type == kIOFBVBLInterruptType) { procs_.lock(); updateVBLLocked(); procs_.unlock(); }
    if (result == kIOReturnSuccess && type == kIOFBConnectInterruptType) publishRaises();   // #595: a pending raise
    return result;
}
IOReturn BigSurfHeadFramebuffer::unregisterInterrupt(void *handle) {
    const IOReturn result = procs_.remove(handle);
    if (result == kIOReturnSuccess) { procs_.lock(); updateVBLLocked(); procs_.unlock(); }
    return result;
}
IOReturn BigSurfHeadFramebuffer::setInterruptState(void *handle, UInt32 state) {
    const IOReturn result = procs_.setState(handle, state);
    if (result == kIOReturnSuccess) { procs_.lock(); updateVBLLocked(); procs_.unlock(); publishRaises(); }
    return result;
}
// #107 ext2: slot 0's registration (BigSurfFramebuffer.cpp initForPM, #119):
// Register the same IONDRVFramebuffer power flags as slot 0, once even if open
// runs again after a WindowServer restart. Then set the clamp and the floor
// on the gate where binds change it.
IOReturn BigSurfHeadFramebuffer::enableController() {
    if (!started_) return kIOReturnNotReady;
    if (gate_ && !pmInit_) {
        pmInit_ = true;
        const bool systemSleep = bootArg("bigsurf-s4") == 1 || bootArg("bigsurf-s0ix") == 1;
        const IOPMPowerFlags hold = systemSleep ? 0 : kIOPMPreventSystemSleep;
        IOPMPowerState states[powerStates] = {
            {kIOPMPowerStateVersion1, hold, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
            {kIOPMPowerStateVersion1, hold, 0, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
            {kIOPMPowerStateVersion1, IOPMDeviceUsable | hold, IOPMPowerOn, IOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
        };
        registerPowerDriver(this, states, powerStates);
        temporaryPowerClampOn();
        gate_->runAction(&BigSurfHeadFramebuffer::powerRegisteredAction, this);
    }
    return kIOReturnSuccess;
}
IOReturn BigSurfHeadFramebuffer::powerRegisteredAction(OSObject *owner, void *, void *, void *, void *) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(owner);
    self->pmRegistered_ = true;
    self->applyPowerFloor();
    return kIOReturnSuccess;
}
// On the gate: changePowerStateTo only queues a PM request.
void BigSurfHeadFramebuffer::applyPowerFloor() {
    if (!pmRegistered_) return;
    const unsigned floor = kms_.bound() ? 1 : 2;
    if (floor == pmFloor_) return;
    pmFloor_ = floor;
    changePowerStateTo(floor);
}
// On the gate: one blocking commit of crtc_state->active through the bridge
// (slot 0's kmsPower, #119 stage 2). Off: Linux disables the pipe and the DP
// link; on: a full modeset of the mode the CRTC kept, the link trained again.
// Flips while off are refused (-ENODEV) and BigSurfAccel copies; a mode set
// while off commits the CRTC inactive. A failure is not retried here: wantOn_
// stays true, so the next off and wake run again.
IOReturn BigSurfHeadFramebuffer::kmsPower(bool on) {
    if (!kms_.bound() || on == wantOn_) return kIOReturnSuccess;
    const IOReturn rc = kms_.power(on);
    wantOn_ = on || rc != kIOReturnSuccess;
    setProperty("BigSurfKmsPower", rc == kIOReturnSuccess ? (on ? "on" : "off") : (on ? "wake-failed" : "off-failed"));
    IOLog("BigSurfHeadFramebuffer: slot %u KMS power %u rc 0x%x\n", slot_, unsigned(on), unsigned(rc));
    return rc;
}
// kIOPowerAttribute on the family's power thread (checkPowerWork's 'pwrs'),
// with IONDRVFramebuffer::ndrvSetPowerState's events as slot 0 sends them:
// leaving 2 WillPowerOff ... DidPowerOff, entering 2 WillPowerOn ...
// DidPowerOn, 1 <-> 0 nothing. The family ignores the result.
IOReturn BigSurfHeadFramebuffer::setAttribute(IOSelect attribute, uintptr_t value) {
    if (probing() && attribute != kIOPowerAttribute) {
        probeAttribute(ProbeSet, attribute, value);
        if (attribute == kIOFBHDRMetaDataAttribute) probeMetadata(value);
    }
    if (attribute != kIOPowerAttribute || !pmInit_) return super::setAttribute(attribute, value);
    const unsigned state = value < 2 ? unsigned(value) : 2;
    if (state == pmState_) return kIOReturnSuccess;
    const bool on = state == 2;
    if (!on && pmState_ != 2) { pmState_ = state; return kIOReturnSuccess; }
    handleEvent(on ? kIOFBNotifyWillPowerOn : kIOFBNotifyWillPowerOff);
    pmState_ = state;
    gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Power), reinterpret_cast<void *>(uintptr_t(on)));
    handleEvent(on ? kIOFBNotifyDidPowerOn : kIOFBNotifyDidPowerOff);
    setProperty("BigSurfPowerState", uint64_t(state), 32);
    return kIOReturnSuccess;
}
unsigned long BigSurfHeadFramebuffer::maxCapabilityForDomainState(IOPMPowerFlags domain) {
    return domain & IOPMPowerOn ? powerStates - 1 : 0;
}
unsigned long BigSurfHeadFramebuffer::initialPowerStateForDomainState(IOPMPowerFlags domain) {
    return domain & IOPMPowerOn ? powerStates - 1 : 0;
}
unsigned long BigSurfHeadFramebuffer::powerStateForDomainState(IOPMPowerFlags domain) {
    return domain & IOPMPowerOn ? getPowerState() : 0;
}
bool BigSurfHeadFramebuffer::isConsoleDevice() { return false; }
// The head buffer as the aperture (IODeviceMemory::withRange is a cast of an
// IOMemoryDescriptor too). A non-contiguous aperture under IOGraphics is S2v's question.
// #559: an offline head without a head buffer answers one zeroed page, as a multi-port driver gives every framebuffer
// an aperture. IOFramebuffer::doSetup(true) of an offline head needs length >= 0 bytes (pixelInfo stays zero,
// IOFramebuffer.cpp:10682-10706, 10754-10762) and then publishes it as kIOFBSystemAperture and IOFBMemorySize (:10783);
// WindowServer maps it (IOFramebufferUserClient::clientMemoryForType, extCopyUserMemory :2597; null is
// kIOReturnBadArgument, its "Can't map framebuffer error(0xe00002c2)"), keeps the user client and sends
// kIOFBWSStartAttribute, which clears the head's fWsWait bit (:11349-11360) so the controller's connect changes
// reach WindowServer (:1884). Nothing scans it out: no pipe is taken until a sink's mode set gives a head buffer.
// An online head before its first mode set still answers null (the placeholder is shorter than its mode).
IODeviceMemory *BigSurfHeadFramebuffer::getApertureRange(IOPixelAperture aperture) {
    if (aperture != kIOFBSystemAperture) return nullptr;
    IOBufferMemoryDescriptor *range = buffer_ ? buffer_ : !kms_.online() ? offlineAperture_ : nullptr;
    if (!range) return nullptr;
    range->retain();
    return reinterpret_cast<IODeviceMemory *>(range);
}
IODeviceMemory *BigSurfHeadFramebuffer::getVRAMRange() { return getApertureRange(kIOFBSystemAperture); }
const char *BigSurfHeadFramebuffer::getPixelFormats() {
    return probing() ? IO32BitDirectPixels "\0" kIO30BitDirectPixels "\0" : IO32BitDirectPixels "\0";
}
IOItemCount BigSurfHeadFramebuffer::getDisplayModeCount() { return kms_.modeCount(); }
IOReturn BigSurfHeadFramebuffer::getDisplayModes(IODisplayModeID *modes) { return kms_.modes(modes); }
IOReturn BigSurfHeadFramebuffer::getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) {
    const IOReturn result = kms_.information(mode, info);
    if (result == kIOReturnSuccess) info->maxDepthIndex = maxDepth(mode);
    return result;
}
UInt64 BigSurfHeadFramebuffer::getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) { return 0; }
IOReturn BigSurfHeadFramebuffer::getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                                     IOPixelInformation *info) {
    if (depth < 0 || depth > maxDepth(mode) || aperture != kIOFBSystemAperture) return kIOReturnBadArgument;
    const IOReturn result = kms_.pixelInformation(mode, info);
    if (result != kIOReturnSuccess || !depth) return result;
    // #128 X5a: depth 1, "--RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB" (IOGraphicsTypes.h), DRM's XRGB2101010.
    info->bitsPerComponent = 10;
    info->componentMasks[0] = 0x3ff00000; info->componentMasks[1] = 0x000ffc00; info->componentMasks[2] = 0x000003ff;
    strlcpy(info->pixelFormat, kIO30BitDirectPixels, sizeof(info->pixelFormat));
    return result;
}
// IOFramebuffer::doSetup (IOFramebuffer.cpp:10691-10708, 25G241) and initFB (:9693-9708) pass the returned mode and
// depth straight to getPixelInformation. Latch commits a 'BGRA' replacement when pipeBpp drops below 30; offlineMode
// always reports depth 0 (#675).
IOReturn BigSurfHeadFramebuffer::getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) {
    if (!mode || !depth) return kIOReturnBadArgument;
    const IOReturn rc = kms_.currentMode(mode);
    const IOIndex max = rc == kIOReturnSuccess && *mode != KmsHead::offlineMode ? maxDepth(*mode) : 0;
    *depth = depth_ <= max ? depth_ : max;
    return rc;
}
IOReturn BigSurfHeadFramebuffer::getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) {
    if (!mode || !depth) return kIOReturnBadArgument;
    *depth = 0;
    return kms_.startupMode(mode);
}
// #595: the Default bit reaches WindowServer only from here (KmsHead::connectFlags); with it a connect change at
// boot leaves the head on its startup mode instead of CoreDisplay's choice (the XDR's 69 Hz mode in run K).
// "BigSurfConnectFlags": the calls IODisplay made (IODisplay.cpp:928) and the last one's mode, answer and result.
IOReturn BigSurfHeadFramebuffer::connectFlags(IOIndex index, IODisplayModeID mode, IOOptionBits *flags) {
    const IOReturn rc = index ? kIOReturnBadArgument : kms_.connectFlags(mode, flags);
    const uint32_t calls = __atomic_add_fetch(&connectFlagsCalls_, 1, __ATOMIC_RELAXED);
    char text[96];
    snprintf(text, sizeof text, "calls %u last 0x%x flags 0x%x rc 0x%x", unsigned(calls), unsigned(mode),
             rc == kIOReturnSuccess && flags ? unsigned(*flags) : 0u, unsigned(rc));
    setProperty("BigSurfConnectFlags", text);
    return rc;
}
IOReturn BigSurfHeadFramebuffer::setDisplayMode(IODisplayModeID mode, IOIndex depth) {
    if (!gate_) return kIOReturnNotReady;
    ModeArgs args{mode, depth};
    return gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(SetMode), &args);
}
IOItemCount BigSurfHeadFramebuffer::getConnectionCount() { return 1; }
IOReturn BigSurfHeadFramebuffer::getAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t *value) {
    // #125: IODisplay::readFramebufferEDID asks with a null value (IODisplay.cpp:862-864), as IOFramebuffer answers it
    // (IOFramebuffer.cpp:13333); the other null-value callers stay refused.
    if (!index && edid_ && attribute == kConnectionSupportsHLDDCSense)
        return kms_.hasEdid() ? kIOReturnSuccess : kIOReturnUnsupported;
    if (index || !value) return kIOReturnBadArgument;
    switch (attribute) {
    case kConnectionFlags: *value = 0; return kIOReturnSuccess;
    case kConnectionCheckEnable: case kConnectionEnable: *value = kms_.online(); return kIOReturnSuccess;
    case kConnectionChanged: {
        if (!kms_.bound()) return kIOReturnSuccess;
        const bool wasOnline = kms_.online();
        const IOReturn rc = gate_->runAction(&BigSurfHeadFramebuffer::gateAction, this, opArg(Latch));
        if (rc == kIOReturnSuccess && wasOnline != kms_.online()) notifyOwnerOnlineChanged();
        return rc;
    }
    case kConnectionSupportsHLDDCSense: return kms_.hasEdid() ? kIOReturnSuccess : kIOReturnUnsupported;
    default:
        if (probing()) probeAttribute(ProbeConnGet, attribute, 0);
        return kIOReturnUnsupported;
    }
}
IOReturn BigSurfHeadFramebuffer::setAttributeForConnection(IOIndex index, IOSelect attribute, uintptr_t value) {
    if (index) return kIOReturnBadArgument;
    if (attribute == kConnectionEnable && value <= 1) return kIOReturnSuccess;
    if (probing()) probeAttribute(ProbeConnSet, attribute, value);
    return kIOReturnUnsupported; // display power is kIOPowerAttribute (setAttribute), as slot 0's (#119)
}
IOReturn BigSurfHeadFramebuffer::getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) {
    const IOReturn result = kms_.timing(mode, info);
    if (result != kIOReturnSuccess || !hdr_) return result;
    // #128 X6: mode index 1 is mode 0's HDR10 twin. CoreDisplay's FindIOModeIDForIODynamicRange (25G241 0x7ff8053e888c)
    // takes the mode whose timing DetailedTimingsEqual (flags 0x80000080: colorimetry and dynamicRange not
    // compared) calls equal to the current one and whose dynamicRange is HDR10; IOFBBuildModeList compares
    // dynamicRange (flags 0, 0x80000000), so the twins stay two modes.
    if (mode == KmsHead::currentAlias) kms_.currentMode(&mode);
    unsigned index = 0;
    if (!kms_.modeIndex(mode, index)) return result;
    const bool twin = index == 1;
    auto &d = info->detailedInfo.v2;
    d.pixelEncoding = kIOPixelEncodingRGB444;
    d.bitsPerColorComponent = kIOBitsPerColorComponent10;
    d.colorimetry = twin ? kIOColorimetryBT2020 : kIOColorimetryNativeRGB;
    d.dynamicRange = twin ? kIODynamicRangeHDR10 : kIODynamicRangeSDR;
    return result;
}
bool BigSurfHeadFramebuffer::hasDDCConnect(IOIndex index) { return !index && edid_ && kms_.hasEdid(); }
// The latched snapshot's EDID, every block Linux read (IODisplay asks for 1..1+extensions, IODisplay.cpp:880-904).
IOReturn BigSurfHeadFramebuffer::getDDCBlock(IOIndex index, UInt32 block, IOSelect type, IOOptionBits, UInt8 *data,
                                             IOByteCount *length) {
    if (index || type != kIODDCBlockTypeEDID) return kIOReturnBadArgument;
    if (!edid_) return kIOReturnUnsupported;
    return kms_.edidBlock(block, data, length);
}

// S2v test head: the local backend behind the same ops table the bridge fills.
int BigSurfHeadFramebuffer::testBind(void *ctx, BsxeKmsBind *bind) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(ctx);
    self->testEvents_ = bind->events;
    bind->ops = &testOps; bind->head = self;
    return 0;
}
void BigSurfHeadFramebuffer::testUnbind(void *ctx, void *) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(ctx);
    self->testVbl_ = false;
    if (self->testTimer_) self->testTimer_->cancelTimeout();
}
int BigSurfHeadFramebuffer::testSnapshot(void *head, BsxeKmsSnapshot *out) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(head);
    *out = BsxeKmsSnapshot{};
    out->version = kBsxeKmsVersion; out->epoch = 1; out->connected = 1; out->modeCount = self->hdr_ ? 2 : 1;
    out->modes[0] = testMode;
    if (self->hdr_) { out->modes[1] = testMode; out->modes[1].flags = 0; } // #128 X6: the HDR10 twin, not preferred
    if (self->testCurrent_) out->modes[self->testIndex_].flags |= kBsxeKmsModeCurrent;
    uint8_t edid[384];
    const unsigned bytes = testEdid(edid, self->appleXdr_ ? EdidAppleXdr : self->hdr_ ? EdidHdr
                                          : self->depth10_ ? EdidDepth10 : EdidS2v);
    memcpy(out->edid, edid, bytes); out->edidBytes = bytes;
    out->widthMm = 527; out->heightMm = 296;
    return 0;
}
int BigSurfHeadFramebuffer::testSetMode(void *head, uint32_t epoch, uint32_t mode, void *, uint64_t) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(head);
    if (epoch != 1) return -ESTALE;
    if (mode >= (self->hdr_ ? 2u : 1u)) return -EINVAL;
    self->testCurrent_ = true; self->testIndex_ = mode;
    return 0;
}
int BigSurfHeadFramebuffer::testDisable(void *head) { static_cast<BigSurfHeadFramebuffer *>(head)->testCurrent_ = false; return 0; }
int BigSurfHeadFramebuffer::testPower(void *, uint32_t) { return 0; }
int BigSurfHeadFramebuffer::testFlip(void *, const BsxeKmsFlip *) { return -EINVAL; } // no engine: the caller copies
int BigSurfHeadFramebuffer::testBacklight(void *, uint32_t, uint32_t *, uint32_t *) { return -ENODEV; }
int BigSurfHeadFramebuffer::testVblankEnable(void *head, uint32_t on) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(head);
    if (bool(on) == self->testVbl_) return 0;
    self->testVbl_ = on != 0;
    if (on) self->testTimer_->wakeAtTime(mach_absolute_time() + self->testPeriod_);
    else self->testTimer_->cancelTimeout();
    return 0;
}
void BigSurfHeadFramebuffer::testTick(OSObject *owner, IOTimerEventSource *timer) {
    auto self = static_cast<BigSurfHeadFramebuffer *>(owner);
    if (!self->testVbl_) return;
    const uint64_t now = mach_absolute_time();
    timer->wakeAtTime(now + self->testPeriod_); // before the event, which may disable it
    if (self->testEvents_.vblank) self->testEvents_.vblank(self->testEvents_.ctx, now, ++self->testCount_);
}

// #128 X5a, test head: a copy into the head buffer is a 4-byte copy, so at depth 1 it also takes the 30-bit
// formats; BGRA stays accepted at either depth (the legacy swap labels every 4-byte surface BGRA, Presentation.cpp
// copySwap). #128 X5b-2, real head (BigSurfDisplay::copyRoute in the Copy case): the head buffer is scanned out in
// its own format, so a copy must be of that format; a 'BGRA'-labelled swap into an 'l10r' head buffer at depth 1 is
// refused (a dropped frame in BigSurfAccelRequests, never wrong colours; boot B of the X5a run saw no swap at depth
// 1). Under bigsurf-edr-l10r at depth 0 a copy of the other 4-byte format switches the head buffer (copySwitch).
bool BigSurfHeadFramebuffer::copyFormatOk(uint32_t format) const {
    if (format == bsaccel::kBGRA) return true;
    return depth10_ && depth_ == 1 && format == kL10R;
}
// #128 X5b-2 (PLAN-x5b.md 5.3): a real head flips 'BGRA' pins, and 'l10r' pins when it lists 'l10r' (a format change
// between two flips is an ordinary plane update); 'RGhA' and the rest are copied. The head buffer (pin null) is
// always shown in its own format. The test head flips 'BGRA' only.
bool BigSurfHeadFramebuffer::flipFormatOk(const void *pin, uint32_t format) const {
    if (format == bsaccel::kBGRA) return true;
    if (test_) return false;
    if (!pin) return true;
    if (format != kBsxeKmsFormatL10R) return false;
    // #128 X5b/X6b, #428: a bigsurf-edr-l10r or bigsurf-depth10 head takes an 'l10r' pin at any depth, since
    // CoreDisplay sends 'l10r' whatever the depth index. #719: a bigsurf-depth10 head lists 'l10r' only on a 30 bpp
    // pipe but keeps taking the pins on a 24 bpp one, for a WindowServer that composed from an earlier listing. The
    // plane takes the
    // pin's format (Apple's configurePlane does the same, 25G241 ICL 0x2201-0x2297; Linux's plane check takes
    // XRGB2101010 on a 24 bpp pipe). A bigsurf-depth10 head whose mode has no 30 bpp plan (a sink without DSC) stays
    // at depth 0 and refused every such flip, so its display kept the last 'BGRA' frame while EDR was composed.
    return (edrL10r_ || depthReal_) && kms_.version() >= 5;
}
// #719, on the gate: bsaccel::kScanoutL10rKey follows listsL10r(); a change after the first bind is counted.
void BigSurfHeadFramebuffer::publishL10r() {
    const bool listed = listsL10r();
    if (listed == l10rListed_) return;
    l10rListed_ = listed;
    setProperty(bsaccel::kScanoutL10rKey, listed);
    if (!l10rBound_) return;
    ++l10rChanges_;
    setProperty("BigSurfScanoutL10rChanges", uint64_t(l10rChanges_), 32);
}
// "BigSurfHeadDepth": the real head's depth in use, its head buffer's format and the format-changing mode sets.
void BigSurfHeadFramebuffer::publishDepth() {
    char text[64];
    const uint32_t f = format_;
    snprintf(text, sizeof text, "depth=%d format=%c%c%c%c sets=%u", int(depth_), char(f >> 24), char(f >> 16),
             char(f >> 8), char(f), unsigned(depthSets_));
    setProperty("BigSurfHeadDepth", text);
}
IOReturn BigSurfHeadFramebuffer::getAttribute(IOSelect attribute, uintptr_t *value) {
    if (probing()) probeAttribute(ProbeGet, attribute, 0);
    // #479/#762: cursor capability, answered rather than unsupported. IOFramebuffer::open returns this attribute's
    // result when the framebuffer is offline (IOFramebuffer.cpp:9277; reset only when online, :9352), so an offline
    // head that WindowServer opens first failed newUserClient (0xe00002be) and kept its fWsWait bit (:9056); the
    // controller then never read the clamshell (:7011-7012) nor finished a connect change (:1884).
    if (attribute == kIOHardwareCursorAttribute && value) {
        // Capability survives an offline mode; v7 defers its desired state until the head lights.
        // Unbound/test/old providers still answer success/0, preserving #479's first-open contract.
        *value = !test_ && kms_.hardwareCursor() ? 1 : 0;
        return kIOReturnSuccess;
    }
    return super::getAttribute(attribute, value);
}
// #128: one record per (kind, code), the count and the last value, published whole as
// "BigSurfTestAttributes" after each call: "<kind> <code> n=<count> last=0x<value>; ...".
void BigSurfHeadFramebuffer::probeAttribute(uint32_t kind, IOSelect code, uint64_t value) {
    IOLockLock(probeLock_);
    ProbeRecord *r = nullptr;
    for (unsigned i = 0; i < probeCount_ && !r; ++i)
        if (probe_[i].kind == kind && probe_[i].code == code) r = &probe_[i];
    if (!r && probeCount_ < probeMax) { r = &probe_[probeCount_++]; *r = ProbeRecord{kind, code, 0, 0}; }
    if (r) { ++r->count; r->last = value; } else ++probeDropped_;
    size_t at = 0;
    probeText_[0] = 0;
    for (unsigned i = 0; i < probeCount_ && at < sizeof(probeText_); ++i) {
        char name[16];
        codeText(name, sizeof(name), probe_[i].code);
        const int n = snprintf(probeText_ + at, sizeof(probeText_) - at, "%s %s n=%u last=0x%llx; ",
                               probeKindName[probe_[i].kind], name, probe_[i].count, (unsigned long long)probe_[i].last);
        if (n < 0) break;
        at += size_t(n);
    }
    if (probeDropped_ && at < sizeof(probeText_)) snprintf(probeText_ + at, sizeof(probeText_) - at, "dropped n=%u", probeDropped_);
    setProperty("BigSurfTestAttributes", probeText_);
    IOLockUnlock(probeLock_);
}
// "BigSurfTestModeSets": the number of setDisplayMode calls and the last eight as mode/depth:result, oldest
// first; "BigSurfTestDepth": the depth the head runs at.
void BigSurfHeadFramebuffer::probeModeSet(IODisplayModeID mode, IOIndex depth, IOReturn rc) {
    IOLockLock(probeLock_);
    modeSets_[modeSetCount_ % modeSetMax] = ModeSet{mode, depth, rc};
    ++modeSetCount_;
    size_t at = size_t(snprintf(probeText_, sizeof(probeText_), "n=%u", modeSetCount_));
    const uint32_t first = modeSetCount_ > modeSetMax ? modeSetCount_ - modeSetMax : 0;
    for (uint32_t i = first; i < modeSetCount_ && at < sizeof(probeText_); ++i) {
        const ModeSet &m = modeSets_[i % modeSetMax];
        const int n = snprintf(probeText_ + at, sizeof(probeText_) - at, " 0x%x/%d:0x%x", unsigned(m.mode), int(m.depth),
                               unsigned(m.rc));
        if (n < 0) break;
        at += size_t(n);
    }
    setProperty("BigSurfTestModeSets", probeText_);
    setProperty("BigSurfTestDepth", uint64_t(depth_), 32);
    IOLockUnlock(probeLock_);
}
// kIOFBHDRMetaDataAttribute: user space reaches setAttribute through extSetAttribute with a 32-bit value
// (IOFramebuffer.cpp:11231), so only a kernel caller can pass the IOFBHDRMetaData pointer the type implies; only
// such a pointer is read. "BigSurfTestHDRMetadata": the value and, for a kernel pointer, the twelve V1 fields.
void BigSurfHeadFramebuffer::probeMetadata(uintptr_t value) {
    IOLockLock(probeLock_);
    const bool pointer = value >= 0xffffff8000000000ULL;
    int n = snprintf(probeText_, sizeof(probeText_), "value=0x%llx", (unsigned long long)value);
    if (pointer && n > 0) {
        IOFBHDRMetaDataV1 m;
        memcpy(&m, reinterpret_cast<const void *>(value), sizeof(m));
        snprintf(probeText_ + n, sizeof(probeText_) - size_t(n),
                 " r=%u,%u g=%u,%u b=%u,%u w=%u,%u maxlum=%u minlum=%u maxfall=%u maxcll=%u",
                 m.displayPrimary_X0, m.displayPrimary_Y0, m.displayPrimary_X1, m.displayPrimary_Y1, m.displayPrimary_X2,
                 m.displayPrimary_Y2, m.displayPrimary_X, m.displayPrimary_Y, m.desiredLuminance_Max,
                 m.desiredLuminance_Min, m.desiredLightLevel_Avg, m.desiredLightLevel_Max);
    }
    setProperty("BigSurfTestHDRMetadata", probeText_);
    IOLockUnlock(probeLock_);
}
