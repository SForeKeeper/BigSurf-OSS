// BigSurfAMFI: let third-party apps reach TCC prompts while own code keeps the
// platform stamp (#1073). A Lilu plugin that patches AppleMobileFileIntegrity.
//
// Today the machine boots with amfi_get_out_of_my_way, so AMFI stamps every
// binary CS_PLATFORM_BINARY; tccd then denies prompting for third-party apps
// (platformBinaryFromApple is set). Removing the boot-arg would un-stamp own
// code too: WindowServer could not load /Library/GPUBundles/BigSurfMTLDriver
// and the Bluetooth helper daemons would lose their entitlements.
//
// This plugin replaces, inside AMFI's _vnode_check_signature, the one test of
// the getOutOfMyWay global (`testb $1, getOutOfMyWay(%rip)`, 25G241 +0xfa25)
// with a call into a gate, leaving AMFI's own `je`, csr_check and the
// platform-stamp branch untouched. A file the gate accepts gets exactly today's
// result; every other file gets stock AMFI and so can reach a TCC prompt. See
// AMFILogic.hpp for the byte profile, the call encoding, the own-file predicate
// and the mode machine, all exercised by tests/AMFITests.cpp.
//
// Modes and the invariant: the gate starts in global mode (accepts everything,
// today's behaviour) and switches to scoped mode (accepts own files only) only
// after its own predicate has accepted three installed anchor files; entering
// scoped mode it clears AMFI's two bypass globals so the kext's other readers
// also behave stock. Either the scoped gate is active with both globals 0, or a
// global bypass is active. Any failure to install the patch lands on
// failsafe-global: the plugin sets both globals to 1 itself, which is today's
// behaviour, never a machine whose own files cannot load.
//
// State is published as the dictionary "BigSurfAMFI" on the IORegistry root
// (where BigSurfBTSkip/Watchdog/Sched publish theirs), so `ioreg -l -w0` shows
// the mode and counters without the kernel log.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_mach.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/kern_version.hpp>
#include <Headers/plugin_start.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <sys/param.h>
#include <sys/vnode.h>
#include <string.h>

#include "AMFILogic.hpp"

using bsamfi::Mode;

// libkern global: the running OS build string, e.g. "25G241". Empty until
// launchd writes kern.osversion; published for comparison with ExpectedBuild.
extern "C" char osversion[];

