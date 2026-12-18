// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
/*
 * PCI services for the port on IOPCIDevice. Compiled with Apple's headers only.
 *
 * Interrupts: each vector is an IOInterruptEventSource on a work loop of its own, so the driver's handler runs on a
 * kernel thread (Linux "hard irq" handlers in amdgpu only read the interrupt ring and schedule work, which is safe
 * there, and the port's locks may be taken). That thread runs at priority 94, above the vblank worker it wakes
 * (bsxe_irq_priority.hpp). Message-signalled vectors are preferred, as on Linux.
 *
 * Derived from NullMoth gpu-port xkpi/xnu/nmx_pci.cpp (d96eaca with the NullMoth-Xe series applied; vendored
 * unchanged at kexts/BigSurfXe/shim/nullmoth/xnu/nmx_pci.cpp, Required Notice in kexts/BigSurfXe/NOTICE). It
 * replaces that file whole (PLAN.md D6). BigSurf changes (PLAN.md §5.4, §6.3, D21, D25; issue #36):
 *  - one timed config funnel for 00:02.0 with a read-once cache seeded from IORegistry properties, the GGC
 *    MMIO mirror for GMCH_CTRL, and a COMMAND guard that refuses clearing I/O, Memory or Bus Master;
 *  - only the bound GFX0 is served; any other device reads as absent and is never touched;
 *  - BAR2 (0x18/0x1c) is never mapped; BAR registers and the ROM BAR are never written;
 *  - BAR type comes from assigned-addresses, not a config read;
 *  - MSI only: no configureInterrupts (not in the pinned SDK, PLAN-ADDENDA A14) and no legacy fallback;
 *  - the expansion ROM BAR is never enabled (no ROM read through config space).
 */
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOKitKeys.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include <mach/mach_time.h>
#include <mach/thread_act.h>
#include <mach/thread_policy.h>
#include <string.h>

#include "nmx_xnu.h"
#include "nmx_port.h"
#include "bsxe_hooks.h"
#include "bsxe_platform.hpp"
#include "bsxe_service.hpp"
#include "bsxe_devres_unwind.hpp"
#include "bsxe_irq_gate.hpp"
#include "bsxe_irq_priority.hpp"

class BSXEIrq;

