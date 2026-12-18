// BigSurfAMFI: the byte profile of AppleMobileFileIntegrity's getOutOfMyWay
// test and the encoder for the gate call that replaces it (#1073). Free of
// kernel dependencies so the host tests (tests/AMFITests.cpp) exercise the
// exact bytes, displacement arithmetic and reach check the kernel plugin uses,
// compiled as ordinary userspace code.
//
// The plugin replaces the 7-byte `testb $1, getOutOfMyWay(%rip)` inside
// _vnode_check_signature with `call thunk; test %eax,%eax`, leaving AMFI's own
// `je` to decide as before on the thunk's return value. See BigSurfAMFI.cpp for
// the patch site, the thunk and the gate.
#ifndef BIGSURF_AMFI_LOGIC_HPP
#define BIGSURF_AMFI_LOGIC_HPP

#include <stddef.h>
#include <stdint.h>

namespace bsamfi {

// The OS build the byte profile was read against. The AMFI binary lives on the
// sealed system volume, so the build fixes its bytes; a different build fails
// the profile and keeps the plugin in global mode (see the mode machine in
// stage 3) rather than patching code it has not verified.
static constexpr char kExpectedBuild[] = "25G241";

// Profiled bytes of the AppleMobileFileIntegrity x86_64 slice, build 25G241
// (KDK 25G241, Mach-O sha256 63930af94bfa40e2ea277c823d923a81083d80e95090f7b586af976defd6d02d;
// offsets are __TEXT offsets from the kext Mach-O header as `otool -arch x86_64
// -t` reports them, symbols from `nm -arch x86_64`). All four sites are inside
// __text, so they share the base the plugin derives from the patch site; the
// globals are reached by the site instruction's own RIP displacement at
// runtime, never by a static __DATA offset (which a kernel collection does not
// lay out contiguously with __text).

// The patch site: `testb $0x1, 0x2fbc7(%rip)` in _vnode_check_signature (static
// symbol __ZL22_vnode_check_signature…, +0x4c8), the test AMFI makes on
// getOutOfMyWay before granting the platform stamp. These 7 bytes become the
// gate call.
static constexpr size_t  kSiteOffset = 0xfa25;
static constexpr uint8_t kSiteBytes[] = {0xf6, 0x05, 0xc7, 0xfb, 0x02, 0x00, 0x01};
static constexpr size_t  kSiteLen = sizeof(kSiteBytes);  // 7; the gate encoding is the same length

// The RIP-relative displacement encoded in kSiteBytes[2..5], little-endian.
// Used to locate getOutOfMyWay at runtime: the global is at
// siteRuntimeAddr + kSiteLen + kSiteDisp (RIP is the end of the instruction).
static constexpr uint32_t kSiteDisp = 0x0002fbc7;

// Distance from the _vnode_check_signature entry (the solvable static symbol)
// to the patch site, so the plugin can find the site by symbol when a kernel
// collection places the kext's __text apart from its Mach-O header.
static constexpr size_t kSymbolToSite = 0x4c8;

// `movq %rbx, 0x410(%r14)`: the store that puts the vnode at LazyPath+0x410,
// the offset the thunk loads as the gate's argument. Profiled so a build whose
// LazyPath layout differs is caught before the thunk reads a wrong offset.
static constexpr size_t  kVnodeStoreOffset = 0xf5e3;
static constexpr uint8_t kVnodeStoreBytes[] = {0x49, 0x89, 0x9e, 0x10, 0x04, 0x00, 0x00};

// `movq %r14, %rdi` on the fatal-error path: r14 still holds the LazyPath past
// the site, confirming it is the register live across the patch point.
static constexpr size_t  kVnodeUseOffset = 0xfdb5;
static constexpr uint8_t kVnodeUseBytes[] = {0x4c, 0x89, 0xf7};

// `movw $0x101, 0x30939(%rip)` in _initializeAppleMobileFileIntegrity, setting
// both globals to 1 for the boot-arg. Profiled because its word store confirms
// the two bypass globals are the adjacent bytes getOutOfMyWay-1 and
// getOutOfMyWay that scoped mode clears and failsafe sets.
static constexpr size_t  kInitOffset = 0xecb0;
static constexpr uint8_t kInitBytes[] = {0x66, 0xc7, 0x05, 0x39, 0x09, 0x03, 0x00, 0x01, 0x01};

// Little-endian uint32 at a byte pointer.
inline uint32_t readLE32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// True when the `len` bytes at `offset` in a `size`-byte image equal `want`.
inline bool bytesAt(const uint8_t *image, size_t size, size_t offset, const uint8_t *want, size_t len) {
    if (offset > size || size - offset < len)
        return false;
    for (size_t i = 0; i < len; i++)
        if (image[offset + i] != want[i])
            return false;
    return true;
}

// Verify the four profiled sites against an AMFI __TEXT image whose byte 0 is
// the Mach-O header. Checked once before patching; a mismatch means the running
// build is not the profiled one and the plugin installs no patch. Matching the
// 7 site bytes exactly already pins the displacement, so kSiteDisp is used only
// to locate the global, not re-checked here.
inline bool profileMatches(const uint8_t *image, size_t size) {
    return bytesAt(image, size, kSiteOffset, kSiteBytes, kSiteLen) &&
           bytesAt(image, size, kVnodeStoreOffset, kVnodeStoreBytes, sizeof(kVnodeStoreBytes)) &&
           bytesAt(image, size, kVnodeUseOffset, kVnodeUseBytes, sizeof(kVnodeUseBytes)) &&
           bytesAt(image, size, kInitOffset, kInitBytes, sizeof(kInitBytes));
}

// Encode `call rel32; test %eax,%eax` (7 bytes) to replace kSiteBytes. The call
// targets the gate thunk; AMFI's own `je` then runs on the thunk's return in
// %eax. rel32 is measured from the end of the 5-byte call (siteAddr + 5).
// Returns false when the thunk is outside a near call's +-2 GiB reach, in which
// case the caller installs no patch and falls back to the global bypass.
inline bool encodeGate(uint64_t siteAddr, uint64_t thunkAddr, uint8_t out[7]) {
    int64_t rel = (int64_t)thunkAddr - (int64_t)(siteAddr + 5);
    if (rel < -0x80000000LL || rel > 0x7fffffffLL)
        return false;
    uint32_t r = (uint32_t)(int32_t)rel;
    out[0] = 0xe8;                 // call rel32
    out[1] = (uint8_t)r;
    out[2] = (uint8_t)(r >> 8);
    out[3] = (uint8_t)(r >> 16);
    out[4] = (uint8_t)(r >> 24);
    out[5] = 0x85;                 // test %eax,%eax
    out[6] = 0xc0;
    return true;
}

// ---- The gate's file predicate (plan stage 2) ----

// Accept files under exactly these directories. The trailing slash is required
// so a sibling such as BigSurfMTLDriver.bundle2/ does not match. The GPU bundle
// holds the Metal driver WindowServer loads (tools/stage-metal-plugin.py TARGET
// re-signs it root:wheel, go-w); the Bluetooth bin holds the helper daemons
// (tools/provision.py BT_BIN, installed root:wheel, go-w). No other installed
// path carries own code that needs the platform stamp.
static constexpr char kPrefixGPU[] = "/Library/GPUBundles/BigSurfMTLDriver.bundle/";
static constexpr char kPrefixBT[]  = "/Library/Application Support/BigSurf/Bluetooth/bin/";

// The firmlink spelling vn_getpath can return for a file on the writable data
// volume. Stripped before the prefix test so either spelling is accepted.
// macOS 25G241: a data-volume path appears as /System/Volumes/Data/<path>.
static constexpr char kDataPrefix[] = "/System/Volumes/Data";

// True when s begins with prefix. Reads no further than s's terminator, so a
// short s returns false at its NUL without reading out of bounds.
inline bool startsWith(const char *s, const char *prefix) {
    for (size_t i = 0; prefix[i]; i++)
        if (s[i] != prefix[i])
            return false;
    return true;
}

// The path with the data-volume firmlink prefix removed, if present and
// followed by '/', so /System/Volumes/Data/Library/... and /Library/... test
// the same. A name merely starting with the prefix (…/DataFoo) is left intact.
inline const char *stripData(const char *path) {
    const size_t len = sizeof(kDataPrefix) - 1;
    if (startsWith(path, kDataPrefix) && path[len] == '/')
        return path + len;
    return path;
}

// The gate accepts a regular file, owned by root, not writable by group or
// other, under one of the two prefixes. `mode` is the low permission bits,
// `type` is enum vtype (sys/vnode.h: VREG == 1). Everything else gets stock
// AMFI. This is the whole identity test: path plus ownership, not a cdhash
// list, because stage-metal-plugin.py re-signs the bundle without a reboot and
// already enforces root:wheel and go-w at its install path.
inline bool ownFile(const char *path, uint32_t uid, uint32_t mode, int type) {
    static constexpr int kVREG = 1;                      // sys/vnode.h enum vtype
    static constexpr uint32_t kWriteGroupOther = 0022;   // S_IWGRP | S_IWOTH
    if (!path || type != kVREG || uid != 0 || (mode & kWriteGroupOther))
        return false;
    const char *p = stripData(path);
    return startsWith(p, kPrefixGPU) || startsWith(p, kPrefixBT);
}

// Whether an accepted own file is under the GPU bundle (as opposed to the
// Bluetooth bin), for the two published accept counters. Meaningful only when
// ownFile is true.
inline bool underBundle(const char *path) {
    return startsWith(stripData(path), kPrefixGPU);
}

// ---- The mode machine (plan stage 3) ----

// The plugin's mode, published as State and read by the gate. The invariant
// (#1073): either Scoped is active and both AMFI globals are 0, or a global
// bypass is active (Global with the globals left as the boot-arg set them,
// FailsafeGlobal with the plugin setting them to 1). A failure always lands on
// today's behaviour, never on a machine whose own files cannot load.
enum class Mode : uint32_t { Waiting, Global, Scoped, FailsafeGlobal };

inline const char *modeName(Mode m) {
    switch (m) {
        case Mode::Waiting: return "waiting";
        case Mode::Global: return "global";
        case Mode::Scoped: return "scoped";
        case Mode::FailsafeGlobal: return "failsafe-global";
    }
    return "unknown";
}

// The gate's answer for AMFI's patched branch. Nonzero makes AMFI fall through
// to the platform-stamp path (exactly today's getOutOfMyWay result); zero sends
// it to its stock strict path. Global accepts every file (today's behaviour);
// Scoped accepts only own files. The gate is installed only in Global and
// Scoped; Waiting and FailsafeGlobal run with the site unpatched, so their
// answer here is never consulted and is defined as accept for completeness.
inline int gateAccept(Mode mode, bool isOwn) {
    switch (mode) {
        case Mode::Scoped: return isOwn ? 1 : 0;
        case Mode::Global: return 1;
        case Mode::Waiting:
        case Mode::FailsafeGlobal: return 1;
    }
    return 1;
}

// The mode from the facts the kernel establishes, matching the #1073 failure
// table row for row:
//   Lilu has not reported AMFI yet        -> Waiting (site unpatched)
//   reported, but the patch did not take  -> FailsafeGlobal (plugin sets both globals to 1)
//   patched, scope off or anchors < needed -> Global (gate accepts everything)
//   patched, scope on, anchors == needed   -> Scoped (gate scoped, globals 0)
// A missing or rejected anchor keeps anchorsAccepted below anchorsRequired, so
// the plugin stays in Global; it never advances to Scoped on partial evidence.
inline Mode decideMode(bool liluReported, bool patchInstalled, bool scopeEnabled,
                       int anchorsAccepted, int anchorsRequired) {
    if (!liluReported)
        return Mode::Waiting;
    if (!patchInstalled)
        return Mode::FailsafeGlobal;
    if (scopeEnabled && anchorsAccepted >= anchorsRequired)
        return Mode::Scoped;
    return Mode::Global;
}

}  // namespace bsamfi

#endif  // BIGSURF_AMFI_LOGIC_HPP
