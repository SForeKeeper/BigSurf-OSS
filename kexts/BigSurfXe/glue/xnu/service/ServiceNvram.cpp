// SPDX-License-Identifier: MIT
// NVRAM guard `bigsurfxe-guard` in /options (glue-plan.md §2.5 with PLAN.md D20: set at the first begin of a
// stage >= 2, cleared when the handback completes; the StageMachine decides, this file only writes).
// Adapted from NullMoth's attach marker (refs/nullmoth-gpuport/gpu-port/xkpi/xnu/nmx_kext.cpp:140-183).
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>

#include "ServiceInternal.hpp"

namespace bsxe {
namespace {

// /options, retained; null when there is no NVRAM.
IORegistryEntry *options() { return IORegistryEntry::fromPath("/options", gIODTPlane); }

// Force-commits through the IORegistryEntry interface only. The MacKernelSDK IODTNVRAM vtable does not match
// 25G241 (IODTNVRAM::sync is SDK slot 0x11d, kernel DWARF slot 0x10b; PLAN-ADDENDA A28) and no KPI exports
// IODTNVRAM::sync, so the glue never calls an IODTNVRAM virtual. Setting the force-sync key to an OSString
// makes IODTNVRAM::setPropertyWithGUIDAndName call syncInternal(rateLimit = false) (xnu-12377.121.6
// IONVRAM.cpp:1971, 2006-2015). The plain SyncNow key is rate-limited to one commit per 15 min
// (MIN_SYNC_NOW_INTERVAL, IONVRAM.cpp:69, 1649), which could keep the stage-2 guard off flash (review C7).
// The key is not in the pinned SDK headers (xnu has it in the private IOKitKeysPrivate.h:73); the 25G241
// kernel contains the string (evidence/X6/nvram-forcesync-verification.txt). Still 2 guard writes per
// session (D20): this commit follows each of them.
constexpr const char kForceSyncNowKey[] = "IONVRAM-FORCESYNCNOW-PROPERTY";

bool syncAndRelease(IORegistryEntry *e) {
    bool ok = false;
    if (OSString *v = OSString::withCString(kForceSyncNowKey)) {
        ok = e->setProperty(kForceSyncNowKey, v);
        v->release();
    }
    e->release();
    return ok;
}

}  // namespace

bool nvramReadGuard(char *out, size_t cap) {
    if (!out || cap == 0) return false;
    out[0] = 0;
    IORegistryEntry *e = options();
    if (!e) return false;
    OSObject *v = e->copyProperty(kGuardKey);
    bool found = false;
    if (OSData *d = OSDynamicCast(OSData, v)) {
        size_t n = d->getLength() < cap - 1 ? d->getLength() : cap - 1;
        byteCopy(out, d->getBytesNoCopy(), n);
        out[n] = 0;
        found = true;
    } else if (OSString *s = OSDynamicCast(OSString, v)) {
        copyStr(out, cap, s->getCStringNoCopy());
        found = true;
    }
    if (v) v->release();
    e->release();
    if (found && !out[0]) copyStr(out, cap, "empty");  // a present guard is never treated as absent
    return found;
}

bool nvramWriteGuard(const char *value) {
    IORegistryEntry *e = options();
    if (!e) return false;
    OSData *d = OSData::withBytes(value, static_cast<unsigned int>(strLen(value, kGuardMax)));
    bool ok = d && e->setProperty(kGuardKey, d);
    if (d) d->release();
    bool committed = syncAndRelease(e);
    if (!committed) logV1(nullptr, 0, Event::Step, -kEIO, "what=nvram-force-sync-failed op=write", nullptr);
    return ok;
}

bool nvramClearGuard() {
    IORegistryEntry *e = options();
    if (!e) return false;
    e->removeProperty(kGuardKey);
    if (!syncAndRelease(e)) logV1(nullptr, 0, Event::Step, -kEIO, "what=nvram-force-sync-failed op=clear", nullptr);
    return true;
}

bool nvramPowerGuardFound() {
    IORegistryEntry *e = options();
    if (!e) return false;
    OSObject *v = e->copyProperty(kPowerGuardKey);
    const bool found = v != nullptr;
    if (v) v->release();
    e->release();
    return found;
}

bool nvramWritePowerGuard(const char *value) {
    IORegistryEntry *e = options();
    if (!e) return false;
    OSData *d = OSData::withBytes(value, static_cast<unsigned int>(strLen(value, kGuardMax)));
    bool ok = d && e->setProperty(kPowerGuardKey, d);
    if (d) d->release();
    if (!syncAndRelease(e)) logV1(nullptr, 0, Event::Step, -kEIO, "what=nvram-force-sync-failed op=power-write", nullptr);
    return ok;
}

bool nvramClearPowerGuard() {
    IORegistryEntry *e = options();
    if (!e) return false;
    e->removeProperty(kPowerGuardKey);
    if (!syncAndRelease(e)) logV1(nullptr, 0, Event::Step, -kEIO, "what=nvram-force-sync-failed op=power-clear", nullptr);
    return true;
}

}  // namespace bsxe
