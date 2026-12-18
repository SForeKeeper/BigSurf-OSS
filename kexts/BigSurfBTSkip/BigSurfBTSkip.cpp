// BigSurfBTSkip: stop macOS bluetoothd from probing the Studio Display's USB
// device while it hunts for a Bluetooth controller (#618).
//
// The 25G241 legacy USB transport (-btlfxboardid, which BlueToolFixup enables)
// opens every IOUSBHostDevice of class 0xE0/0xEF/0xFF, calls SetConfiguration
// for each configuration without restoring it, and only skips a short list of
// vendor:product pairs. The Studio Display XDR (05ac:1116, class 0xEF, three
// configurations) is probed every round, which tears down and rebuilds its
// audio/camera/HID functions and can wedge the display's USB firmware (#130).
//
// Smallest change (established in #618): patch /usr/sbin/bluetoothd's code
// pages as they are paged in, widening its existing "05ac:110a -> ignore" test
// to "any device of vendor 0x5ac -> ignore" at the two sites where it occurs.
// The bridge that carries this machine's Bluetooth is 8087:0037 and is
// untouched. See BTSkipLogic.hpp for the exact bytes and the reasoning.
//
// Mechanism: the one BlueToolFixup uses for the same binary on this machine.
// Lilu's UserPatcher (onProcLoad / BinaryModInfo) cannot be used: Lilu sets
// isUserDisabled on every kernel >= Big Sur (Lilu kern_start.cpp, getBootArguments),
// and its registerPatches then returns success without doing anything. So,
// like BlueToolFixup, this plugin routes _cs_validate_page from Lilu's
// patcher-load callback and replaces the bytes in each validated page whose
// vnode is /usr/sbin/bluetoothd. Lilu chains the two routes.
//
// The state is published as the dictionary "BigSurfBTSkip" on the IORegistry
// root (where BigSurfWatchdog and BigSurfSched publish theirs), so
// `ioreg -l -d1 -w0` shows whether the patch took without the kernel log.
//
// This is a separate kext (not folded into another BigSurf Lilu plugin) so it
// loads and fails on its own: it can be dropped from an ESP kit without
// touching BigSurfWatchdog/Power/Sched, and a refusal here never affects them.
#include <Headers/kern_api.hpp>
#include <Headers/kern_patcher.hpp>
#include <Headers/kern_util.hpp>
#include <Headers/plugin_start.hpp>
#include <Headers/kern_version.hpp>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <mach/memory_object_types.h>
#include <sys/kauth.h>
#include <sys/vnode.h>

#include "BTSkipLogic.hpp"

// libkern global: the running OS build string, e.g. "25G241". Empty until
// launchd writes kern.osversion, so it is read when bluetoothd's pages arrive.
extern "C" char osversion[];

