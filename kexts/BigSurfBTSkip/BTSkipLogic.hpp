// BigSurfBTSkip: pattern, page-patch and decision logic, free of kernel
// dependencies (#618).
//
// Kept in its own header so the host tests (tests/BTSkipTests.cpp) exercise the
// exact bytes, page patcher, path match, off switch and build guard the kernel
// plugin uses, compiled as ordinary userspace code.
#ifndef BIGSURF_BTSKIP_LOGIC_HPP
#define BIGSURF_BTSKIP_LOGIC_HPP

#include <stddef.h>
#include <stdint.h>

namespace bsbtskip {

// The 25G241 build string this patch was derived against.
// The binary lives on the sealed system volume, so the build fixes its bytes.
static constexpr char kExpectedBuild[] = "25G241";

// The executable whose pages are patched, as vn_getpath reports it (the same
// form BlueToolFixup compares for this binary).
static constexpr char kBluetoothdPath[] = "/usr/sbin/bluetoothd";

// bluetoothd's "05ac:110a -> ignore this device" test, x86_64:
//   81 F6 0A 11 00 00   xor esi, 0x110a      (esi = idProduct ^ 0x110a)
// preceded at both sites by   ... xor <vendorreg>, 0x5ac   and followed by
//   or <vendorreg>, esi ; jne <probe>        so the zero (ignore/next-device)
// branch is taken only when vendor==0x5ac AND product==0x110a.
static constexpr uint8_t kFind[] = {0x81, 0xF6, 0x0A, 0x11, 0x00, 0x00};
// Replacement:
//   31 F6               xor esi, esi         (esi = 0)
//   90 90 90 90         nop x4
// after it, "or <vendorreg>, esi ; jne" tests vendor^0x5ac alone, so any
// device of vendor 0x5ac takes the ignore/next-device branch. 8087:0037 (the
// BE201 bridge) is untouched.
static constexpr uint8_t kReplace[] = {0x31, 0xF6, 0x90, 0x90, 0x90, 0x90};
static constexpr size_t kPatchSize = sizeof(kFind);
static_assert(sizeof(kReplace) == sizeof(kFind), "find/replace must be equal length");

// Pages are patched as cs_validate_page hands them over, one 4 KiB page at a time.
static constexpr size_t kPageSize = 4096;

// The two sites in the 25G241 x86_64 __text: Found_USB_Dongle (0x1000e983a)
// and GetProductAndVendorID (0x1000ee195). The x86_64 slice starts at file
// offset 0x4000, so the file offsets are 0xed83a and 0xf2195 and the offsets
// inside their 4 KiB pages are 0x83a and 0x195. Neither crosses a page.
static constexpr size_t kExpectedHits = 2;
static constexpr uint32_t kSiteInPage[kExpectedHits] = {0x83a, 0x195};
// SitesPatched bits: bit i for site i, kSiteUnexpected for a match elsewhere.
static constexpr uint32_t kSiteUnexpected = 1u << kExpectedHits;
static constexpr uint32_t kAllSites = (1u << kExpectedHits) - 1;

// Count occurrences of kFind in [data, data+size).
inline size_t countMatches(const uint8_t *data, size_t size) {
    if (!data || size < kPatchSize)
        return 0;
    size_t hits = 0;
    for (size_t p = 0; p + kPatchSize <= size; ++p) {
        size_t j = 0;
        for (; j < kPatchSize; ++j)
            if (data[p + j] != kFind[j])
                break;
        if (j == kPatchSize)
            ++hits;
    }
    return hits;
}

// Replace every whole occurrence of kFind inside one page with kReplace, as
// BlueToolFixup's searchAndPatch does over the same page. Returns the number
// replaced and ORs the site bits of each into *sites.
inline size_t patchPage(uint8_t *page, size_t size, uint32_t *sites) {
    if (!page || size < kPatchSize)
        return 0;
    size_t hits = 0;
    for (size_t p = 0; p + kPatchSize <= size; ++p) {
        size_t j = 0;
        for (; j < kPatchSize; ++j)
            if (page[p + j] != kFind[j])
                break;
        if (j != kPatchSize)
            continue;
        for (j = 0; j < kPatchSize; ++j)
            page[p + j] = kReplace[j];
        ++hits;
        uint32_t bit = kSiteUnexpected;
        for (size_t s = 0; s < kExpectedHits; ++s)
            if ((p % kPageSize) == kSiteInPage[s])
                bit = 1u << s;
        if (sites)
            *sites |= bit;
        p += kPatchSize - 1;
    }
    return hits;
}

inline bool sameString(const char *a, const char *b) {
    if (!a || !b)
        return false;
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

inline bool buildMatches(const char *build) { return sameString(build, kExpectedBuild); }
inline bool isBluetoothd(const char *path) { return sameString(path, kBluetoothdPath); }

// What the cs_validate_page hook does with one validated page.
enum class PageAction { Ignore, WrongBuild, Patch };

// path: vn_getpath of the page's vnode. build: libkern osversion at that moment
// (empty until launchd sets kern.osversion, which happens before any daemon
// runs). The off switch never reaches here: with it the hook is not installed.
inline PageAction pageAction(const char *path, const char *build) {
    if (!isBluetoothd(path))
        return PageAction::Ignore;
    if (!buildMatches(build))
        return PageAction::WrongBuild;
    return PageAction::Patch;
}

}  // namespace bsbtskip

#endif  // BIGSURF_BTSKIP_LOGIC_HPP
