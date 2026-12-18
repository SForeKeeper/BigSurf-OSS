// SPDX-License-Identifier: MIT
// Kernel side of the stage-2a probe (PLAN.md X12): the ProbePlatform/ProbeSink seams over glue/xnu/platform,
// glue/xnu/service and glue/xe, the probe's own UC BAR0 transport, and the bsxe_probe.hpp entry points.
//
// PLAN.md §6.3 as applied here: GFX0 is found by registry properties only (pciFindGfx0/pciIsGfx0); every
// IOPCIDevice call outside the config funnel (open, close, getInterruptType) is inside BSXE_TIMED_PCI; BAR0 and
// BAR2 sizes come from IOKit's assigned ranges (getDeviceMemoryWithRegister), and BAR2 is never mapped; GGC
// comes from pciBind's BAR0 MMIO mirror; no config-space access is made here. Every BAR0 loop is timed in
// ProbeCore.cpp.
#include "bsxe_probe.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

#include "ProbeLnl.hpp"
#include "bsxe_hooks.h"
#include "bsxe_platform.hpp"
#include "bsxe_service.hpp"

namespace bsxe {

namespace {

// Plain data only: no static constructor (PLAN.md D27 rule, kext static initialisers).
struct KernelState {
    ProbeSession session;
    IOPCIDevice *gfx;     // retained (pciFindGfx0) while a session is being built or is active
    IOService *client;    // the opener, retained while GFX0 is open
    IOMemoryMap *bar0;    // the probe's own UC BAR0 mapping
};
KernelState gProbe;

constexpr uint64_t kBootArgWindowMax = 256ull << 20;  // drivers/Display RamScanoutActivation.cpp:19
constexpr uint64_t kBootArgWindowMin = 0x800000;      // drivers/GPU lnlGgttStart

void releaseGfx() {
    if (gProbe.gfx) {
        gProbe.gfx->release();
        gProbe.gfx = nullptr;
    }
}

IOService *findSelf() {
    OSDictionary *match = IOService::serviceMatching("BigSurfXe");
    if (!match) return nullptr;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return nullptr;
    IOService *self = nullptr;
    while (OSObject *o = it->getNextObject()) {
        if (IOService *s = OSDynamicCast(IOService, o)) {
            s->retain();
            self = s;
            break;
        }
    }
    it->release();
    return self;
}

#if BSXE_PROBE_HAVE_LNL
// The probe's RegisterIo over its own BAR0 map; the same access bodies as drivers/GPU IOKitMmio (GpuMmio.cpp:24-64),
// whose open() cannot be used: it calls Controller::matches, four configRead16s (PLAN.md §6.3).
class BarIo final : public BigSurfGpu::RegisterIo {
public:
    void attach(IOMemoryMap *map) {
        base_ = map ? reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(map->getVirtualAddress())) : nullptr;
        bytes_ = map ? map->getLength() : 0;
    }
    BigSurfGpu::Result read32(uint32_t offset, uint32_t &value) override {
        if (!valid(offset, 4)) return BigSurfGpu::Result::Invalid;
        __asm__ volatile("" ::: "memory");
        value = *reinterpret_cast<volatile uint32_t *>(base_ + offset);
        __asm__ volatile("" ::: "memory");
        return BigSurfGpu::Result::Ok;
    }
    BigSurfGpu::Result read64(uint32_t offset, uint64_t &value) override {
        if (!valid(offset, 8)) return BigSurfGpu::Result::Invalid;
        __asm__ volatile("" ::: "memory");
        value = *reinterpret_cast<volatile uint64_t *>(base_ + offset);
        __asm__ volatile("" ::: "memory");
        return BigSurfGpu::Result::Ok;
    }
    BigSurfGpu::Result write32(uint32_t offset, uint32_t value) override {
        if (!valid(offset, 4)) return BigSurfGpu::Result::Invalid;
        __asm__ volatile("" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(base_ + offset) = value;
        __asm__ volatile("" ::: "memory");
        return BigSurfGpu::Result::Ok;
    }
    BigSurfGpu::Result write64(uint32_t offset, uint64_t value) override {
        if (!valid(offset, 8)) return BigSurfGpu::Result::Invalid;
        __asm__ volatile("" ::: "memory");
        *reinterpret_cast<volatile uint64_t *>(base_ + offset) = value;
        __asm__ volatile("" ::: "memory");
        return BigSurfGpu::Result::Ok;
    }
    uint64_t nowUs() override {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
    }
    void delayUs(unsigned us) override { IODelay(us); }

private:
    bool valid(uint32_t offset, unsigned width) const {
        return base_ && !(offset & (width - 1)) && offset <= bytes_ && width <= bytes_ - offset;
    }
    volatile uint8_t *base_ = nullptr;
    uint64_t bytes_ = 0;
};
#endif

// Service-plane names may carry characters a v1 value cannot; map them to '_'.
void putName(Text &t, const char *name) {
    for (const char *c = name; c && *c; ++c) {
        const char ch = *c;
        const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
                        ch == '_' || ch == '.' || ch == ':' || ch == '+' || ch == '-';
        t.put(ok ? ch : '_');
    }
}

class KernelPlatform final : public ProbePlatform {
public:
    explicit KernelPlatform(IOService *client) : client_(client)
#if BSXE_PROBE_HAVE_LNL
        , hw_(io_)
#endif
    {
#if BSXE_PROBE_HAVE_LNL
        io_.attach(gProbe.bar0);
#endif
    }