namespace bsxe {
namespace {

constexpr unsigned kCfgSpace = 0x1000;
constexpr uint32_t kGgcMmio = 0x108040;  // 6.14 regs/xe_regs.h:33 GGC
constexpr int kRegCommand = 0x04;
constexpr int kRegCapPtr = 0x34;
constexpr int kRegBar0 = 0x10;
constexpr int kRegBar2 = 0x18;
constexpr int kRegBarEnd = 0x28;   // BARs 0x10-0x27
constexpr int kRegRom = 0x30;      // expansion ROM BAR 0x30-0x33
constexpr int kRegGmch = 0x50;     // SNB_GMCH_CTRL (drm-kmod include/drm/intel/i915_drm.h:49)
constexpr uint8_t kCapPcie = 0x10;
constexpr uint8_t kCapMsi = 0x05;

struct Funnel {
    IOLock *lock;
    IOPCIDevice *pci;
    uint8_t value[kCfgSpace];
    uint8_t valid[kCfgSpace / 8];    // byte holds a cached value
    uint8_t stat[kCfgSpace / 8];     // byte is static: read at most once, then served from the cache
    uint8_t vol[kCfgSpace / 8];      // byte is volatile: never static, whatever discovery says (MSI control)
    uint64_t bar2Base, bar2Len;      // GFX0 BAR2 as IOKit assigned it (bind); never mapped (#36)
    bool ioBarAssigned;              // assigned-addresses lists an I/O BAR (bind); else I/O decode stays off
    // CfgStats has a constructor; it lives in raw storage so the kext has no static initialiser (no
    // __mod_init_func). platformInit() resets it before first use; zero storage is never read as stats
    // because every reader checks `lock` first.
    alignas(CfgStats) uint8_t statsStorage[sizeof(CfgStats)];
    uint64_t refusedUnbound;         // accesses for a device other than the bound one (atomic)
    GfxIdentity id;
};

Funnel gF;  // zero-initialised, constant-initialised storage

CfgStats &stats() { return *reinterpret_cast<CfgStats *>(gF.statsStorage); }

// Live interrupt vectors, for bsxe_irq_disable_all (PLAN-ADDENDA A26). A spin lock, never held across anything
// that sleeps: the watchdog thread_call must not wait for a vector's work loop or for a stalled config cycle.
constexpr unsigned kIrqSlots = 8;
struct IrqRegistry {
    IOSimpleLock *lock;
    BSXEIrq *slot[kIrqSlots];
    bool quarantined;   // set by bsxe_irq_disable_all: no source is enabled again and no handler runs until reboot
                        // (written under lock, read lock-free by irq_action with __atomic_load_n)
};
IrqRegistry gIrq;

bool bit(const uint8_t *map, unsigned i) { return (map[i >> 3] >> (i & 7)) & 1; }
void setBit(uint8_t *map, unsigned i) { map[i >> 3] = static_cast<uint8_t>(map[i >> 3] | (1u << (i & 7))); }
void clearBit(uint8_t *map, unsigned i) { map[i >> 3] = static_cast<uint8_t>(map[i >> 3] & ~(1u << (i & 7))); }

void markStatic(unsigned reg, unsigned len) {
    for (unsigned i = reg; i < reg + len && i < kCfgSpace; ++i)
        if (!bit(gF.vol, i)) setBit(gF.stat, i);
}

void storeValue(unsigned reg, unsigned len, uint32_t v) {
    for (unsigned i = 0; i < len && reg + i < kCfgSpace; ++i) {
        gF.value[reg + i] = static_cast<uint8_t>(v >> (8 * i));
        setBit(gF.valid, reg + i);
    }
}

bool allBits(const uint8_t *map, unsigned reg, unsigned len) {
    for (unsigned i = reg; i < reg + len; ++i)
        if (!bit(map, i)) return false;
    return true;
}

uint32_t cachedValue(unsigned reg, unsigned len) {
    uint32_t v = 0;
    for (unsigned i = 0; i < len; ++i) v |= static_cast<uint32_t>(gF.value[reg + i]) << (8 * i);
    return v;
}

// Marks capability headers static as the chain becomes known: classic list from 0x34 (ID, next; plus PCIe
// flags and MSI control at cap + 2), extended list from 0x100 (one header dword each). Bounded like the shim's
// own walkers (nmx_bus.c pci_find_next_cap: 48, pci_find_next_extcap: 960).
void discoverCapabilities() {
    if (bit(gF.valid, kRegCapPtr)) {
        unsigned p = gF.value[kRegCapPtr] & ~3u;
        for (int guard = 0; p >= 0x40 && p + 1 < 0x100 && guard < 48; ++guard) {
            markStatic(p, 2);
            if (!bit(gF.valid, p)) break;
            uint8_t capId = gF.value[p];
            if (capId == kCapPcie || capId == kCapMsi) markStatic(p + 2, 2);
            if (!bit(gF.valid, p + 1)) break;
            p = gF.value[p + 1] & ~3u;
        }
    }
    unsigned e = 0x100;
    for (int guard = 0; e >= 0x100 && e + 4 <= kCfgSpace && guard < 960; ++guard) {
        markStatic(e, 4);
        if (!allBits(gF.valid, e, 4)) break;
        uint32_t hdr = cachedValue(e, 4);
        if (hdr == 0 || hdr == 0xffffffffu) break;
        e = (hdr >> 20) & 0xffc;
    }
}

// Under gF.lock. IOPCIFamily rewrites COMMAND and the MSI capability when an interrupt source is added or
// removed: drop COMMAND from the cache (re-read once, timed, before the guard next decides) and make MSI
// control volatile for the rest of the session.
void invalidateIrqWords() {
    for (unsigned r = kRegCommand; r < kRegCommand + 2; ++r) clearBit(gF.valid, r);
    if (!bit(gF.valid, kRegCapPtr)) return;
    unsigned p = gF.value[kRegCapPtr] & ~3u;
    for (int guard = 0; p >= 0x40 && p + 3 < 0x100 && guard < 48 && bit(gF.valid, p); ++guard) {
        if (gF.value[p] == kCapMsi) {
            for (unsigned r = p + 2; r < p + 4; ++r) {
                clearBit(gF.valid, r);
                clearBit(gF.stat, r);
                setBit(gF.vol, r);
            }
            return;
        }
        if (!bit(gF.valid, p + 1)) return;
        p = gF.value[p + 1] & ~3u;
    }
}

uint64_t nsSince(uint64_t t0) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
    return ns;
}

void syncStage() {
    int s = bsxe_current_stage();
    if (s != stats().stage()) stats().setStage(s);
}

// A deferred log line: built under the lock, emitted after it is dropped (the log/registry path may read the
// statistics and must not wait on the funnel).
struct Pending {
    const char *ev;
    int rc;
    char pairs[160];
};

void pendingSlow(Pending &p, unsigned reg, unsigned width, bool write, uint64_t ns, const char *tag) {
    Text t(p.pairs, sizeof p.pairs);
    t.put("reg="); t.putHex(reg);
    t.put(" width="); t.putUnsigned(width);
    t.put(write ? " rw=w" : " rw=r");
    t.put(" us="); t.putUnsigned(ns / 1000);
    t.put(" tag="); t.put(tag);
    p.ev = "cfg-slow";
}

// LinuxKPI's pci_enable_device asked for I/O decoding of a device without an I/O BAR (commandWithoutUnbackedIo).
void pendingIoDropped(Pending &p, unsigned reg, unsigned width, uint32_t val, uint16_t cached) {
    Text t(p.pairs, sizeof p.pairs);
    t.put("what=cfg-io-enable-dropped reg="); t.putHex(reg);
    t.put(" width="); t.putUnsigned(width);
    t.put(" val="); t.putHex(val);
    t.put(" command="); t.putHex(cached);
    p.ev = "step";
    p.rc = 0;
}

void pendingRefused(Pending &p, unsigned reg, unsigned width, uint32_t val, const char *what) {
    Text t(p.pairs, sizeof p.pairs);
    t.put("reg="); t.putHex(reg);
    t.put(" width="); t.putUnsigned(width);
    t.put(" val="); t.putHex(val);
    t.put(" what="); t.put(what);
    p.ev = "cfg-refused";
    p.rc = -kEPERM;
}

void emit(const Pending &p) {
    if (p.ev) bsxe_log_v1(p.ev, p.rc, p.pairs);
}

uint32_t hwRead(IOPCIDevice *d, unsigned reg, unsigned width) {
    switch (width) {
    case 1: return d->extendedConfigRead8(static_cast<IOByteCount>(reg));
    case 2: return d->extendedConfigRead16(static_cast<IOByteCount>(reg));
    default: return d->extendedConfigRead32(static_cast<IOByteCount>(reg));
    }
}

void hwWrite(IOPCIDevice *d, unsigned reg, unsigned width, uint32_t val) {
    switch (width) {
    case 1: d->extendedConfigWrite8(static_cast<IOByteCount>(reg), static_cast<UInt8>(val)); break;
    case 2: d->extendedConfigWrite16(static_cast<IOByteCount>(reg), static_cast<UInt16>(val)); break;
    default: d->extendedConfigWrite32(static_cast<IOByteCount>(reg), val); break;
    }
}

// Timed hardware read under the lock; stores the bytes that are static. Returns the value read.
uint32_t timedRead(unsigned reg, unsigned width, const char *tag, Pending &p) {
    syncStage();
    uint64_t t0 = mach_absolute_time();
    uint32_t v = hwRead(gF.pci, reg, width);
    uint64_t ns = nsSince(t0);
    if (stats().recordAccess(static_cast<uint16_t>(reg), static_cast<uint8_t>(width), CfgRw::Read, ns, tag))
        pendingSlow(p, reg, width, false, ns, tag);
    for (unsigned i = 0; i < width; ++i)
        if (bit(gF.stat, reg + i)) storeValue(reg + i, 1, v >> (8 * i));
    discoverCapabilities();
    return v;
}

void timedWrite(unsigned reg, unsigned width, uint32_t val, const char *tag, Pending &p) {
    syncStage();
    uint64_t t0 = mach_absolute_time();
    hwWrite(gF.pci, reg, width, val);
    uint64_t ns = nsSince(t0);
    if (stats().recordAccess(static_cast<uint16_t>(reg), static_cast<uint8_t>(width), CfgRw::Write, ns, tag))
        pendingSlow(p, reg, width, true, ns, tag);
}

bool validAccess(int reg, int width) {
    return (width == 1 || width == 2 || width == 4) && reg >= 0 && static_cast<unsigned>(reg) + static_cast<unsigned>(width) <= kCfgSpace;
}

uint32_t allOnes(int width) { return width == 1 ? 0xffu : width == 2 ? 0xffffu : 0xffffffffu; }

// The funnel read under the lock. Static bytes not yet cached are fetched with one aligned dword read, which
// covers the 13 header reads of the shim's fill_pci_info in a handful of cycles.
uint32_t funnelRead(unsigned reg, unsigned width, Pending &p) {
    if (allBits(gF.valid, reg, width)) {
        stats().recordCached();
        return cachedValue(reg, width);
    }
    if (allBits(gF.stat, reg, width)) {
        unsigned a = reg & ~3u;
        if (reg + width <= a + 4) {
            (void)timedRead(a, 4, "static", p);
            if (allBits(gF.valid, reg, width)) return cachedValue(reg, width);
        }
    }
    return timedRead(reg, width, "read", p);
}

// COMMAND as cached at bind (or now, timed, if bind could not read it).
uint16_t commandCached(Pending &p) {
    if (!allBits(gF.valid, kRegCommand, 2)) (void)timedRead(kRegCommand, 2, "command", p);
    return static_cast<uint16_t>(cachedValue(kRegCommand, 2));
}

// Refusals are counted, leave the hardware untouched and queue ev=cfg-refused.
void funnelWrite(unsigned reg, unsigned width, uint32_t val, Pending &p) {
    const unsigned end = reg + width;
    if ((reg < kRegBarEnd && end > kRegBar0) || (reg < kRegRom + 4 && end > kRegRom)) {
        stats().recordRefused();
        pendingRefused(p, reg, width, val, "bar");
        return;
    }
    if (reg < kRegCommand + 2 && end > kRegCommand) {
        uint16_t cached = commandCached(p);
        uint16_t next = cached;
        for (unsigned i = 0; i < width; ++i) {
            unsigned r = reg + i;
            if (r == kRegCommand || r == kRegCommand + 1) {
                unsigned shift = 8 * (r - kRegCommand);
                next = static_cast<uint16_t>((next & ~(0xffu << shift)) | (((val >> (8 * i)) & 0xffu) << shift));
            }
        }
        const uint16_t backed = commandWithoutUnbackedIo(cached, next, gF.ioBarAssigned);
        if (backed != next) {
            // The I/O bit is bit 0 of byte 0x04, which this write covers (reg <= 0x04 < end).
            pendingIoDropped(p, reg, width, val, cached);
            val &= ~(static_cast<uint32_t>(kPciCommandIo) << (8 * (kRegCommand - reg)));
            next = backed;
        }
        CommandWrite d = commandWriteDecision(cached, next);
        if (d == CommandWrite::Refuse) {
            stats().recordRefused();
            pendingRefused(p, reg, width, val, "command");
            return;
        }
        bool onlyCommand = reg >= kRegCommand && end <= kRegCommand + 2;
        if (d == CommandWrite::Drop && onlyCommand) {
            stats().recordCached();
            return;
        }
        timedWrite(reg, width, val, "command", p);
        storeValue(kRegCommand, 2, next);
        for (unsigned r = reg; r < end; ++r)
            if (r < kRegCommand || r >= kRegCommand + 2) clearBit(gF.valid, r);
        return;
    }
    timedWrite(reg, width, val, "write", p);
    for (unsigned r = reg; r < end; ++r) clearBit(gF.valid, r);
}

uint32_t le32(OSObject *o, bool *ok) {
    OSData *d = OSDynamicCast(OSData, o);
    *ok = false;
    if (d == nullptr || d->getLength() < 4) return 0;
    const uint8_t *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
    *ok = true;
    return b[0] | (static_cast<uint32_t>(b[1]) << 8) | (static_cast<uint32_t>(b[2]) << 16) |
           (static_cast<uint32_t>(b[3]) << 24);
}

uint32_t prop32(IOPCIDevice *pci, const char *key, bool *ok) {
    OSObject *o = pci->copyProperty(key);
    uint32_t v = le32(o, ok);
    if (o) o->release();
    return v;
}

// assigned-addresses: 5 cells per BAR (phys.hi, phys.mid, phys.lo, size.hi, size.lo); phys.hi bits 7:0 are the
// register, 25:24 the space (1 I/O, 2 mem32, 3 mem64), bit 30 prefetchable (IEEE 1275 PCI binding).
unsigned prefillBars(IOPCIDevice *pci, bool *ioBar) {
    *ioBar = false;
    OSObject *o = pci->copyProperty("assigned-addresses");
    OSData *d = OSDynamicCast(OSData, o);
    unsigned n = 0;
    if (d != nullptr) {
        const uint8_t *b = static_cast<const uint8_t *>(d->getBytesNoCopy());
        unsigned len = d->getLength();
        for (unsigned off = 0; off + 20 <= len; off += 20) {
            uint32_t cell[3];
            for (unsigned c = 0; c < 3; ++c) {
                const uint8_t *q = b + off + 4 * c;
                cell[c] = q[0] | (static_cast<uint32_t>(q[1]) << 8) | (static_cast<uint32_t>(q[2]) << 16) |
                          (static_cast<uint32_t>(q[3]) << 24);
            }
            unsigned reg = cell[0] & 0xff;
            unsigned space = (cell[0] >> 24) & 3;
            bool prefetch = (cell[0] >> 30) & 1;
            if (reg < kRegBar0 || reg >= kRegBarEnd || (reg & 3) || space == 0) continue;
            if (space == 1) {
                storeValue(reg, 4, (cell[2] & ~3u) | 1u);
                *ioBar = true;
            } else {
                uint32_t lo = (cell[2] & ~0xfu) | (prefetch ? 8u : 0u) | (space == 3 ? 4u : 0u);
                storeValue(reg, 4, lo);
                if (space == 3 && reg + 4 < kRegBarEnd) storeValue(reg + 4, 4, cell[1]);
            }
            ++n;
        }
    }
    if (o) o->release();
    return n;
}

// GMCH_CTRL through the BAR0 mirror (PLAN.md §6.3 "GGC by MMIO"). GGC's low word has the config layout
// (GGMS 7:6, GMS 15:8: regs/xe_regs.h:34-35 vs i915_drm.h:54-57).
bool seedGgc(IOPCIDevice *pci, uint32_t *ggc) {
    IODeviceMemory *mem = pci->getDeviceMemoryWithRegister(kRegBar0);
    if (mem == nullptr || mem->getLength() < kGgcMmio + 4) return false;
    IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    if (map == nullptr) return false;
    const volatile uint32_t *r =
        reinterpret_cast<const volatile uint32_t *>(static_cast<uintptr_t>(map->getVirtualAddress()) + kGgcMmio);
    uint32_t v = *r;
    map->release();
    if (v == 0xffffffffu) return false;
    *ggc = v;
    storeValue(kRegGmch, 2, v & 0xffffu);
    return true;
}

}  // namespace

