// AGDC association of the accelerator's heads (one per framebuffer, in pipe order). The packed replies follow WTLIntelGfx XeGfxAGDC
// nvrm-agdc.cpp (ff64f836), Copyright (c) 2026 NullMoth Systems, PolyForm Noncommercial 1.0.0.
// See ../NOTICE and ../vendor/wtl/PolyForm-Noncommercial-1.0.0.md.
#include "Accel.hpp"
#include "EdrSdp.hpp"
#include "PostGamma.hpp"
#include "ScanoutCopy.hpp"
#include <IOKit/graphics/IOFramebuffer.h>
#include <libkern/libkern.h>

#pragma pack(push, 1)
struct BigSurfAGDCVendor { uint32_t version; char vendor[32]; uint32_t vendorID, vendorClass; };
struct BigSurfAGDCCapability {
    uint64_t portMask, featureA, featureB, featureC;
    uint32_t countA, countB, countC, countD, maxFramebuffers;
    IOService *pci, *framebuffers[20];
};
// 0x921 (AGDCLinkConfig_t) and 0x711 (AGDCFBGetExtendedCapability_t), the two queries IOPresentment's
// capability gathering needs (25G241 __GatherAGDCLogicalDeviceCapabilities 0x7ff815989ba0 fails the
// whole display with 0x80e when 0x921 fails; __GatherAGDCDisplayPipelineCapabilities asks 0x711 per
// type and skips refused ones). Layouts and the plane-scaler reply as WTLIntelGfx nvrm-agdc-k5.h.
struct BigSurfAGDCTiming {
    uint32_t hScaledInset, vScaledInset, scalerFlags, hScaled, vScaled, signalConfig, signalLevels;
    uint64_t pixelClock, minPixelClock, maxPixelClock;
    uint32_t hActive, hBlanking, hSyncOffset, hSyncPulseWidth;
    uint32_t vActive, vBlanking, vSyncOffset, vSyncPulseWidth;
    uint32_t hBorderLeft, hBorderRight, vBorderTop, vBorderBottom;
    uint32_t hSyncConfig, hSyncLevel, vSyncConfig, vSyncLevel;
    uint32_t numLinks, vBlankingExtension;
    uint16_t pixelEncoding, bitsPerColorComponent, colorimetry, dynamicRange;
    uint16_t dscBitsPerPixel, dscSliceHeight, dscSliceWidth, field8a;
    uint8_t tail[8];
};
struct BigSurfAGDCLinkConfig {
    int32_t id, groupID;
    uint64_t flags;
    BigSurfAGDCTiming timing;
    uint32_t port, stream, state;
};
struct BigSurfAGDCExtendedCapability { uint32_t fbIndex, type, count; uint8_t entry[8][0x32c]; };
#pragma pack(pop)
static_assert(sizeof(BigSurfAGDCVendor) == 0x2c && sizeof(BigSurfAGDCCapability) == 0xdc, "AGDC reply ABI");
static_assert(sizeof(BigSurfAGDCTiming) == 0x94 && sizeof(BigSurfAGDCLinkConfig) == 0xb0 &&
              __builtin_offsetof(BigSurfAGDCLinkConfig, port) == 0xa4 && sizeof(BigSurfAGDCExtendedCapability) == 0x196c,
              "AGDC K5 ABI");
