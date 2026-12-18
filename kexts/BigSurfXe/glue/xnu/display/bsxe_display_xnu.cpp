// SPDX-License-Identifier: MIT
// #47 xe internal I3: the
// XNU side of the internal-panel takeover in BigSurfXe. Build profile disp only (group display-glue-cxx), reached
// from the service through glue/xnu/service/bsxe_display_seam.h.
//
//   stage 2, after the probe: the NVRAM guard bigsurf-xe-display-guard, then the read-only pre-checks T1-T5 on live
//     registers, DisplayEarly's registry facts and the OpRegion; a pass sets xe_modparam.probe_display before
//     xe_pci_probe runs (E-DISP-1), and a failure leaves the inherited RAM scanout untouched.
//   xe_display.c steps (E-DISP-STEP): noirq/noaccel/init mark the takeover as owned (stage 6, abort and the U
//     close are refused from then on); init holds at gate GD when the operator armed it; the result is owned or
//     dead; Linux's teardown is dead.
//   owned: the dark timer samples Linux's state every 10 s (DisplayTakeover.hpp); 90 s dark without the hold
//     writes the guard once and restarts. The next boot's stage 2 declines on the guard and clears it (#290).
//   report: registry property BigSurfXeDisplay on the service, rewritten at every step and on demand.
//
// Sysctls (root):
//   debug.bigsurfxe_display_report        W 1: rewrite the report (with the live DPCD link status while the CRTC is
//                                         active); R: the step; W 2: zero the #741 stall table ("stalls"), arm its lock
//                                         rows (until reboot), then rewrite
//   debug.bigsurfxe_display_hold          RW: 1 keeps the dark timer from restarting the machine
//   debug.bigsurfxe_display_clear_guard   W 1: removes bigsurf-xe-display-guard from NVRAM
//   debug.bigsurfxe_display_gd            RW: 1 arms gate GD for the next xe_display_init, 0 releases a held gate
//   debug.bigsurfxe_display_claim         W 1: the claim commit of slot 0 (bsxe_kms_claim_slot), then the report
//   debug.bigsurfxe_display_fail_wake     W 1: slot 0's next wake commit fails, once (#290: the dark timer's trial)
//   debug.bigsurfxe_display_check         W <index>: the check of slot 0's mode <index>, logged and reported;
//                                         #127 X4: W (slot << 16) + index checks that slot's mode
//   debug.bigsurfxe_display_flips         R (sysctl -b): slot 0's newest flips one by one (#118; layout at FlipDump)
//   debug.bigsurfxe_cursor_times          R (sysctl -b): slot 0's newest cursor-only commit ticks (#118/#123; CursorDump)
//   debug.bigsurfxe_display_flip_last     R (sysctl -b): slot 0's flip count and newest flip (#704; FlipLast)
//   debug.bigsurfxe_display_flip_heads    R (sysctl -b): every slot's flip counts and newest flip tick (#705; FlipHeads)
//   debug.bigsurfxe_display_vblank_sample W <n>: n consecutive vblanks of slot 0 (blocks n frames); W (slot << 16) + n:
//                                         of that slot (#107); R: the count held
//   debug.bigsurfxe_display_vblanks       R (sysctl -b): the vblanks the last sample took (#47 R3; VblankDump)
//   debug.bigsurfxe_display_vblank_sources R (sysctl -b): committed DRM timestamps during that sample (#974)
//   debug.bigsurfxe_display_pipe_crc      W (slot << 16) + n, n 1..16 (decimal or 0x hex text): n pipe CRCs of each
//                                         pipe of the slot's lit head (#128 X5b-1; blocks n + 2 frames per pipe);
//                                         R: the last result, one line "crc <pipe> <n hex values>" per pipe, or
//                                         "crc rc=<errno>"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "BigSurfPowerLink.hpp"
#include "BigSurfXe.hpp"
#include "DisplayTakeover.hpp"
#include "TakeoverChecks.hpp"
#include "bsxe_display.h"
#include "bsxe_display_hook.h"
#include "bsxe_hooks.h"
#include "bsxe_kms_internal.h"
#include "bsxe_vblank_capture.h"
#include "bsxe_platform.hpp"
#include "bsxe_stall.h"

// #702: kmalloc's kept two-page runs (shim nmx_page.c E-NMX-RUNCACHE): hits, misses, full
extern "C" unsigned long long nmx_run_cache_stats[3];
// #702: the slow-check record's thread (Mach.exports thread_tid, as bsxe_devfs.cpp declares it)
extern "C" uint64_t thread_tid(thread_t thread);
extern "C" uint64_t bsxe_kms_thread_id(void) { return thread_tid(current_thread()); }

// #373: the same boot-resident peer link used for primary frames. Boost remains off by default.
extern "C" int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern "C" void bsxe_kms_cursor_motion_mark(uint64_t tick) {
    static bsp::Link *link;
    static uint32_t looked;
    if (!__atomic_load_n(&looked, __ATOMIC_ACQUIRE)) {
        uint64_t address = 0;
        size_t size = sizeof(address);
        bsp::Link *peer = nullptr;
        if (!sysctlbyname("kern.bigsurf_power.link", &address, &size, nullptr, 0) && size == sizeof(address))
            peer = reinterpret_cast<bsp::Link *>(uintptr_t(address));
        __atomic_store_n(&link, bsp::linkUsable(peer) ? peer : nullptr, __ATOMIC_RELEASE);
        __atomic_store_n(&looked, 1U, __ATOMIC_RELEASE);
    }
    bsp::linkMark(__atomic_load_n(&link, __ATOMIC_ACQUIRE), 1 /* Frame */, tick);
}

// #989: the bridge's fine timer (bsxe_kms_internal.h). A thread call's soft deadline is the wake asked for; XNU adds
// timer_call_slop to it (thread_call_enter_delayed_internal), which bsxe_kms_fine_wake's 8/9 keeps inside the window.
// inFlight counts the call while it is pending or running, as BigSurfXe::armTimer does: +1 when an enter queues it,
// -1 when a cancel dequeues it and at the end of each run; cancel returns at 0.
namespace {
struct FineTimer {
    thread_call_t call;
    IOLock *lock;
    void (*fn)(void *, uint64_t, uint64_t, uint64_t);
    void *arg;
    uint64_t due;       // mach_absolute_time units; 0: none
    uint64_t softDeadline;  // most recent deadline passed to XNU for this target
    int32_t inFlight;
};
uint64_t fineSlack() {
    uint64_t slack = 0;
    nanoseconds_to_absolutetime(BSXE_KMS_FINE_SLACK_NS, &slack);
    return slack;
}
void fineFired(thread_call_param_t param, thread_call_param_t) {
    auto *t = static_cast<FineTimer *>(param);
    const uint64_t entered = mach_absolute_time();
    uint64_t due = 0, soft = 0;
    IOLockLock(t->lock);
    if (t->due) {
        const uint64_t wake = bsxe_kms_fine_wake(mach_absolute_time(), t->due, fineSlack());
        if (!wake) {
            due = t->due;
            soft = t->softDeadline;
            t->due = 0;
        } else {   // woke early: the rest of the way
            t->softDeadline = wake;
            if (!thread_call_enter_delayed(t->call, wake)) ++t->inFlight;
        }
    }
    IOLockUnlock(t->lock);
    if (due) t->fn(t->arg, entered, due, soft);
    IOLockLock(t->lock);
    if (--t->inFlight == 0) IOLockWakeup(t->lock, &t->inFlight, false);
    IOLockUnlock(t->lock);
}
}  // namespace
extern "C" void *bsxe_kms_fine_alloc(void (*fn)(void *, uint64_t, uint64_t, uint64_t), void *arg) {
    auto *t = static_cast<FineTimer *>(IOMallocZero(sizeof(FineTimer)));
    if (!t) return nullptr;
    t->lock = IOLockAlloc();
    if (t->lock) t->call = thread_call_allocate_with_options(fineFired, t, THREAD_CALL_PRIORITY_KERNEL_HIGH, 0);
    if (!t->call) {
        if (t->lock) IOLockFree(t->lock);
        IOFree(t, sizeof(FineTimer));
        return nullptr;
    }
    t->fn = fn;
    t->arg = arg;
    return t;
}
extern "C" void bsxe_kms_fine_arm(void *timer, uint64_t ns) {
    auto *t = static_cast<FineTimer *>(timer);
    uint64_t interval = 0;
    nanoseconds_to_absolutetime(ns, &interval);
    IOLockLock(t->lock);
    const uint64_t now = mach_absolute_time();
    t->due = now + interval;
    const uint64_t wake = bsxe_kms_fine_wake(now, t->due, fineSlack());
    t->softDeadline = wake ? wake : now;
    if (!thread_call_enter_delayed(t->call, t->softDeadline)) ++t->inFlight;   // TRUE: was pending, moved
    IOLockUnlock(t->lock);
}
extern "C" void bsxe_kms_fine_cancel(void *timer) {
    auto *t = static_cast<FineTimer *>(timer);
    IOLockLock(t->lock);
    t->due = 0;
    if (thread_call_cancel(t->call)) --t->inFlight;
    while (t->inFlight) IOLockSleep(t->lock, &t->inFlight, THREAD_UNINT);
    IOLockUnlock(t->lock);
}

namespace bsxe {
namespace {

using display::Decline;
using display::DarkAction;
using display::DarkTimer;
using display::LitSample;
using display::Step;
using namespace takeover;

constexpr const char kGuardKey[] = "bigsurf-xe-display-guard";
constexpr const char kForceSyncNowKey[] = "IONVRAM-FORCESYNCNOW-PROPERTY";  // ServiceNvram.cpp
constexpr uint32_t kOpRegionBytes = 8192, kVbtMax = 64 * 1024;

struct State {
    IOLock *lock;                // guards everything below except the atomics
    IOService *service;          // not retained: lives from start to stop of the service that owns this
    thread_call_t timer;
    Step step;
    Decline decline;
    bool guard;
    char guardValue[32];
    char t1[16], t2[24], t4[16], t5[32];
    uint32_t cdclkKHz, vbtVersion, planeSurf;
    bool t2Pipe, t3;
    int32_t initRc;
    DarkTimer dark;
    bool gdArmed, gdHeld;        // gate GD armed for the next init; the worker waits in it
    volatile SInt32 hold;        // debug.bigsurfxe_display_hold
    bool stopping;
    bool paused;                 // #683: the S4 suspend paused the dark sampler (bsxe_display_sampler_pause)
    bool registered;             // the display sysctls have been registered
    volatile SInt32 timerBusy;  // timerFired is running (stop waits for it before freeing the call)
    thread_call_t lutCall;       // #617: publishLut (THREAD_CALL_OPTIONS_ONCE); atomic: Linux's LUT load reads it
    volatile SInt32 lutEntering; // #617: bsxe_display_lut_changed is between its load of lutCall and the enter
    volatile SInt32 lutBusy;     // #617: publishLut is running (stop clears lutCall, then waits for this)
    bool userAccess;             // sub-stage U ran xe_display_register (BSXE_DISPLAY_STEP_REGISTERED)
    bool claimTried;             // the boot task ran slot 0's claim before Ready (display::claimsBeforeReady)
    uint32_t claimHz;            // #120: boot-arg bigsurf-xe-display-hz (0: absent)
    uint32_t lrr;                // #121: boot-arg bigsurf-xe-display-lrr (1: absent)
    uint32_t vrrOffer, vrrF2;    // #838 bigsurf-vrr, #839 bigsurf-xe-display-vrr (slot mask); 0: absent
    int32_t checkIndex, checkRc;
    BsxeKmsPlan checkPlan;
};
State gState;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}

void copyName(char *out, size_t cap, const char *s) { strlcpy(out, s, cap); }

void dlog(int32_t rc, const char *what, const char *more = nullptr) {
    char pairs[160];
    snprintf(pairs, sizeof pairs, "what=%s%s%s", what, more ? " " : "", more ? more : "");
    bsxe_log_v1("step", rc, pairs);
}

// ---- NVRAM guard ----------------------------------------------------------------------------------------------

IORegistryEntry *options() { return IORegistryEntry::fromPath("/options", gIODTPlane); }

void syncAndRelease(IORegistryEntry *e) {
    if (OSString *v = OSString::withCString(kForceSyncNowKey)) {
        e->setProperty(kForceSyncNowKey, v);
        v->release();
    }
    e->release();
}

bool readGuard(char *out, size_t cap) {
    out[0] = 0;
    IORegistryEntry *e = options();
    if (!e) return false;
    OSObject *v = e->copyProperty(kGuardKey);
    bool found = v != nullptr;
    if (OSData *d = OSDynamicCast(OSData, v)) {
        size_t n = d->getLength() < cap - 1 ? d->getLength() : cap - 1;
        memcpy(out, d->getBytesNoCopy(), n);
        out[n] = 0;
    }
    if (found && !out[0]) copyName(out, cap, "present");
    if (v) v->release();
    e->release();
    return found;
}

void writeGuard(const char *value) {
    IORegistryEntry *e = options();
    if (!e) return;
    if (OSData *d = OSData::withBytes(value, static_cast<unsigned>(strlen(value)))) {
        e->setProperty(kGuardKey, d);
        d->release();
    }
    syncAndRelease(e);
}

void clearGuard() {
    IORegistryEntry *e = options();
    if (!e) return;
    e->removeProperty(kGuardKey);
    syncAndRelease(e);
}

// ---- pre-checks (stage 2, read only) --------------------------------------------------------------------------

struct Bar0 {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *base = nullptr;
    bool fault = false;
    bool open(IOPCIDevice *gfx) {
        IODeviceMemory *m = gfx ? gfx->getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0) : nullptr;
        if (!m || m->getLength() < 0x80000) return false;
        map = m->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        if (!map || !map->getVirtualAddress()) return false;
        base = reinterpret_cast<volatile uint8_t *>(static_cast<uintptr_t>(map->getVirtualAddress()));
        return true;
    }
    uint32_t rd(uint32_t off) {
        if (!base) { fault = true; return 0; }
        __asm__ volatile("" ::: "memory");
        const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
        __asm__ volatile("" ::: "memory");
        if (v == 0xffffffffu) fault = true;  // a powered-down or absent register reads all ones
        return v;
    }
    ~Bar0() { if (map) map->release(); }
};