namespace {

enum class State : uint32_t { Starting, Off, WaitingForPatcher, Routed, RouteFailed, RegisterFailed };

const char *stateName(uint32_t s) {
    switch (static_cast<State>(s)) {
        case State::Starting: return "starting";
        case State::Off: return "off";
        case State::WaitingForPatcher: return "waiting-for-lilu";
        case State::Routed: return "routed";
        case State::RouteFailed: return "route-failed";
        case State::RegisterFailed: return "register-failed";
    }
    return "unknown";
}

static_assert(PAGE_SIZE == bsbtskip::kPageSize, "cs_validate_page hands over 4 KiB pages");

// Written from the page-validation and exec paths, read by publish().
// A bluetoothd launch whose code pages are still resident from an earlier
// launch reuses those already patched pages without a new validation, so
// HitsSinceExec can be 0 for a relaunch; SitesPatched shows both sites took.
uint32_t gState = static_cast<uint32_t>(State::Starting);
bool gOff;
bool gExecListener;
uint64_t gExecs;            // bluetoothd execs seen (kauth fileop exec)
uint64_t gPages;            // bluetoothd pages that went through cs_validate_page
uint64_t gHits;             // site replacements, all launches
uint64_t gHitsAtExec;       // gHits at the last bluetoothd exec
uint64_t gWrongBuildPages;  // bluetoothd pages left alone by the build guard
uint32_t gSites;            // bsbtskip site bits ever patched

mach_vm_address_t orgCsValidatePage;
thread_call_t publishCall;
kauth_listener_t execListener;

template <typename T> T load(const T &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }

// Build the readout dictionary and set it on the registry root. Runs from a
// thread call, never from the page-validation path, which holds a VM object lock.
void publish(thread_call_param_t, thread_call_param_t) {
    auto root = IORegistryEntry::getRegistryRoot();
    auto dict = OSDictionary::withCapacity(12);
    if (!root || !dict)
        return;
    const uint64_t hits = load(gHits);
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
    setStr("State", stateName(load(gState)));
    dict->setObject("Off", load(gOff) ? kOSBooleanTrue : kOSBooleanFalse);
    dict->setObject("ExecListener", load(gExecListener) ? kOSBooleanTrue : kOSBooleanFalse);
    setStr("Path", bsbtskip::kBluetoothdPath);
    setStr("Build", osversion[0] ? osversion : "unset");
    setStr("ExpectedBuild", bsbtskip::kExpectedBuild);
    setNum("Execs", load(gExecs));
    setNum("Pages", load(gPages));
    setNum("Hits", hits);
    setNum("HitsSinceExec", hits - load(gHitsAtExec));
    setNum("SitesPatched", load(gSites));
    setNum("WrongBuildPages", load(gWrongBuildPages));
    root->setProperty("BigSurfBTSkip", dict);
    dict->release();
}

void schedulePublish() {
    if (publishCall)
        thread_call_enter(publishCall);
}

void patchedCsValidatePage(vnode_t vp, memory_object_t pager, memory_object_offset_t pageOffset,
                           const void *data, int *validated, int *tainted, int *nx) {
    FunctionCast(patchedCsValidatePage, orgCsValidatePage)(vp, pager, pageOffset, data, validated, tainted, nx);

    char path[PATH_MAX];
    int pathlen = PATH_MAX;
    if (vn_getpath(vp, path, &pathlen) != 0)
        return;
    const bsbtskip::PageAction action = bsbtskip::pageAction(path, osversion);
    if (action == bsbtskip::PageAction::Ignore)
        return;

    __atomic_add_fetch(&gPages, 1, __ATOMIC_RELAXED);
    if (action == bsbtskip::PageAction::WrongBuild) {
        __atomic_add_fetch(&gWrongBuildPages, 1, __ATOMIC_RELAXED);
    } else {
        // Written in place, after the original validated the page, as
        // BlueToolFixup and WhateverGreen do in their cs_validate_page routes.
        uint32_t sites = 0;
        const size_t hits = bsbtskip::patchPage(static_cast<uint8_t *>(const_cast<void *>(data)),
                                                PAGE_SIZE, &sites);
        if (hits) {
            __atomic_add_fetch(&gHits, hits, __ATOMIC_RELAXED);
            __atomic_or_fetch(&gSites, sites, __ATOMIC_RELAXED);
        }
    }
    schedulePublish();
}

int onExec(kauth_cred_t, void *, kauth_action_t action, uintptr_t, uintptr_t arg1, uintptr_t, uintptr_t) {
    if (action == KAUTH_FILEOP_EXEC && arg1 && bsbtskip::isBluetoothd(reinterpret_cast<const char *>(arg1))) {
        __atomic_add_fetch(&gExecs, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&gHitsAtExec, load(gHits), __ATOMIC_RELAXED);
        schedulePublish();
    }
    return KAUTH_RESULT_DEFER;
}

void onPatcherLoad(void *, KernelPatcher &patcher) {
    KernelPatcher::RouteRequest route("_cs_validate_page", patchedCsValidatePage, orgCsValidatePage);
    const bool routed = patcher.routeMultipleLong(KernelPatcher::KernelID, &route, 1);
    if (!routed)
        patcher.clearError();
    // The exec listener only feeds the readout; the patch does not depend on it.
    execListener = kauth_listen_scope(KAUTH_SCOPE_FILEOP, onExec, nullptr);
    __atomic_store_n(&gExecListener, execListener != nullptr, __ATOMIC_RELAXED);
    __atomic_store_n(&gState, static_cast<uint32_t>(routed ? State::Routed : State::RouteFailed), __ATOMIC_RELAXED);
    lilu_os_log("BigSurfBTSkip: %s\n", routed ? "routed _cs_validate_page" : "failed to route _cs_validate_page");
    schedulePublish();
}

void start() {
    publishCall = thread_call_allocate(publish, nullptr);
    gOff = checkKernelArgument("-bigsurf-btskip-off");
    if (gOff) {
        gState = static_cast<uint32_t>(State::Off);
        lilu_os_log("BigSurfBTSkip: off by -bigsurf-btskip-off\n");
    } else {
        // Set first: Lilu runs the callback later, from its common init thread.
        gState = static_cast<uint32_t>(State::WaitingForPatcher);
        if (lilu.onPatcherLoad(onPatcherLoad) != LiluAPI::Error::NoError) {
            gState = static_cast<uint32_t>(State::RegisterFailed);
            lilu_os_log("BigSurfBTSkip: onPatcherLoad failed\n");
        }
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