namespace {
constexpr unsigned kAGDCLinkConfig = 0x921, kAGDCExtendedCapability = 0x711, kAGDCPlaneScaler = 0x10;
constexpr unsigned kAGDCPostGamma = 2;   // #604: 0x711 type 2, the pipe's post-CSC gamma table
void put32(uint8_t *e, unsigned offset, uint32_t value) { memcpy(e + offset, &value, sizeof value); }

// The current mode of a head. width x height is the mode's nominal size, the buffer WindowServer renders.
// activeWidth x activeHeight is the active size of the timing that is lit. The two differ only in a scaled mode:
// its detailed timing carries the buffer's size in horizontalScaled/verticalScaled and the panel's in its active
// fields (IOGraphics IONDRVFramebuffer::getResInfoForDetailed reads a scaled timing the same way), and the pipe's
// plane scaler fits the buffer to the panel (#1043).
struct CurrentMode { uint32_t width, height, activeWidth, activeHeight, scalerFlags; };
bool currentMode(IOFramebuffer *fb, CurrentMode &m)
{
    IODisplayModeID mode = 0; IOIndex depth = 0; IODisplayModeInformation info{};
    if (!fb || fb->getCurrentDisplayMode(&mode, &depth) != kIOReturnSuccess ||
        fb->getInformationForDisplayMode(mode, &info) != kIOReturnSuccess) return false;
    m = CurrentMode{info.nominalWidth, info.nominalHeight, info.nominalWidth, info.nominalHeight, 0};
    if (!m.width || !m.height) return false;
    IOTimingInformation timing{};
    if (fb->getTimingInfoForDisplayMode(mode, &timing) != kIOReturnSuccess) return true;
    const IODetailedTimingInformationV2 &d = timing.detailedInfo.v2;
    const IOOptionBits scaled = kIODetailedTimingValid | kIOScalingInfoValid;
    if ((timing.flags & scaled) == scaled && d.horizontalScaled == m.width && d.verticalScaled == m.height &&
        d.horizontalActive && d.verticalActive) {
        m.activeWidth = d.horizontalActive; m.activeHeight = d.verticalActive; m.scalerFlags = d.scalerFlags;
    }
    return true;
}
// "BigSurfPanelTiming" in the order of drivers/Display/PanelFacts.hpp: a head framebuffer publishes its
// current mode's on itself; for head 0, DisplayEarly's below the PCI device otherwise (it publishes it
// only when its fields are ordered).
bool panelTiming(IOFramebuffer *fb, IOService *pci, uint32_t width, uint32_t height, BigSurfAGDCTiming &t)
{
    enum { Clock, HActive, HTotal, HSyncStart, HSyncEnd, VActive, VTotal, VSyncStart, VSyncEnd, Sync, Fields };
    OSObject *property = fb->copyProperty("BigSurfPanelTiming");
    if (!property && pci) property = pci->copyProperty("BigSurfPanelTiming", gIOServicePlane, kIORegistryIterateRecursively);
    OSArray *list = OSDynamicCast(OSArray, property);
    uint64_t f[Fields] = {};
    bool found = list && list->getCount() == Fields;
    for (unsigned i = 0; found && i < Fields; ++i) {
        OSNumber *n = OSDynamicCast(OSNumber, list->getObject(i));
        found = n != nullptr;
        if (n) f[i] = n->unsigned64BitValue();
    }
    OSSafeReleaseNULL(property);
    if (!found || f[HActive] != width || f[VActive] != height) return false;
    t.hBlanking = uint32_t(f[HTotal] - width); t.hSyncOffset = uint32_t(f[HSyncStart] - width);
    t.hSyncPulseWidth = uint32_t(f[HSyncEnd] - f[HSyncStart]);
    t.vBlanking = uint32_t(f[VTotal] - height); t.vSyncOffset = uint32_t(f[VSyncStart] - height);
    t.vSyncPulseWidth = uint32_t(f[VSyncEnd] - f[VSyncStart]);
    t.pixelClock = t.minPixelClock = t.maxPixelClock = f[Clock];
    t.hSyncConfig = f[Sync] & 1; t.vSyncConfig = (f[Sync] >> 1) & 1;
    return true;
}
// The 0x921 record of a head: the timing that is lit, and in a scaled mode the buffer's size in hScaled/vScaled.
// IOPresentment (25G241) copies the timing into an IODetailedTimingInformationV2 and derives from it:
// - the refresh rate it reports as kIOPresentmentRefreshTime, MinRefreshTime and MaxRefreshTime, pixel clock /
//   ((hActive + hBlanking) x (vActive + vBlanking)) (IOPresentmentCapabilities::__gatherCapabilities), so the timing
//   must be the lit one in every mode: a timing made up for the buffer's size would report 60 Hz for a panel that
//   runs at 120 Hz;
// - the size of the surface a transaction presents, hScaled x vScaled when they are not zero and hActive x vActive
//   otherwise (IOPresentmentCapabilities::IOPresentmentGetCurrentEndPointDimensions, read in
//   IOPresentmentDisplayPipe::IOPresentmentEnd), so a scaled mode names its buffer there and nowhere else.
// The timing is the panel's transcoder timing when the framebuffer or DisplayEarly published it for the active
// size, else a synthesized one: CVT reduced blanking (160 pixels; at least 460 us of lines) and a nominal 60 Hz
// clock. A mode that is not scaled leaves hScaled, vScaled and scalerFlags zero.
void fillLink(BigSurfAGDCLinkConfig &link, const CurrentMode &m, IOFramebuffer *fb, IOService *pci)
{
    const int32_t id = link.id;
    const uint32_t width = m.activeWidth, height = m.activeHeight;
    bzero(&link, sizeof link);
    link.id = id; link.groupID = -1; link.flags = 0x8 | 0x1 | 0x2;
    BigSurfAGDCTiming &t = link.timing;
    const uint32_t vBlank = (height * 29 + 999) / 1000 + 3;   // >= 460 us at 60 Hz
    t.hActive = width; t.hBlanking = 160; t.hSyncOffset = 48; t.hSyncPulseWidth = 32;
    t.vActive = height; t.vBlanking = vBlank; t.vSyncOffset = 3; t.vSyncPulseWidth = 10;
    t.pixelClock = t.minPixelClock = t.maxPixelClock = uint64_t(width + 160) * (height + vBlank) * 60;
    t.hSyncConfig = 1; t.numLinks = 1;
    t.pixelEncoding = 1; t.bitsPerColorComponent = 2; t.colorimetry = 1; t.dynamicRange = 1;
    link.port = 1 + uint32_t(id); link.stream = 0; link.state = 1;   // portMask bit 1+id
    if (m.width != width || m.height != height) { t.hScaled = m.width; t.vScaled = m.height; t.scalerFlags = m.scalerFlags; }
    panelTiming(fb, id ? nullptr : pci, width, height, t);
}
// #128 X5b/X6b: formats is the head's format word (bsaccel::kAgdcFormatsL10r or kAgdcFormatsNoL10r, ScanoutCopy.hpp).
void fillPlaneScaler(BigSurfAGDCExtendedCapability &cap, uint32_t width, uint32_t height, uint32_t formats)
{
    const uint32_t index = cap.fbIndex, type = cap.type;
    bzero(&cap, sizeof cap);
    cap.fbIndex = index; cap.type = type; cap.count = 1;
    uint8_t *e = cap.entry[0];
    put32(e, 0x000, 0x80004); put32(e, 0x01c, 1);
    put32(e, 0x024, height); put32(e, 0x028, width); put32(e, 0x02c, height); put32(e, 0x030, width);
    put32(e, 0x034, formats); put32(e, 0x1a4, 1);
    put32(e, 0x1ac, height); put32(e, 0x1b0, width); put32(e, 0x1b4, height); put32(e, 0x1b8, width);
    put32(e, 0x1bc, formats);
}
}
static_assert(__builtin_offsetof(BigSurfAGDCCapability, pci) == 0x34 &&
              __builtin_offsetof(BigSurfAGDCCapability, framebuffers) == 0x3c, "AGDC object offsets");

