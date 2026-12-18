// SPDX-License-Identifier: MIT
// Embedded firmware served to the shim (PLAN.md D10, §5.4 E-SHIM-FW callee; PLAN-ADDENDA A1, A12;
// glue-plan §5; build-plan §5).
//
// The build generates bsxe_fwblob.S (X4): in __DATA,__const, the global `_bsxe_fw_embedded`, a table of
// {name, data, size, sha256[32]} entries terminated by an entry whose name is null, followed by the
// .incbin of firmware/firmware.lock's blobs (one: xe/lnl_guc_70.bin, 348992 bytes). The forked
// nmx_xnu_firmware_load (nmx_platform.cpp after E-SHIM-FW) calls bsxe_fw_lookup and copies the bytes into
// IOMalloc; this file never allocates, never opens a vnode and never calls OSKextRequestResource.
//
// Hashing: every entry is checked against its recorded SHA-256 once (firmwareArmCheck at arm/stage 1, or
// lazily on its first lookup); an entry that does not match is never served.
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <sys/errno.h>

#include "bsxe_hooks.h"
#include "bsxe_platform.hpp"
#include "FirmwareTable.hpp"
#include "Sha256.hpp"

// Layout contract with the generated assembly (A12: entries {name, data, size, sha256[32]}).
static_assert(sizeof(bsxe::FirmwareEntry) == 56, "FirmwareEntry is four quads + 32 bytes in bsxe_fwblob.S");
static_assert(__builtin_offsetof(bsxe::FirmwareEntry, name) == 0, "name at 0");
static_assert(__builtin_offsetof(bsxe::FirmwareEntry, data) == 8, "data at 8");
static_assert(__builtin_offsetof(bsxe::FirmwareEntry, size) == 16, "size at 16");
static_assert(__builtin_offsetof(bsxe::FirmwareEntry, sha256) == 24, "sha256 at 24");

extern "C" const bsxe::FirmwareEntry bsxe_fw_embedded[];

namespace bsxe {
namespace {

constexpr unsigned kMaxEntries = 8;
// Per-entry verification state: 0 unchecked, 1 good, 2 bad. Set once; races recompute the same answer.
volatile SInt32 gVerified[kMaxEntries];

size_t tableCount() {
    size_t n = 0;
    while (n < kMaxEntries && bsxe_fw_embedded[n].name != nullptr) ++n;
    return n;
}

bool entryGood(size_t i) {
    SInt32 v = OSAddAtomic(0, &gVerified[i]);
    if (v == 0) {
        v = firmwareVerify(bsxe_fw_embedded[i]) ? 1 : 2;
        OSCompareAndSwap(0, static_cast<UInt32>(v), reinterpret_cast<volatile UInt32 *>(&gVerified[i]));
    }
    return v == 1;
}

}  // namespace

bool firmwareArmCheck(unsigned *count) {
    size_t n = tableCount();
    bool all = n > 0;
    for (size_t i = 0; i < n; ++i) {
        bool good = entryGood(i);
        char pairs[192];
        Text t(pairs, sizeof pairs);
        t.put("fw="); t.put(bsxe_fw_embedded[i].name);
        t.put(" size="); t.putUnsigned(bsxe_fw_embedded[i].size);
        t.put(good ? " sha256=ok" : " sha256=mismatch");
        bsxe_log_v1("step", good ? 0 : -kEIO, pairs);
        all = all && good;
    }
    if (count) *count = static_cast<unsigned>(n);
    return all;
}

}  // namespace bsxe

extern "C" int bsxe_fw_lookup(const char *name, const void **data, size_t *size)
{
    using namespace bsxe;
    if (data) *data = nullptr;
    if (size) *size = 0;
    if (name == nullptr || data == nullptr || size == nullptr)
        return EINVAL;
    size_t n = tableCount();
    const FirmwareEntry *e = firmwareLookup(bsxe_fw_embedded, n, name);
    if (e == nullptr)
        return ENOENT;
    if (!entryGood(static_cast<size_t>(e - bsxe_fw_embedded)))
        return EIO;
    *data = e->data;
    *size = e->size;
    return 0;
}
