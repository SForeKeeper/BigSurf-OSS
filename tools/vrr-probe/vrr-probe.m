/*
 * VRR plan item 2: what macOS decides about variable refresh per display
 * and per mode, read without a window, one line per reading.
 *
 * SkyLight signatures, read from 25G241:
 *   bool SLSIsDisplayModeVRR(CGDirectDisplayID, int mode)  0x7ff8093bf66b: CGSDisplayMode[mode] byte +0x69
 *   bool SLSIsDisplayModeProMotion(CGDirectDisplayID, int mode)  0x7ff8093bfa6d: IsDisplayModeVRR && StatusQuery(5)
 *   CGError SLSGetDisplayModeMinRefreshRate(CGDirectDisplayID, int mode, float *)  0x7ff8093bfa9a: +0x18, else 1001
 *   int SLSDisplayStatusQuery(CGDirectDisplayID, int selector)  0x7ff8093bc174
 * "mode" is SkyLight's mode number (index into its CGSDisplayMode list), the one SLSGetNumberOfDisplayModes counts
 * and SLSGetDisplayModeDescriptionOfLength (0xd4 bytes) describes.
 * Every private symbol is resolved with dlsym; a missing one prints "symbol missing".
 *
 * Output:
 *   display <id> builtin <0|1> modes <count> current <n> status5 <int>
 *   display <id> mode <n> <w>x<h>@<hz> scale <density> vrr <0|1> promotion <0|1> min <hz> max <hz>
 *       (max is the mode's nominal refresh; min is SLSGetDisplayModeMinRefreshRate, "none" when it fails)
 *   display <id> range ... (the display's framebuffer IOFBTimingRange, TimingRange.h), or "range none"
 *   fb <name> 0x<registry id> range ...      for every IOFramebuffer that publishes IOFBTimingRange
 *   pref <scope> <key> <value>               every com.apple.CoreDisplay key in each CFPreferences scope
 * usage: vrr-probe (as the console user: sudo launchctl asuser <uid> ./vrr-probe)
 * Exit 0 when it printed every display, 1 when CoreGraphics lists none.
 * build: tools/vrr-probe/build.sh (x86_64, macOS 26.0, ad-hoc signed)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include "TimingRange.h"

_Static_assert(offsetof(IODisplayTimingRangeV2, version) == kBsRangeVersion, "version");
_Static_assert(offsetof(IODisplayTimingRangeV2, minPixelClock) == kBsRangeMinPixelClock, "minPixelClock");
_Static_assert(offsetof(IODisplayTimingRangeV2, supportedSyncFlags) == kBsRangeSupportedSyncFlags, "syncFlags");
_Static_assert(offsetof(IODisplayTimingRangeV2, minFrameRate) == kBsRangeMinFrameRate, "minFrameRate");
_Static_assert(offsetof(IODisplayTimingRangeV2, maxLineRate) == kBsRangeMaxLineRate, "maxLineRate");
_Static_assert(offsetof(IODisplayTimingRangeV2, maxVerticalTotal) == kBsRangeMaxVerticalTotal, "maxVerticalTotal");
_Static_assert(offsetof(IODisplayTimingRangeV2, minVerticalActiveClocks) == kBsRangeMinVerticalActive, "vActive");
_Static_assert(offsetof(IODisplayTimingRangeV2, maxVerticalBlankingClocks) == kBsRangeMaxVerticalBlanking, "vBlank");
_Static_assert(offsetof(IODisplayTimingRangeV2, supportedDynamicRangeModes) == kBsRangeSupportedDynamicRangeModes,
               "dynamicRange");
_Static_assert(kIORangeSupportsVRR == kBsRangeSyncVRR, "kIORangeSupportsVRR");

static const char *const kSkyLight = "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight";
static void *sym(const char *name)
{
    void *h = dlopen(kSkyLight, RTLD_LAZY);
    return h ? dlsym(h, name) : NULL;
}

// SLSGetDisplayModeDescriptionOfLength's 0xd4-byte record (copied by length at 25G241 0x7ff8093bf2c4). Only the
// fields printed here; their offsets are the commonly used CGSDisplayModeDescription layout, not checked in the
// disassembly: mode number +0, width +8, height +0xc, refresh (uint16 Hz, truncated: 59.94 reads 59) +0xbe, density
// (float) +0xd0.
typedef struct {
    uint32_t modeNumber, flags, width, height, depth;
    uint8_t unknown[170];
    uint16_t freq;
    uint8_t more[16];
    float density;
} ModeDescription;
_Static_assert(sizeof(ModeDescription) == 0xd4, "ModeDescription");

typedef CGError (*CountFn)(CGDirectDisplayID, int *);
typedef CGError (*DescribeFn)(CGDirectDisplayID, int, ModeDescription *, int);
typedef bool (*ModeBoolFn)(CGDirectDisplayID, int);
typedef CGError (*MinRateFn)(CGDirectDisplayID, int, float *);
typedef int (*StatusFn)(CGDirectDisplayID, int);

static void printCF(const char *key, CFTypeRef value)
{
    if (!value) { printf("%s null\n", key); return; }
    CFStringRef text = CFCopyDescription(value);
    char buffer[4096] = "";
    if (text) {
        CFIndex used = 0;
        CFStringGetBytes(text, CFRangeMake(0, CFStringGetLength(text)), kCFStringEncodingUTF8, '?', false,
                         (UInt8 *)buffer, sizeof buffer - 1, &used);
        buffer[used] = 0;
        CFRelease(text);
    }
    for (char *p = buffer; *p; ++p) if (*p == ' ' && p[1] == ' ') memmove(p, p + 1, strlen(p));
    for (char *p = buffer; *p; ++p) if (*p == '\n' || *p == '\r') *p = ' ';
    printf("%s %s\n", key, buffer);
}

static void printRange(const char *prefix, CFTypeRef data)
{
    if (!data || CFGetTypeID(data) != CFDataGetTypeID()) { printf("%s range none\n", prefix); return; }
    BsTimingRange r;
    const size_t length = (size_t)CFDataGetLength(data);
    if (!bsDecodeTimingRange(CFDataGetBytePtr(data), length, &r)) {
        printf("%s range short %zu bytes\n", prefix, length);
        return;
    }
    printf("%s range bytes %zu version %u sync 0x%x vrr %d frame %u-%u line %u-%u pixel %llu-%llu total %ux%u "
           "vactive %u-%u vblank %u-%u dynamic 0x%x\n", prefix, length, r.version, r.supportedSyncFlags, r.vrr,
           r.minFrameRate, r.maxFrameRate, r.minLineRate, r.maxLineRate, (unsigned long long)r.minPixelClock,
           (unsigned long long)r.maxPixelClock, r.maxHorizontalTotal, r.maxVerticalTotal, r.minVerticalActive,
           r.maxVerticalActive, r.minVerticalBlanking, r.maxVerticalBlanking, r.supportedDynamicRangeModes);
}

static void display(CGDirectDisplayID d)
{
    char prefix[32];
    snprintf(prefix, sizeof prefix, "display 0x%x", d);
    CountFn count = (CountFn)sym("SLSGetNumberOfDisplayModes");
    CountFn current = (CountFn)sym("SLSGetCurrentDisplayMode");
    DescribeFn describe = (DescribeFn)sym("SLSGetDisplayModeDescriptionOfLength");
    ModeBoolFn vrr = (ModeBoolFn)sym("SLSIsDisplayModeVRR");
    ModeBoolFn promotion = (ModeBoolFn)sym("SLSIsDisplayModeProMotion");
    MinRateFn minRate = (MinRateFn)sym("SLSGetDisplayModeMinRefreshRate");
    StatusFn status = (StatusFn)sym("SLSDisplayStatusQuery");
    int n = -1, now = -1;
    if (count && count(d, &n) != kCGErrorSuccess) n = -1;
    if (current && current(d, &now) != kCGErrorSuccess) now = -1;
    printf("%s builtin %d modes %d current %d", prefix, CGDisplayIsBuiltin(d), n, now);
    if (status) printf(" status5 %d\n", status(d, 5)); else printf(" SLSDisplayStatusQuery symbol missing\n");
    static const char *const names[] = {"SLSGetNumberOfDisplayModes", "SLSGetDisplayModeDescriptionOfLength",
                                        "SLSIsDisplayModeVRR", "SLSIsDisplayModeProMotion",
                                        "SLSGetDisplayModeMinRefreshRate"};
    const void *fns[] = {(void *)count, (void *)describe, (void *)vrr, (void *)promotion, (void *)minRate};
    bool all = true;
    for (int i = 0; i < 5; ++i) if (!fns[i]) { printf("%s %s symbol missing\n", prefix, names[i]); all = false; }
    if (all) {
        for (int i = 0; i < n && i < 256; ++i) {
            ModeDescription m;
            memset(&m, 0, sizeof m);
            if (describe(d, i, &m, (int)sizeof m) != kCGErrorSuccess) { printf("%s mode %d none\n", prefix, i); continue; }
            float min = 0;
            const bool haveMin = minRate(d, i, &min) == kCGErrorSuccess;
            printf("%s mode %d %ux%u@%u scale %.1f vrr %d promotion %d min ", prefix, i, m.width, m.height,
                   m.freq, (double)m.density, vrr(d, i) ? 1 : 0, promotion(d, i) ? 1 : 0);
            if (haveMin) printf("%g", (double)min); else printf("none");
            printf(" max %u\n", m.freq);
        }
    }
    io_service_t fb = CGDisplayIOServicePort(d);
    CFTypeRef range = fb ? IORegistryEntryCreateCFProperty(fb, CFSTR(kIOFBTimingRangeKey), NULL, 0) : NULL;
    printRange(prefix, range);
    if (range) CFRelease(range);
}

static void framebuffers(void)
{
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it) != KERN_SUCCESS) return;
    for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
        CFTypeRef range = IORegistryEntryCreateCFProperty(s, CFSTR(kIOFBTimingRangeKey), NULL, 0);
        if (!range) continue;
        io_name_t name = "";
        uint64_t id = 0;
        IORegistryEntryGetName(s, name);
        IORegistryEntryGetRegistryEntryID(s, &id);
        char prefix[192];
        snprintf(prefix, sizeof prefix, "fb %s 0x%llx", name, (unsigned long long)id);
        printRange(prefix, range);
        CFRelease(range);
    }
    IOObjectRelease(it);
}

static void prefs(void)
{
    const CFStringRef app = CFSTR("com.apple.CoreDisplay");
    const struct { const char *name; CFStringRef user, host; } scopes[] = {
        {"any_user_current_host", kCFPreferencesAnyUser, kCFPreferencesCurrentHost},
        {"any_user_any_host", kCFPreferencesAnyUser, kCFPreferencesAnyHost},
        {"current_user_current_host", kCFPreferencesCurrentUser, kCFPreferencesCurrentHost},
        {"current_user_any_host", kCFPreferencesCurrentUser, kCFPreferencesAnyHost},
    };
    for (size_t s = 0; s < sizeof scopes / sizeof scopes[0]; ++s) {
        CFArrayRef keys = CFPreferencesCopyKeyList(app, scopes[s].user, scopes[s].host);
        const CFIndex n = keys ? CFArrayGetCount(keys) : 0;
        if (!n) printf("pref %s none\n", scopes[s].name);
        for (CFIndex i = 0; i < n && i < 256; ++i) {
            CFStringRef k = (CFStringRef)CFArrayGetValueAtIndex(keys, i);
            char key[160], line[256];
            if (!CFStringGetCString(k, key, sizeof key, kCFStringEncodingUTF8)) snprintf(key, sizeof key, "?");
            snprintf(line, sizeof line, "pref %s %s", scopes[s].name, key);
            CFPropertyListRef value = CFPreferencesCopyValue(k, app, scopes[s].user, scopes[s].host);
            printCF(line, value);
            if (value) CFRelease(value);
        }
        if (keys) CFRelease(keys);
    }
}

int main(void)
{
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    int rc = 0;
    if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess || !count) {
        printf("displays none\n");
        rc = 1;
    } else {
        printf("displays %u\n", count);
        for (uint32_t i = 0; i < count; ++i) display(ids[i]);
    }
    framebuffers();
    prefs();
    return rc;
}