// Our provider is the started, registered BigSurfAccel (it registers last in start). The accelerator
// retains the framebuffers until its free, and their PCI provider is our own ancestor; our attachment
// holds them, so in-flight client calls can still convert the 0x980 reply pointers.
// #128 X6: every command this client does not answer, with its count, sizes and the first 32 bytes of its input,
// published as "BigSurfAGDCOther". IOPresentment's link-config and SDP requests that carry a dynamic range or HDR
// metadata arrive here. Always recorded; published on each call under bigsurf-depth10-test=1 or bigsurf-hdr-test=1
// (`full`), otherwise when a row appears and at counts 1, 2, 4 ... 64 and every 64th after.
// #128 X6c (bigsurf-edr-sdp=1): command 0x713 is answered; the last packet and a count per head.
struct AGDCProbe {
    struct Row { unsigned int cmd; uint32_t count; unsigned long inSize, outSize; uint8_t in[32]; };
    static constexpr unsigned maxRows = 12;
    struct Edr { uint32_t count, refused; bsaccel::EdrSdpPacket last; IOReturn headResult; };
    IOLock *lock;
    bool full, edrSdp;
    Row rows[maxRows];
    unsigned count;
    uint32_t dropped;
    char text[1600];
    Edr edr[4];
    uint32_t edrRefused;     // packets refused before a head was known (size, version, index)
    char edrText[160];
};
static bool probePublishes(uint32_t count) { return count <= 64 ? (count & (count - 1)) == 0 : count % 64 == 0; }
static void probeCommand(AGDCProbe *probe, IOService *owner, unsigned int cmd, const unsigned long *in, unsigned long inSize,
                         const unsigned long *outSize)
{
    IOLockLock(probe->lock);
    AGDCProbe::Row *row = nullptr;
    for (unsigned i = 0; i < probe->count && !row; ++i)
        if (probe->rows[i].cmd == cmd) row = &probe->rows[i];
    bool publish = probe->full;
    if (!row && probe->count < AGDCProbe::maxRows) {
        row = &probe->rows[probe->count++]; bzero(row, sizeof(*row)); row->cmd = cmd;
    }
    if (row) {
        ++row->count; row->inSize = inSize; row->outSize = outSize ? *outSize : 0;
        bzero(row->in, sizeof(row->in));
        if (in) memcpy(row->in, in, inSize < sizeof(row->in) ? inSize : sizeof(row->in));
        publish = publish || probePublishes(row->count);
    } else {
        publish = publish || probePublishes(++probe->dropped);
    }
    if (!publish) { IOLockUnlock(probe->lock); return; }
    size_t at = 0;
    probe->text[0] = 0;
    for (unsigned i = 0; i < probe->count && at < sizeof(probe->text); ++i) {
        const AGDCProbe::Row &r = probe->rows[i];
        int n = snprintf(probe->text + at, sizeof(probe->text) - at, "0x%x n=%u in=%lu out=%lu data=", r.cmd, r.count, r.inSize,
                         r.outSize);
        for (unsigned b = 0; n >= 0 && b < sizeof(r.in) && b < r.inSize && at + size_t(n) < sizeof(probe->text); ++b) {
            const int m = snprintf(probe->text + at + n, sizeof(probe->text) - at - size_t(n), "%02x", r.in[b]);
            if (m < 0) { n = -1; break; }
            n += m;
        }
        if (n < 0) break;
        at += size_t(n);
        if (at < sizeof(probe->text)) at += size_t(snprintf(probe->text + at, sizeof(probe->text) - at, "; "));
    }
    if (probe->dropped && at < sizeof(probe->text)) snprintf(probe->text + at, sizeof(probe->text) - at, "dropped=%u", probe->dropped);
    owner->setProperty("BigSurfAGDCOther", probe->text);
    IOLockUnlock(probe->lock);
}

