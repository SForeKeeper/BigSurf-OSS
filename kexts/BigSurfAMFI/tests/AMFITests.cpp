// Host tests for the BigSurfAMFI site profile and gate encoder (AMFILogic.hpp),
// #1073. Compiled and run on the host as ordinary userspace code. The profiled
// bytes are the committed constants read from the 25G241 AMFI x86_64 slice
// (AMFILogic.hpp names the binary, build and offsets); the tests do not read
// the KDK, so they run without it.
#include "../AMFILogic.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bsamfi;

// A synthetic AMFI __TEXT image: a buffer large enough to hold every profiled
// site, with each site's bytes placed at its offset the way the running kext
// lays them out, and 0 elsewhere.
static std::vector<uint8_t> profileImage() {
    std::vector<uint8_t> image(0x10000, 0);
    std::memcpy(image.data() + kSiteOffset, kSiteBytes, sizeof(kSiteBytes));
    std::memcpy(image.data() + kVnodeStoreOffset, kVnodeStoreBytes, sizeof(kVnodeStoreBytes));
    std::memcpy(image.data() + kVnodeUseOffset, kVnodeUseBytes, sizeof(kVnodeUseBytes));
    std::memcpy(image.data() + kInitOffset, kInitBytes, sizeof(kInitBytes));
    return image;
}

// The profile accepts the 25G241 bytes and rejects any drift at a profiled
// site or a truncated image (the three negative cases of plan stage 1: a
// shifted displacement, another build, an unreachable site for bounds).
static void profile() {
    std::vector<uint8_t> image = profileImage();
    CHECK(profileMatches(image.data(), image.size()));

    // The site bytes encode kSiteDisp, the displacement used to locate the
    // global at runtime.
    CHECK(readLE32(kSiteBytes + 2) == kSiteDisp);

    // Shifted displacement: the testb opcode is intact but points elsewhere, as
    // a rebuilt binary would. The exact-byte match must reject it.
    std::vector<uint8_t> shifted = profileImage();
    shifted[kSiteOffset + 2] ^= 0x10;
    CHECK(!profileMatches(shifted.data(), shifted.size()));

    // Another build: a different instruction at the site.
    std::vector<uint8_t> other = profileImage();
    other[kSiteOffset] = 0x90;
    CHECK(!profileMatches(other.data(), other.size()));

    // A confirmation site that drifts (the init word store) also rejects.
    std::vector<uint8_t> init = profileImage();
    init[kInitOffset + sizeof(kInitBytes) - 1] = 0x00;
    CHECK(!profileMatches(init.data(), init.size()));

    // An image too small to hold a profiled site is rejected, not read past.
    CHECK(!profileMatches(image.data(), kInitOffset + 1));
    CHECK(!profileMatches(image.data(), 0));
}

// The encoder produces `call rel32; test %eax,%eax` with a correct forward and
// backward displacement, and refuses a target out of a near call's reach (the
// unreachable-target case of plan stage 1).
static void encode() {
    uint8_t out[7];

    // Forward: thunk 0x40 bytes after the site.
    uint64_t site = 0x1000;
    CHECK(encodeGate(site, site + 0x40, out));
    CHECK(out[0] == 0xe8 && out[5] == 0x85 && out[6] == 0xc0);
    CHECK((int32_t)readLE32(out + 1) == (int32_t)(0x40 - 5));

    // Backward: thunk before the site.
    CHECK(encodeGate(site, site - 0x20, out));
    CHECK((int32_t)readLE32(out + 1) == (int32_t)(-0x20 - 5));

    // Largest in-range forward (rel == INT32_MAX) and backward (rel == INT32_MIN)
    // displacements.
    CHECK(encodeGate(0, 0x7fffffffULL + 5, out));
    CHECK((int32_t)readLE32(out + 1) == 0x7fffffff);
    CHECK(encodeGate(0x80000000ULL, 5, out));
    CHECK((int32_t)readLE32(out + 1) == (int32_t)0x80000000);

    // Unreachable: one byte past +2 GiB and one past -2 GiB.
    CHECK(!encodeGate(0, 0x80000000ULL + 5, out));
    CHECK(!encodeGate(0x80000000ULL, 4, out));
}

