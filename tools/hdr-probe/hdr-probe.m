/*
 * #128 X6 experiments 1-2: what macOS 26.7.1 (25G241) decides about HDR and EDR on this machine, read without a
 * window, one "key value" line per reading.
 *
 * The chain (25G241, read from the binaries):
 *   CoreDisplay CGXIsHDRSupported (0x7ff80541f7e0): an AMD machine without mux, or isSkylakeOrLater, which is
 *     std::string(sysctl machdep.cpu.leaf7_features).find("SGX") != npos (0x7ff8053f0b0b, a substring: "SGXLC"
 *     would match too); then one display device must report the capability. The server routine __CGXIsHDRSupported
 *     (0x7ff8053c81df) answers SkyLight's SLSIsHDRSupported (MIG 0x1513), so that call is CGXIsHDRSupported itself.
 *     CGXIsHDRSupported in a client process calls through gWSCallbacks, which only WindowServer fills: not called.
 *   Per display: SLSDisplaySupportsHDRMode -> CoreDisplay::Display::SupportsHDRMode (0x7ff805398b7e); the others
 *     below are the same server's state.
 * Every private symbol is resolved with dlsym; a missing one prints "symbol missing".
 *
 * #128 X6 kit revision (PLAN-edr.md section 5, readings 3-4): per display CoreDisplay's headroom as the client sees it
 *   (CoreDisplay_Display_GetCurrentHeadroom/GetPotentialHeadroom/GetReferenceHeadroom(display ID), 25G241
 *   0x7ff805348692/0x7ff805348b41/0x7ff805348b69: the realtime display info in SkyLight's shared memory, +8/+0xc/+0x10),
 *   each preset's PresetMaxHDRLuminance/PresetMaxSDRLuminance/PresetMinLuminance/PresetMaxUserAdjustmentLuminance,
 *   board-id, and com.apple.CoreDisplay's disableSDP and edrMaxAllowedHeadroom (CoreDisplay::GetBoolCFPreference's
 *   domain, 0x7ff8053505f0). Not callable from a client: CoreDisplay_Display_IsEDREnabled,
 *   _IsActivePresetReference and _RequestHeadroom take WindowServer's CoreDisplay::Display object (0x7ff8053871cf,
 *   0x7ff80539938e, 0x7ff80538c81c: RequestHeadroom(Display *, float) sets EDRDisplay::SetMinEDRScaleFactor(1/h)),
 *   and DSBrightnessExternalGetRanges (DSExternalDisplay) takes a DSBrightnessExternal handle; tools/xdr-bright get
 *   prints the same HID range (min, max).
 *
 * usage: hdr-probe          (as the console user: sudo launchctl asuser <uid> ./hdr-probe; plain ssh works for the
 *                           sysctl lines only)
 *        hdr-probe request-headroom <display-id hex> <value> <seconds>
 *                           EDR demand: a 32x32 borderless window in the display's top left corner whose layer asks
 *                           for extended dynamic range and shows linear extended Display P3 white at <value> (> 1.0),
 *                           as long as <seconds>; prints the headroom readings every second. No client call makes
 *                           EDR demand without a layer on screen (above), so this puts one there: it refuses to run
 *                           unless BigSurfAGDC is registered (the Surface), and needs an unlocked console session
 *                           (a window of a locked session is not composited).
 *        hdr-probe hdr-eligible
 *                           #582: AVPlayer.eligibleForHDRPlayback and its decoder and display inputs (hdrEligible).
 * Exit 0 when it printed every display, 1 when CoreGraphics lists none, 2 on usage errors or a refused run.
 * build: tools/hdr-probe/build.sh (x86_64, macOS 26.0, ad-hoc signed)
 */
#import <AppKit/AppKit.h>
#import <AVFoundation/AVFoundation.h>
#include <ColorSync/ColorSync.h>
#import <Metal/Metal.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

static void *sym(const char *lib, const char *name)
{
    void *h = dlopen(lib, RTLD_LAZY);
    return h ? dlsym(h, name) : NULL;
}
static const char *const kSkyLight = "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight";
static const char *const kCoreDisplay = "/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay";