// IntelFBClientControl's 0x713 entry calls updateAndEnableEDRDIP with the indexed head and this 36-byte type-1 SDP.
// AppleIntelFramebuffer on ICL reads the payload without a size/version guard; this boundary instead requires exactly
// 20 bytes of version 1. A decoded command is acknowledged even when the head refuses it because its served EDID does
// not declare type 1, is dark, or lacks the bridge operation; that result remains visible as head-rc in BigSurfEDRSDP.
IOReturn BigSurfAGDC::setEdrSdp(const unsigned long *in, unsigned long inSize)
{
    bsaccel::EdrSdpPacket p{};
    if (!bsaccel::decodeEdrSdp(in, inSize, p) || p.fbIndex >= fDisplayCount || p.fbIndex >= 4) {
        IOLockLock(fProbe->lock); ++fProbe->edrRefused; IOLockUnlock(fProbe->lock);
        return kIOReturnBadArgument;
    }
    bsaccel::EdrSdpRequest request{bsaccel::kEdrSdpRequestVersion, {}};
    bsaccel::packEdrSdp(p, request.sdp);
    IOFramebuffer *fb = fDisplayFramebuffers[p.fbIndex];
    const IOReturn head = static_cast<IOService *>(fb)->callPlatformFunction(bsaccel::kEdrSdpSelector, false, &request, nullptr, nullptr, nullptr);
    IOLockLock(fProbe->lock);
    AGDCProbe::Edr &e = fProbe->edr[p.fbIndex];
    ++e.count; e.last = p; e.headResult = head;
    const unsigned valid = (p.maxDimmingValid == 1 ? 1u : 0u) | (p.backlightValid == 1 ? 2u : 0u) |
                           (p.contrastValid == 1 ? 4u : 0u) | (p.referenceWhiteValid == 1 ? 8u : 0u);
    snprintf(fProbe->edrText, sizeof(fProbe->edrText),
             "n=%u maxdim=%u backlight=%u refwhite=%u contrast=%u valid=0x%x raw-backlight=0x%x head-rc=0x%x refused=%u",
             e.count, p.maxDimming, bsaccel::edrNitsX100(p.backlight), p.referenceWhite, p.contrast, valid, p.backlight,
             unsigned(head), fProbe->edrRefused);
    fb->setProperty("BigSurfEDRSDP", fProbe->edrText);
    IOLockUnlock(fProbe->lock);
    return kIOReturnSuccess;
}