// Copies `bytes` of physical memory at `pa` (ACPI NVS: the OpRegion and an external VBT), as Linux memremaps them.
bool readPhysical(uint64_t pa, uint8_t *out, uint32_t bytes) {
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, bytes, kIODirectionIn);
    if (!md) return false;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    bool ok = map && map->getLength() >= bytes && map->getVirtualAddress();
    if (ok) memcpy(out, reinterpret_cast<const void *>(static_cast<uintptr_t>(map->getVirtualAddress())), bytes);
    if (map) map->release();
    md->release();
    return ok;
}

// T5 through Linux's path: ASLS, the OpRegion, the VBT behind RVDA, else mailbox 4 (intel_opregion.c:981-1035:
// an RVDA VBT that does not map or is not a valid VBT falls back to the mailbox).
VbtVerdict checkVbt(IOPCIDevice *gfx, uint32_t *version) {
    *version = 0;
    const uint32_t asls = gfx ? gfx->configRead32(0xfc) : 0;
    if (!asls) return VbtVerdict::OpRegionSignature;
    uint8_t *op = static_cast<uint8_t *>(IOMalloc(kOpRegionBytes));
    if (!op) return VbtVerdict::NoVbt;
    VbtSource src{};
    VbtVerdict v = readPhysical(asls, op, kOpRegionBytes) ? opregionVbt(op, kOpRegionBytes, asls, src)
                                                          : VbtVerdict::OpRegionSignature;
    if (v == VbtVerdict::EdpPortA && src.external) {
        const uint32_t n = src.size < kVbtMax ? src.size : kVbtMax;
        uint8_t *ext = static_cast<uint8_t *>(IOMalloc(n));
        const bool read = ext && readPhysical(src.rvda, ext, n);
        v = read ? vbtEdpPortA(ext, n, version) : VbtVerdict::NoVbt;
        if (ext) IOFree(ext, n);
        const bool valid = v != VbtVerdict::NoVbt && v != VbtVerdict::VbtSignature && v != VbtVerdict::VbtBounds &&
                           v != VbtVerdict::BdbBounds;
        if (!valid) {
            VbtSource mailbox{};
            opregionMailboxVbt(op, mailbox);
            v = vbtEdpPortA(op + mailbox.offset, mailbox.size, version);
        }
    } else if (v == VbtVerdict::EdpPortA) {
        v = vbtEdpPortA(op + src.offset, src.size, version);
    }
    IOFree(op, kOpRegionBytes);
    return v;
}

Decline runPrechecks() {
    display::AdmitInputs in{};
    in.guard = gState.guard;
    in.t2 = PlaneVerdict::Disabled;
    in.t4 = CdclkVerdict::PllOff;
    in.t5 = VbtVerdict::NoVbt;
    copyName(gState.t1, sizeof gState.t1, "unread");
    copyName(gState.t2, sizeof gState.t2, "unread");
    copyName(gState.t4, sizeof gState.t4, "unread");
    copyName(gState.t5, sizeof gState.t5, "unread");
    if (in.guard) return display::admit(in);

    bsxe_kms_ram ram{};
    in.ramBlock = bsxe_kms_ram_block(&ram) == 0;
    IOPCIDevice *gfx = pciBound();
    Bar0 bar;
    const bool mapped = bar.open(gfx);
    PlaneRegs plane{bar.rd(0x70180), bar.rd(0x701cc), bar.rd(0x70188), bar.rd(0x70190), bar.rd(0x7019c),
                    bar.rd(0x701a4), false};
    const uint32_t pipeSrc = bar.rd(0x6001c), ps1 = bar.rd(0x68180), ps2 = bar.rd(0x68280);
    uint32_t bufCfg[kPipeAPlanes] = {bar.rd(0x7027c), bar.rd(0x7037c), bar.rd(0x7047c), bar.rd(0x7057c),
                                     bar.rd(0x7067c), bar.rd(0x7017c)};
    const uint32_t mbus = bar.rd(0x4438c);
    const CdclkRegs cd{bar.rd(0x51004), bar.rd(0x46070), bar.rd(0x46000), bar.rd(0x46008)};
    in.registersRead = mapped && !bar.fault;
    gState.planeSurf = plane.surf;

    // T1: the surface in either binding of DisplayEarly's block (bsxe_kms_initial_match, as E-DISP-INIT tests it)
    const uint64_t base = plane.surf & 0xfffff000u;
    const uint64_t size = uint64_t(plane.stride & 0xfffu) * 64 * ((plane.size >> 16) + 1);
    uint64_t offset = 0;
    in.t1 = in.ramBlock && bsxe_kms_initial_match(&ram, base, size, &offset);
    copyName(gState.t1, sizeof gState.t1, in.t1 ? (base == ram.gpu + offset ? "main" : "alias") : "outside");
    // T2 on the binding the plane scans
    const RamBlock block{in.t1 ? base - offset : ram.gpu, ram.bytes};
    uint64_t planeBytes = 0;
    in.t2 = initialPlane(plane, block, &planeBytes);
    copyName(gState.t2, sizeof gState.t2, planeVerdictName(in.t2));
    in.t2Pipe = gState.t2Pipe = pipeUnscaled(plane.size, pipeSrc, ps1, ps2);
    const DbufResult db = dbufPipeAAlone(bufCfg, (mbus & (1u << 31)) != 0);
    in.t3 = gState.t3 = !db.misconfigured;
    in.t4 = cdclkKept(cd, &gState.cdclkKHz);
    copyName(gState.t4, sizeof gState.t4, cdclkVerdictName(in.t4));
    in.t5 = checkVbt(gfx, &gState.vbtVersion);
    copyName(gState.t5, sizeof gState.t5, vbtVerdictName(in.t5));
    return display::admit(in);
}

// #47 I8: DisplayEarly's takeover calls (drivers/Display EarlyService.cpp "BigSurfDisplayClaim" and
// "BigSurfDisplayReclaim"), on the BigSurfDisplayEarly child of GFX0. kIOReturnNotReady without it.
IOReturn earlyTakeover(const char *function, uint32_t *verdict) {
    IOPCIDevice *gfx = pciBound();
    OSIterator *it = gfx ? gfx->getChildIterator(gIOServicePlane) : nullptr;
    if (!it) return kIOReturnNotReady;
    IOReturn r = kIOReturnNotReady;
    while (OSObject *o = it->getNextObject()) {
        IOService *e = OSDynamicCast(IOService, o);
        if (!e || !e->metaCast("BigSurfDisplayEarly")) continue;
        r = e->callPlatformFunction(function, false, verdict, nullptr, nullptr, nullptr);
        break;
    }
    it->release();
    return r;
}

// ---- report ---------------------------------------------------------------------------------------------------

void putNum(OSDictionary *d, const char *k, uint64_t v) {
    if (OSNumber *n = OSNumber::withNumber(v, 64)) { d->setObject(k, n); n->release(); }
}
void putStr(OSDictionary *d, const char *k, const char *v) {
    if (OSString *s = OSString::withCString(v)) { d->setObject(k, s); s->release(); }
}
void putData(OSDictionary *d, const char *k, const void *p, unsigned n) {
    if (OSData *x = OSData::withBytes(p, n)) { d->setObject(k, x); x->release(); }
}

// #128 X5b-1: a FourCC as text ("XR24"; "none" for 0)
void putFourcc(OSDictionary *d, const char *k, uint32_t v) {
    char s[5] = {static_cast<char>(v), static_cast<char>(v >> 8), static_cast<char>(v >> 16), static_cast<char>(v >> 24), 0};
    for (char &c : s)
        if (c && (c < 0x20 || c > 0x7e)) c = '_';
    putStr(d, k, v ? s : "none");
}

// #128 X5b-1: the depth registers of one pipe (struct bsxe_display_color), each only when its domain was read
void putColor(OSDictionary *d, const char *prefix, const struct bsxe_display_color &c) {
    char k[40];
    auto num = [&](const char *name, uint32_t v) { snprintf(k, sizeof k, "%s%s", prefix, name); putNum(d, k, v); };
    if (c.pipe_read) {
        num("plane-ctl", c.plane_ctl);
        num("plane-color-ctl", c.plane_color_ctl);
        num("plane-stride", c.plane_stride);
        num("pipe-misc", c.pipe_misc);
        num("gamma-mode", c.gamma_mode);
        num("csc-mode", c.csc_mode);
    }
    if (c.tran_read) {
        num("ddi-func-ctl", c.ddi_func_ctl);
        num("msa-misc", c.msa_misc);
    }
    snprintf(k, sizeof k, "%splane-format", prefix);
    putFourcc(d, k, c.plane_format);
}

// #604: the head's gamma table (contract version 6), only once its framebuffer called gamma: the counts, the last
// commit's result, and Linux's readout ("gamma-lut-mode" GAMMA_MODE; "gamma-lut" entries 0, 511, 1023 as
// "r=a,b,c g=a,b,c b=a,b,c"; "gamma-want" the same entries of the table held, "off" without one).
void putGamma(OSDictionary *d, uint32_t slot) {
    bsxe_kms_gamma_record g{};
    bsxe_kms_gamma_result(slot, &g);
    if (!g.used) return;
    char s[96];
    putNum(d, "gamma-sets", g.sets);
    putNum(d, "gamma-commits", g.commits);
    putNum(d, "gamma-failures", g.failures);
    putNum(d, "gamma-pending", g.pending);
    putNum(d, "gamma-rc", static_cast<uint32_t>(g.ret));
    auto triple = [&](const uint16_t (&v)[3][3]) {
        snprintf(s, sizeof s, "r=%u,%u,%u g=%u,%u,%u b=%u,%u,%u", v[0][0], v[0][1], v[0][2], v[1][0], v[1][1], v[1][2],
                 v[2][0], v[2][1], v[2][2]);
    };
    if (g.on) triple(g.want); else snprintf(s, sizeof s, "off");
    putStr(d, "gamma-want", s);
    if (!g.read) return;
    putNum(d, "gamma-lut-mode", g.mode);
    if (g.lut_read) triple(g.lut); else snprintf(s, sizeof s, "none");
    putStr(d, "gamma-lut", s);
}

// #741: the commit-worker stall table (glue/xe/bsxe_stall.c) as one text value, one line per row that saw an event.
void putStalls(OSDictionary *d) {
    constexpr unsigned long kSize = 32768;   // up to BSXE_STALL_RING slow events per row
    char *t = static_cast<char *>(IOMalloc(kSize));
    if (!t) return;
    if (bsxe_stall_format(t, kSize) >= 0) putStr(d, "stalls", t);
    IOFree(t, kSize);
}

// #762: live bridge counters, distinct from flip-count and display/composite transactions.
void putCursor(OSDictionary *d, uint32_t slot) {
    bsxe_kms_cursor_record c{};
    bsxe_kms_cursor_result(slot, &c);
    putNum(d, "cursor-requests", c.requests);
    putNum(d, "cursor-uploads", c.uploads);
    putNum(d, "cursor-commits", c.commits);
    putNum(d, "cursor-motion-commits", c.motion_commits);
    putNum(d, "cursor-legacy", c.legacy);            // #946: through intel_legacy_cursor_update
    putNum(d, "cursor-legacy-fast", c.legacy_fast);  // of those, without a commit
    putNum(d, "cursor-legacy-on", c.legacy_on);      // bigsurf-xe-cursor-legacy
    // #1045: new images at the shown size sent through the legacy update, those served without a commit, and new
    // images that took the blocking cursor-only commit (first image, another size, or with a show)
    putNum(d, "cursor-image-legacy", c.image_legacy);
    putNum(d, "cursor-image-fast", c.image_fast);
    putNum(d, "cursor-image-commits", c.image_commits);
    putNum(d, "cursor-vrr-pushes", c.vrr_pushes);    // #967: of the fast ones, those that sent the VRR push
    putNum(d, "cursor-vrr-owed", c.vrr_owed);    // #967: fast moves left to WindowServer's flips
    putNum(d, "cursor-vrr-late-pushes", c.vrr_late_pushes);    // #967: owed moves no flip latched, pushed by the timer
    putNum(d, "cursor-tx-hints", c.tx_hints);          // #989: transactions BigSurfAccel announced
    putNum(d, "cursor-tx-deferred", c.tx_deferred);    // #989: moves left to an announced transaction's flip
    putNum(d, "cursor-tx-expired", c.tx_expired);      // #989: of those, pushed at the deadline (no flip armed)
    putNum(d, "cursor-tx-flipline", c.tx_flipline);    // #989: pushes sent at the look before the flipline
    putNum(d, "cursor-tx-late", c.tx_late);            // #989: of those, looks that ran past the flipline
    putNum(d, "cursor-tx-late-max-us", c.tx_late_max_us);
    if (c.tx_late) putData(d, "cursor-tx-late-events-v2", c.tx_late_events, sizeof c.tx_late_events);
    putNum(d, "cursor-failures", c.failures);
    putNum(d, "cursor-deferred", c.deferred);
    putNum(d, "cursor-visible", c.visible);   // desired state; deferred while offline
    putNum(d, "cursor-size", c.size);
    // #986: plane updates that showed an image not yet written from the CPU cache to memory (0), and the cursor
    // plane as committed: framebuffer id (0: plane off), its size, pitch and fourcc, and the mode rectangle covered
    putNum(d, "cursor-unflushed", c.unflushed);
    putNum(d, "cursor-plane-fb", c.plane_fb);
    putNum(d, "cursor-plane-width", c.plane_width);
    putNum(d, "cursor-plane-height", c.plane_height);
    putNum(d, "cursor-plane-pitch", c.plane_pitch);
    putNum(d, "cursor-plane-format", c.plane_format);
    putNum(d, "cursor-plane-x1", static_cast<uint32_t>(c.plane_x1));
    putNum(d, "cursor-plane-y1", static_cast<uint32_t>(c.plane_y1));
    putNum(d, "cursor-plane-x2", static_cast<uint32_t>(c.plane_x2));
    putNum(d, "cursor-plane-y2", static_cast<uint32_t>(c.plane_y2));
    putNum(d, "cursor-x", static_cast<uint32_t>(c.x));
    putNum(d, "cursor-y", static_cast<uint32_t>(c.y));
    putNum(d, "cursor-rc", static_cast<uint32_t>(c.ret));
}