static void printCF(const char *key, CFTypeRef value)
{
    if (!value) { printf("%s null\n", key); return; }
    CFStringRef text = CFCopyDescription(value);
    // At most 4 KiB of the description (CFStringGetCString would fail whole on a longer one).
    char buffer[4096] = "";
    if (text) {
        CFIndex used = 0;
        CFStringGetBytes(text, CFRangeMake(0, CFStringGetLength(text)), kCFStringEncodingUTF8, '?', false,
                         (UInt8 *)buffer, sizeof buffer - 1, &used);
        buffer[used] = 0;
    }
    for (char *p = buffer; *p; ++p) if (*p == ' ' && p[1] == ' ') memmove(p, p + 1, strlen(p));
    for (char *p = buffer; *p; ++p) if (*p == '\n' || *p == '\r') *p = ' ';
    printf("%s %s\n", key, buffer);
    if (text) CFRelease(text);
}

static void machine(void)
{
    char features[1024] = "";
    size_t size = sizeof features;
    if (sysctlbyname("machdep.cpu.leaf7_features", features, &size, NULL, 0) != 0) {
        printf("leaf7_features unreadable\n");
        return;
    }
    printf("leaf7_features %s\n", features);
    // CoreDisplay's test (a substring) and a whole-word test.
    int word = 0;
    char copy[1024];
    strlcpy(copy, features, sizeof copy);
    for (char *save = NULL, *t = strtok_r(copy, " ", &save); t; t = strtok_r(NULL, " ", &save)) word |= !strcmp(t, "SGX");
    printf("leaf7_sgx_substring %d\n", strstr(features, "SGX") != NULL);
    printf("leaf7_sgx_word %d\n", word);
    char brand[256] = "";
    size = sizeof brand;
    if (sysctlbyname("machdep.cpu.brand_string", brand, &size, NULL, 0) == 0) printf("cpu %s\n", brand);
}

typedef bool (*BoolVoid)(void);
typedef bool (*BoolDisplay)(CGDirectDisplayID);
typedef float (*FloatDisplay)(CGDirectDisplayID);
typedef int (*IntDisplay)(CGDirectDisplayID);
typedef CFTypeRef (*CopyDisplay)(CGDirectDisplayID);
typedef CFTypeRef (*CopyDisplayIndex)(CGDirectDisplayID, int);

static void boolVoid(const char *name)
{
    BoolVoid f = (BoolVoid)sym(kSkyLight, name);
    if (!f) printf("%s symbol missing\n", name);
    else printf("%s %d\n", name, f() ? 1 : 0);
}
static void boolDisplay(const char *prefix, const char *name, CGDirectDisplayID d)
{
    BoolDisplay f = (BoolDisplay)sym(kSkyLight, name);
    if (!f) printf("%s %s symbol missing\n", prefix, name);
    else printf("%s %s %d\n", prefix, name, f(d) ? 1 : 0);
}

static void colour(const char *prefix, CGDirectDisplayID d)
{
    CGColorSpaceRef space = CGDisplayCopyColorSpace(d);
    if (!space) { printf("%s colorspace null\n", prefix); return; }
    CFStringRef name = CGColorSpaceCopyName(space);
    char text[256] = "unnamed";
    if (name) { CFStringGetCString(name, text, sizeof text, kCFStringEncodingUTF8); CFRelease(name); }
    printf("%s colorspace %s model %d wide %d itur2100 %d\n", prefix, text, (int)CGColorSpaceGetModel(space),
           CGColorSpaceIsWideGamutRGB(space) ? 1 : 0, CGColorSpaceUsesITUR_2100TF(space) ? 1 : 0);
    CFDataRef icc = CGColorSpaceCopyICCData(space);
    if (icc) {
        ColorSyncProfileRef profile = ColorSyncProfileCreate(icc, NULL);
        CFStringRef description = profile ? ColorSyncProfileCopyDescriptionString(profile) : NULL;
        char desc[256] = "none";
        if (description) { CFStringGetCString(description, desc, sizeof desc, kCFStringEncodingUTF8); CFRelease(description); }
        printf("%s profile \"%s\" icc_bytes %ld\n", prefix, desc, (long)CFDataGetLength(icc));
        if (profile) CFRelease(profile);
        CFRelease(icc);
    }
    CGColorSpaceRelease(space);
    // ColorSync's device record for the display (its profile ID and the profile it names).
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(d);
    if (uuid) {
        CFDictionaryRef info = ColorSyncDeviceCopyDeviceInfo(kColorSyncDisplayDeviceClass, uuid);
        if (info) {
            CFTypeRef current = CFDictionaryGetValue(info, kColorSyncDeviceDefaultProfileID);
            char k[64]; snprintf(k, sizeof k, "%s colorsync_default_profile_id", prefix); printCF(k, current);
            CFTypeRef custom = CFDictionaryGetValue(info, kColorSyncCustomProfiles);
            snprintf(k, sizeof k, "%s colorsync_custom_profiles", prefix); printCF(k, custom);
            CFRelease(info);
        }
        CFRelease(uuid);
    }
}