void BigSurfAGDC::free()
{
    if (fProbe) {
        if (fProbe->lock) IOLockFree(fProbe->lock);
        IOFree(fProbe, sizeof(AGDCProbe));
        fProbe = nullptr;
    }
    AppleGraphicsDeviceControl::free();
}

bool BigSurfAGDC::start(IOService *provider)
{
    BigSurfAccel *accel = OSDynamicCast(BigSurfAccel, provider);
    if (!accel || !accel->fFramebufferCount) return false;
    fDisplayCount = accel->fFramebufferCount;
    for (unsigned i = 0; i < fDisplayCount; ++i) fDisplayFramebuffers[i] = accel->fFramebuffers[i];
    fDisplayPCI = fDisplayFramebuffers[0]->getProvider();
    unsigned depth10 = 0, hdr = 0, edrSdp = 0;
    if (!fProbe) {
        fProbe = static_cast<AGDCProbe *>(IOMallocZero(sizeof(AGDCProbe)));
        if (fProbe && !(fProbe->lock = IOLockAlloc())) { IOFree(fProbe, sizeof(AGDCProbe)); fProbe = nullptr; }
    }
    if (fProbe) {
        fProbe->full = (PE_parse_boot_argn("bigsurf-depth10-test", &depth10, sizeof(depth10)) && depth10 == 1) ||
                       (PE_parse_boot_argn("bigsurf-hdr-test", &hdr, sizeof(hdr)) && hdr >= 1);
        fProbe->edrSdp = PE_parse_boot_argn("bigsurf-edr-sdp", &edrSdp, sizeof(edrSdp)) && edrSdp == 1;
    }
    return AppleGraphicsDeviceControl::start(provider);
}