bool pciIsGfx0(IOPCIDevice *pci, GfxIdentity *out) {
    if (pci == nullptr) return false;
    GfxIdentity id{};
    bool okV = false, okD = false, okC = false, okR = false, okSv = false, okSd = false;
    id.vendor = static_cast<uint16_t>(prop32(pci, "vendor-id", &okV));
    id.device = static_cast<uint16_t>(prop32(pci, "device-id", &okD));
    id.classCode = prop32(pci, "class-code", &okC) & 0xffffffu;
    id.revision = static_cast<uint8_t>(prop32(pci, "revision-id", &okR));
    id.subvendor = static_cast<uint16_t>(prop32(pci, "subsystem-vendor-id", &okSv));
    id.subdevice = static_cast<uint16_t>(prop32(pci, "subsystem-id", &okSd));
    id.bus = pci->getBusNumber();
    id.dev = pci->getDeviceNumber();
    id.func = pci->getFunctionNumber();
    if (out) *out = id;
    return okV && okD && okC && id.vendor == kGfxVendor && id.device == kGfxDevice &&
           (id.classCode >> 16) == 0x03 && id.bus == 0 && id.dev == 2 && id.func == 0;
}

IOPCIDevice *pciFindGfx0() {
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (match == nullptr) return nullptr;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (it == nullptr) return nullptr;
    IOPCIDevice *found = nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o);
        if (d != nullptr && pciIsGfx0(d, nullptr)) {
            d->retain();
            found = d;
            break;
        }
    }
    it->release();
    return found;
}