// #839/#843: a slot's VRR as the bridge set it (bsxe_kms_vrr_record), as "vrr-*" keys of the slot's dictionary.
void putVrrRecord(OSDictionary *d, uint32_t slot) {
    bsxe_kms_vrr_record v{};
    bsxe_kms_vrr_result(slot, &v);
    putNum(d, "vrr-offer", v.offer);
    putNum(d, "vrr-f2", v.f2);
    putNum(d, "vrr-twin", v.twin);
    putNum(d, "vrr-want", v.want);
    putNum(d, "vrr-floor-hz", v.floor_hz);
    putNum(d, "vrr-enabled-uapi", v.on);
    putNum(d, "vrr-commits", v.commits);
    putNum(d, "vrr-failed", v.failed);
    putNum(d, "vrr-refused", v.refused);
    putNum(d, "vrr-modesets", v.modesets);
    putNum(d, "vrr-rc", static_cast<uint32_t>(v.ret));
    putNum(d, "vrr-linux-enable", v.linux_state.enable);
    putNum(d, "vrr-linux-vmin", v.linux_state.vmin);
    putNum(d, "vrr-linux-vmax", v.linux_state.vmax);
    putNum(d, "vrr-linux-flipline", v.linux_state.flipline);
    putNum(d, "vrr-linux-guardband", v.linux_state.guardband);
    // #841 VRR9: the twin's flips by where WindowServer's requested time fell in the frame (BSXE_KMS_PRESENT_*)
    putNum(d, "vrr-present-free", v.present_free);
    putNum(d, "vrr-present-honoured", v.present_honoured);
    putNum(d, "vrr-present-past", v.present_past);
    putNum(d, "vrr-present-clamp-max", v.present_clamp_max);
    putNum(d, "vrr-present-clamp-min", v.present_clamp_min);
    putNum(d, "vrr-present-no-frame", v.present_no_frame);
    // The frame limits WindowServer last set (lines over vmin), and the pushes kept for a requested latch time
    putNum(d, "vrr-limits-set", v.limits_set);
    putNum(d, "vrr-limit-min-lines", v.limit_min_lines);
    putNum(d, "vrr-limit-max-lines", v.limit_max_lines);
    putNum(d, "vrr-push-kept", v.push_kept);
    putNum(d, "vrr-push-timed", v.push_timed);
}

// #107: an external slot's Linux state, its modes with their timings and its setMode/flip records, as "ext-slot<N>"
// (layout of "sample": struct bsxe_display_ext; a slot without a DP connector publishes nothing).
void putExt(OSDictionary *d, uint32_t slot, bool live) {
    struct bsxe_display_ext e{};
    if (bsxe_display_ext_sample(slot, &e, live) != 0) return;
    OSDictionary *x = OSDictionary::withCapacity(112);
    if (!x) return;
    putData(x, "sample", &e, sizeof e);
    putNum(x, "connected", e.connected);
    putNum(x, "connector-id", e.connector_id);
    putNum(x, "mst-stream", e.mst_stream);
    static const char *const kMst[] = {"sst", "mst", "sst-sideband"};
    putStr(x, "mst-capability", e.mst_detect < 3 ? kMst[e.mst_detect] : "unknown");
    putNum(x, "mst-active", e.mst_active);
    if (e.mst_path[0]) putStr(x, "mst-path", e.mst_path);
    putNum(x, "port", static_cast<uint32_t>(e.port));
    putNum(x, "tc-port", static_cast<uint32_t>(e.tc_port));
    static const char *const kTc[] = {"none", "dp-alt", "tbt-alt", "legacy", "disconnected"};
    putStr(x, "tc-mode", e.tc_mode < 5 ? kTc[e.tc_mode] : "none");
    putNum(x, "tcss-ddi-status", e.tcss_ddi_status);
    putNum(x, "pin-assignment", (e.tcss_ddi_status >> 25) & 0xf);
    putNum(x, "pica-isr", e.pica_isr);
    putNum(x, "mbus-ctl", e.mbus_ctl);
    putData(x, "dbuf-ctl", e.dbuf_ctl, sizeof e.dbuf_ctl);
    putNum(x, "cdclk-khz", e.cdclk_khz);
    putNum(x, "cdclk-vco-khz", e.cdclk_vco_khz);
    putNum(x, "cdclk-joined-mbus", e.cdclk_joined_mbus);
    putNum(x, "pipe", static_cast<uint32_t>(e.pipe));
    putNum(x, "crtc-active", e.crtc_active);
    putNum(x, "pipe-powered", e.pipe_powered);
    putNum(x, "transconf", e.transconf);
    putNum(x, "frame", e.frame);
    putNum(x, "clock-khz", e.clock_khz);
    putNum(x, "port-clock-khz", e.port_clock_khz);
    putNum(x, "lanes", e.lanes);
    putNum(x, "pipe-bpp", e.pipe_bpp);
    putNum(x, "dsc", e.dsc);
    putNum(x, "joiner-pipes", e.joiner_pipes);
    // #126 X3: fuses and what Linux kept, the DSC/FEC choice, the switch's fields and the registers Linux programs
    putNum(x, "dfsm", e.dfsm);
    putNum(x, "de-cap", e.de_cap);
    putNum(x, "pipe-mask", e.pipe_mask);
    putNum(x, "has-dsc", e.has_dsc);
    putNum(x, "force-dsc", e.force_dsc_en);
    putNum(x, "force-dsc-bpc", e.force_dsc_bpc);
    putNum(x, "dsc-bpp-x16", e.dsc_bpp_x16);
    putNum(x, "dsc-slices", e.dsc_slices);
    putNum(x, "dsc-streams", e.dsc_streams);
    putNum(x, "dsc-bpc", e.dsc_bpc);
    putNum(x, "fec", e.fec);
    // #127 X4: the FEC status waits after the transcoder enable (E-DISP-FECRETRY)
    putNum(x, "fec-waits", e.fec_waits);
    putNum(x, "fec-wait-first", static_cast<uint32_t>(e.fec_wait_first));
    putNum(x, "dp-tp-ctl", e.dp_tp_ctl);
    putNum(x, "dp-tp-status", e.dp_tp_status);
    putNum(x, "dip-ctl", e.dip_ctl);
    // #128 X5b-1: depth registers of the head's pipe (and its joiner secondary's, "sec-"), the head buffer's format
    // and the framebuffer's deep flag, and the PPS's bits per component (PPS 0 bits 11:8)
    putColor(x, "", e.color);
    if (e.sec_pipe >= 0) putColor(x, "sec-", e.sec_color);
    {
        uint32_t format = 0, deep = 0, forced = 0;
        bsxe_kms_head_format(slot, &format, &deep, &forced);
        putFourcc(x, "head-format", __builtin_bswap32(format));   // a macOS FourCC, most significant byte first
        putNum(x, "deep", deep);
        putNum(x, "deep-forced", forced);
    }
    if (e.dsc_powered) putNum(x, "pps-bpc", (e.dsc_pps[0][0] >> 8) & 0xf);
    putNum(x, "dsc-powered", e.dsc_powered);
    if (e.dsc_powered) {
        putNum(x, "dss-ctl1", e.dss_ctl1);
        putNum(x, "dss-ctl2", e.dss_ctl2);
        putData(x, "dsc0-pps", e.dsc_pps[0], sizeof e.dsc_pps[0]);  // PPS 0-10, 16, 17, 18
        putData(x, "dsc1-pps", e.dsc_pps[1], sizeof e.dsc_pps[1]);
    }
    // #127 X4: the head's joined pipes, its secondary's DSC registers, each joined pipe's FIFO underrun state
    putNum(x, "joined-pipes", e.joined_pipes);
    putNum(x, "sec-pipe", static_cast<uint32_t>(e.sec_pipe));
    putNum(x, "sec-dsc-powered", e.sec_dsc_powered);
    if (e.sec_dsc_powered) {
        putNum(x, "sec-dss-ctl1", e.sec_dss_ctl1);
        putNum(x, "sec-dss-ctl2", e.sec_dss_ctl2);
        putData(x, "sec-dsc0-pps", e.sec_dsc_pps[0], sizeof e.sec_dsc_pps[0]);
        putData(x, "sec-dsc1-pps", e.sec_dsc_pps[1], sizeof e.sec_dsc_pps[1]);
    }
    putNum(x, "underrun-powered", e.underrun_powered);
    putNum(x, "underrun-isr", e.underrun_isr);
    putNum(x, "underrun-reported", e.underrun_reported);
    if (gState.vrrOffer == 1 || gState.vrrF2) {   // #843 VRR11: the slot's VRR, the bridge's and the transcoder's
        putVrrRecord(x, slot);
        if (e.vrr_read) {   // in Linux's units, as slot 0's (intel_vrr_get_config: VMIN/VMAX/FLIPLINE + 1)
            putNum(x, "vrr-enable", e.vrr_ctl >> 31);
            putNum(x, "vrr-ctl", e.vrr_ctl);
            putNum(x, "vrr-guardband", e.vrr_ctl & 0xffff);
            putNum(x, "vrr-vmin", e.vrr_vmin + 1);
            putNum(x, "vrr-vmax", e.vrr_vmax + 1);
            putNum(x, "vrr-flipline", e.vrr_flipline + 1);
            putNum(x, "vrr-status", e.vrr_status);
            putNum(x, "vrr-push", e.vrr_push);
        }
        putNum(x, "vrr-push-count", e.vrr_pushes);
    }
    putNum(x, "has-audio", e.has_audio);
    putNum(x, "link-rate", e.link_rate);
    putNum(x, "link-lanes", e.link_lanes);
    putNum(x, "link-trained", e.link_trained);
    putNum(x, "max-link-rate", e.max_link_rate);
    putNum(x, "max-link-lanes", e.max_link_lanes);
    putNum(x, "max-sink-lanes", e.max_sink_lanes);
    putNum(x, "max-source-rate", e.max_source_rate);
    putData(x, "sink-rates", e.sink_rates, e.num_sink_rates * sizeof e.sink_rates[0]);
    putData(x, "dpcd-000", e.dpcd, sizeof e.dpcd);
    putData(x, "dpcd-060", e.dsc_dpcd, sizeof e.dsc_dpcd);
    putNum(x, "dpcd-090", e.fec_capability);
    putData(x, "dpcd-f0000", e.lttpr_common_caps, sizeof e.lttpr_common_caps);
    if (live) {
        putNum(x, "dpcd-live-rc", static_cast<uint32_t>(e.live_rc));
        if (e.live_rc == 0) {
            putData(x, "dpcd-100", e.live_link_set, sizeof e.live_link_set);
            putData(x, "dpcd-200", e.live_status, sizeof e.live_status);
            putNum(x, "dpcd-600", e.live_power);
            putData(x, "dpcd-2200", e.live_ext_caps, sizeof e.live_ext_caps);
            putData(x, "dpcd-2210", e.live_ext_2210, sizeof e.live_ext_2210);
        }
        putNum(x, "dpcd-dsc-rc", static_cast<uint32_t>(e.live_dsc_rc));
        if (e.live_dsc_rc == 0) {
            putNum(x, "dpcd-120", e.live_fec_config);
            putNum(x, "dpcd-160", e.live_dsc_enable);
            putData(x, "dpcd-280", e.live_fec_status, sizeof e.live_fec_status);
        }
        // #127 X4: LTTPR 1's FEC status and capability, read only
        putNum(x, "dpcd-lttpr-rc", static_cast<uint32_t>(e.live_lttpr_rc));
        if (e.live_lttpr_rc == 0) {
            putData(x, "dpcd-f0290", e.live_lttpr_fec_status, sizeof e.live_lttpr_fec_status);
            putNum(x, "dpcd-f0294", e.live_lttpr_fec_cap);
        }
        // #127 X4: sink health, read only: lane status, DSC status, symbol error counts (clear on read), ESI
        putNum(x, "dpcd-health-rc", static_cast<uint32_t>(e.live_health_rc));
        if (e.live_health_rc == 0) {
            putData(x, "dpcd-202", e.live_lane_status, sizeof e.live_lane_status);
            putNum(x, "dpcd-20f", e.live_dsc_status);
            putData(x, "dpcd-210", e.live_symbol_errors, sizeof e.live_symbol_errors);
            putData(x, "dpcd-2002", e.live_esi, sizeof e.live_esi);
        }
    }
    // every mode with its timing: "WxH@mHz clk <Hz> h <total>/<sync start>/<sync end> v ... sync <bits> flags <bits>"
    auto modes = static_cast<BsxeKmsMode *>(IOMalloc(sizeof(BsxeKmsMode) * BSXE_KMS_MAX_MODES));
    const uint32_t n = modes ? bsxe_kms_modes(slot, modes, BSXE_KMS_MAX_MODES) : 0;
    if (OSArray *list = modes ? OSArray::withCapacity(n ? n : 1) : nullptr) {
        for (uint32_t i = 0; i < n; ++i) {
            const BsxeKmsMode &m = modes[i];
            char line[128];
            snprintf(line, sizeof line, "%ux%u@%u clk %llu h %u/%u/%u v %u/%u/%u sync %u flags %u", m.hActive,
                     m.vActive, m.refreshMilliHz, static_cast<unsigned long long>(m.clockHz), m.hTotal, m.hSyncStart,
                     m.hSyncEnd, m.vTotal, m.vSyncStart, m.vSyncEnd, m.sync, m.flags);
            if (OSString *s = OSString::withCString(line)) { list->setObject(s); s->release(); }
        }
        x->setObject("modes", list);
        list->release();
    }
    if (modes) IOFree(modes, sizeof(BsxeKmsMode) * BSXE_KMS_MAX_MODES);
    // The monotonic-nanosecond stamps let a later report correlate an observed blank with the last link-changing
    // operation without keeping a high-rate trace active during ordinary use.
    bsxe_kms_mode_record mr{};
    bsxe_kms_mode_result(slot, &mr);
    putNum(x, "mode-count", mr.count);
    putNum(x, "mode-failed", mr.failed);
    putNum(x, "mode-index", static_cast<uint32_t>(mr.mode));
    putNum(x, "mode-rc", static_cast<uint32_t>(mr.ret));
    putNum(x, "mode-us", mr.us);
    putNum(x, "mode-at-ns", mr.at_ns);
    putStr(x, "mode-kind", !mr.count || mr.ret ? "none" : !mr.commits ? "same" : mr.plan.modeset ? "modeset" : "fastset");
    putStr(x, "mode-plane", !mr.count || mr.ret ? "none" : mr.kept ? "kept" : "ram");
    putData(x, "mode-plan", &mr.plan, sizeof mr.plan);
    bsxe_kms_flip_record fr{};
    bsxe_kms_flip_result(slot, &fr);
    putNum(x, "flip-count", fr.count);
    putNum(x, "flip-failed", fr.failed);
    putNum(x, "flip-sequenced-latches", fr.sequenced_latches);
    putNum(x, "flip-out-of-order-latches", fr.out_of_order_latches);
    // #127 X4: the bridge's joiner record (pipes are Linux's numbers, 0 = A; -1 none)
    bsxe_kms_join_record jr{};
    bsxe_kms_join_result(slot, &jr);
    putNum(x, "joiner-switch", jr.on);
    putNum(x, "join-pipes", jr.pipes);
    putNum(x, "join-primary", static_cast<uint32_t>(jr.primary));
    putNum(x, "join-listed", jr.listed);
    putNum(x, "join-withheld", jr.withheld);
    putNum(x, "join-pipe", static_cast<uint32_t>(jr.join_pipe));
    putNum(x, "join-modes", jr.joined_modes);
    putNum(x, "join-check-joiner", jr.check_joiner);
    putNum(x, "join-mode-joiner", jr.mode_joiner);
    putNum(x, "join-moves", jr.moves);
    putNum(x, "join-move-failed", jr.move_failed);
    putNum(x, "join-moved-from", static_cast<uint32_t>(jr.moved_from));
    putNum(x, "join-moved-to", static_cast<uint32_t>(jr.moved_to));
    putNum(x, "join-move-rc", static_cast<uint32_t>(jr.move_rc));
    putNum(x, "join-rechecks", jr.rechecks);
    // #650 X8b: the pipes left for other heads, and this head's wait for a joined head's pipe
    putNum(x, "join-reserved", jr.reserved);
    putNum(x, "join-waiting", jr.waiting);
    putNum(x, "join-waits", jr.waits);
    putNum(x, "join-wait-expired", jr.wait_expired);
    putNum(x, "join-wait-reported", jr.wait_reported);
    putNum(x, "join-wait-ms", jr.wait_ms);
    // #127 X4: bigsurf-fec-warm, the settings now and the last warm FEC modeset (-errno as 32-bit; 1 not needed)
    bsxe_kms_fec_warm_record wr{};
    bsxe_kms_fec_warm_result(slot, &wr);
    putNum(x, "fec-warm", wr.mode);
    putNum(x, "fec-warm-ms", wr.ms);
    putNum(x, "fec-warm-runs", wr.runs);
    putNum(x, "fec-warm-used", wr.used);
    putNum(x, "fec-warm-used-ms", wr.used_ms);
    putNum(x, "fec-warm-off-rc", static_cast<uint32_t>(wr.off_rc));
    putNum(x, "fec-warm-lttpr-rc", static_cast<uint32_t>(wr.lttpr_rc));
    putNum(x, "fec-warm-d0-tries", wr.d0_tries);
    putNum(x, "fec-warm-d0-rc", static_cast<uint32_t>(wr.d0_rc));
    putNum(x, "fec-warm-caps-rc", static_cast<uint32_t>(wr.caps_rc));
    putNum(x, "fec-warm-mode-rc", static_cast<uint32_t>(wr.mode_rc));
    putNum(x, "fec-warm-restore-rc", static_cast<uint32_t>(wr.restore_rc));
    putNum(x, "fec-warm-hold-us", wr.hold_us);
    // #127: the in-sync check after an enable: reads, retrains, sinks left out of sync, and 0x202-0x205 of the last
    // read and of the read that ran the last retrain (-errno as 32-bit; check-rc 1 not applicable, retrain-rc 1 none)
    bsxe_kms_sync_record yr{};
    bsxe_kms_sync_result(slot, &yr);
    putNum(x, "sync-retrain", yr.mode);
    putNum(x, "sync-checks", yr.checks);
    putNum(x, "sync-retrains", yr.retrains);
    putNum(x, "sync-unsynced", yr.unsynced);
    putNum(x, "sync-check-rc", static_cast<uint32_t>(yr.check_rc));
    putNum(x, "sync-retrain-rc", static_cast<uint32_t>(yr.retrain_rc));
    putNum(x, "sync-check-at-ns", yr.check_ns);
    putNum(x, "sync-retrain-at-ns", yr.retrain_ns);
    if (yr.checks) putData(x, "sync-last", yr.last, sizeof yr.last);
    if (yr.retrains) putData(x, "sync-trigger", yr.trigger, sizeof yr.trigger);
    // #128 X6e: the EDR SDP the bridge holds, its writes, and the GMP slot as read with dip-ctl (bit 4 its enable)
    bsxe_kms_sdp_record sr{};
    bsxe_kms_sdp_result(slot, &sr);
    putNum(x, "edr-sdp-valid", sr.valid);
    putNum(x, "edr-sdp-writes", sr.writes);
    putNum(x, "edr-sdp-skipped", sr.skipped);
    putNum(x, "edr-sdp-failed", sr.failed);
    putNum(x, "edr-sdp-rc", static_cast<uint32_t>(sr.ret));
    putNum(x, "edr-sdp-at-ns", sr.at_ns);
    if (sr.valid) putData(x, "edr-sdp", sr.packet, sizeof sr.packet);
    if (e.gmp_read) putData(x, "gmp-dip", e.gmp, sizeof e.gmp);
    // HDR10 (bridge contract 11): the head's state and the luminances of the metadata last set. With hdr10-sent 1,
    // dip-ctl has bits 20 (VSC) and 4 (GMP), gmp-dip is Linux's HDR infoframe SDP (header 00 87 1d 4c, then version
    // 1, length 26, EOTF 2) and vsc-dip carries the colorimetry (bsxe_display.h, vsc).
    bsxe_kms_hdr_record hr{};
    bsxe_kms_hdr_result(slot, &hr);
    putNum(x, "hdr10-offered", hr.offered);
    putNum(x, "hdr10-sink", hr.sink);
    putNum(x, "hdr10", hr.on);
    putNum(x, "hdr10-sent", hr.sent);
    putNum(x, "hdr10-changes", hr.changes);
    putNum(x, "hdr10-refused", hr.refused);
    putNum(x, "hdr10-max-nits", hr.max_nits);
    putNum(x, "hdr10-fall-nits", hr.fall_nits);
    putNum(x, "hdr10-min-units", hr.min_units);
    if (e.vsc_read) putData(x, "vsc-dip", e.vsc, sizeof e.vsc);
    putGamma(x, slot);
    putCursor(x, slot);
    char key[16];
    snprintf(key, sizeof key, "ext-slot%u", slot);
    d->setObject(key, x);
    x->release();
}