// CoreDisplay's client-side headroom of a display (0 when the symbol is missing).
typedef float (*HeadroomFn)(uint32_t);
static void headroom(const char *prefix, CGDirectDisplayID d)
{
    static const char *const names[] = {"CoreDisplay_Display_GetCurrentHeadroom", "CoreDisplay_Display_GetPotentialHeadroom",
                                        "CoreDisplay_Display_GetReferenceHeadroom"};
    static const char *const keys[] = {"cd_headroom_current", "cd_headroom_potential", "cd_headroom_reference"};
    for (int i = 0; i < 3; ++i) {
        HeadroomFn f = (HeadroomFn)sym(kCoreDisplay, names[i]);
        if (f) printf("%s %s %.4f\n", prefix, keys[i], (double)f(d)); else printf("%s %s symbol missing\n", prefix, names[i]);
    }
}
static void presetLuminance(const char *prefix, int index, CFTypeRef p)
{
    if (!p || CFGetTypeID(p) != CFDictionaryGetTypeID()) return;
    static const char *const keys[] = {"PresetMaxHDRLuminance", "PresetMaxSDRLuminance", "PresetMinLuminance",
                                       "PresetMaxUserAdjustmentLuminance"};
    for (int i = 0; i < 4; ++i) {
        CFStringRef k = CFStringCreateWithCString(NULL, keys[i], kCFStringEncodingUTF8);
        char key[96]; snprintf(key, sizeof key, "%s preset %d %s", prefix, index, keys[i]);
        printCF(key, CFDictionaryGetValue((CFDictionaryRef)p, k));
        CFRelease(k);
    }
}

static void presets(const char *prefix, CGDirectDisplayID d)
{
    IntDisplay count = (IntDisplay)sym(kSkyLight, "SLSDisplayGetPresetCount");
    IntDisplay active = (IntDisplay)sym(kSkyLight, "SLSDisplayGetActivePresetIndex");
    CopyDisplayIndex copy = (CopyDisplayIndex)sym(kSkyLight, "SLSDisplayCopyPreset");
    CopyDisplay copyActive = (CopyDisplay)sym(kSkyLight, "SLSDisplayCopyActivePreset");
    if (!count) { printf("%s SLSDisplayGetPresetCount symbol missing\n", prefix); return; }
    const int n = count(d);
    printf("%s preset_count %d\n", prefix, n);
    if (active) printf("%s preset_active %d\n", prefix, active(d)); else printf("%s SLSDisplayGetActivePresetIndex symbol missing\n", prefix);
    char key[64];
    for (int i = 0; copy && i < n && i < 32; ++i) {
        CFTypeRef p = copy(d, i);
        snprintf(key, sizeof key, "%s preset %d", prefix, i);
        printCF(key, p);
        presetLuminance(prefix, i, p);
        if (p) CFRelease(p);
    }
    if (!copy) printf("%s SLSDisplayCopyPreset symbol missing\n", prefix);
    if (copyActive) {
        CFTypeRef p = copyActive(d);
        snprintf(key, sizeof key, "%s preset_active_record", prefix);
        printCF(key, p);
        if (p) CFRelease(p);
    } else {
        printf("%s SLSDisplayCopyActivePreset symbol missing\n", prefix);
    }
}