int platformInit() {
    if (gIrq.lock == nullptr) gIrq.lock = IOSimpleLockAlloc();
    if (gIrq.lock == nullptr) return kEIO;
    if (gF.lock != nullptr) return 0;
    stats().reset();
    IOLock *l = IOLockAlloc();
    if (l == nullptr) return kEIO;
    gF.lock = l;
    return 0;
}

void platformFini() {
    pciUnbind();
    if (gF.lock != nullptr) {
        IOLockFree(gF.lock);
        gF.lock = nullptr;
    }
    // The registry lock stays: a watchdog thread_call may still run bsxe_irq_disable_all after stop() began.
}

int pciBind(IOPCIDevice *pci, GfxIdentity *out) {
    GfxIdentity id{};
    if (!pciIsGfx0(pci, &id)) return kEINVAL;
    if (platformInit() != 0) return kEIO;
    Pending p{};
    IOLockLock(gF.lock);
    if (gF.pci != nullptr) {
        IOLockUnlock(gF.lock);
        return kEBUSY;
    }
    byteZero(gF.value, sizeof gF.value);
    byteZero(gF.valid, sizeof gF.valid);
    byteZero(gF.stat, sizeof gF.stat);
    byteZero(gF.vol, sizeof gF.vol);
    // PLAN.md §6.3 read-once set.
    markStatic(0x00, 0x10);
    markStatic(kRegBar0, kRegBarEnd - kRegBar0);
    markStatic(0x2c, 4);
    markStatic(kRegCapPtr, 1);
    markStatic(0x3c, 2);
    markStatic(kRegGmch, 2);
    // Registry seeds: these are never read from config space.
    storeValue(0x00, 2, id.vendor);
    storeValue(0x02, 2, id.device);
    storeValue(0x08, 1, id.revision);
    storeValue(0x09, 3, id.classCode);
    bool ok = false;
    uint32_t sv = prop32(pci, "subsystem-vendor-id", &ok);
    if (ok) storeValue(0x2c, 2, sv);
    uint32_t sd = prop32(pci, "subsystem-id", &ok);
    if (ok) storeValue(0x2e, 2, sd);
    id.barsFromRegistry = prefillBars(pci, &gF.ioBarAssigned);
    id.ggcFromMmio = seedGgc(pci, &id.ggc);
    if (IODeviceMemory *bar2 = pci->getDeviceMemoryWithRegister(kRegBar2)) {
        gF.bar2Base = bar2->getPhysicalAddress();
        gF.bar2Len = bar2->getLength();
    } else {
        gF.bar2Base = gF.bar2Len = 0;
    }
    pci->retain();
    gF.pci = pci;
    id.command = static_cast<uint16_t>(timedRead(kRegCommand, 2, "bind-command", p));
    gF.id = id;
    IOLockUnlock(gF.lock);
    emit(p);
    if (out) *out = id;
    return 0;
}

// #683 H2.2, S4 resume (the service's power thread, before xe_pm_resume): IOPCIFamily restored GFX0's config space
// as its parent powered up (IOPCIDevice.cpp:780-792); what the firmware changed meanwhile must not be served from the
// cache. Every cached byte that is not read-once is dropped, and COMMAND with them (as invalidateIrqWords does: it is
// read once, timed, here); then Memory and Bus Master are set as Linux's pci_enable_device and pci_set_master do
// (xe_pci.c:959-963). The read-once bytes (identity, BARs, capability headers, GMCH) describe the same device.
void pciResume() {
    if (gF.lock == nullptr) return;
    Pending p{};
    IOLockLock(gF.lock);
    if (gF.pci != nullptr) {
        for (unsigned r = 0; r < kCfgSpace; ++r)
            if (!bit(gF.stat, r)) clearBit(gF.valid, r);
        for (unsigned r = kRegCommand; r < kRegCommand + 2; ++r) clearBit(gF.valid, r);
        const uint16_t now = static_cast<uint16_t>(timedRead(kRegCommand, 2, "resume-command", p));
        const uint16_t want = commandAfterResume(now, gF.ioBarAssigned);
        if (want != now) timedWrite(kRegCommand, 2, want, "resume-command", p);
        storeValue(kRegCommand, 2, want);
    }
    IOLockUnlock(gF.lock);
    emit(p);
}

// #749, S4 suspend (the service's power thread, after xe_pm_suspend returned 0): Bus Master off, as Linux's
// xe_pci_suspend does with pci_disable_device after pci_save_state (xe_pci.c:1329-1330). The write is the glue's own,
// past the funnel's COMMAND guard, which refuses xe's clears because a Memory clear would cut WindowServer's BAR2
// decode; Memory and I/O stay. IOPCIFamily saves COMMAND as it is now when GFX0 powers off and writes it back at
// the restore; pciResume sets Bus Master again before xe_pm_resume.
void pciSuspend() {
    if (gF.lock == nullptr) return;
    Pending p{};
    IOLockLock(gF.lock);
    if (gF.pci != nullptr) {
        clearBit(gF.valid, kRegCommand);
        clearBit(gF.valid, kRegCommand + 1);
        const uint16_t now = static_cast<uint16_t>(timedRead(kRegCommand, 2, "suspend-command", p));
        const uint16_t want = commandAfterSuspend(now);
        if (want != now) timedWrite(kRegCommand, 2, want, "suspend-command", p);
        storeValue(kRegCommand, 2, want);
    }
    IOLockUnlock(gF.lock);
    emit(p);
}

void pciUnbind() {
    if (gF.lock == nullptr) return;
    IOLockLock(gF.lock);
    IOPCIDevice *d = gF.pci;
    gF.pci = nullptr;
    IOLockUnlock(gF.lock);
    if (d) d->release();
}

IOPCIDevice *pciBound() { return gF.pci; }

void cfgSnapshot(CfgStats &out) {
    if (gF.lock == nullptr) { out.reset(); return; }
    IOLockLock(gF.lock);
    out = stats();
    IOLockUnlock(gF.lock);
}

void cfgStageView(int stage, uint64_t *reads, uint64_t *maxNs) {
    *reads = 0;
    *maxNs = 0;
    if (gF.lock == nullptr) return;
    IOLockLock(gF.lock);
    if (stats().stage() == stage) {
        *reads = stats().stageReads();
        *maxNs = stats().stageMaxNs();
    }
    IOLockUnlock(gF.lock);
}

uint64_t pciTimerStart() { return mach_absolute_time(); }

void pciTimerEnd(uint64_t start, const char *tag, bool write) {
    uint64_t ns = nsSince(start);
    if (gF.lock == nullptr) return;
    Pending p{};
    IOLockLock(gF.lock);
    syncStage();
    if (stats().recordAccess(kCfgRegCall, 0, write ? CfgRw::Write : CfgRw::Read, ns, tag))
        pendingSlow(p, kCfgRegCall, 0, write, ns, tag);
    IOLockUnlock(gF.lock);
    emit(p);
}

}  // namespace bsxe

using namespace bsxe;