    bool findGfx0(Gfx0Facts &out) override {
        releaseGfx();
        IOPCIDevice *gfx = pciFindGfx0();
        GfxIdentity id{};
        if (!gfx) return false;
        if (!pciIsGfx0(gfx, &id)) {
            gfx->release();
            return false;
        }
        gProbe.gfx = gfx;
        out.vendor = id.vendor;
        out.device = id.device;
        out.subvendor = id.subvendor;
        out.subdevice = id.subdevice;
        out.revision = id.revision;
        out.classCode = id.classCode;
        if (IODeviceMemory *m = gfx->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)) {
            out.bar0Base = m->getPhysicalAddress();
            out.bar0Bytes = m->getLength();
        }
        if (IODeviceMemory *m = gfx->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress2)) {
            out.bar2Base = m->getPhysicalAddress();  // recorded only; never mapped (#36)
            out.bar2Bytes = m->getLength();
        }
        return true;
    }

    // Any BigSurfFramebuffer owns GFX0 except the #44 adopting one (framebufferOwnsGfx0, ProbeCore.hpp): registry
    // reads only. GFX0's verdict comes from the nub findGfx0 retained; without it every framebuffer refuses.
    bool framebufferOwnerPresent() override {
        OSString *adopt = gProbe.gfx ? OSDynamicCast(OSString, gProbe.gfx->getProperty("BigSurfFramebufferAdopt"))
                                     : nullptr;
        const char *classes[] = {"BigSurfIntelFramebuffer", "BigSurfFramebuffer"};
        for (const char *name : classes) {
            OSDictionary *match = IOService::serviceMatching(name);
            if (!match) continue;
            OSIterator *it = IOService::getMatchingServices(match);
            match->release();
            if (!it) continue;
            bool owner = false;
            while (OSObject *o = it->getNextObject()) {
                IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                OSString *capability = e ? OSDynamicCast(OSString, e->getProperty("BigSurfDisplayCapability")) : nullptr;
                if (framebufferOwnsGfx0(capability ? capability->getCStringNoCopy() : nullptr,
                                        adopt ? adopt->getCStringNoCopy() : nullptr)) { owner = true; break; }
            }
            it->release();
            if (owner) return true;
        }
        return false;
    }

    bool openGfx0() override {
        if (!gProbe.gfx) return false;
        IOService *client = client_;
        if (client) client->retain();
        else client = findSelf();
        if (!client) return false;
        bool ok = false;
        BSXE_TIMED_PCI("open", ok = gProbe.gfx->open(client));
        if (!ok) {
            client->release();
            return false;
        }
        gProbe.client = client;
        return true;
    }

    void closeGfx0() override {
        if (!gProbe.gfx || !gProbe.client) return;
        BSXE_TIMED_PCI("close", gProbe.gfx->close(gProbe.client));
        gProbe.client->release();
        gProbe.client = nullptr;
    }

    void describeHolders(Text &out) override {
        if (!gProbe.gfx) return;
        OSIterator *it = gProbe.gfx->getChildIterator(gIOServicePlane);
        if (!it) return;
        while (OSObject *o = it->getNextObject()) {
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
            if (!e) continue;
            if (out.length()) out.put('/');
            putName(out, e->getName(gIOServicePlane));
        }
        it->release();
    }