// #604: 0x711 type 2 with one entry as Apple's entry 0 (bsaccel::fillPostGammaEntry), only with bigsurf-gamma=1 and
// only for a head whose framebuffer takes CoreDisplay's IOPresentment gamma route (its class name holds "Intel",
// GetGPUVendorForFramebufferService; it publishes BigSurfPostGamma true): the pipe applies the table the
// transactions carry (Presentation.cpp, dirty bit 0x80). Every other head and every boot without the switch keeps
// the refusal (CoreDisplay sends an external head its gamma through IOFramebuffer::setGammaTable instead).
// Advertising it lets CoreDisplay move EOTF work into the pipe (DisplayPipe::IsEOTFSupportedInHW takes the table
// branch for type 0x10, AddEOTF folds the curves into the same post-gamma table); type 1 (CSC) and the plane
// linearization type 4 stay refused, so that work stays in CoreDisplay's GPU pass.
IOReturn BigSurfAGDC::postGammaCapability(BigSurfAGDCExtendedCapability &cap)
{
    unsigned on = 0;   // read at each query: IOPresentment asks once per display at capability gathering
    if (!PE_parse_boot_argn(bsaccel::kGammaBootArg, &on, sizeof(on)) || on != 1) return kIOReturnUnsupported;
    if (cap.fbIndex >= fDisplayCount) return kIOReturnBadArgument;
    IOFramebuffer *fb = fDisplayFramebuffers[cap.fbIndex];
    if (fb->getProperty("BigSurfPostGamma") != kOSBooleanTrue) return kIOReturnUnsupported;
    CurrentMode m{};
    if (!currentMode(fb, m)) return kIOReturnNotReady;
    // Apple's refresh: pixel clock / (htotal x vtotal) + 1 (SetupTimings), from the head's timing as 0x921 has it:
    // the lit timing's, which in a scaled mode is not the buffer's size
    const uint32_t width = m.activeWidth, height = m.activeHeight;
    BigSurfAGDCTiming t{};
    t.hActive = width; t.vActive = height; t.hBlanking = 160; t.vBlanking = (height * 29 + 999) / 1000 + 3;   // as fillLink
    t.pixelClock = uint64_t(width + 160) * (height + t.vBlanking) * 60;
    panelTiming(fb, cap.fbIndex ? nullptr : fDisplayPCI, width, height, t);
    const uint64_t frame = uint64_t(t.hActive + t.hBlanking) * (t.vActive + t.vBlanking);
    const uint32_t refresh = frame ? uint32_t(t.pixelClock / frame) + 1 : 61;
    const uint32_t index = cap.fbIndex, type = cap.type;
    bzero(&cap, sizeof cap);
    cap.fbIndex = index; cap.type = type; cap.count = 1;
    bsaccel::fillPostGammaEntry(cap.entry[0], refresh);
    fb->setProperty("BigSurfAGDCPostGamma", uint64_t(refresh), 32);
    return kIOReturnSuccess;
}