static void edr(const char *prefix, CGDirectDisplayID d)
{
    for (NSScreen *screen in [NSScreen screens]) {
        NSNumber *number = screen.deviceDescription[@"NSScreenNumber"];
        if (number.unsignedIntValue != d) continue;
        printf("%s edr_current %.4f edr_potential %.4f edr_reference %.4f\n", prefix,
               (double)screen.maximumExtendedDynamicRangeColorComponentValue,
               (double)screen.maximumPotentialExtendedDynamicRangeColorComponentValue,
               (double)screen.maximumReferenceExtendedDynamicRangeColorComponentValue);
        return;
    }
    printf("%s edr no NSScreen\n", prefix);
}

static void display(CGDirectDisplayID d)
{
    char prefix[32];
    snprintf(prefix, sizeof prefix, "display 0x%x", d);
    printf("%s vendor 0x%x product 0x%x serial 0x%x builtin %d main %d online %d\n", prefix, CGDisplayVendorNumber(d),
           CGDisplayModelNumber(d), CGDisplaySerialNumber(d), CGDisplayIsBuiltin(d), CGDisplayIsMain(d),
           CGDisplayIsOnline(d));
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(d);
    if (mode) {
        CFStringRef encoding = CGDisplayModeCopyPixelEncoding(mode);
        char text[64] = "none";
        if (encoding) { CFStringGetCString(encoding, text, sizeof text, kCFStringEncodingUTF8); CFRelease(encoding); }
        printf("%s mode io 0x%x %zux%zu pixels %zux%zu %.3f Hz ioflags 0x%x encoding %s\n", prefix,
               CGDisplayModeGetIODisplayModeID(mode), CGDisplayModeGetWidth(mode), CGDisplayModeGetHeight(mode),
               CGDisplayModeGetPixelWidth(mode), CGDisplayModeGetPixelHeight(mode), CGDisplayModeGetRefreshRate(mode),
               CGDisplayModeGetIOFlags(mode), text);
        CGDisplayModeRelease(mode);
    }
    // Every mode CoreGraphics lists, with its IO mode ID (an HDR10 twin shares the size and rate of its SDR mode).
    const void *keys[] = {kCGDisplayShowDuplicateLowResolutionModes};
    const void *values[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(d, options);
    CFRelease(options);
    for (CFIndex i = 0; modes && i < CFArrayGetCount(modes) && i < 64; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        CFStringRef encoding = CGDisplayModeCopyPixelEncoding(m);
        char text[64] = "none";
        if (encoding) { CFStringGetCString(encoding, text, sizeof text, kCFStringEncodingUTF8); CFRelease(encoding); }
        printf("%s list io 0x%x %zux%zu pixels %zux%zu %.3f Hz ioflags 0x%x encoding %s\n", prefix,
               CGDisplayModeGetIODisplayModeID(m), CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m),
               CGDisplayModeGetPixelWidth(m), CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m),
               CGDisplayModeGetIOFlags(m), text);
    }
    if (modes) CFRelease(modes);
    boolDisplay(prefix, "SLSDisplaySupportsHDRMode", d);
    boolDisplay(prefix, "SLSDisplayIsHDRModeEnabled", d);
    boolDisplay(prefix, "SLSDisplayGetPreferHDR10", d);
    FloatDisplay maxHdr = (FloatDisplay)sym(kSkyLight, "SLSGetDisplayMaximumHDRValue");
    if (maxHdr) printf("%s SLSGetDisplayMaximumHDRValue %.4f\n", prefix, (double)maxHdr(d));
    else printf("%s SLSGetDisplayMaximumHDRValue symbol missing\n", prefix);
    edr(prefix, d);
    headroom(prefix, d);
    colour(prefix, d);
    presets(prefix, d);
}