// The file predicate: the accept and reject cases of plan stage 2. VREG is 1,
// a directory (VDIR) is 2; root is uid 0; 0755 is go-w clear, 0775 has the
// group-write bit, 0757 the other-write bit.
static void predicate() {
    const char *bundleFile = "/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver";
    const char *helper = "/Library/Application Support/BigSurf/Bluetooth/bin/bigsurf-switch2";

    // Accept: a bundle file and a helper, root-owned, go-w clear, regular.
    CHECK(ownFile(bundleFile, 0, 0755, 1));
    CHECK(ownFile(helper, 0, 0755, 1));
    CHECK(underBundle(bundleFile));
    CHECK(!underBundle(helper));

    // Accept: the data-volume firmlink spelling of a bundle file.
    CHECK(ownFile("/System/Volumes/Data/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver",
                  0, 0755, 1));
    CHECK(underBundle("/System/Volumes/Data/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver"));

    // Reject: the shader store spool beside the bundle, not under it.
    CHECK(!ownFile("/Library/GPUBundles/BigSurfShaderStore/state.json", 0, 0755, 1));
    // Reject: the atomic-rename staging directory, a different name.
    CHECK(!ownFile("/Library/GPUBundles/.BigSurfMTLDriver.1234.new/Contents/MacOS/BigSurfMTLDriver", 0, 0755, 1));
    // Reject: a sibling whose name only begins with the bundle name.
    CHECK(!ownFile("/Library/GPUBundles/BigSurfMTLDriver.bundle2/Contents/MacOS/x", 0, 0755, 1));
    // Reject: not root-owned.
    CHECK(!ownFile(bundleFile, 501, 0755, 1));
    // Reject: group-writable, then other-writable.
    CHECK(!ownFile(bundleFile, 0, 0775, 1));
    CHECK(!ownFile(bundleFile, 0, 0757, 1));
    // Reject: not a regular file (a directory).
    CHECK(!ownFile("/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS", 0, 0755, 2));
    // Reject: a path merely starting with the data prefix string, and a null path.
    CHECK(!ownFile("/System/Volumes/DataFoo/Library/GPUBundles/BigSurfMTLDriver.bundle/x", 0, 0755, 1));
    CHECK(!ownFile(nullptr, 0, 0755, 1));
    // Reject: outside both prefixes.
    CHECK(!ownFile("/usr/sbin/bluetoothd", 0, 0755, 1));
}

// The mode machine, one assertion per row of the #1073 failure table, plus the
// gate's answer in each mode.
static void modes() {
    const int required = 3;

    // Lilu has not reported AMFI: the site is unpatched, the plugin waits.
    CHECK(decideMode(false, false, true, required, required) == Mode::Waiting);

    // Reported but the patch did not take (site mismatch, failed write, or the
    // thunk out of range): failsafe, even if the anchors would have passed.
    CHECK(decideMode(true, false, true, required, required) == Mode::FailsafeGlobal);

    // Patched, scope boot-arg off: global by choice.
    CHECK(decideMode(true, true, false, required, required) == Mode::Global);

    // Patched, scope on, an anchor still missing or rejected: stays global.
    CHECK(decideMode(true, true, true, required - 1, required) == Mode::Global);
    CHECK(decideMode(true, true, true, 0, required) == Mode::Global);

    // Patched, scope on, all anchors accepted: scoped.
    CHECK(decideMode(true, true, true, required, required) == Mode::Scoped);

    // The gate's answer: global accepts all; scoped accepts own files only.
    CHECK(gateAccept(Mode::Global, false) == 1);
    CHECK(gateAccept(Mode::Global, true) == 1);
    CHECK(gateAccept(Mode::Scoped, true) == 1);
    CHECK(gateAccept(Mode::Scoped, false) == 0);
}

int main() {
    profile();
    encode();
    predicate();
    modes();
    std::printf("AMFITests: %u checks passed\n", checks);
    return 0;
}