extern "C" void bsxe_cfg_stats(struct bsxe_cfg_stats *out) {
    static_assert(sizeof(struct bsxe_cfg_stats) == sizeof(CfgCounters), "bsxe_cfg_stats layout");
    if (out == nullptr) return;
    CfgCounters c{};
    if (gF.lock != nullptr) {
        IOLockLock(gF.lock);
        c = stats().counters();
        IOLockUnlock(gF.lock);
    }
    out->reads = c.reads;
    out->writes = c.writes;
    out->cached = c.cached;
    out->refused = c.refused + __atomic_load_n(&gF.refusedUnbound, __ATOMIC_RELAXED);
    out->over_1ms = c.over_1ms;
    out->max_ns = c.max_ns;
    for (unsigned i = 0; i < kCfgBuckets; ++i) out->buckets[i] = c.buckets[i];
}

namespace {

// True when `pci` is the bound GFX0; otherwise counts the refusal. The caller then does nothing.
bool served(void *pci) {
    if (pci != nullptr && pci == gF.pci && gF.lock != nullptr) return true;
    if (pci != nullptr) __atomic_fetch_add(&gF.refusedUnbound, 1, __ATOMIC_RELAXED);
    return false;
}

}  // namespace

extern "C" uint32_t nmx_xnu_pci_read(void *pci, int reg, int width)
{
    if (!served(pci) || !validAccess(reg, width))   /* reads like a device that is not there */
        return allOnes(width);
    Pending p{};
    IOLockLock(gF.lock);
    uint32_t v = gF.pci ? funnelRead(static_cast<unsigned>(reg), static_cast<unsigned>(width), p) : allOnes(width);
    IOLockUnlock(gF.lock);
    emit(p);
    return v;
}

extern "C" void nmx_xnu_pci_write(void *pci, int reg, uint32_t val, int width)
{
    if (!served(pci) || !validAccess(reg, width))
        return;
    Pending p{};
    IOLockLock(gF.lock);
    if (gF.pci) funnelWrite(static_cast<unsigned>(reg), static_cast<unsigned>(width), val, p);
    IOLockUnlock(gF.lock);
    emit(p);    /* cfg-refused carries rc -EPERM, cfg-slow rc 0 */
}

extern "C" void nmx_xnu_pci_location(void *pci, uint32_t *domain, uint8_t *bus, uint8_t *dev, uint8_t *func)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    *domain = 0;
    if (d == nullptr) {
        *bus = *dev = *func = 0xff;
        return;
    }
    *bus = d->getBusNumber();       /* IOPCIAddressSpace fields: no config cycle */
    *dev = d->getDeviceNumber();
    *func = d->getFunctionNumber();
}

static IOOptionBits cache_option(int cache)
{
    switch (cache) {
    case NMX_CACHE_UC: return kIOMapInhibitCache;
    case NMX_CACHE_WC: return kIOMapWriteCombineCache;
    case NMX_CACHE_WT: return kIOMapWriteThruCache;
    default: return kIOMapDefaultCache;
    }
}

/* #36 rule made structural: the stolen-memory aperture (BAR2 at 0x18, its high half 0x1c) is never mapped. */
extern "C" void *nmx_xnu_pci_map_bar(void *pci, int bar_reg, int cache, uint64_t *phys, uint64_t *size, void **handle)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    *handle = nullptr;
    if (!served(pci))
        return nullptr;
    if (bar_reg == kRegBar2 || bar_reg == kRegBar2 + 4) {
        IOLockLock(gF.lock);
        stats().recordRefused();
        IOLockUnlock(gF.lock);
        Pending p{};
        pendingRefused(p, static_cast<unsigned>(bar_reg), 4, 0, "bar2-map");
        emit(p);
        return nullptr;
    }
    IODeviceMemory *mem = d->getDeviceMemoryWithRegister((UInt8)bar_reg);
    if (mem == nullptr)
        return nullptr;
    IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | cache_option(cache));
    if (map == nullptr)
        return nullptr;
    *phys = map->getPhysicalAddress();
    *size = map->getLength();
    *handle = map;
    return (void *)(uintptr_t)map->getVirtualAddress();
}

/*
 * The BAR2 ban for every kernel mapping, not only map_bar (review C14/F11): LinuxKPI ioremap/devm_ioremap_wc reach
 * nmx_xnu_map_phys through pmap_mapdev_attr (nmx_page.c:654-659) with pci_resource_start(pdev, 2) as the address
 * (6.14 xe_ttm_stolen_mgr.c:256, cut today by E-STOLEN-2). The shim calls this from nmx_vm.cpp (X2 edit
 * E-SHIM-BAR2-MAP) and the glue's own kmapPhys does too. 0 = allowed; EPERM = overlaps GFX0's BAR2 (refused, logged).
 */
extern "C" int bsxe_map_phys_check(uint64_t pa, size_t size)
{
    uint64_t base = gF.bar2Base, len = gF.bar2Len;
    const bool unknown = len == 0;   /* before pciBind, or IOKit assigned no BAR2: fail closed (agy review 4, F-04) */
    if (size == 0)
        size = 1;   /* the mappers round a zero-length request up to the page that holds pa (agy review 3, B) */
    uint64_t end = pa + size;
    if (end < pa)
        end = ~0ULL;
    if (!unknown && (end <= base || pa >= base + len))
        return 0;
    if (gF.lock != nullptr) {
        IOLockLock(gF.lock);
        stats().recordRefused();
        IOLockUnlock(gF.lock);
    }
    char pairs[96];
    Text t(pairs, sizeof pairs);
    t.put(unknown ? "what=bar2-unknown pa=" : "what=bar2-map pa="); t.putHex(pa);
    t.put(" size="); t.putHex(size);
    bsxe_log_v1("cfg-refused", -kEPERM, pairs);
    return kEPERM;
}

/* BAR type from the cached BAR value (registry-seeded from assigned-addresses); a BAR the registry did not list
 * is read once through the funnel (static register) instead of NullMoth's raw configRead32. */
extern "C" int nmx_xnu_pci_bar_info(void *pci, int bar_reg, uint64_t *phys, uint64_t *size, int *is_io)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (!served(pci) || bar_reg < kRegBar0 || bar_reg + 4 > kRegBarEnd || (bar_reg & 3))
        return 0;
    IODeviceMemory *mem = d->getDeviceMemoryWithRegister((UInt8)bar_reg);
    if (mem == nullptr)
        return 0;
    *phys = mem->getPhysicalAddress();
    *size = mem->getLength();
    *is_io = (nmx_xnu_pci_read(pci, bar_reg, 4) & 1) != 0;
    return 1;
}

/* ---- interrupts --------------------------------------------------------------------------------------------------- */

/* the owner of an interrupt event source must be an OSObject; this one carries the driver's handler */
class BSXEIrq : public OSObject {
    OSDeclareDefaultStructors(BSXEIrq)
public:
    IOWorkLoop *wl;
    IOInterruptEventSource *es;
    void (*handler)(void *);
    void *arg;
    int vector;
    int index;
    uint64_t setupAbs;
    volatile SInt32 delivered;
    bool orphaned;   // source removed by bsxe_devres_unwind; only the release is left
    bool retired;    // teardown or orphaning began: irq_action no longer calls the handler (bsxe_irq_gate.hpp)
    bool initIrq() {
        wl = nullptr; es = nullptr; handler = nullptr; arg = nullptr; delivered = 0; orphaned = false;
        retired = false;
        return init();
    }
};
OSDefineMetaClassAndStructors(BSXEIrq, OSObject)