namespace {

// _vnode_check_signature, the file-local static whose +0x4c8 is the patch site.
// Resolvable in the BootKC symbol table (MachInfo::solveSymbol filters only
// N_STAB), so the site is found even when a collection lays __text apart from
// the kext Mach-O header. 25G241 x86_64.
static constexpr const char *kVnodeCheckSymbol =
    "__ZL22_vnode_check_signatureP5vnodeP5labeliP7cs_blobPjS5_ijPPcPm";

// The three installed files the plugin probes with its own predicate before
// switching to scoped mode: the Metal driver WindowServer loads, and the two
// core Bluetooth helper daemons. All three are root:wheel, go-w regular files
// under the two accepted prefixes. The GPU driver is required by the invariant;
// probing the Bluetooth bin as well confirms the helper prefix is installed
// before third-party binaries lose the stamp. A missing or rejected anchor
// keeps the plugin in global mode (today's behaviour).
static const char *const kAnchors[] = {
    "/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver",
    "/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-btusb",
    "/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-flex-connect",
};
static constexpr int kAnchorCount = sizeof(kAnchors) / sizeof(kAnchors[0]);

// How long after the patch to keep retrying the anchor probe, for files that
// appear just after boot. After this the plugin stays in global mode.
static constexpr uint64_t kAnchorWindowNs = 30ULL * 1000 * 1000 * 1000;

static const char *kAMFIPaths[] = {
    "/System/Library/Extensions/AppleMobileFileIntegrity.kext/Contents/MacOS/AppleMobileFileIntegrity",
};
// sys[Loaded] = true: AMFI is already in the boot collection by the time Lilu's
// patcher loads, so the handler must fire for an already-loaded kext.
static KernelPatcher::KextInfo kextAMFI {
    "com.apple.driver.AppleMobileFileIntegrity", kAMFIPaths, 1, {true}, {},
    KernelPatcher::KextInfo::Unloaded,
};

// Facts gathered once, at boot, and the published counters. Transitions are
// driven by the kext-load callback and the anchor thread call; the gate only
// reads gModeRaw. Counters are relaxed atomics, published on demand.
bool gOff;                       // -bigsurf-amfi-off: plugin does nothing
bool gScopeEnabled = true;       // bigsurf-amfi-scope != 0 (default on)
bool gLiluReported;              // Lilu reported AMFI loaded
bool gPatchInstalled;            // the 7-byte site patch was written
bool gFailsafe;                  // the plugin set the globals to 1 itself
bool gGlobalsKnown;              // the two globals' addresses are located
uint64_t gGlobGetOut;            // runtime address of getOutOfMyWay (0x3f5f3)
uint64_t gGlobOther;             // runtime address of its neighbour (0x3f5f2)
uint64_t gSiteAddr;              // runtime address of the patch site
uint32_t gModeRaw = static_cast<uint32_t>(Mode::Waiting);
uint32_t gGlobalsNow = 0xffffffff;  // bit0 getOut, bit1 other; 0xffffffff unknown
uint64_t gHookUptimeMs;          // uptime at the patch, ms
const char *gReason;             // why global/failsafe, when not the plain case

int gAnchorsAccepted;
int gAnchorAttempts;
uint64_t gProbeStart;            // uptime when the anchor probe was armed

uint64_t gGateCalls;             // gate entries, all modes
uint64_t gRejects;               // scoped-mode rejections
uint64_t gAllowedBundle;         // scoped-mode accepts under the GPU bundle
uint64_t gAllowedHelpers;        // scoped-mode accepts under the Bluetooth bin

thread_call_t publishCall;
thread_call_t anchorCall;

template <typename T> T load(const T &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }

// ---- The gate, reached by AMFI's patched call ----

// The real gate. Reached by the thunk with the vnode in %rdi. Runs once per
// code-signature validation (ubc_cs_blob_add / revalidate), off the frame path;
// in scoped mode it does one vn_getpath, one vnode_getattr and two atomics, no
// lock and no logging. Returns nonzero to let AMFI fall through to the
// platform-stamp path (today's getOutOfMyWay result), zero to send it to its
// stock strict path. vn_getpath and vnode_getattr may block on the filesystem;
// this path is already blockable (a blob add, not interrupt context).
extern "C" int BigSurfAMFI_gate(vnode_t vp) {
    __atomic_add_fetch(&gGateCalls, 1, __ATOMIC_RELAXED);
    const Mode mode = static_cast<Mode>(__atomic_load_n(&gModeRaw, __ATOMIC_ACQUIRE));
    if (mode != Mode::Scoped)
        return bsamfi::gateAccept(mode, false);  // global bypass: accept everything

    if (!vp)
        return 0;
    char path[PATH_MAX];
    int len = PATH_MAX;
    if (vn_getpath(vp, path, &len) != 0)
        return 0;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_uid);
    VATTR_WANTED(&va, va_mode);
    if (vnode_getattr(vp, &va, vfs_context_current()) != 0 ||
        !VATTR_IS_SUPPORTED(&va, va_uid) || !VATTR_IS_SUPPORTED(&va, va_mode))
        return 0;
    if (!bsamfi::ownFile(path, va.va_uid, va.va_mode, static_cast<int>(vnode_vtype(vp)))) {
        __atomic_add_fetch(&gRejects, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (bsamfi::underBundle(path))
        __atomic_add_fetch(&gAllowedBundle, 1, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&gAllowedHelpers, 1, __ATOMIC_RELAXED);
    return 1;
}

// The trampoline AMFI's patched `call` lands on. At the site, r14 holds the
// LazyPath whose vnode is at +0x410 (the profiled +0xf5e3 store), and the
// caller-saved registers are dead on both successors (25G241 #1073 analysis),
// so loading %rdi here and tail-calling the gate is safe; the gate's return in
// %eax feeds AMFI's own `je`. Naked: the frame and r14 are exactly as AMFI
// left them, and the gate's `ret` returns past the call to the `test` the patch
// wrote.
__attribute__((naked, used)) void gateThunk() {
    __asm__ volatile(
        "movq 0x410(%%r14), %%rdi\n\t"
        "jmp _BigSurfAMFI_gate\n\t"
        ::: "memory");
}

// ---- Publishing ----

void publish(thread_call_param_t, thread_call_param_t) {
    auto root = IORegistryEntry::getRegistryRoot();
    auto dict = OSDictionary::withCapacity(18);
    if (!root || !dict)
        return;
    auto setNum = [dict](const char *key, uint64_t v) {
        if (auto n = OSNumber::withNumber(v, 64)) {
            dict->setObject(key, n);
            n->release();
        }
    };
    auto setStr = [dict](const char *key, const char *v) {
        if (auto s = OSString::withCString(v)) {
            dict->setObject(key, s);
            s->release();
        }
    };
    setStr("State", gOff ? "off" : bsamfi::modeName(static_cast<Mode>(load(gModeRaw))));
    setStr("Build", osversion[0] ? osversion : "unset");
    setStr("ExpectedBuild", bsamfi::kExpectedBuild);
    dict->setObject("Failsafe", load(gFailsafe) ? kOSBooleanTrue : kOSBooleanFalse);
    dict->setObject("SitePatched", load(gPatchInstalled) ? kOSBooleanTrue : kOSBooleanFalse);
    dict->setObject("ScopeArg", gScopeEnabled ? kOSBooleanTrue : kOSBooleanFalse);
    if (gReason)
        setStr("Reason", gReason);
    setNum("Anchors", static_cast<uint64_t>(load(gAnchorsAccepted)));
    setNum("AnchorAttempts", static_cast<uint64_t>(load(gAnchorAttempts)));
    const uint32_t globals = load(gGlobalsNow);
    if (globals == 0xffffffff)
        setStr("GlobalsNow", "unknown");
    else
        setNum("GlobalsNow", globals);
    setNum("AllowedBundle", load(gAllowedBundle));
    setNum("AllowedHelpers", load(gAllowedHelpers));
    setNum("GateCalls", load(gGateCalls));
    setNum("Rejects", load(gRejects));
    setNum("HookUptimeMs", load(gHookUptimeMs));
    if (gSiteAddr)
        setNum("Site", gSiteAddr);
    root->setProperty("BigSurfAMFI", dict);
    dict->release();
}

void schedulePublish() {
    if (publishCall)
        thread_call_enter(publishCall);
}

// ---- Patch installation and the mode transitions ----

// The four profiled sites match at textBase (byte 0 = the AMFI Mach-O header).
bool profileOK(uint64_t textBase, size_t size) {
    return textBase != 0 && bsamfi::profileMatches(reinterpret_cast<const uint8_t *>(textBase), size);
}

// The runtime address of getOutOfMyWay from the testb still at siteAddr, or 0
// if the opcode there is not `testb $imm8, disp32(%rip)`. Read before patching,
// while the instruction is intact.
uint64_t locateGetOut(uint64_t siteAddr) {
    const uint8_t *p = reinterpret_cast<const uint8_t *>(siteAddr);
    if (p[0] != 0xf6 || p[1] != 0x05)
        return 0;
    return siteAddr + bsamfi::kSiteLen + bsamfi::readLE32(p + 2);
}

// Write n bytes into kernel text with the write-protect bit cleared, as Lilu's
// own patching does. Returns false if write protection could not be disabled.
bool writeText(uint64_t addr, const uint8_t *src, size_t n) {
    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS)
        return false;
    memcpy(reinterpret_cast<void *>(addr), src, n);
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
    return true;
}

// Set both bypass globals to val (0 to clear for scoped mode, 1 for failsafe).
bool setGlobals(uint8_t val) {
    if (!gGlobalsKnown)
        return false;
    if (MachInfo::setKernelWriting(true, KernelPatcher::kernelWriteLock) != KERN_SUCCESS)
        return false;
    *reinterpret_cast<volatile uint8_t *>(gGlobGetOut) = val;
    *reinterpret_cast<volatile uint8_t *>(gGlobOther) = val;
    MachInfo::setKernelWriting(false, KernelPatcher::kernelWriteLock);
    return true;
}

// The two globals' low bits: bit0 getOutOfMyWay, bit1 its neighbour.
uint32_t readGlobals() {
    if (!gGlobalsKnown)
        return 0xffffffff;
    const uint32_t a = *reinterpret_cast<volatile uint8_t *>(gGlobGetOut) & 1;
    const uint32_t b = *reinterpret_cast<volatile uint8_t *>(gGlobOther) & 1;
    return a | (b << 1);
}

// Recompute the published mode from the gathered facts (the tested decideMode)
// and store it for the gate. The scoped transition clears the globals first, so
// there is never a window where the gate is scoped while the globals still
// bypass; if they cannot be cleared the plugin stays global.
void republishMode() {
    Mode m = bsamfi::decideMode(gLiluReported, gPatchInstalled, gScopeEnabled,
                                load(gAnchorsAccepted), kAnchorCount);
    if (m == Mode::Scoped && readGlobals() != 0) {
        if (!setGlobals(0)) {
            m = Mode::Global;
            gReason = "could not clear bypass globals";
        }
    }
    gGlobalsNow = readGlobals();
    __atomic_store_n(&gModeRaw, static_cast<uint32_t>(m), __ATOMIC_RELEASE);
    schedulePublish();
}

// No patch: reproduce today's behaviour through the globals the unpatched AMFI
// still reads, then publish failsafe-global. Locate the globals from the live
// site if it is still the recognizable testb; otherwise the boot-arg token (if
// present) already holds them.
void enterFailsafe(uint64_t textBase, const char *reason) {
    if (!gGlobalsKnown && textBase) {
        const uint64_t getOut = locateGetOut(textBase + bsamfi::kSiteOffset);
        if (getOut) {
            gGlobGetOut = getOut;
            gGlobOther = getOut - 1;
            gGlobalsKnown = true;
        }
    }
    setGlobals(1);
    gFailsafe = true;
    gReason = reason;
    republishMode();  // !gPatchInstalled => failsafe-global
}

// The anchor probe: run the gate's own predicate on each anchor as vn_getpath
// spells it, so scoped mode engages only once own files actually pass the gate.
bool probeAnchor(const char *path) {
    vfs_context_t ctx = vfs_context_current();
    vnode_t vp = NULLVP;
    if (vnode_lookup(path, 0, &vp, ctx) != 0 || !vp)
        return false;
    bool accepted = false;
    char got[PATH_MAX];
    int len = PATH_MAX;
    if (vn_getpath(vp, got, &len) == 0) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_uid);
        VATTR_WANTED(&va, va_mode);
        if (vnode_getattr(vp, &va, ctx) == 0 &&
            VATTR_IS_SUPPORTED(&va, va_uid) && VATTR_IS_SUPPORTED(&va, va_mode))
            accepted = bsamfi::ownFile(got, va.va_uid, va.va_mode, static_cast<int>(vnode_vtype(vp)));
    }
    vnode_put(vp);
    return accepted;
}