// #617: "BigSurfXeGammaLoaded", one string per pipe that loaded a LUT since boot ("pipe-A".."pipe-D"):
// "loads=N entries=E hash=0xH r=a,b,c g=a,b,c b=a,b,c", the record of Linux's last load (struct bsxe_display_lut;
// entries 0 and hash 0: the last load had no post-CSC LUT). Run by lutCall after each load, so the key follows the
// palette with nobody asking; the ext slot's "pipe" (and "joiner-pipes") name the head's pipes.
void publishLutRecords(IOService *service);
void publishLut(thread_call_param_t, thread_call_param_t) {
    // displayStop clears lutCall, then waits while lutBusy: a run that still sees lutCall has the service
    __atomic_add_fetch(&gState.lutBusy, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gState.lutCall, __ATOMIC_SEQ_CST) && gState.service) publishLutRecords(gState.service);
    __atomic_sub_fetch(&gState.lutBusy, 1, __ATOMIC_SEQ_CST);
}

void publishLutRecords(IOService *service) {
    struct bsxe_display_lut r[BSXE_DISPLAY_LUT_PIPES];
    bsxe_display_lut_records(r);
    OSDictionary *d = OSDictionary::withCapacity(BSXE_DISPLAY_LUT_PIPES);
    if (!d) return;
    char k[8], s[128];
    for (unsigned p = 0; p < BSXE_DISPLAY_LUT_PIPES; p++) {
        if (!r[p].loads) continue;
        const auto &v = r[p].pick;
        snprintf(s, sizeof s, "loads=%u entries=%u hash=0x%08x r=%u,%u,%u g=%u,%u,%u b=%u,%u,%u", r[p].loads,
                 r[p].entries, r[p].hash, v[0][0], v[0][1], v[0][2], v[1][0], v[1][1], v[1][2], v[2][0], v[2][1],
                 v[2][2]);
        snprintf(k, sizeof k, "pipe-%c", static_cast<char>('A' + p));
        putStr(d, k, s);
    }
    service->setProperty("BigSurfXeGammaLoaded", d);
    d->release();
}