    int bind(BindFacts &out) override {
        GfxIdentity id{};
        const int rc = pciBind(gProbe.gfx, &id);
        out.ggcFromMmio = id.ggcFromMmio;
        out.ggc = id.ggc;
        out.command = id.command;
        out.barsFromRegistry = id.barsFromRegistry;
        return rc;
    }
    void unbind() override { pciUnbind(); }

    DmaDecision qualifyDma() override { return dmaQualifyAndSet(gProbe.gfx, DmaForce::Auto); }
    void refuseDma() override { bsxe_dma_set_policy(0); }

    unsigned interruptTypes(uint32_t *types, unsigned cap) override {
        unsigned n = 0;
        for (int i = 0; gProbe.gfx && n < cap; ++i) {
            int type = 0;
            IOReturn r = kIOReturnError;
            BSXE_TIMED_PCI("irq-type", r = gProbe.gfx->getInterruptType(i, &type));
            if (r != kIOReturnSuccess) break;
            types[n++] = static_cast<uint32_t>(type);
        }
        return n;
    }

    bool mapBar0() override {
        if (!gProbe.gfx || gProbe.bar0) return false;
        IODeviceMemory *m = gProbe.gfx->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
        if (!m || m->getLength() != kBar0Bytes) return false;
        IOMemoryMap *map = m->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        if (!map) return false;
        if (map->getLength() != kBar0Bytes || !map->getVirtualAddress() || (map->getVirtualAddress() & 0xfff)) {
            map->release();
            return false;
        }
        gProbe.bar0 = map;
#if BSXE_PROBE_HAVE_LNL
        io_.attach(map);
#endif
        return true;
    }
    void unmapBar0() override {
#if BSXE_PROBE_HAVE_LNL
        io_.attach(nullptr);
#endif
        if (gProbe.bar0) {
            gProbe.bar0->release();
            gProbe.bar0 = nullptr;
        }
    }
    ProbeHw *hw() override {
#if BSXE_PROBE_HAVE_LNL
        return gProbe.bar0 ? &hw_ : nullptr;
#else
        return nullptr;
#endif
    }

    bool bootArgWindow(GgttRange &out) override {
        uint64_t start = 0, bytes = 0;
        if (!PE_parse_boot_argn("bigsurf-ggtt-start", &start, sizeof start) ||
            !PE_parse_boot_argn("bigsurf-ggtt-bytes", &bytes, sizeof bytes))
            return false;
        if (!bytes || (start & 0xfff) || (bytes & 0xfff) || bytes > kBootArgWindowMax || start < kBootArgWindowMin ||
            start > kGucGgttTop || bytes > kGucGgttTop - start) {
            bsxe_log_v1("step", 0, "what=bootarg-window-ignored");
            return false;
        }
        out = {start, start + bytes};
        return true;
    }

    // #102: drivers/Display EarlyService.cpp publish()/publishContract() on the BigSurfDisplayEarly nub, whose
    // class lives in another kext: matched by metaclass name. Registry reads only, no IOPCIDevice call.
    bool ramScanout(RamScanoutFacts &out) override {
        byteZero(&out, sizeof out);
        if (!gProbe.gfx) return false;
        OSIterator *it = gProbe.gfx->getChildIterator(gIOServicePlane);
        if (!it) return false;
        bool found = false;
        while (OSObject *o = it->getNextObject()) {
            IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
            if (!e || !e->metaCast("BigSurfDisplayEarly")) continue;
            OSString *state = OSDynamicCast(OSString, e->getProperty("BigSurfRamScanout"));
            if (!state) continue;
            found = true;
            copyStr(out.state, sizeof out.state, state->getCStringNoCopy());
            copyText(e, "BigSurfRamScanoutStep", out.step, sizeof out.step);
            copyText(e, "BigSurfRamScanoutProviderOpen", out.providerOpen, sizeof out.providerOpen);
            out.contract = static_cast<uint32_t>(number(e, "BigSurfRamScanoutContract"));
            out.patIndex = static_cast<uint32_t>(number(e, "BigSurfRamScanoutPatIndex"));
            out.gpu = number(e, "BigSurfRamScanoutGpu");
            out.alias = number(e, "BigSurfRamScanoutAlias");
            out.physical = number(e, "BigSurfRamScanoutPhysical");
            out.bytes = number(e, "BigSurfRamScanoutBytes");
            out.windowBase = number(e, "BigSurfRamScanoutWindowBase");
            out.windowBytes = number(e, "BigSurfRamScanoutWindowBytes");
            out.inheritedSurface = number(e, "BigSurfRamScanoutInheritedSurface");
            OSBoolean *idle = OSDynamicCast(OSBoolean, e->getProperty("BigSurfRamScanoutPowerIdle"));
            out.powerIdle = idle && idle->isTrue();
            break;
        }
        it->release();
        return found;
    }
    bool displayOwned() override { return BSXE_DISPLAY_OWNS(); }
    bool bootArgTlbtoZero() override {
        uint32_t us = 1;  // XNU parses it into a uint32_t (osfmk/i386/machine_routines.c)
        return PE_parse_boot_argn("tlbto_us", &us, sizeof us) && us == 0;
    }