void anchorProbe(thread_call_param_t, thread_call_param_t) {
    int accepted = 0;
    for (int i = 0; i < kAnchorCount; i++)
        if (probeAnchor(kAnchors[i]))
            accepted++;
    __atomic_store_n(&gAnchorsAccepted, accepted, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gAnchorAttempts, 1, __ATOMIC_RELAXED);
    republishMode();  // scoped when all accepted and scope on; global otherwise

    if (accepted >= kAnchorCount || !gScopeEnabled)
        return;  // done: scoped, or scope off and nothing to wait for
    uint64_t now = 0, elapsed = 0;
    clock_get_uptime(&now);
    absolutetime_to_nanoseconds(now - gProbeStart, &elapsed);
    if (elapsed < kAnchorWindowNs) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(1, 1000 * 1000 * 1000, &deadline);  // retry in 1 s
        thread_call_enter_delayed(anchorCall, deadline);
    }
}

// Lilu reports AMFI loaded: resolve and verify the site, patch it, and arm the
// anchor probe. Any failure routes to enterFailsafe.
void onAMFILoad(void *, KernelPatcher &patcher, size_t id, mach_vm_address_t slide, size_t size) {
    if (id != kextAMFI.loadIndex)
        return;
    gLiluReported = true;

    // The site, by the kmod base; cross-checked and, in a split collection,
    // replaced by the symbol-derived address whose profile matches.
    uint64_t textBase = slide;
    mach_vm_address_t sym = patcher.solveSymbol(id, kVnodeCheckSymbol);
    patcher.clearError();
    if (sym) {
        const uint64_t fromSym = sym + bsamfi::kSymbolToSite - bsamfi::kSiteOffset;
        if (!profileOK(textBase, size) && profileOK(fromSym, size))
            textBase = fromSym;
    }
    if (!profileOK(textBase, size)) {
        enterFailsafe(textBase, "site profile did not match");
        return;
    }

    const uint64_t siteAddr = textBase + bsamfi::kSiteOffset;
    const uint64_t getOut = locateGetOut(siteAddr);
    if (getOut) {
        gGlobGetOut = getOut;
        gGlobOther = getOut - 1;
        gGlobalsKnown = true;
    }

    uint8_t gate[7];
    if (!bsamfi::encodeGate(siteAddr, reinterpret_cast<uint64_t>(&gateThunk), gate)) {
        enterFailsafe(textBase, "gate thunk out of call range");
        return;
    }
    if (!writeText(siteAddr, gate, sizeof(gate))) {
        enterFailsafe(textBase, "site write failed");
        return;
    }

    gSiteAddr = siteAddr;
    gPatchInstalled = true;
    uint64_t now = 0;
    clock_get_uptime(&now);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(now, &ns);
    gHookUptimeMs = ns / (1000 * 1000);
    gProbeStart = now;
    lilu_os_log("BigSurfAMFI: patched _vnode_check_signature at 0x%llx\n", siteAddr);

    republishMode();  // global until the anchors are accepted
    if (anchorCall)
        thread_call_enter(anchorCall);
}

void start() {
    publishCall = thread_call_allocate(publish, nullptr);
    anchorCall = thread_call_allocate(anchorProbe, nullptr);

    gOff = checkKernelArgument("-bigsurf-amfi-off");
    int scope = 1;
    lilu_get_boot_args("bigsurf-amfi-scope", &scope, sizeof(scope));
    gScopeEnabled = scope != 0;

    if (gOff) {
        lilu_os_log("BigSurfAMFI: off by -bigsurf-amfi-off\n");
    } else if (lilu.onKextLoad(&kextAMFI, 1, onAMFILoad, nullptr) != LiluAPI::Error::NoError) {
        gReason = "onKextLoad registration failed";
        lilu_os_log("BigSurfAMFI: onKextLoad failed\n");
    }
    schedulePublish();
}

}  // namespace

PluginConfiguration ADDPR(config) {
    xStringify(PRODUCT_NAME),
    parseModuleVersion(xStringify(MODULE_VERSION)),
    LiluAPI::AllowNormal,
    nullptr, 0,
    nullptr, 0,
    nullptr, 0,
    KernelVersion::Tahoe,
    KernelVersion::Tahoe,
    start,
};