// Thread context that may block (DRM locks, AUX). Not under gState.lock.
void publishReport(bool live) {
    IOService *service = gState.service;
    OSDictionary *d = service ? OSDictionary::withCapacity(64) : nullptr;
    if (!d) return;
    IOLockLock(gState.lock);
    putStr(d, "step", display::stepName(gState.step));
    putStr(d, "decline", display::declineName(gState.decline));
    putStr(d, "guard", gState.guard ? gState.guardValue : "none");
    putNum(d, "hold", static_cast<uint64_t>(gState.hold));
    putNum(d, "gd-armed", gState.gdArmed);
    putNum(d, "gd-held", gState.gdHeld);
    putStr(d, "t1", gState.t1);
    putStr(d, "t2", gState.t2);
    putNum(d, "t2-pipe", gState.t2Pipe);
    putNum(d, "t3", gState.t3);
    putStr(d, "t4", gState.t4);
    putNum(d, "t4-cdclk-khz", gState.cdclkKHz);
    putStr(d, "t5", gState.t5);
    putNum(d, "vbt-version", gState.vbtVersion);
    putNum(d, "plane-surf", gState.planeSurf);
    putNum(d, "init-rc", static_cast<uint32_t>(gState.initRc));
    putNum(d, "user-access", gState.userAccess);
    putNum(d, "dark", gState.dark.dark());
    putNum(d, "dark-ms", gState.dark.darkMs(nowMs()));
    putNum(d, "dark-fired", gState.dark.fired());
    putNum(d, "check-index", static_cast<uint32_t>(gState.checkIndex));
    putNum(d, "check-rc", static_cast<uint32_t>(gState.checkRc));
    putData(d, "check-plan", &gState.checkPlan, sizeof gState.checkPlan);
    const bool sample = gState.step == Step::Owned || gState.step == Step::Init || gState.step == Step::Noaccel;
    const bool bridge = display::bridgeReady(gState.step);
    IOLockUnlock(gState.lock);

    bsxe_kms_claim_record claim{};
    if (bridge) bsxe_kms_claim_result(&claim);  // before stage 1 its lock does not exist (#108)
    putNum(d, "claim-count", claim.count);
    putNum(d, "claim-rc", static_cast<uint32_t>(claim.ret));
    putNum(d, "claim-us", claim.us);
    putNum(d, "claim-mode", static_cast<uint32_t>(claim.mode));
    putNum(d, "claim-wanted", static_cast<uint32_t>(claim.wanted));      // #120: the rate policy's index
    putNum(d, "claim-check-rc", static_cast<uint32_t>(claim.check_rc));
    putNum(d, "claim-commit-rc", static_cast<uint32_t>(claim.commit_rc));
    putNum(d, "claim-hz", gState.claimHz);
    putNum(d, "lrr", gState.lrr);                                       // #121 B1: the boot-arg (1: absent)
    putNum(d, "lrr-modes", bridge ? bsxe_kms_lrr_modes(0) : 0);        // slot 0 modes on the highest rate's timing
    if (bridge) {  // #121 B2b: why the last bridge check or rate commit was a modeset or a fastset
        char why[256];
        bsxe_kms_why(why, sizeof why);
        // #479: Linux's debug lines end in '\n', which split ioreg's line and hid the keys printed after it
        for (char *c = why; *c; ++c) if (*c == '\n') *c = ' ';
        putStr(d, "kms-why", why);
    }
    putStr(d, "claim-kind", claim.count ? (claim.plan.modeset ? "modeset" : "fastset") : "none");
    putData(d, "claim-plan", &claim.plan, sizeof claim.plan);
    bsxe_kms_flip_record flips{};
    if (bridge) bsxe_kms_flip_result(0, &flips);
    putNum(d, "flip-count", flips.count);
    putNum(d, "flip-failed", flips.failed);
    putNum(d, "flip-sequenced-latches", flips.sequenced_latches);
    putNum(d, "flip-out-of-order-latches", flips.out_of_order_latches);
    static const char *const kFlipParts[BSXE_KMS_FLIP_PARTS] = {"wait", "check", "enter", "pin-bo", "pin-node",
        "pin-ptes", "pin-end", "prepare", "setup", "swap", "queue"};
    for (int i = 0; i < BSXE_KMS_FLIP_PARTS; ++i) {
        char key[32];
        snprintf(key, sizeof key, "flip-%s-us", kFlipParts[i]);
        putNum(d, key, flips.sum_us[i]);
        snprintf(key, sizeof key, "flip-%s-max-us", kFlipParts[i]);
        putNum(d, key, flips.max_us[i]);
    }
    putNum(d, "flip-pin-flush-us", flips.flush_us);
    putNum(d, "flip-pin-flush-max-us", flips.flush_max_us);
    // #702: the check part by step (bsxe_kms_internal.h BSXE_KMS_CHECK_*); -slow: flips whose step took >= 1 ms
    static const char *const kCheckSteps[BSXE_KMS_CHECK_STEPS] = {"fill", "core", "modeset", "planes", "global",
        "crtcs", "tail", "commit"};
    for (int i = 0; i < BSXE_KMS_CHECK_STEPS; ++i) {
        char key[40];
        snprintf(key, sizeof key, "flip-check-%s-us", kCheckSteps[i]);
        putNum(d, key, flips.check_us[i]);
        snprintf(key, sizeof key, "flip-check-%s-max-us", kCheckSteps[i]);
        putNum(d, key, flips.check_max_us[i]);
        snprintf(key, sizeof key, "flip-check-%s-slow", kCheckSteps[i]);
        putNum(d, key, flips.check_slow[i]);
    }
    // #702: the flip's CRTC state (5560 bytes) is such a run; a hit is one without vm_page_find_contiguous
    static const char *const kRunCache[3] = {"hits", "misses", "full"};
    for (int i = 0; i < 3; ++i) {
        char key[40];
        snprintf(key, sizeof key, "kmalloc-run-cache-%s", kRunCache[i]);
        putNum(d, key, __atomic_load_n(&nmx_run_cache_stats[i], __ATOMIC_RELAXED));
    }
    // #702: the newest flips with a check step >= 1 ms, oldest first (bsxe_kms_internal.h bsxe_kms_slow_check):
    // flip-check-slow-0 .. -7, each "tick seq step us fill-us check-us cpu start>filled>end run-hits run-misses
    // backoffs tid"; cpu filled 255: the fill mark did not fire
    putNum(d, "flip-check-slow-recorded", flips.slow_recorded);
    {
        const uint32_t n = flips.slow_recorded < BSXE_KMS_SLOW_CHECKS ? flips.slow_recorded : BSXE_KMS_SLOW_CHECKS;
        for (uint32_t k = 0; k < n; ++k) {
            const bsxe_kms_slow_check &e = flips.slow[(flips.slow_recorded - n + k) % BSXE_KMS_SLOW_CHECKS];
            char key[40], v[200];
            snprintf(key, sizeof key, "flip-check-slow-%u", k);
            snprintf(v, sizeof v, "tick=%llu seq=%u step=%s us=%u fill-us=%u check-us=%u cpu=%u>%u>%u run-hits=%u "
                     "run-misses=%u backoffs=%u tid=%llu", (unsigned long long)e.tick, e.seq,
                     e.step < BSXE_KMS_CHECK_STEPS ? kCheckSteps[e.step] : "?", e.step_us, e.fill_us, e.check_us,
                     e.cpu_start, e.cpu_filled, e.cpu_end, e.run_hits, e.run_misses, e.backoffs,
                     (unsigned long long)e.tid);
            putStr(d, key, v);
        }
    }
    bsxe_kms_bind_record binds{};
    if (bridge) bsxe_kms_bind_result(&binds);
    putNum(d, "bind-count", binds.count);
    putNum(d, "bind-failed", binds.failed);
    putNum(d, "bind-us", binds.sum_us);
    putNum(d, "bind-max-us", binds.max_us);
    putNum(d, "bind-flush-us", binds.flush_us);
    putNum(d, "bind-flush-writes", binds.flush_writes);
    bsxe_kms_mode_record modes{};
    if (bridge) bsxe_kms_mode_result(0, &modes);  // #47 R3: setMode, as the framebuffer's setDisplayMode asks
    putNum(d, "mode-count", modes.count);
    putNum(d, "mode-failed", modes.failed);
    putNum(d, "mode-index", static_cast<uint32_t>(modes.mode));
    putNum(d, "mode-rc", static_cast<uint32_t>(modes.ret));
    putNum(d, "mode-us", modes.us);
    putNum(d, "mode-max-us", modes.max_us);
    putStr(d, "mode-kind", !modes.count || modes.ret ? "none" : !modes.commits ? "same" :
                           modes.plan.modeset ? "modeset" : "fastset");
    putData(d, "mode-plan", &modes.plan, sizeof modes.plan);
    // #121 B2: the last setMode left the plane on its surface (kept) or put the head buffer on it (ram)
    putStr(d, "mode-plane", !modes.count || modes.ret ? "none" : modes.kept ? "kept" : "ram");
    putNum(d, "mode-commits", modes.commits);
    putNum(d, "mode-kept-count", modes.kept_count);
    // #684 H2.3: the bridge across S4 (bsxe_kms_internal.h struct bsxe_kms_pm_record)
    bsxe_kms_pm_record pm{};
    if (bridge) bsxe_kms_pm_result(&pm);
    putNum(d, "pm-suspends", pm.suspends);
    putNum(d, "pm-resumes", pm.resumes);
    putNum(d, "pm-flip-waits", pm.flip_waits);
    putNum(d, "pm-flip-stuck", pm.flip_stuck);
    putNum(d, "pm-vbl-stops", pm.vbl_stops);
    putNum(d, "pm-waits", pm.waits);
    putNum(d, "pm-timeouts", pm.timeouts);
    putNum(d, "pm-offs", pm.offs);
    putNum(d, "pm-passes", pm.passes);
    putNum(d, "pm-power-on-waits", pm.power_on_waits);
    putNum(d, "pm-power-on-rc", static_cast<uint32_t>(pm.power_on_rc));
    putNum(d, "pm-ggtt-fbs", pm.ggtt_fbs);
    putNum(d, "pm-ggtt-dropped", pm.ggtt_dropped);
    putNum(d, "pm-ggtt-rc", static_cast<uint32_t>(pm.ggtt_ret));
    putNum(d, "pm-first-flip", pm.first_flip);
    putNum(d, "pm-first-flip-rc", static_cast<uint32_t>(pm.first_flip_rc));
    putNum(d, "pm-first-flip-us", pm.first_flip_us);
    // #1041: the runtime standby's display off and on (bsxe_kms_internal.h struct bsxe_kms_standby_record)
    bsxe_kms_standby_record standby{};
    if (bridge) bsxe_kms_standby_result(&standby);
    putNum(d, "standby-enters", standby.enters);
    putNum(d, "standby-exits", standby.exits);
    putNum(d, "standby-enter-rc", static_cast<uint32_t>(standby.enter_rc));
    putNum(d, "standby-exit-rc", static_cast<uint32_t>(standby.exit_rc));
    putNum(d, "standby-held", standby.held);
    putNum(d, "standby-fb-ended", standby.fb_ended);
    putNum(d, "standby-relight-fb", standby.relight_fb);
    putNum(d, "standby-relight-fb-rc", static_cast<uint32_t>(standby.relight_fb_rc));
    putNum(d, "standby-first-flip", standby.first_flip);
    putNum(d, "standby-first-flip-rc", static_cast<uint32_t>(standby.first_flip_rc));
    putNum(d, "standby-first-flip-us", standby.first_flip_us);
    // #1041: macOS display sleep and wake as the framebuffers' power ops carried them out (struct
    // bsxe_kms_sleep_record). After a wake, standby-first-flip* above is the first flip after its relight.
    bsxe_kms_sleep_record sleep{};
    if (bridge) bsxe_kms_sleep_result(&sleep);
    putNum(d, "fb-asleep", sleep.asleep);
    putNum(d, "fb-sleeps", sleep.sleeps);
    putNum(d, "fb-wakes", sleep.wakes);
    putNum(d, "fb-wake-rc", static_cast<uint32_t>(sleep.wake_rc));
    putNum(d, "fb-wake-us", sleep.wake_us);
    for (uint32_t slot = 1; bridge && slot < BSXE_KMS_SLOTS; ++slot) {  // #107: external sinks
        uint8_t edid[BSXE_KMS_EDID_MAX];
        const uint32_t bytes = bsxe_kms_edid(slot, edid, sizeof edid);
        char key[24];
        snprintf(key, sizeof key, "edid-slot%u", slot);
        if (bytes) putData(d, key, edid, bytes);
        putExt(d, slot, live);
    }
    putStalls(d);   // #741: what held up the commit worker (glue/xe/bsxe_stall.c)
    int32_t initCommitRc = 0;
    const uint32_t initCommit = bsxe_display_initial_commit_kind(&initCommitRc);
    static const char *const kCommitNames[] = {"none", "planes", "fastset", "modeset"};
    putStr(d, "init-commit-kind", initCommit < 4 ? kCommitNames[initCommit] : "none");
    putNum(d, "init-commit-rc", static_cast<uint32_t>(initCommitRc));
    struct bsxe_display_sample s{};
    if (sample && bsxe_display_sample(&s, live) == 0) {
        struct bsxe_display_sample s2{};
        IOSleep(100);  // the frame counter twice, 100 ms apart
        if (bsxe_display_sample(&s2, 0) == 0) putNum(d, "frames-100ms", s2.frame - s.frame);
        // the sample as one blob (layout glue/include/bsxe_display.h) plus the fields an operator reads first
        putData(d, "sample", &s, sizeof s);
        putNum(d, "crtc-active", s.crtc_active);
        putNum(d, "crtc-wanted", s.crtc_wanted);
        putNum(d, "pipe-powered", s.pipe_powered);
        putNum(d, "transconf", s.transconf);
        putNum(d, "link-good", s.link_good);
        putNum(d, "port-clock-khz", s.port_clock_khz);
        putNum(d, "lanes", s.lanes);
        putNum(d, "pipe-bpp", s.pipe_bpp);
        putNum(d, "clock-khz", s.clock_khz);
        putNum(d, "trans-htotal", s.trans_htotal);
        // #868: the panel's DRRS (VBT type 0 none / 1 static / 2 seamless; Linux's decision; the rate it runs now)
        putNum(d, "drrs-vbt-type", s.vbt_drrs);
        putNum(d, "drrs-has", s.drrs_has);
        putNum(d, "drrs-active", s.drrs_active);
        putStr(d, "drrs-refresh", s.drrs_low ? "low" : "high");
        putNum(d, "drrs-downclock-khz", s.drrs_downclock_khz);
        putNum(d, "drrs-downclocks", s.drrs_downs);
        putNum(d, "drrs-upclocks", s.drrs_ups);
        putNum(d, "drrs-last-switch-ms", s.drrs_last_ms);
        putNum(d, "drrs-sample-ms", s.drrs_now_ms);
        putNum(d, "trans-vtotal", s.trans_vtotal);
        putNum(d, "cdclk-khz", s.cdclk_khz);
        putNum(d, "plane-fb", s.plane_fb);
        putNum(d, "underrun-isr", s.underrun_isr);            // #684: pipe A
        putNum(d, "underrun-reported", s.underrun_reported);
        putColor(d, "", s.color);  // #128 X5b-1: pipe A
        putGamma(d, 0);            // #604: slot 0's table, read on its CRTC
        putCursor(d, 0);           // #762: cursor-only commits, no primary flip accounting
        putNum(d, "cursor-reg-read", s.cur_read);   // #763: pipe A's CURCNTR, CURBASE, CURPOS as read
        putNum(d, "cursor-reg-ctl", s.cur_ctl);
        putNum(d, "cursor-reg-base", s.cur_base);
        putNum(d, "cursor-reg-pos", s.cur_pos);
        {
            uint32_t format = 0, deep = 0, forced = 0;
            bsxe_kms_head_format(0, &format, &deep, &forced);
            putFourcc(d, "head-format", __builtin_bswap32(format));   // a macOS FourCC, most significant byte first
            putNum(d, "deep", deep);
            putNum(d, "deep-forced", forced);
        }
        putNum(d, "backlight-enabled", s.bl_enabled);
        putNum(d, "backlight-level", s.bl_level);
        putNum(d, "backlight-max", s.bl_max);
        putNum(d, "backlight-kind", s.bl_kind);
        if (s.pwm_read) {  // #45 G2: the hardware behind backlight-level
            putNum(d, "pwm-ctl", s.pwm_ctl);
            putNum(d, "pwm-freq", s.pwm_freq);
            putNum(d, "pwm-duty", s.pwm_duty);
        }
        if (s.pps_read) {
            putNum(d, "pp-status", s.pp_status);
            putNum(d, "pp-control", s.pp_control);
        }
        putNum(d, "dpcd-cached-valid", s.dpcd_cached_valid);
        putNum(d, "dpcd-000-valid", s.dpcd_rc == 0);
        putNum(d, "dpcd-000-rc", static_cast<uint32_t>(s.dpcd_rc));
        if (s.dpcd_cached_valid) {
            putData(d, "dpcd-cached-000", s.dpcd_cached, sizeof s.dpcd_cached);
            putStr(d, "dpcd-cached-source", "intel_dp->dpcd (effective receiver caps)");
        }
        if (s.dpcd_rc == 0) {
            putData(d, "dpcd-000", s.dpcd, sizeof s.dpcd);
            putStr(d, "dpcd-000-source", "live AUX 0x000..0x00f");
            putNum(d, "dpcd-007", s.dpcd[7]);
            putNum(d, "dpcd-007-msa-timing-par-ignored", (s.dpcd[7] >> 6) & 1);
        }
        if (live && s.live_rc == 0) putData(d, "dpcd-202", s.live, sizeof s.live);
        if (live) putNum(d, "dpcd-live-rc", static_cast<uint32_t>(s.live_rc));
        if (gState.vrrOffer == 1 || gState.vrrF2) {  // #839 VRR7: slot 0's VRR as the bridge set it and the hardware runs it
            putVrrRecord(d, 0);
            if (s.vrr_read) {   // the registers, in Linux's units (intel_vrr_get_config: VMIN/VMAX/FLIPLINE + 1)
                putNum(d, "vrr-enable", s.vrr_ctl >> 31);
                putNum(d, "vrr-ctl", s.vrr_ctl);
                putNum(d, "vrr-guardband", s.vrr_ctl & 0xffff);
                putNum(d, "vrr-vmin", s.vrr_vmin + 1);
                putNum(d, "vrr-vmax", s.vrr_vmax + 1);
                putNum(d, "vrr-flipline", s.vrr_flipline + 1);
                putNum(d, "vrr-status", s.vrr_status);
                putNum(d, "vrr-push", s.vrr_push);
            }
            putNum(d, "vrr-push-count", s.vrr_pushes);
            putNum(d, "vrr-dpcd-rc", static_cast<uint32_t>(s.vrr_dpcd_rc));
            if (s.vrr_dpcd_rc == 0) {
                putNum(d, "dpcd-2214", s.vrr_dpcd[0]);
                putNum(d, "dpcd-070", s.vrr_dpcd[1]);
                putData(d, "dpcd-0b0", s.vrr_dpcd + 2, 3);
                putNum(d, "dpcd-02e", s.vrr_dpcd[5]);
                putNum(d, "dpcd-107", s.vrr_dpcd[6]);   // bit 7: the sink ignores MSA timing (VRR frames)
            }
        }
    }
    service->setProperty("BigSurfXeDisplay", d);
    d->release();
}

// Both dark detection and an unrecoverable owning-to-Dead transition use this one bounded recovery. The caller has
// latched DarkTimer::fired(), so a second path cannot write the guard or request another restart in this boot.
void guardAndRestart(const char *guardValue, const char *cause) {
    char more[96];
    snprintf(more, sizeof more, "action=guard-restart cause=%s", cause);
    dlog(-EIO, "display-dark", more);
    writeGuard(guardValue);
    publishReport(false);
    PEHaltRestart(kPERestartCPU);
}

// ---- dark timer -----------------------------------------------------------------------------------------------

void armTimer() {
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(DarkTimer::kSampleMs), kMillisecondScale, &deadline);
    thread_call_enter_delayed(gState.timer, deadline);
}

void timerSample();
void timerFired(thread_call_param_t, thread_call_param_t) {
    OSIncrementAtomic(&gState.timerBusy);
    timerSample();
    OSDecrementAtomic(&gState.timerBusy);
}