IOReturn BigSurfAGDC::vendor_doDeviceAttribute(unsigned int cmd, unsigned long *in, unsigned long inSize,
                                               unsigned long *out, unsigned long *outSize, IOExternalMethodArguments *)
{
    if (cmd == kAGDCLinkConfig || cmd == kAGDCExtendedCapability) {
        const unsigned long want = cmd == kAGDCLinkConfig ? sizeof(BigSurfAGDCLinkConfig) : sizeof(BigSurfAGDCExtendedCapability);
        if (!in || inSize != want || !out || !outSize || *outSize != want) return kIOReturnBadArgument;
        if (in != out) memmove(out, in, want);
        CurrentMode m{};
        if (cmd == kAGDCLinkConfig) {
            auto &link = *reinterpret_cast<BigSurfAGDCLinkConfig *>(out);
            // the framebuffers the 0x980 reply lists; an offline head has no mode
            if (link.id < 0 || unsigned(link.id) >= fDisplayCount) return kIOReturnBadArgument;
            IOFramebuffer *fb = fDisplayFramebuffers[link.id];
            if (!currentMode(fb, m)) return kIOReturnNotReady;
            fillLink(link, m, fb, fDisplayPCI);
            // Passive readout of the answer, "BigSurfAGDCLink" on the head's framebuffer. IOPresentment asks when it
            // gathers a display's capabilities, so the text is the record of the mode it last asked in; mhz is the
            // refresh rate IOPresentment derives from it, in mHz.
            const BigSurfAGDCTiming &t = link.timing;
            const uint64_t frame = uint64_t(t.hActive + t.hBlanking) * (t.vActive + t.vBlanking);
            char text[96];
            snprintf(text, sizeof text, "active=%ux%u scaled=%ux%u clock=%llu mhz=%llu", t.hActive, t.vActive, t.hScaled,
                     t.vScaled, static_cast<unsigned long long>(t.pixelClock),
                     static_cast<unsigned long long>(frame ? t.pixelClock * 1000 / frame : 0));
            fb->setProperty("BigSurfAGDCLink", text);
            return kIOReturnSuccess;
        }
        auto &cap = *reinterpret_cast<BigSurfAGDCExtendedCapability *>(out);
        if (cap.type == kAGDCPostGamma) return postGammaCapability(cap);
        if (cap.type != kAGDCPlaneScaler) return kIOReturnUnsupported;
        if (cap.fbIndex >= fDisplayCount) return kIOReturnBadArgument;
        IOFramebuffer *fb = fDisplayFramebuffers[cap.fbIndex];
        if (!currentMode(fb, m)) return kIOReturnNotReady;
        // #128 X5b/X6b: 'l10r' only for a head that takes it (its framebuffer's bsaccel::kScanoutL10rKey); with the
        // SGX gate open CoreDisplay otherwise flips EDR compositions in 'l10r' to a head that refuses them.
        const uint32_t formats = fb->getProperty(bsaccel::kScanoutL10rKey) == kOSBooleanTrue ? bsaccel::kAgdcFormatsL10r
                                                                                           : bsaccel::kAgdcFormatsNoL10r;
        fillPlaneScaler(cap, m.width, m.height, formats);   // the buffer's size in every mode
        fb->setProperty("BigSurfAGDCPlaneFormats", uint64_t(formats), 32);
        return kIOReturnSuccess;
    }
    if (cmd == 1) {
        if (!out || !outSize || *outSize != sizeof(BigSurfAGDCVendor)) return kIOReturnBadArgument;
        BigSurfAGDCVendor reply{};
        reply.version = 0x30000;
        reply.vendor[0] = 'I'; reply.vendor[1] = 'n'; reply.vendor[2] = 't'; reply.vendor[3] = 'e'; reply.vendor[4] = 'l';
        reply.vendorID = 0x8086; reply.vendorClass = 2;
        memcpy(out, &reply, sizeof reply);
        return kIOReturnSuccess;
    }
    if (cmd == 0x980) {
        if (!out || !outSize || *outSize != sizeof(BigSurfAGDCCapability)) return kIOReturnBadArgument;
        BigSurfAGDCCapability reply{};
        // nvrm-agdc.cpp:253-255: one port bit (1+i) and one framebuffer entry per head
        reply.countA = reply.countB = reply.countC = reply.countD = reply.maxFramebuffers = fDisplayCount;
        reply.pci = fDisplayPCI;
        for (unsigned i = 0; i < fDisplayCount; ++i) {
            reply.portMask |= 2ull << i;
            reply.framebuffers[i] = fDisplayFramebuffers[i];
        }
        memcpy(out, &reply, sizeof reply);
        if (__sync_bool_compare_and_swap(&fAssociationReported, 0, 1)) {
            setProperty("BigSurfAGDCPCIRegistryID", fDisplayPCI->getRegistryEntryID(), 64);
            setProperty("BigSurfAGDCFramebufferRegistryID", fDisplayFramebuffers[0]->getRegistryEntryID(), 64);
            setProperty("BigSurfAGDC980Delivered", true);
        }
        return kIOReturnSuccess;
    }
    if (cmd == bsaccel::kAGDCSetEDRSDP && fProbe && fProbe->edrSdp) return setEdrSdp(in, inSize);
    if (fProbe) probeCommand(fProbe, this, cmd, in, inSize, outSize);
    return kIOReturnUnsupported;
}