static volatile SInt64 gIrqDeliveredTotal;   /* MSI deliveries across all vectors since boot (plain data, D27) */
static volatile SInt64 gIrqSuppressedTotal;  /* of those, not passed to the handler (quarantine or retired vector) */
static bsxe::IrqThreadStats gIrqThread;      /* the interrupt threads' priority requests (bsxe_irq_priority.hpp) */

/* runs on the vector's own work-loop thread, at priority 94 (bsxe_irq_priority.hpp): xe's handler (dg1_irq_handler)
 * is never on the primary interrupt path. May sleep: the handler and the irq_works it queues take the port's
 * mutex-backed spinlocks. */
static void irq_action(OSObject *owner, IOInterruptEventSource *src, int count)
{
    (void)src;
    (void)count;
    BSXEIrq *irq = OSDynamicCast(BSXEIrq, owner);
    if (irq == nullptr)
        return;
    OSIncrementAtomic64(&gIrqDeliveredTotal);   /* bsxe_irq_counters: all vectors, this boot */
    /*
     * X13R2: disable() does not stop a plain MSI from reaching this action (bsxe_irq_gate.hpp), so the quarantine
     * and a teardown in progress are enforced here. The first suppressed delivery is logged with its reason.
     */
    const IrqDispatch d = irqDispatch(__atomic_load_n(&gIrq.quarantined, __ATOMIC_ACQUIRE),
                                      __atomic_load_n(&irq->retired, __ATOMIC_ACQUIRE));
    if (d != IrqDispatch::Run) {
        if (OSIncrementAtomic64(&gIrqSuppressedTotal) == 0) {
            char pairs[96];
            Text t(pairs, sizeof pairs);
            t.put("what=irq-suppressed reason="); t.put(irqDispatchName(d));
            t.put(" vector="); t.putUnsigned(static_cast<unsigned>(irq->vector));
            t.put(" index="); t.putUnsigned(static_cast<unsigned>(irq->index));
            bsxe_log_v1("step", 0, pairs);
        }
        return;
    }
    if (OSIncrementAtomic(&irq->delivered) == 0) {
        char pairs[96];
        Text t(pairs, sizeof pairs);
        t.put("vector="); t.putUnsigned(static_cast<unsigned>(irq->vector));
        t.put(" index="); t.putUnsigned(static_cast<unsigned>(irq->index));
        t.put(" after_ms="); t.putUnsigned(nsSince(irq->setupAbs) / 1000000);
        bsxe_log_v1("irq-first", 0, pairs);
    }
    /*
     * Linux runs an irq_work queued by a hard interrupt handler when that handler returns, still in interrupt
     * context. xe signals its hardware fences from one, so the works the handler queues run here, on this thread,
     * before the action returns (glue/xe/bsxe_irq_work.c): a job's waiter is woken by this thread and not by a
     * taskqueue thread this thread would have to wake first (#1045).
     */
    struct bsxe_irq_frame works;
    bsxe_irq_work_enter(&works);
    irq->handler(irq->arg);
    bsxe_irq_work_leave(&works);
}

/*
 * Registers `irq` and enables it in one critical section with the quarantine check (review C14/F5): once
 * bsxe_irq_disable_all has run, no source can be enabled, because both take gIrq.lock. Enabling an MSI source
 * takes no sleeping lock: IOService::enableInterrupt resolves nothing (lookupInterrupt(..., false)) and
 * IOInterruptController::enableInterrupt only clears soft/hard disable flags and spins while the vector is
 * active (xnu iokit/Kernel/IOService.cpp:9162-9174, IOInterruptController.cpp:296-334). The enable is timed
 * here and recorded after the spin lock is dropped (the funnel lock is a mutex).
 */
static bool irq_register_enable(BSXEIrq *irq)
{
    if (gIrq.lock == nullptr)
        return false;
    bool ok = false;
    uint64_t t0 = 0;
    IOSimpleLockLock(gIrq.lock);
    for (unsigned i = 0; !gIrq.quarantined && !ok && i < kIrqSlots; i++)
        if (gIrq.slot[i] == nullptr) {
            gIrq.slot[i] = irq;
            ok = true;
        }
    if (ok) {
        t0 = pciTimerStart();
        irq->es->enable();
    }
    IOSimpleLockUnlock(gIrq.lock);
    if (ok)
        pciTimerEnd(t0, "irq-enable", true);
    return ok;
}

static void irq_unregister(BSXEIrq *irq)
{
    if (gIrq.lock == nullptr)
        return;
    IOSimpleLockLock(gIrq.lock);
    for (unsigned i = 0; i < kIrqSlots; i++)
        if (gIrq.slot[i] == irq)
            gIrq.slot[i] = nullptr;
    IOSimpleLockUnlock(gIrq.lock);
}

static bool irq_quarantined()
{
    if (gIrq.lock == nullptr)
        return false;
    IOSimpleLockLock(gIrq.lock);
    bool q = gIrq.quarantined;
    IOSimpleLockUnlock(gIrq.lock);
    return q;
}

/*
 * IOPCIFamily programs config space when a vector's event source is added to or removed from a work loop:
 * registerInterrupt enables the device's MSI (MSI address/data/control) and sets COMMAND bits (Bus Master,
 * INTx Disable), unregisterInterrupt's disableDeviceMSI rewrites MSI control and does a COMMAND
 * read-modify-write (review C6). Those cycles bypass the funnel, so the calls are timed with BSXE_TIMED_PCI_W
 * and the cached words they change are dropped afterwards: COMMAND is re-read (timed, once) before the guard
 * next decides, and MSI control stays volatile (never cached again, review C14/F12).
 */
static void irq_cfg_changed()
{
    IOLockLock(gF.lock);
    invalidateIrqWords();
    IOLockUnlock(gF.lock);
}

static IOReturn irq_add_source(BSXEIrq *irq)
{
    IOLockLock(gF.lock);
    invalidateIrqWords();   /* also marks MSI control volatile before IOPCIFamily touches it */
    IOLockUnlock(gF.lock);
    IOReturn r = kIOReturnError;
    BSXE_TIMED_PCI_W("irq-add", r = irq->wl->addEventSource(irq->es));
    irq_cfg_changed();
    return r;
}

static void irq_remove_source(BSXEIrq *irq)
{
    BSXE_TIMED_PCI_W("irq-remove", irq->wl->removeEventSource(irq->es));
    irq_cfg_changed();
}

/* the IOKit interrupt index of the n-th message-signalled vector; there is no legacy index (D21) */
static int msi_index(IOPCIDevice *d, int vector)
{
    int n = 0;
    for (int index = 0; index < 64; index++) {
        int type = 0;
        IOReturn r = kIOReturnError;
        BSXE_TIMED_PCI("irq-type", r = d->getInterruptType(index, &type));
        if (r != kIOReturnSuccess)
            break;
        if (type & kIOInterruptTypePCIMessaged) {
            if (n == vector)
                return index;
            n++;
        }
    }
    return -1;
}