static void platform(void)
{
    io_registry_entry_t root = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/");
    CFTypeRef board = root ? IORegistryEntryCreateCFProperty(root, CFSTR("board-id"), NULL, 0) : NULL;
    if (board && CFGetTypeID(board) == CFDataGetTypeID()) {
        char text[64] = "";
        CFIndex n = CFDataGetLength(board) < 63 ? CFDataGetLength(board) : 63;
        memcpy(text, CFDataGetBytePtr(board), (size_t)n);
        printf("board_id %s\n", text);
    } else {
        printCF("board_id", board);
    }
    if (board) CFRelease(board);
    if (root) IOObjectRelease(root);
    static const char *const prefs[] = {"disableSDP", "edrMaxAllowedHeadroom"};
    for (int i = 0; i < 2; ++i) {
        CFStringRef k = CFStringCreateWithCString(NULL, prefs[i], kCFStringEncodingUTF8);
        char key[96];
        CFPropertyListRef any = CFPreferencesCopyValue(k, CFSTR("com.apple.CoreDisplay"), kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
        if (!any) any = CFPreferencesCopyValue(k, CFSTR("com.apple.CoreDisplay"), kCFPreferencesAnyUser, kCFPreferencesAnyHost);
        snprintf(key, sizeof key, "pref_any_user %s", prefs[i]); printCF(key, any);
        CFPropertyListRef user = CFPreferencesCopyAppValue(k, CFSTR("com.apple.CoreDisplay"));
        snprintf(key, sizeof key, "pref_user %s", prefs[i]); printCF(key, user);
        if (any) CFRelease(any);
        if (user) CFRelease(user);
        CFRelease(k);
    }
}

// request-headroom: see the header. Only on the Surface (BigSurfAGDC registered), never on another Mac.
static int requestHeadroom(CGDirectDisplayID d, double value, int seconds)
{
    io_service_t agdc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAGDC"));
    if (!agdc) { printf("request-headroom refused: BigSurfAGDC is not registered (not the Surface)\n"); return 2; }
    IOObjectRelease(agdc);
    NSScreen *target = nil;
    for (NSScreen *screen in [NSScreen screens])
        if ([screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue] == d) target = screen;
    if (!target) { printf("request-headroom refused: no NSScreen for display 0x%x\n", d); return 2; }
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    const NSRect frame = target.frame;
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(frame.origin.x, frame.origin.y + frame.size.height - 32, 32, 32)
                                                   styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    window.level = NSStatusWindowLevel;
    window.opaque = YES;
    NSView *view = window.contentView;
    view.wantsLayer = YES;
    // One 32x32 RGBA half-float image of linear extended Display P3 white at `value`.
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearDisplayP3);
    float *pixels = calloc(32 * 32 * 4, sizeof(float));
    for (int i = 0; i < 32 * 32; ++i) { pixels[4 * i] = pixels[4 * i + 1] = pixels[4 * i + 2] = (float)value; pixels[4 * i + 3] = 1; }
    CGContextRef ctx = CGBitmapContextCreate(pixels, 32, 32, 32, 32 * 16, space,
                                             kCGImageAlphaPremultipliedLast | kCGBitmapFloatComponents | kCGBitmapByteOrder32Little);
    CGImageRef image = ctx ? CGBitmapContextCreateImage(ctx) : NULL;
    if (!image) { printf("request-headroom: image creation failed\n"); return 1; }
    view.layer.contents = (__bridge id)image;
    view.layer.wantsExtendedDynamicRangeContent = YES;
    [window orderFrontRegardless];
    printf("request-headroom display 0x%x value %.3f seconds %d\n", d, value, seconds);
    char prefix[48]; snprintf(prefix, sizeof prefix, "display 0x%x", d);
    for (int s = 0; s <= seconds; ++s) {
        printf("t %d\n", s);
        edr(prefix, d);
        headroom(prefix, d);
        fflush(stdout);
        if (s < seconds) [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.0]];
    }
    [window orderOut:nil];
    CGImageRelease(image); CGContextRelease(ctx); CGColorSpaceRelease(space); free(pixels);
    return 0;
}