    int publishGgtt(const GgttRange *ranges, unsigned count) override {
        static_assert(sizeof(struct bsxe_range) == sizeof(GgttRange), "bsxe_range and GgttRange differ");
        struct bsxe_range r[kBalloonMax];
        if (count > kBalloonMax) return -BSXE_E2BIG;
        for (unsigned i = 0; i < count; ++i) r[i] = {ranges[i].start, ranges[i].end};
        return bsxe_ggtt_publish(r, count);
    }
    int publishPat(bool published, unsigned index, uint32_t gt, uint32_t media) override {
        struct bsxe_pat_baseline b = {published ? 1 : 0, index, gt, media};
        return bsxe_pat_publish(&b);
    }
    void sleepMs(unsigned ms) override { IOSleep(ms); }

private:
    static uint64_t number(IORegistryEntry *e, const char *key) {
        OSNumber *n = OSDynamicCast(OSNumber, e->getProperty(key));
        return n ? n->unsigned64BitValue() : 0;
    }
    static void copyText(IORegistryEntry *e, const char *key, char *dst, size_t cap) {
        OSString *v = OSDynamicCast(OSString, e->getProperty(key));
        (void)copyStr(dst, cap, v ? v->getCStringNoCopy() : "");
    }

    IOService *client_;
#if BSXE_PROBE_HAVE_LNL
    BarIo io_;
    LnlProbeHw hw_;
#endif
};

class KernelSink final : public ProbeSink {
public:
    int number(const char *key, int64_t value) override { return serviceRecordNumber(key, value); }
    int string(const char *key, const char *value) override { return serviceRecordString(key, value); }
    void log(const char *ev, int32_t rc, const char *pairs) override { bsxe_log_v1(ev, rc, pairs); }
    void step(unsigned s) override { serviceStep(s); }
};

}  // namespace

int32_t probeStage2a(const ProbeOptions &opt, IOService *client) {
    KernelPlatform platform(client);
    KernelSink sink;
    Prober prober(gProbe.session, platform, sink);
    const int32_t rc = prober.stage2a(opt);
    if (rc && !gProbe.session.active) releaseGfx();  // failure: Prober already closed, unbound and unmapped
    return rc;
}

int32_t probeGateCheck2(const XeInfoObserved &xe) {
    KernelPlatform platform(nullptr);
    KernelSink sink;
    return Prober(gProbe.session, platform, sink).gateCheck2(xe);
}

int32_t probeScanoutCheck(int afterStage) {
    KernelPlatform platform(nullptr);
    KernelSink sink;
    return Prober(gProbe.session, platform, sink).scanoutCheck(afterStage);
}

int32_t probeHandback(const HandbackOptions &opt, HandbackReport &out) {
    KernelPlatform platform(nullptr);
    KernelSink sink;
    return Prober(gProbe.session, platform, sink).handback(opt, out);
}

int32_t probeRelease() {
    KernelPlatform platform(nullptr);
    KernelSink sink;
    const int32_t rc = Prober(gProbe.session, platform, sink).release();
    releaseGfx();
    return rc;
}

bool probeActive() { return gProbe.session.active; }

uint64_t probeGgttBytes() { return gProbe.session.active ? gProbe.session.ggttBytes : 0; }

unsigned probeBalloons(const GgttRange **ranges) {
    if (ranges) *ranges = gProbe.session.active ? gProbe.session.balloons : nullptr;
    return gProbe.session.active ? gProbe.session.balloonCount : 0;
}

}  // namespace bsxe