/*
 * Message-signalled vectors IOPCIFamily already publishes on GFX0 (getInterruptType with kIOInterruptTypePCIMessaged).
 * NullMoth asked IOPCIFamily for one with IOPCIDevice::configureInterrupts (NullMoth-Xe 0026); that method is not in
 * the pinned MacKernelSDK header (PLAN-ADDENDA A14), so nothing is requested here. Zero means MSI is unavailable and
 * stage 3 fails with -1013 (D21): there is no legacy-line fallback.
 */
extern "C" int nmx_xnu_pci_msi_count(void *pci)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (!served(pci))
        return 0;
    int n = 0;
    while (msi_index(d, n) >= 0)
        n++;
    if (n == 0)
        bsxe_log_v1("refused", -1013, "what=msi-unavailable");
    return n;
}

extern "C" int nmx_xnu_pci_irq_setup(void *pci, int vector, void (*handler)(void *), void *arg, void **cookie)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    *cookie = nullptr;
    if (!served(pci) || handler == nullptr)
        return kIOReturnNotFound;
    if (irq_quarantined())
        return kIOReturnNotPermitted;
    if (vector < 0) {   /* rid 0, the legacy line: never used (D21) */
        bsxe_log_v1("refused", -1013, "what=intx");
        return kIOReturnUnsupported;
    }
    int index = msi_index(d, vector);
    if (index < 0)
        return kIOReturnNotFound;
    BSXEIrq *irq = OSTypeAlloc(BSXEIrq);
    if (irq == nullptr || !irq->initIrq()) {
        if (irq)
            irq->release();
        return kIOReturnNoMemory;
    }
    irq->handler = handler;
    irq->arg = arg;
    irq->vector = vector;
    irq->index = index;
    irq->wl = IOWorkLoop::workLoop();
    if (irq->wl == nullptr) {
        irq->release();
        return kIOReturnNoMemory;
    }
    /*
     * The work loop's thread, which runs nothing but irq_action, is raised before the source exists, so the first
     * interrupt already runs at 94 (bsxe_irq_priority.hpp). getThread() is not null here: IOWorkLoop::init fails,
     * and workLoop() returns null, when it cannot start the thread, and the thread ends only when the last
     * reference to the loop goes (xnu-12377.121.6 iokit/Kernel/IOWorkLoop.cpp). thread_policy_set takes the
     * thread's mutex and may sleep, as addEventSource below does.
     */
    irqThreadRaise([irq](int importance) {
        thread_precedence_policy_data_t precedence = { importance };
        return static_cast<int>(thread_policy_set(irq->wl->getThread(), THREAD_PRECEDENCE_POLICY,
                                                  reinterpret_cast<thread_policy_t>(&precedence),
                                                  THREAD_PRECEDENCE_POLICY_COUNT));
    }, gIrqThread);
    /* provider is GFX0 although the glue is not its client (glue-plan §3.2 step 6) */
    irq->es = IOInterruptEventSource::interruptEventSource(irq, irq_action, d, index);
    if (irq->es == nullptr || irq_add_source(irq) != kIOReturnSuccess) {
        if (irq->es)
            irq->es->release();
        irq->wl->release();
        irq->release();
        return kIOReturnError;
    }
    irq->setupAbs = mach_absolute_time();
    if (!irq_register_enable(irq)) {   /* quarantined, or no free slot: the source is never enabled */
        irq_remove_source(irq);
        irq->es->release();
        irq->wl->release();
        irq->release();
        return kIOReturnNotPermitted;
    }
    *cookie = irq;
    return 0;
}

static IOReturn drain_action(OSObject *, void *, void *, void *, void *)
{
    return kIOReturnSuccess;
}

/* synchronize_irq: the work loop gate is held while a handler runs, so taking it once waits for that handler */
extern "C" void nmx_xnu_pci_irq_drain(void *cookie)
{
    BSXEIrq *irq = (BSXEIrq *)cookie;
    if (irq != nullptr && irq->wl != nullptr && !irq->orphaned)
        irq->wl->runAction(drain_action, irq);
}

/* enable re-checks the quarantine under the registry lock (F5); disable needs no lock */
extern "C" void nmx_xnu_pci_irq_enable(void *cookie, int on)
{
    BSXEIrq *irq = (BSXEIrq *)cookie;
    if (irq == nullptr || irq->orphaned)
        return;
    if (!on || gIrq.lock == nullptr) {
        irq->es->disable();
        return;
    }
    IOSimpleLockLock(gIrq.lock);
    if (gIrq.quarantined)
        irq->es->disable();
    else
        irq->es->enable();
    IOSimpleLockUnlock(gIrq.lock);
}

/* disable, then removeEventSource (it takes the gate, so a running handler finishes), then release */
extern "C" void nmx_xnu_pci_irq_teardown(void *cookie)
{
    BSXEIrq *irq = (BSXEIrq *)cookie;
    if (irq == nullptr)
        return;
    irq_unregister(irq);
    __atomic_store_n(&irq->retired, true, __ATOMIC_RELEASE);   /* free_irq: no handler call from here on */
    if (!irq->orphaned) {   /* an orphan's source was already removed by bsxe_devres_unwind */
        irq->es->disable();
        irq_remove_source(irq);
    }
    irq->es->release();
    irq->wl->release();
    irq->release();
}

/*
 * Vectors still registered after xe's devres unwind (its irq_uninstall should have freed them) would keep a
 * handler whose argument lives in the pci_dev softc that nmx_bus_remove_device frees next. They are disabled and
 * removed from their work loops here, before that free; the objects are kept (orphaned) because the shim's
 * nmx_intr may still hold the cookie, and a later nmx_xnu_pci_irq_teardown then only releases them.
 */
static unsigned irq_orphan_all()
{
    BSXEIrq *left[kIrqSlots] = {};
    unsigned n = 0;
    if (gIrq.lock == nullptr)
        return 0;
    IOSimpleLockLock(gIrq.lock);
    for (unsigned i = 0; i < kIrqSlots; i++)
        if (gIrq.slot[i] != nullptr) {
            left[n++] = gIrq.slot[i];
            gIrq.slot[i] = nullptr;
            __atomic_store_n(&left[n - 1]->retired, true, __ATOMIC_RELEASE);   /* its softc is freed next */
            left[n - 1]->es->disable();
            left[n - 1]->orphaned = true;   /* under the lock: a concurrent teardown then only releases */
            /* agy review 4, F-01: that teardown may release irq, wl and es before the removal below runs */
            left[n - 1]->retain();
            left[n - 1]->wl->retain();
            left[n - 1]->es->retain();
        }
    IOSimpleLockUnlock(gIrq.lock);
    for (unsigned i = 0; i < n; i++) {
        irq_remove_source(left[i]);
        left[i]->es->release();
        left[i]->wl->release();
        left[i]->release();
    }
    return n;
}