// hdr-eligible (#582): the inputs of AVPlayer.eligibleForHDRPlayback (25G241 MediaToolbox
// FPSupport_EligibleForHDRPlayback, 0x7ff8166679c4) as this process sees them. It makes a Metal device first, so the
// BigSurf Metal plugin registers libbsvdec_vt here as it does in QuickTime Player (bigsurf-metal-vtdec=1 or 3).
// Decoder half: VTCopyHEVCDecoderCapabilitiesDictionary (no SDK header; dlsym) must list profile 2 (Main 10) with
// VTIsHardwareAccelerated true in VTPerProfileSupport. Display half (FPSupport_GetVideoRangeForCoreDisplay,
// 0x7ff8161fa748): some active display with SLSDisplayGetPotentialHeadroom > 1.0 that is built in or has a wide-gamut
// colour space (hw.model in MediaToolbox's model table, which holds iMac20,1 and MacBookPro16,2). Prints one "key value" line per reading.
static int hdrEligible(void)
{
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    printf("metal_device %s\n", dev ? dev.name.UTF8String : "none");
    CFDictionaryRef (*caps_of)(void) = (CFDictionaryRef (*)(void))dlsym(RTLD_DEFAULT, "VTCopyHEVCDecoderCapabilitiesDictionary");
    CFDictionaryRef caps = caps_of ? caps_of() : NULL;
    if (!caps_of) printf("hevc_caps symbol missing\n");
    CFArrayRef profiles = caps ? CFDictionaryGetValue(caps, CFSTR("VTSupportedProfiles")) : NULL;
    printf("hevc_profiles");
    for (CFIndex i = 0; profiles && i < CFArrayGetCount(profiles); i++) {
        int p = 0; CFNumberGetValue(CFArrayGetValueAtIndex(profiles, i), kCFNumberIntType, &p); printf(" %d", p);
    }
    printf("\n");
    CFDictionaryRef per = caps ? CFDictionaryGetValue(caps, CFSTR("VTPerProfileSupport")) : NULL;
    CFDictionaryRef main10 = per ? CFDictionaryGetValue(per, CFSTR("2")) : NULL;
    CFBooleanRef hw = main10 ? CFDictionaryGetValue(main10, CFSTR("VTIsHardwareAccelerated")) : NULL;
    printf("hevc_main10_hardware %d\n", hw ? CFBooleanGetValue(hw) : -1);
    if (caps) CFRelease(caps);
    float (*potential)(CGDirectDisplayID) = (float (*)(CGDirectDisplayID))dlsym(RTLD_DEFAULT, "SLSDisplayGetPotentialHeadroom");
    CGDirectDisplayID ids[16];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(16, ids, &count) != kCGErrorSuccess) count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        CGColorSpaceRef cs = CGDisplayCopyColorSpace(ids[i]);
        const CGRect b = CGDisplayBounds(ids[i]);   // global points, top-left origin, as surface-gui windows reports frames
        printf("display 0x%x potential_headroom %.3f builtin %d wide_gamut %d main %d bounds %.0f %.0f %.0f %.0f\n", ids[i],
               potential ? potential(ids[i]) : -1.0f, (int)CGDisplayIsBuiltin(ids[i]), cs ? (int)CGColorSpaceIsWideGamutRGB(cs) : -1,
               (int)CGDisplayIsMain(ids[i]), b.origin.x, b.origin.y, b.size.width, b.size.height);
        if (cs) CGColorSpaceRelease(cs);
    }
    printf("avplayer_eligible_for_hdr %d\n", (int)AVPlayer.eligibleForHDRPlayback);
    return 0;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "hdr-eligible")) return hdrEligible();
        if (argc > 1) {
            if (argc != 5 || strcmp(argv[1], "request-headroom")) { printf("usage: hdr-probe [request-headroom <display-id hex> <value> <seconds>]\n"); return 2; }
            const double value = atof(argv[3]);
            const int seconds = atoi(argv[4]);
            if (value <= 1.0 || seconds < 1 || seconds > 600) { printf("request-headroom: value > 1.0, seconds 1..600\n"); return 2; }
            return requestHeadroom((CGDirectDisplayID)strtoul(argv[2], NULL, 16), value, seconds);
        }
        machine();
        platform();
        boolVoid("SLSIsHDRSupported");
        boolVoid("SLSIsHDREnabled");
        CGDirectDisplayID ids[16];
        uint32_t count = 0;
        if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess || !count) {
            printf("displays none\n");
            return 1;
        }
        printf("displays %u\n", count);
        for (uint32_t i = 0; i < count; ++i) display(ids[i]);
    }
    return 0;
}