void timerSample() {
    IOLockLock(gState.lock);
    const bool paused = gState.paused;
    IOLockUnlock(gState.lock);
    if (paused) return;   // #683: no PPS lock (it powers DISPLAY_CORE on) while the device is suspended
    // intel_pps_lock (intel_pps.c:69-81) acquires POWER_DOMAIN_DISPLAY_CORE (gen9_dc_off_power_well_ops in
    // intel_display_power_well.c:1126-1151), exiting and re-entering DC6 on every sample. Linux runs no periodic
    // display poll while all CRTCs are inactive; skip bsxe_display_sample in RAM when every head and CRTC is
    // intentionally dark, while still sampling any lit pipe or refused wake (#1041).
    const bool darkExpected = bsxe_kms_dark_expected() != 0;
    LitSample lit{false, false, false, 0};
    if (!darkExpected) {
        struct bsxe_display_sample s{};
        if (bsxe_display_sample(&s, 0) != 0) return;
        lit = LitSample{s.crtc_wanted != 0, (s.transconf & (1u << 31)) != 0, s.link_good != 0, s.frame};
    }
    IOLockLock(gState.lock);
    const bool owned = gState.step == Step::Owned && !gState.stopping && !gState.paused;
    const bool wasDark = gState.dark.dark();
    const DarkAction a = owned ? gState.dark.tick(lit, __atomic_load_n(&gState.hold, __ATOMIC_ACQUIRE) != 0, nowMs())
                               : DarkAction::None;
    const bool darkChanged = gState.dark.dark() != wasDark;
    IOLockUnlock(gState.lock);
    // #290: the report follows the panel going dark and coming back by itself, so `dark`, `crtc-active` and
    // `crtc-wanted` read the failed wake within one sample with nobody asking (the panel shows nothing to ask from).
    // publishReport also samples through intel_pps_lock, so skip it while darkExpected holds.
    if (darkChanged && !darkExpected && a == DarkAction::None) publishReport(false);
    if (a == DarkAction::GuardAndRestart) {
        guardAndRestart("owned:dark", "timer");
        return;
    }
    if (owned) armTimer();
}

// ---- sysctls --------------------------------------------------------------------------------------------------

int intOut(struct sysctl_oid *oidp, struct sysctl_req *req, int value, int *in) {
    int v = value;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (!err && req->newptr) *in = v;
    return err ? err : (req->newptr ? -1 : 0);  // -1: a write arrived in *in
}

int reportHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, static_cast<int>(gState.step), &v);
    if (r >= 0) return r;
    IOLockLock(gState.lock);
    const bool paused = gState.paused;
    IOLockUnlock(gState.lock);
    if (paused) return EBUSY;   // #683: the report samples through the PPS lock; the device is suspended
    if (v == 1) publishReport(true);
    if (v == 2) {   // #741: a fresh stall table, the lock rows armed (before a workload), then the report
        bsxe_stall_reset();
        bsxe_stall_arm();
        publishReport(false);
    }
    return 0;
}

int userptrCaptureHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    int pid = 0;
    const int rc = SYSCTL_IN(req, &pid, sizeof(pid));
    if (rc) return rc;
    if (pid < 0) return EINVAL;
    return bsxe_stall_capture_userptr(pid) ? 0 : EBUSY;
}

int userptrCaptureLog(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    // Five streams of twenty decimal rows, including bind phase timestamps, fit in 32 KiB.
    constexpr unsigned long kSize = 32768;
    const unsigned long allocSize = kSize + bsxe_stall_userptr_snapshot_size();
    char *buf = static_cast<char *>(IOMalloc(allocSize));
    if (!buf) return ENOMEM;
    const int count = bsxe_stall_format_userptr(buf, kSize, buf + kSize);
    const int rc = count < 0 ? EBUSY : SYSCTL_OUT(req, buf, static_cast<size_t>(count));
    IOFree(buf, allocSize);
    return rc;
}

int holdHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, static_cast<int>(gState.hold), &v);
    if (r >= 0) return r;
    __atomic_store_n(&gState.hold, v ? 1 : 0, __ATOMIC_RELEASE);
    publishReport(false);
    return 0;
}

int clearGuardHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (!req->newptr) return EPERM;
    int r = intOut(oidp, req, 0, &v);
    if (r >= 0) return r;
    if (v != 1) return EINVAL;
    clearGuard();
    IOLockLock(gState.lock);
    gState.guard = false;
    copyName(gState.guardValue, sizeof gState.guardValue, "none");
    IOLockUnlock(gState.lock);
    dlog(0, "display-guard-cleared");
    publishReport(false);
    return 0;
}

int gdHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, gState.gdHeld ? 2 : gState.gdArmed ? 1 : 0, &v);
    if (r >= 0) return r;
    IOLockLock(gState.lock);
    gState.gdArmed = v == 1;
    if (v == 0) IOLockWakeup(gState.lock, &gState.gdHeld, false);
    IOLockUnlock(gState.lock);
    publishReport(false);
    return 0;
}

// The errno of display::bridgeEntry for the current step.
int bridgeEntry() {
    IOLockLock(gState.lock);
    const int e = display::bridgeEntry(gState.step, gState.userAccess);
    IOLockUnlock(gState.lock);
    return e;
}

int claimHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (!req->newptr) return EPERM;
    int r = intOut(oidp, req, 0, &v);
    if (r >= 0) return r;
    if (v != 1) return EINVAL;
    if (const int e = bridgeEntry()) {
        if (e == EACCES) dlog(-e, "display-claim", "reason=no-user-access");
        return e;
    }
    const int rc = bsxe_kms_claim_slot(0);
    dlog(rc, "display-claim");
    publishReport(false);
    return rc ? EIO : 0;
}

// #290: a failed wake commit (bsxe_kms_fail_wake_slot); the dark timer then counts the panel dark.
int failWakeHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    if (!req->newptr) return EPERM;
    int r = intOut(oidp, req, 0, &v);
    if (r >= 0) return r;
    if (v != 1) return EINVAL;
    if (const int e = bridgeEntry()) return e;
    const int rc = bsxe_kms_fail_wake_slot(0);
    dlog(rc, "display-fail-wake", "armed=1");
    return rc ? EIO : 0;
}

// #127 X4: bigsurf-fec-warm's option and hold, changeable without a reboot (the next warm FEC modeset uses them)
uint32_t gFecWarm, gFecWarmMs = 1000;

int fecWarmHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, static_cast<int>(gFecWarm), &v);
    if (r >= 0) return r;
    if (v < 0 || v > 2) return EINVAL;
    gFecWarm = static_cast<uint32_t>(v);
    bsxe_kms_set_fec_warm(gFecWarm, gFecWarmMs);
    dlog(0, "display-fec-warm", v == 2 ? "option=2" : v == 1 ? "option=1" : "option=0");
    return 0;
}

int fecWarmMsHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, static_cast<int>(gFecWarmMs), &v);
    if (r >= 0) return r;
    if (v < 0 || v > 10000) return EINVAL;
    gFecWarmMs = static_cast<uint32_t>(v);
    bsxe_kms_set_fec_warm(gFecWarm, gFecWarmMs);
    return 0;
}

int checkHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, static_cast<int>(gState.checkIndex), &v);
    if (r >= 0) return r;
    if (v < 0) return EINVAL;
    const int e = bridgeEntry();
    if (e == ENXIO) return e;
    BsxeKmsPlan plan{};
    const uint32_t slot = static_cast<uint32_t>(v) >> 16, index = static_cast<uint32_t>(v) & 0xffff;  // #127 X4
    const int rc = e ? -e : bsxe_kms_check_slot(slot, index, &plan);
    char more[140];
    snprintf(more, sizeof more, "slot=%u index=%u port-clock=%u lanes=%u bpp=%u dsc=%u cdclk=%u modeset=%u%s", slot,
             index, plan.portClockKHz, plan.lanes, plan.pipeBpp, plan.dsc, plan.cdclkKHz, plan.modeset,
             e ? " reason=no-user-access" : "");
    dlog(rc, "display-check", more);
    IOLockLock(gState.lock);
    gState.checkIndex = v;
    gState.checkRc = rc;
    gState.checkPlan = plan;
    IOLockUnlock(gState.lock);
    publishReport(false);
    return rc == -EINVAL ? EINVAL : 0;
}

// sysctl -b dumps, little endian: this header, then `count` samples of `sampleBytes` each, oldest first.
// FlipDump: magic "BSXF", samples struct bsxe_kms_flip_sample (32 bytes: u64 tick (mach_absolute_time at the flip's
// entry), u32 seq (flip-count after it), u32 total_us, u16 wait/check/enter/pin/prepare/setup/swap/queue us);
// `recorded` counts every sample written since the bridge started. VblankDump: magic "BSXV", samples struct
// bsxe_kms_vbl_sample (24 bytes: u64 ns (DRM's vblank timestamp), u64 tick (the same in mach_absolute_time units),
// u64 count (DRM's vblank counter)); `recorded` = count.
struct DumpHeader {
    char magic[4];
    uint32_t version, headerBytes, sampleBytes, count, reserved;
    uint64_t recorded;
};
static_assert(sizeof(DumpHeader) == 32, "dump header");
static_assert(sizeof(bsxe_kms_flip_sample) == 32 && sizeof(bsxe_kms_vbl_sample) == 24, "dump samples");

int dumpOut(struct sysctl_req *req, const char *magic, const void *samples, uint32_t sampleBytes, uint32_t count,
            uint64_t recorded) {
    DumpHeader h{};
    memcpy(h.magic, magic, 4);
    h.version = 1; h.headerBytes = sizeof h; h.sampleBytes = sampleBytes; h.count = count; h.recorded = recorded;
    const int err = SYSCTL_OUT(req, &h, sizeof h);
    return err ? err : SYSCTL_OUT(req, samples, static_cast<size_t>(count) * sampleBytes);
}

// CursorDump (#118/#123): magic "BSCT", one u64 tick (mach_absolute_time at the cursor commit) per standalone
// cursor-only commit, oldest first, the newest BSXE_KMS_CURSOR_TIMES of slot 0; `recorded` counts every commit.
int cursorTimesHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr size_t kBytes = sizeof(uint64_t) * BSXE_KMS_CURSOR_TIMES;
    if (req->newptr) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(DumpHeader) + kBytes);  // size probe
    if (bridgeEntry() == ENXIO) return ENXIO;  // the bridge's locks do not exist yet
    auto *times = static_cast<uint64_t *>(IOMallocZero(kBytes));
    if (!times) return ENOMEM;
    uint64_t recorded = 0;
    const uint32_t n = bsxe_kms_cursor_times(0, times, BSXE_KMS_CURSOR_TIMES, &recorded);
    const int err = dumpOut(req, "BSCT", times, sizeof *times, n, recorded);
    IOFree(times, kBytes);
    return err;
}

int flipsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr size_t kBytes = sizeof(bsxe_kms_flip_sample) * BSXE_KMS_FLIP_SAMPLES;
    if (req->newptr) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(DumpHeader) + kBytes);  // size probe
    if (bridgeEntry() == ENXIO) return ENXIO;  // the bridge's locks do not exist yet
    auto *samples = static_cast<bsxe_kms_flip_sample *>(IOMallocZero(kBytes));
    if (!samples) return ENOMEM;
    uint64_t recorded = 0;
    const uint32_t n = bsxe_kms_flip_samples(samples, BSXE_KMS_FLIP_SAMPLES, &recorded);
    const int err = dumpOut(req, "BSXF", samples, sizeof *samples, n, recorded);
    IOFree(samples, kBytes);
    return err;
}

// FlipLast (#704): u64 `recorded` as in FlipDump, then the newest flip sample (zeros while recorded is 0), 40 bytes and
// no header. A poller compares `recorded` with its last reading; it reads FlipDump only when it needs the samples
// in between. One sample copied under the head mutex the full dump takes, onto the stack.
struct FlipLast {
    uint64_t recorded;
    bsxe_kms_flip_sample last;
};
static_assert(sizeof(FlipLast) == 40 && __builtin_offsetof(FlipLast, last) == 8, "flip last");

int flipLastHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(FlipLast));  // size probe
    if (bridgeEntry() == ENXIO) return ENXIO;  // the bridge's locks do not exist yet
    FlipLast out{};
    bsxe_kms_flip_samples(&out.last, 1, &out.recorded);
    return SYSCTL_OUT(req, &out, sizeof out);
}

// FlipHeads (#705): BSXE_KMS_SLOTS entries of 16 bytes, slot 0 first, no header: u32 count (committed flips), u32
// failed, u64 last_tick (the newest committed flip's entry in mach_absolute_time units, 0 before any). The stall
// recorder closes a gap at a flip on any slot, so an idle internal panel beside a busy external display still measures.
struct FlipHeads {
    bsxe_kms_flip_head heads[BSXE_KMS_SLOTS];
};
static_assert(sizeof(bsxe_kms_flip_head) == 16 && __builtin_offsetof(bsxe_kms_flip_head, failed) == 4 &&
                  __builtin_offsetof(bsxe_kms_flip_head, last_tick) == 8,
              "flip head");
static_assert(sizeof(FlipHeads) == 64 && BSXE_KMS_SLOTS == 4, "flip heads");

int flipHeadsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(FlipHeads));  // size probe
    if (bridgeEntry() == ENXIO) return ENXIO;  // the bridge's locks do not exist yet
    FlipHeads out{};
    bsxe_kms_flip_heads(out.heads);
    return SYSCTL_OUT(req, &out, sizeof out);
}

// The last vblank sample; a sample in progress owns it (gVblank.busy), and a dump then answers EBUSY.
struct {
    volatile SInt32 busy;
    uint32_t count;
    bsxe_kms_vbl_sample samples[BSXE_KMS_VBL_SAMPLES];
    bsxe_vblank_source_sample sources[BSXE_KMS_VBL_SAMPLES + 16];
    bsxe_vblank_capture capture;
} gVblank;

// Passive phase capture uses the same DRM source hook, never the sampler or its vblank reference.
// gVblank.busy serializes the native hook's two owners and protects snapshots after detach.
struct {
    int armed;
    bsxe_vblank_source_sample sources[BSXE_KMS_VBL_SAMPLES];
    bsxe_vrr_push_sample pushes[BSXE_KMS_VBL_SAMPLES];
    bsxe_vblank_capture native;
    bsxe_vrr_push_capture sends;
} gCursorPhase;

int cursorPhaseHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int value = 0;
    int r = intOut(oidp, req, __atomic_load_n(&gCursorPhase.armed, __ATOMIC_RELAXED), &value);
    if (r >= 0) return r;
    if (value != 0 && value != 1) return EINVAL;
    if (value) {
        if (const int e = bridgeEntry()) return e;
    }
    if (!OSCompareAndSwap(0, 1, &gVblank.busy)) return EBUSY;
    if (value && gCursorPhase.armed) {
        r = EBUSY;
    } else if (value) {
        gCursorPhase.native = {gCursorPhase.sources, BSXE_KMS_VBL_SAMPLES, 0, 0, true};
        gCursorPhase.sends = {gCursorPhase.pushes, BSXE_KMS_VBL_SAMPLES, 0, 0};
        r = -bsxe_kms_cursor_phase(&gCursorPhase.native, &gCursorPhase.sends);
        if (!r) __atomic_store_n(&gCursorPhase.armed, 1, __ATOMIC_RELAXED);
    } else {
        r = gCursorPhase.armed ? -bsxe_kms_cursor_phase(nullptr, nullptr) : 0;
        __atomic_store_n(&gCursorPhase.armed, 0, __ATOMIC_RELAXED);
    }
    OSCompareAndSwap(1, 0, &gVblank.busy);
    return r;
}

int cursorPhaseDump(sysctl_req *req, bool pushes) {
    if (req->newptr) return EPERM;
    if (!req->oldptr)
        return SYSCTL_OUT(req, nullptr, sizeof(DumpHeader) +
            (pushes ? sizeof gCursorPhase.pushes : sizeof gCursorPhase.sources));
    if (!OSCompareAndSwap(0, 1, &gVblank.busy)) return EBUSY;
    int r = EBUSY;
    if (!gCursorPhase.armed)
        r = pushes ? dumpOut(req, "BSXP", gCursorPhase.pushes, sizeof gCursorPhase.pushes[0],
                            gCursorPhase.sends.count, gCursorPhase.sends.recorded) :
                     dumpOut(req, "BSXS", gCursorPhase.sources, sizeof gCursorPhase.sources[0],
                            gCursorPhase.native.count, gCursorPhase.native.recorded);
    OSCompareAndSwap(1, 0, &gVblank.busy);
    return r;
}

int cursorPhaseVblanksHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return cursorPhaseDump(req, false);
}

int cursorPhasePushesHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    return cursorPhaseDump(req, true);
}

int vblankSampleHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    int v = 0;
    int r = intOut(oidp, req, static_cast<int>(gVblank.count), &v);
    if (r >= 0) return r;
    const uint32_t slot = static_cast<uint32_t>(v) >> 16, n = static_cast<uint32_t>(v) & 0xffff;  // #107: slot << 16
    if (v <= 0 || !n || n > BSXE_KMS_VBL_SAMPLES || slot >= BSXE_KMS_SLOTS) return EINVAL;
    if (const int e = bridgeEntry()) return e;
    if (!OSCompareAndSwap(0, 1, &gVblank.busy)) return EBUSY;
    if (gCursorPhase.armed) {
        OSCompareAndSwap(1, 0, &gVblank.busy);
        return EBUSY;
    }
    gVblank.capture = {gVblank.sources, BSXE_KMS_VBL_SAMPLES + 16, 0, 0, false};
    const int rc = bsxe_kms_vblank_sample(slot, n, gVblank.samples, &gVblank.capture);
    gVblank.count = rc > 0 ? static_cast<uint32_t>(rc) : 0;
    OSCompareAndSwap(1, 0, &gVblank.busy);
    char more[64];
    snprintf(more, sizeof more, "slot=%u asked=%u taken=%u", slot, n, gVblank.count);
    dlog(rc < 0 ? rc : 0, "display-vblank-sample", more);
    return rc < 0 ? EIO : 0;
}

int vblanksHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(DumpHeader) + sizeof gVblank.samples);  // size probe
    if (!OSCompareAndSwap(0, 1, &gVblank.busy)) return EBUSY;
    const int err = dumpOut(req, "BSXV", gVblank.samples, sizeof gVblank.samples[0], gVblank.count, gVblank.count);
    OSCompareAndSwap(1, 0, &gVblank.busy);
    return err;
}

// BSXS v1: selected DRM timestamps from the same armed capture as BSXV. Each row joins by
// pipe, cooked sequence and exact DRM timestamp. recorded > count means the prefix overflowed.
int vblankSourcesHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (req->newptr) return EPERM;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, sizeof(DumpHeader) + sizeof gVblank.sources);
    if (!OSCompareAndSwap(0, 1, &gVblank.busy)) return EBUSY;
    const int err = dumpOut(req, "BSXS", gVblank.sources, sizeof gVblank.sources[0],
                            gVblank.capture.count, gVblank.capture.recorded);
    OSCompareAndSwap(1, 0, &gVblank.busy);
    return err;
}

// #128 X5b-1: the last pipe CRC result as text; a run in progress owns it (gCrc.busy).
struct {
    volatile SInt32 busy;
    char text[512];
} gCrc;

void crcText(int rc, uint32_t slot, const bsxe_kms_crc &c) {
    size_t at = 0;
    gCrc.text[0] = 0;
    if (rc) {
        snprintf(gCrc.text, sizeof gCrc.text, "crc slot=%u rc=%d", slot, rc);
        return;
    }
    for (uint32_t p = 0; p < c.count && p < 2; p++) {
        at += static_cast<size_t>(snprintf(gCrc.text + at, sizeof gCrc.text - at, "%scrc %d", p ? "\n" : "", c.pipe[p]));
        for (uint32_t i = 0; i < c.n && at < sizeof gCrc.text; i++)
            at += static_cast<size_t>(snprintf(gCrc.text + at, sizeof gCrc.text - at, " %08x", c.crc[p][i]));
        if (at >= sizeof gCrc.text) break;
    }
}

// W: the request as text (sysctl(8) passes a string oid's value as typed); decimal or 0x hex
int pipeCrcHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!OSCompareAndSwap(0, 1, &gCrc.busy)) return EBUSY;
    int err = req->oldptr ? SYSCTL_OUT(req, gCrc.text, strlen(gCrc.text) + 1) : 0;
    if (!req->oldptr && !req->newptr) err = SYSCTL_OUT(req, nullptr, sizeof gCrc.text);  // size probe
    OSCompareAndSwap(1, 0, &gCrc.busy);
    if (err || !req->newptr) return err;
    char in[24] = {};
    if (req->newlen == 0 || req->newlen >= sizeof in) return EINVAL;
    if ((err = SYSCTL_IN(req, in, req->newlen))) return err;
    uint64_t v = 0;
    const char *s = in;
    const unsigned base = s[0] == '0' && (s[1] == 'x' || s[1] == 'X') ? 16 : 10;
    if (base == 16) s += 2;
    for (; *s && *s != '\n'; s++) {
        const int dgt = *s >= '0' && *s <= '9' ? *s - '0' : base == 16 && *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 :
                        base == 16 && *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : -1;
        if (dgt < 0 || v > 0xffffffffu) return EINVAL;
        v = v * base + static_cast<unsigned>(dgt);
    }
    const uint32_t slot = static_cast<uint32_t>(v >> 16), n = static_cast<uint32_t>(v & 0xffff);
    if (v > 0xffffffffu || !n || n > BSXE_KMS_CRC_MAX || slot >= BSXE_KMS_SLOTS) return EINVAL;
    if (const int e = bridgeEntry()) return e;
    if (!OSCompareAndSwap(0, 1, &gCrc.busy)) return EBUSY;
    bsxe_kms_crc c{};
    drm_connector *connector = bsxe_kms_slot_connector_get(slot);
    const int rc = bsxe_kms_pipe_crc(connector, n, &c);
    bsxe_kms_slot_connector_put(connector);
    crcText(rc, slot, c);
    OSCompareAndSwap(1, 0, &gCrc.busy);
    char more[48];
    snprintf(more, sizeof more, "slot=%u n=%u pipes=%u", slot, n, c.count);
    dlog(rc, "display-pipe-crc", more);
    return rc ? EIO : 0;
}

}  // namespace
}  // namespace bsxe

SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_report, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::reportHandler, "I", "BigSurfXe display step; 1 rewrites BigSurfXeDisplay");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_userptr_capture_pid, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::userptrCaptureHandler, "I", "#1031 sample the named process for 150 seconds, or stop on zero");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_userptr_capture, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::userptrCaptureLog, "S", "#1031 recent prepare, walk and registry stages");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::holdHandler, "I", "1: the dark timer never restarts");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_clear_guard, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::clearGuardHandler, "I", "1 clears bigsurf-xe-display-guard");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_gd, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::gdHandler, "I", "1 arms gate GD, 0 releases it; reads 2 while held");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_claim, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::claimHandler, "I", "1: claim commit of the internal panel");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_fail_wake, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::failWakeHandler, "I", "1: the internal panel's next wake commit fails, once");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_check, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::checkHandler, "I", "check-only commit of mode <index> of the internal panel");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_flips, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::flipsHandler, "S", "the internal panel's newest flips, one sample each");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_cursor_times, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::cursorTimesHandler, "S", "the internal panel's newest cursor-only commit ticks");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_flip_last, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::flipLastHandler, "S", "the internal panel's flip count and newest flip");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_flip_heads, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::flipHeadsHandler, "S", "every display's flip counts and newest flip tick");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_vblank_sample, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::vblankSampleHandler, "I", "<n>: take n consecutive vblanks of the internal panel");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_cursor_phase, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::cursorPhaseHandler, "I", "passive cursor phase arm (1) and detach (0)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_cursor_phase_vblanks, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, bsxe::cursorPhaseVblanksHandler, "S", "native vblank sources during the passive arm");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_cursor_phase_pushes, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, bsxe::cursorPhasePushesHandler, "S", "actual VRR push writes during the passive arm");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_vblanks, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::vblanksHandler, "S", "the vblanks of the last sample");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_vblank_sources, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, bsxe::vblankSourcesHandler, "S", "selected DRM timestamp source samples");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_fec_warm, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::fecWarmHandler, "I", "#127: 0 off, 1 link-off hold before a FEC modeset, 2 also LTTPR and sink init");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_fec_warm_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::fecWarmMsHandler, "I", "#127: the link-off hold in ms (0..10000)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_display_pipe_crc, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            bsxe::pipeCrcHandler, "A", "(slot << 16) + n: n pipe CRCs of the slot's head; R: the last result");