static unsigned irq_live_count()
{
    unsigned n = 0;
    if (gIrq.lock == nullptr)
        return 0;
    IOSimpleLockLock(gIrq.lock);
    for (unsigned i = 0; i < kIrqSlots; i++)
        if (gIrq.slot[i] != nullptr)
            n++;
    IOSimpleLockUnlock(gIrq.lock);
    return n;
}

/*
 * Stage checks (glue/stages, G3 "MSI count rose" and stage 6 "MSI deliveries stopped"): total deliveries since boot
 * and the number of live vectors. Always available here; the stage unit carries a weak fallback that reports -1.
 */
extern "C" int bsxe_irq_counters(unsigned long long *delivered, unsigned *vectors)
{
    if (delivered)
        *delivered = static_cast<unsigned long long>(OSAddAtomic64(0, &gIrqDeliveredTotal));   /* F-15: one atomic read */
    if (vectors)
        *vectors = irq_live_count();
    return 0;
}

/* debug.bigsurfxe_wake_path: interrupt threads raised, requests xnu refused, the last thread_policy_set result, and
 * the priority the latest vector's thread was left at (bsxe_irq_priority.hpp IrqThreadStats). */
extern "C" void bsxe_irq_thread_counts(unsigned long long out[4])
{
    out[0] = __atomic_load_n(&gIrqThread.raised, __ATOMIC_RELAXED);
    out[1] = __atomic_load_n(&gIrqThread.refused, __ATOMIC_RELAXED);
    out[2] = static_cast<unsigned int>(__atomic_load_n(&gIrqThread.lastKr, __ATOMIC_RELAXED));
    out[3] = static_cast<unsigned int>(__atomic_load_n(&gIrqThread.lastPriority, __ATOMIC_RELAXED));
}

namespace {
struct UnwindKernelOps {
    void *dev;
    void (*releaseList)(void *);
    unsigned liveVectors() { return irq_live_count(); }
    void releaseDevres() { releaseList(dev); }
    unsigned orphanVectors() { return irq_orphan_all(); }
};
}  // namespace

/*
 * Review C2 / PLAN-ADDENDA (fix round 1): LinuxKPI runs a pci_dev's devres list only from its last-reference
 * release, while drm_dev_init holds a reference on that pci_dev until a devres action (drm_dev_put) runs, so
 * without this nothing of xe's devm/drmm unwind ever runs. The shim calls this (X2 edits E-LKPI-DEVRES-1/-2 in
 * override/src/linux_pci.c) where Linux's driver core calls devres_release_all: after a failed probe and after
 * remove, both before the final put_device and before nmx_bus_remove_device frees the softc. Ordering contract
 * in bsxe_platform.hpp. Logs one ev=step line with what=devres-unwind.
 */
extern "C" void bsxe_devres_unwind(void *dev, void (*release_list)(void *dev), const char *where)
{
    if (dev == nullptr || release_list == nullptr)
        return;
    UnwindKernelOps ops{dev, release_list};
    DevresUnwindResult r = devresUnwind(ops);
    char pairs[128];
    Text t(pairs, sizeof pairs);
    t.put("what=devres-unwind where="); t.put(where ? where : "none");
    t.put(" irq_before="); t.putUnsigned(r.vectorsBefore);
    t.put(" irq_after="); t.putUnsigned(r.vectorsAfter);
    t.put(" irq_orphaned="); t.putUnsigned(r.vectorsOrphaned);
    bsxe_log_v1("step", r.vectorsAfter ? -kEIO : 0, pairs);
}

/*
 * Watchdog step 2 (glue-plan §2.3, PLAN-ADDENDA A26), called from a thread_call: quarantines interrupts until
 * reboot. IOInterruptEventSource::disable() only calls the provider's disableInterrupt() and clears its flags; it
 * takes no work-loop gate (xnu iokit/Kernel/IOInterruptEventSource.cpp 262-269), so a handler stuck on a vector's
 * work loop cannot hold this up. For a plain MSI vector that disable is soft only and does not stop deliveries
 * (bsxe_irq_gate.hpp, X13R2): the quarantine flag set here is what keeps irq_action from calling xe's handler again;
 * the device itself may keep signalling (counted in bsxe_irq_counters' delivered total). Only a spin lock is taken,
 * and no object is released here (teardown unregisters before it releases, under the same lock).
 */
extern "C" void bsxe_irq_disable_all(void)
{
    unsigned n = 0;
    if (gIrq.lock != nullptr) {
        IOSimpleLockLock(gIrq.lock);
        __atomic_store_n(&gIrq.quarantined, true, __ATOMIC_RELEASE);
        for (unsigned i = 0; i < kIrqSlots; i++)
            if (gIrq.slot[i] != nullptr && gIrq.slot[i]->es != nullptr) {
                gIrq.slot[i]->es->disable();
                n++;
            }
        IOSimpleLockUnlock(gIrq.lock);
    }
    char pairs[48];
    Text t(pairs, sizeof pairs);
    t.put("what=irq-disable n="); t.putUnsigned(n);
    bsxe_log_v1("step", 0, pairs);
}

/*
 * NullMoth's display bridge hook (bsdcompat/include/nmx_port.h:28), called by the shim's attach_on() before a
 * display-class device attaches (bsdcompat/src/nmx_port.c:96). Its only definition is NullMoth xnu/nmx_fb.cpp,
 * which BigSurfXe neither vendors nor compiles (PLAN.md D3/D6: display probing off, no framebuffer bridge; the
 * firmware scanout stays owned outside xe). Nothing has to be prepared, so this is a no-op (PLAN-ADDENDA A31).
 */
extern "C" void nmx_fb_before_attach(void)
{
}

/* ---- lookup and ROM ----------------------------------------------------------------------------------------------- */

/* newbus sees only GFX0 (D25): no other IOPCIDevice is returned, so nothing else is ever config-accessed */
extern "C" void *nmx_xnu_pci_find(uint32_t domain, uint8_t bus, uint8_t dev, uint8_t func)
{
    IOPCIDevice *d = gF.pci;
    if (d == nullptr || domain != 0 || bus != d->getBusNumber() || dev != d->getDeviceNumber() ||
        func != d->getFunctionNumber())
        return nullptr;
    return d;
}

/*
 * The expansion ROM only as a published property. NullMoth's fallback enabled the ROM BAR with config writes
 * (0x30) and read it through a UC mapping; on GFX0 under a live firmware scanout that is refused (#36).
 */
extern "C" size_t nmx_xnu_pci_rom(void *pci, void *buf, size_t max)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (!served(pci) || buf == nullptr)
        return 0;
    static const char *const props[] = { "vbios", "ATY,bin_image", "rom", nullptr };
    for (int i = 0; props[i]; i++) {
        OSObject *o = d->copyProperty(props[i]);
        OSData *data = OSDynamicCast(OSData, o);
        size_t n = 0;
        if (data && data->getLength() > 0) {
            n = data->getLength() < max ? data->getLength() : max;
            memcpy(buf, data->getBytesNoCopy(), n);
        }
        if (o)
            o->release();
        if (n)
            return n;
    }
    return 0;
}