namespace bsxe {
namespace {
struct sysctl_oid *const gDisplayOids[] = {
    &sysctl__debug_bigsurfxe_display_report, &sysctl__debug_bigsurfxe_display_hold,
    &sysctl__debug_bigsurfxe_userptr_capture_pid, &sysctl__debug_bigsurfxe_userptr_capture,
    &sysctl__debug_bigsurfxe_display_clear_guard, &sysctl__debug_bigsurfxe_display_gd,
    &sysctl__debug_bigsurfxe_display_claim, &sysctl__debug_bigsurfxe_display_fail_wake,
    &sysctl__debug_bigsurfxe_display_check,
    &sysctl__debug_bigsurfxe_display_flips, &sysctl__debug_bigsurfxe_display_flip_last,
    &sysctl__debug_bigsurfxe_display_flip_heads,
    &sysctl__debug_bigsurfxe_cursor_times,
    &sysctl__debug_bigsurfxe_display_vblank_sample,
    &sysctl__debug_bigsurfxe_cursor_phase, &sysctl__debug_bigsurfxe_cursor_phase_vblanks,
    &sysctl__debug_bigsurfxe_cursor_phase_pushes,
    &sysctl__debug_bigsurfxe_display_vblanks, &sysctl__debug_bigsurfxe_display_vblank_sources, &sysctl__debug_bigsurfxe_display_pipe_crc,
    &sysctl__debug_bigsurfxe_fec_warm, &sysctl__debug_bigsurfxe_fec_warm_ms,
};
}  // namespace

void displayStart(BigSurfXe *service) {
    if (!gState.lock) gState.lock = IOLockAlloc();
    if (!gState.lock) return;
    IOLockLock(gState.lock);
    gState.service = service;
    gState.stopping = false;
    // #107: bigsurf-ext-max-khz caps the modes slots 1..3 offer (the first lighting of an external sink at a low
    // mode); read before the bridge starts at the first bind
    uint32_t extMax = 0;
    bsxe_kms_set_ext_max_khz(PE_parse_boot_argn("bigsurf-ext-max-khz", &extMax, sizeof extMax) ? extMax : 0);
    // #126 X3: bigsurf-ext-dsc=1 forces DSC on slots 1..3 as Linux's debugfs i915_dsc_fec_support/i915_dsc_bpc do
    // (absent or 0: Linux's own decision)
    uint32_t extDsc = 0;
    bsxe_kms_set_ext_dsc(PE_parse_boot_argn("bigsurf-ext-dsc", &extDsc, sizeof extDsc) ? extDsc : 0);
    // #127 X4: bigsurf-ext-joiner=1 offers modes on joined pipes on slots 1..3 while their pipes are free (absent or 0:
    // the bridge as before)
    uint32_t extJoiner = 0;
    bsxe_kms_set_ext_joiner(PE_parse_boot_argn("bigsurf-ext-joiner", &extJoiner, sizeof extJoiner) ? extJoiner : 0);
    // #946: bigsurf-xe-cursor-legacy=0 moves the cursor with a blocking atomic commit (absent or non-zero: Linux's
    // intel_legacy_cursor_update for motion of an unchanged image)
    uint32_t cursorLegacy = 1;
    bsxe_kms_set_cursor_legacy(PE_parse_boot_argn("bigsurf-xe-cursor-legacy", &cursorLegacy, sizeof cursorLegacy) ?
                               cursorLegacy : 1);
    // #127 X4: bigsurf-fec-warm=1|2 holds the link off before a modeset that enables FEC from a live link, for
    // bigsurf-fec-warm-ms (default 1000); the sysctls debug.bigsurfxe_fec_warm{,_ms} change both later
    gFecWarm = 0;
    if (!PE_parse_boot_argn("bigsurf-fec-warm", &gFecWarm, sizeof gFecWarm) || gFecWarm > 2) gFecWarm = 0;
    gFecWarmMs = 1000;
    if (!PE_parse_boot_argn("bigsurf-fec-warm-ms", &gFecWarmMs, sizeof gFecWarmMs) || gFecWarmMs > 10000)
        gFecWarmMs = 1000;
    bsxe_kms_set_fec_warm(gFecWarm, gFecWarmMs);
    // #127: bigsurf-sync-retrain=0 keeps the in-sync check after an enable to its read (absent or 1: one retrain when
    // the link is ok and the sink is not in sync)
    uint32_t syncRetrain = 1;
    if (!PE_parse_boot_argn("bigsurf-sync-retrain", &syncRetrain, sizeof syncRetrain)) syncRetrain = 1;
    bsxe_kms_set_sync_retrain(syncRetrain);
    // #120 A1: bigsurf-xe-display-hz, the refresh slot 0's claim wants (absent: the highest at the panel's size)
    gState.claimHz = 0;
    if (!PE_parse_boot_argn("bigsurf-xe-display-hz", &gState.claimHz, sizeof gState.claimHz)) gState.claimHz = 0;
    bsxe_kms_set_claim_hz(gState.claimHz);
    // #121 B1: bigsurf-xe-display-lrr=0 keeps the panel's own lower-rate timings (absent: 60 Hz on the 120 Hz base)
    gState.lrr = 1;
    if (!PE_parse_boot_argn("bigsurf-xe-display-lrr", &gState.lrr, sizeof gState.lrr)) gState.lrr = 1;
    bsxe_kms_set_lrr(gState.lrr);
    // #838/#839: bigsurf-vrr (the heads' VRR offer) and bigsurf-xe-display-vrr (F2 on these slots, 1: the panel)
    gState.vrrOffer = gState.vrrF2 = 0;
    if (!PE_parse_boot_argn("bigsurf-vrr", &gState.vrrOffer, sizeof gState.vrrOffer)) gState.vrrOffer = 0;
    if (!PE_parse_boot_argn("bigsurf-xe-display-vrr", &gState.vrrF2, sizeof gState.vrrF2)) gState.vrrF2 = 0;
    bsxe_kms_set_vrr(gState.vrrOffer == 1, gState.vrrF2);
    bsxe_display_set_vrr_readout(gState.vrrOffer == 1 || gState.vrrF2 != 0);
    // #290: the guard is read at stage 2 (displayAfterProbe), not here. This runs when the service starts on
    // IOResources, about a second into the boot, before AppleEFIRuntime puts the NVRAM on /options: a read here
    // found nothing (run-20261113T175316Z B4: `nvram` read owned:dark, the report guard none, the panel taken over).
    gState.guard = false;
    copyName(gState.guardValue, sizeof gState.guardValue, "none");
    if (!gState.timer) gState.timer = thread_call_allocate(timerFired, nullptr);
    if (!gState.lutCall)
        __atomic_store_n(&gState.lutCall, thread_call_allocate_with_options(publishLut, nullptr,
                                                                            THREAD_CALL_PRIORITY_KERNEL,
                                                                            THREAD_CALL_OPTIONS_ONCE),
                         __ATOMIC_RELEASE);
    IOLockUnlock(gState.lock);
    for (struct sysctl_oid *o : gDisplayOids) sysctl_register_oid(o);
    gState.registered = true;
    publishReport(false);
}

void displayStop() {
    if (!gState.lock) return;
    IOLockLock(gState.lock);
    gState.stopping = true;
    gState.gdArmed = false;
    IOLockWakeup(gState.lock, &gState.gdHeld, false);
    IOLockUnlock(gState.lock);
    if (gState.registered) {
        for (struct sysctl_oid *o : gDisplayOids) sysctl_unregister_oid(o);
        gState.registered = false;
    }
    if (gState.timer) {
        thread_call_cancel(gState.timer);  // stopping is set: a running sample does not rearm
        while (__atomic_load_n(&gState.timerBusy, __ATOMIC_ACQUIRE)) IOSleep(10);
        thread_call_cancel(gState.timer);  // a sample that rearmed before it saw stopping
        thread_call_free(gState.timer);
        gState.timer = nullptr;
    }
    if (thread_call_t call = gState.lutCall) {   // #617: no new enter, no pending run, the running one done
        __atomic_store_n(&gState.lutCall, nullptr, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(&gState.lutEntering, __ATOMIC_SEQ_CST)) IOSleep(1);
        thread_call_cancel(call);
        while (__atomic_load_n(&gState.lutBusy, __ATOMIC_SEQ_CST)) IOSleep(1);
        thread_call_free(call);   // a run about to start sees lutCall cleared; free waits for it to return
    }
    gState.service = nullptr;
}

int32_t displayAfterProbe(int32_t rc) {
    if (rc != 0 || !gState.lock) return rc;
    IOLockLock(gState.lock);
    const bool fresh = gState.step == Step::Idle;
    IOLockUnlock(gState.lock);
    if (!fresh) return rc;  // one decision per boot
    // #290: stage 2 runs after the boot coordinator saw the framebuffer, which loads from the Auxiliary KC after
    // the root mount, so the NVRAM is on /options by now (the dark timer's write and clear_guard work then too).
    char guardValue[sizeof gState.guardValue];
    const bool guard = readGuard(guardValue, sizeof guardValue);
    IOLockLock(gState.lock);
    gState.guard = guard;
    copyName(gState.guardValue, sizeof gState.guardValue, guard ? guardValue : "none");
    IOLockUnlock(gState.lock);
    Decline d = runPrechecks();
    // #290: a guard leaves the inherited RAM scanout in place for one boot. It is consumed by that boot, so the
    // next one tries xe again; this boot's report keeps `guard <value>` and `decline guard`.
    if (d == Decline::Guard) {
        clearGuard();
        dlog(0, "display-guard-consumed", guardValue);
    }
    if (d == Decline::None) {
        const IOReturn claim = earlyTakeover("BigSurfDisplayClaim", nullptr);
        d = display::afterClaim(d, claim == kIOReturnSuccess);
        if (claim != kIOReturnSuccess) dlog(static_cast<int32_t>(claim), "display-claim-refused");
    }
    IOLockLock(gState.lock);
    gState.decline = d;
    gState.step = d == Decline::None ? Step::Admitted : Step::Declined;
    IOLockUnlock(gState.lock);
    bsxe_display_set_probe(d == Decline::None);
    char more[96];
    snprintf(more, sizeof more, "decline=%s t1=%s t2=%s t4=%s t5=%s", display::declineName(d), gState.t1, gState.t2,
             gState.t4, gState.t5);
    dlog(0, d == Decline::None ? "display-admitted" : "display-declined", more);
    publishReport(false);
    return rc;
}

int displayRefuseStage(int stage) {
    if (!gState.lock) return 0;
    IOLockLock(gState.lock);
    const int e = display::refuseStage(stage, gState.step);
    IOLockUnlock(gState.lock);
    if (e) dlog(-e, "display-refused", stage == display::kStageAbortRequest ? "request=99 reason=display-owned"
                                                                           : "request=6 reason=display-owned");
    return e;
}

bool displayOwns() {
    if (!gState.lock) return false;
    IOLockLock(gState.lock);
    const bool owned = display::owns(gState.step);
    IOLockUnlock(gState.lock);
    return owned;
}

void displayClaimBeforeReady() {
    if (!gState.lock) return;
    IOLockLock(gState.lock);
    const bool claim = display::claimsBeforeReady(gState.step, gState.userAccess, gState.claimTried);
    if (claim) gState.claimTried = true;
    IOLockUnlock(gState.lock);
    if (!claim) return;
    const int rc = bsxe_kms_claim_slot(0);
    bsxe_kms_claim_record c{};
    bsxe_kms_claim_result(&c);
    char more[140];  // dlog's line holds 160 with "what=display-claim "; the report has the check and commit codes
    snprintf(more, sizeof more, "when=before-ready slot=0 claim-count=%u claim-us=%llu claim-kind=%s port-clock=%u lanes=%u "
             "mode=%d wanted=%d cdclk=%u",
             c.count, static_cast<unsigned long long>(c.us), c.count ? (c.plan.modeset ? "modeset" : "fastset") : "none",
             c.plan.portClockKHz, c.plan.lanes, c.mode, c.wanted, c.plan.cdclkKHz);
    dlog(rc, "display-claim", more);
    publishReport(false);
}

int displayRefuseUapi(int v) {
    if (!gState.lock) return 0;
    IOLockLock(gState.lock);
    const int e = display::refuseUapi(v, gState.step);
    IOLockUnlock(gState.lock);
    if (e) dlog(-e, "display-refused", "request=uapi-close reason=display-owned");
    return e;
}

}  // namespace bsxe

// The nub's thread (BigSurfAccel's BigSurfDisplayBindGpu through the framebuffer), after bsxe_kms_bind returned.
extern "C" void bsxe_display_head_bind(uint32_t slot, int ret) {
    using bsxe::gState;
    if (slot != 0 || !gState.lock) return;
    IOLockLock(gState.lock);
    const bool bridge = bsxe::display::bridgeReady(gState.step);
    IOLockUnlock(gState.lock);
    bsxe_kms_claim_record c{};
    if (bridge) bsxe_kms_claim_result(&c);
    char more[120];
    snprintf(more, sizeof more, "slot=0 claim-count=%u claim-rc=%d claim-us=%llu claim-kind=%s port-clock=%u lanes=%u",
             c.count, c.ret, static_cast<unsigned long long>(c.us), c.count ? (c.plan.modeset ? "modeset" : "fastset")
             : "none", c.plan.portClockKHz, c.plan.lanes);
    bsxe::dlog(ret, "display-bind", more);
    bsxe::publishReport(false);
}

// #617: from Linux's LUT load (E-DISP-LUTLOADED, after the record's lock is dropped): queue publishLut. A pending
// call takes the newer record when it runs, so a burst of loads publishes once.
extern "C" void bsxe_display_lut_changed(void) {
    __atomic_add_fetch(&bsxe::gState.lutEntering, 1, __ATOMIC_SEQ_CST);
    if (thread_call_t call = __atomic_load_n(&bsxe::gState.lutCall, __ATOMIC_SEQ_CST)) thread_call_enter(call);
    __atomic_sub_fetch(&bsxe::gState.lutEntering, 1, __ATOMIC_SEQ_CST);
}

// #683: bsxe_sx_suspend pauses the dark sampler before the bridge and xe_pm_suspend, and its resume (and the
// failed suspend's undo) resumes it after the bridge. bsxe_display_sample takes the PPS lock, and intel_pps_lock
// powers DISPLAY_CORE on unconditionally, also after xe_pm_suspend uninitialised the display core and while
// IOPCIFamily takes the device to D3. Linux has no periodic sampler: nothing takes pps_lock between its suspend
// and resume. The cancel, wait, cancel is displayStop's: a sample that read paused false finishes first.
extern "C" void bsxe_display_sampler_pause(int on) {
    using bsxe::gState;
    if (!gState.lock) return;
    IOLockLock(gState.lock);
    gState.paused = on != 0;
    const bool rearm = !on && gState.timer && gState.step == bsxe::Step::Owned && !gState.stopping;
    IOLockUnlock(gState.lock);
    if (on && gState.timer) {
        thread_call_cancel(gState.timer);
        while (__atomic_load_n(&gState.timerBusy, __ATOMIC_ACQUIRE)) IOSleep(10);
        thread_call_cancel(gState.timer);
    }
    if (rearm) bsxe::armTimer();
}

extern "C" int bsxe_display_step(struct xe_device *, int step, int rc) {
    using bsxe::gState;
    if (!gState.lock) return rc;
    bool startTimer = false;
    IOLockLock(gState.lock);
    const bsxe::display::Step before = gState.step;
    switch (step) {
    case BSXE_DISPLAY_STEP_NOIRQ: gState.step = bsxe::display::Step::Noirq; break;
    case BSXE_DISPLAY_STEP_NOACCEL: gState.step = bsxe::display::Step::Noaccel; break;
    case BSXE_DISPLAY_STEP_INIT:
        gState.step = bsxe::display::Step::Init;
        if (gState.gdArmed && !gState.stopping) {  // gate GD: the report shows readout and adoption first
            gState.gdHeld = true;
            IOLockUnlock(gState.lock);
            bsxe::dlog(0, "display-gd", "held=1");
            bsxe::publishReport(false);
            IOLockLock(gState.lock);
            while (gState.gdArmed && !gState.stopping) IOLockSleep(gState.lock, &gState.gdHeld, THREAD_UNINT);
            gState.gdHeld = false;
        }
        break;
    case BSXE_DISPLAY_STEP_DONE:
        gState.initRc = rc;
        gState.step = rc ? bsxe::display::Step::Dead : bsxe::display::Step::Owned;
        startTimer = rc == 0 && gState.timer && !gState.stopping;
        break;
    case BSXE_DISPLAY_STEP_FINI:
        if (bsxe::display::owns(gState.step)) gState.step = bsxe::display::Step::Dead;
        break;
    case BSXE_DISPLAY_STEP_REGISTERED: gState.userAccess = true; break;
    default: break;
    }
    const bsxe::display::Step after = gState.step;
    const bool reclaim = bsxe::display::reclaims(before, after);
    IOLockUnlock(gState.lock);
    char more[64];
    snprintf(more, sizeof more, "step=%d rc=%d", step, rc);
    bsxe::dlog(rc, "display-step", more);
    bsxe::display::ReclaimOutcome outcome = bsxe::display::ReclaimOutcome::NotNeeded;
    if (reclaim) {
        uint32_t verdict = 0;
        const IOReturn r = bsxe::earlyTakeover("BigSurfDisplayReclaim", &verdict);
        outcome = bsxe::display::reclaimOutcome(before, after, r == kIOReturnSuccess, verdict);
        snprintf(more, sizeof more, "verdict=%u outcome=%s", verdict, bsxe::display::reclaimOutcomeName(outcome));
        bsxe::dlog(static_cast<int32_t>(r), "display-reclaim", more);
    }
    IOLockLock(gState.lock);
    const bsxe::display::DarkAction recovery = gState.dark.recover(outcome);
    IOLockUnlock(gState.lock);
    if (recovery == bsxe::display::DarkAction::GuardAndRestart) {
        char guard[32];
        snprintf(guard, sizeof guard, "owned:dead:%s", bsxe::display::reclaimOutcomeName(outcome));
        bsxe::guardAndRestart(guard, bsxe::display::reclaimOutcomeName(outcome));
        return rc;
    }
    if (startTimer) bsxe::armTimer();
    bsxe::publishReport(false);
    return rc;
}
