/*
 * #103/#580: list and switch a display's modes through CoreGraphics, as the Displays settings do
 * (WindowServer -> IOFramebuffer::setDisplayMode -> BigSurfFramebuffer -> DisplayEarly). Run in the console
 * user's GUI session (sudo launchctl asuser <uid> ./setmode ...) on the Surface.
 *
 * usage: setmode [-d N] list
 *        setmode [-d N] set WIDTHxHEIGHT[@HZ] [session|permanent] [2x] [--depth 8|10]
 *        setmode [-d N] set-id IOMODEID [session|permanent]
 *        setmode displays
 * -d N (#107): the Nth active display (CGGetActiveDisplayList order) instead of the main display; it must come
 *       first. "-d ID" is not accepted: take the index from "setmode displays".
 * displays: one line per active display, "display <i> 0x<id> main <0|1> builtin <0|1> mirror-of 0x<id> origin <x>,<y>
 *       size <w>x<h> vendor 0x<v> model 0x<m> serial 0x<s>".
 * list: one line per mode (CGDisplayCopyAllDisplayModes with duplicates, the same rows and order as before),
 *       "mode <ioModeID> <w>x<h> pixels <pw>x<ph> hz <rate> flags 0x.. usable <0|1> bps <n> encoding <string>
 *       num <modeNumber> cgsdepth <d> [current]". bps, encoding and cgsdepth come from the mode's SkyLight
 *       description (CGSGetDisplayModeDescriptionOfLength), num is its index in that list, current is
 *       CGSGetCurrentDisplayMode. The two IOKit depths of an IOFramebuffer mode are two rows with the same ioModeID:
 *       IOKit depth 0 'BGRA' reads "bps 8 encoding --------RRRRRRRRGGGGGGGGBBBBBBBB cgsdepth 4", depth 1 'l10r'
 *       (kIO30BitDirectPixels) "bps 10 encoding --RRRRRRRRRRGGGGGGGGGGBBBBBBBBBB cgsdepth 8".
 *       If a SkyLight symbol is missing it says which on stderr and prints bps/encoding from the public
 *       CGDisplayModeCopyPixelEncoding, which on 25G241 is a constant 8-bit string for every mode.
 * set:  the 1x mode (pixel size == point size; 2x: pixel size == twice the point size) with that size and,
 *       with @HZ (#47), the refresh rate within 0.5 Hz of HZ;
 *       "set <w>x<h>[@<hz>] result <CGError> ms <ms> now <w>x<h> id <id> hz <rate> bps <n> encoding <string>".
 *       session (default): CGCompleteDisplayConfiguration(kCGConfigureForSession), until logout/reboot;
 *       permanent: kCGConfigurePermanently, stored in WindowServer's per-user display prefs
 *       (~/Library/Preferences/ByHost/com.apple.windowserver.<host UUID>.plist, the same store the
 *       Displays settings write; its "Depth" is the CGS depth: 4 = 8 bits per sample, 8 = 10 bits), so it
 *       survives logout and reboot. CoreGraphics writes that store in the calling process for the calling
 *       user, so under root (sudo launchctl asuser) it went to /var/root's ByHost and /Library/Preferences
 *       while the owner's ByHost kept Depth 4 and won at login (#580). A permanent set run as root therefore
 *       first becomes the console user (owner of /dev/console: setgid, initgroups, setuid, HOME/USER/LOGNAME)
 *       before any CoreGraphics call, and says so on stderr; it exits 2 if no user is at the console.
 *       Without --depth: exactly as before, the first matching public mode (the 8-bit row) through
 *       CGConfigureDisplayWithDisplayMode; bps/encoding in the result line are the public (constant) ones.
 * --depth 8|10: of the SkyLight descriptions that match the size/scale/refresh, the one whose bitsPerSample is 8 or
 *       10, set by its mode number with CGSConfigureDisplayMode(config, display, num) between
 *       CGBeginDisplayConfiguration and CGCompleteDisplayConfiguration (session or permanent as above). The current
 *       mode is then read back through CGSGetCurrentDisplayMode and its description:
 *       "set <...> result <CGError> ms <ms> now <w>x<h> id <id> hz <rate> num <n> cgsdepth <d> bps <n> encoding <s>".
 *       Exit 1 if no such mode, the set fails, or the depth read back is not the requested one; a missing SkyLight
 *       symbol is reported and exits 1.
 * set-id (#838 VRR6): the mode whose IOKit mode ID is IOMODEID (decimal or 0x hex) at the current mode's point size,
 *       pixel size and CGS depth, set by its SkyLight mode number as --depth does. Two modes with one size and rate
 *       (the panel's fixed 120 Hz mode and its VRR twin, #969: the fixed ID | 0x10000000) differ only in that ID, so "set" with a
 *       rate always takes the first, the fixed mode; set-id picks either. "set-id <id> result <CGError> ms <ms> now
 *       <w>x<h> id <id> hz <rate> num <n> cgsdepth <d>"; exit 0 when the current mode has that ID afterwards.
 * Exit 0 on success, 1 on a refused/failed switch or wrong depth afterwards, 2 on usage errors.
 *
 * Why not public CoreGraphics (#580, SkyLight 25G241): CGDisplayModeCopyPixelEncoding is SLDisplayModeCopyPixelEncoding
 * (SkyLight 0x7ff8093ec39f), which returns one constant CFString for every mode that has a dictionary; it never
 * reads the mode. The real encoding, depth and bits per sample are in the mode's description, filled by CoreDisplay
 * description_for_mode_number from the framebuffer's IOPixelInformation (pixelFormat kIO32BitDirectPixels -> CGS
 * depth 4, kIO30BitDirectPixels -> 8; bitsPerSample = bitsPerComponent). Private symbols are resolved with dlsym.
 *
 * Operator, on the Surface (index from "setmode displays"; run as the console user):
 *   setmode displays
 *   setmode -d 1 list
 *   setmode -d 1 set 2560x1440@60 permanent 2x --depth 10     # 2560x1440 HiDPI on 5120x2880 @60, 10 bits
 *   setmode -d 1 set 2560x1440@60 permanent 2x --depth 8      # back to 8 bits
 *   (use "session" instead of "permanent" to leave the saved prefs alone; a session set is undone at logout,
 *    and the saved prefs then restore their depth, which is what kept the 2026-11-13 run at 8 bits.)
 *   Afterwards, depth 1 on the head reads: ioreg BigSurfHeadDepth "depth=1 format=l10r", the plane control format
 *   field 0x02000000 (XRGB2101010; 0x04000000 is XRGB8888), and System Information (system_profiler
 *   SPDisplaysDataType) "Framebuffer Depth: 30-Bit Color (ARGB2101010)" on the XDR, 24-bit on the panel.
 *
 * cc -arch x86_64 -mmacosx-version-min=26.0 -O2 -Wall -Wno-deprecated-declarations setmode.c -o setmode -framework CoreGraphics -framework CoreFoundation
 */
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <grp.h>
#include <pwd.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// CGSDisplayModeDescription, 0xd4 bytes (SkyLight 25G241 CGSDisplaySystemStateGetDescription, 0x7ff8091ee740).
typedef struct {
    uint32_t mode;            // 0x00 index in the display's mode list (the CGSConfigureDisplayMode number)
    uint32_t flags;           // 0x04
    uint32_t width, height;   // 0x08 points
    uint32_t depth;           // 0x10 CGS depth: 4 = 32 bpp 8 bits/sample, 8 = 30-bit 10 bits/sample, 5/6/7 = 64/128 bpp
    uint32_t rowBytes;        // 0x14
    uint32_t bitsPerPixel;    // 0x18
    uint32_t bitsPerSample;   // 0x1c IOPixelInformation.bitsPerComponent
    uint32_t samplesPerPixel; // 0x20
    uint32_t refreshHz;       // 0x24 integer
    uint32_t hDpi, vDpi;      // 0x28
    char encoding[0x84];      // 0x30 IOPixelInformation.pixelFormat, NUL-terminated within 0x81
    uint32_t version;         // 0xb4 1
    uint32_t length;          // 0xb8 0xd4
    uint32_t refresh16;       // 0xbc 16.16 fixed point
    uint32_t ioFlags;         // 0xc0
    uint32_t ioModeID;        // 0xc4
    uint32_t pixelWidth, pixelHeight; // 0xc8
    float scale;              // 0xd0
} ModeDescription;
_Static_assert(sizeof(ModeDescription) == 0xd4, "CGSDisplayModeDescription is 0xd4 bytes");
_Static_assert(offsetof(ModeDescription, encoding) == 0x30 && offsetof(ModeDescription, ioModeID) == 0xc4, "layout");

typedef CGError (*CountFn)(CGDirectDisplayID, int *);
typedef CGError (*DescFn)(CGDirectDisplayID, int, ModeDescription *, int);
typedef CGError (*CurrentFn)(CGDirectDisplayID, int *);
typedef CGError (*ConfigureFn)(CGDisplayConfigRef, CGDirectDisplayID, int);
static struct { CountFn count; DescFn desc; CurrentFn current; ConfigureFn configure; const char *missing; } sls;

static void *lookup(const char *cgs, const char *slsName) {
    void *p = dlsym(RTLD_DEFAULT, cgs);
    if (!p) p = dlsym(RTLD_DEFAULT, slsName);
    if (!p && !sls.missing) sls.missing = cgs;
    return p;
}
static void resolvePrivate(void) {
    sls.count = (CountFn)lookup("CGSGetNumberOfDisplayModes", "SLSGetNumberOfDisplayModes");
    sls.desc = (DescFn)lookup("CGSGetDisplayModeDescriptionOfLength", "SLSGetDisplayModeDescriptionOfLength");
    sls.current = (CurrentFn)lookup("CGSGetCurrentDisplayMode", "SLSGetCurrentDisplayMode");
    sls.configure = (ConfigureFn)lookup("CGSConfigureDisplayMode", "SLSConfigureDisplayMode");
}
// The display's SkyLight descriptions; NULL (count 0) when a symbol is missing or the calls fail.
static ModeDescription *copyDescriptions(CGDirectDisplayID display, int *count) {
    *count = 0;
    if (sls.missing) return NULL;
    int n = 0;
    if (sls.count(display, &n) != kCGErrorSuccess || n <= 0) return NULL;
    ModeDescription *all = calloc((size_t)n, sizeof *all);
    if (!all) return NULL;
    for (int i = 0; i < n; ++i)
        if (sls.desc(display, i, &all[i], (int)sizeof all[i]) != kCGErrorSuccess) { free(all); return NULL; }
    *count = n;
    return all;
}
static double descRate(const ModeDescription *d) { return d->refresh16 / 65536.0; }
static int sameRate(double a, double b) { return a > b - 0.5 && a < b + 0.5; }

static CFArrayRef copyModes(CGDirectDisplayID display) {
    const void *keys[] = {kCGDisplayShowDuplicateLowResolutionModes};
    const void *values[] = {kCFBooleanTrue};
    CFDictionaryRef options = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                                 &kCFTypeDictionaryValueCallBacks);
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(display, options);
    CFRelease(options);
    return modes;
}
static void encodingOf(CGDisplayModeRef m, char *text, size_t size, int *bps) {
    text[0] = 0;
    *bps = 0;
    if (!m) return;
    CFStringRef encoding = CGDisplayModeCopyPixelEncoding(m);
    if (!encoding) return;
    CFStringGetCString(encoding, text, (CFIndex)size, kCFStringEncodingUTF8);
    CFRelease(encoding);
    for (const char *c = text; *c; ++c) if (*c == 'R') ++*bps;
}
static int isCurrent(CGDisplayModeRef current, CGDisplayModeRef m) {
    if (!current || CGDisplayModeGetIODisplayModeID(current) != CGDisplayModeGetIODisplayModeID(m)) return 0;
    char a[64], b[64];
    int bpsA, bpsB;
    encodingOf(current, a, sizeof a, &bpsA);
    encodingOf(m, b, sizeof b, &bpsB);
    return !strcmp(a, b);
}
// The description of a public mode: the first unused one (descriptions and public rows are both in mode-number
// order) with the same IO mode ID, point and pixel size and refresh rate.
static int matchDescription(CGDisplayModeRef m, const ModeDescription *all, int n, unsigned char *used) {
    for (int i = 0; i < n; ++i) {
        const ModeDescription *d = &all[i];
        if (used[i] || (int32_t)d->ioModeID != CGDisplayModeGetIODisplayModeID(m) || d->width != CGDisplayModeGetWidth(m) ||
            d->height != CGDisplayModeGetHeight(m) || d->pixelWidth != CGDisplayModeGetPixelWidth(m) ||
            d->pixelHeight != CGDisplayModeGetPixelHeight(m) || !sameRate(descRate(d), CGDisplayModeGetRefreshRate(m)))
            continue;
        used[i] = 1;
        return i;
    }
    return -1;
}
static double nowMs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}
// #580: become the console user so kCGConfigurePermanently writes that user's ByHost display prefs.
static int becomeConsoleUser(void) {
    struct stat st;
    if (stat("/dev/console", &st) != 0 || st.st_uid == 0) { fprintf(stderr, "permanent: no user at the console\n"); return -1; }
    const struct passwd *pw = getpwuid(st.st_uid);
    if (!pw) { fprintf(stderr, "permanent: no passwd entry for console uid %u\n", (unsigned)st.st_uid); return -1; }
    if (setgid(pw->pw_gid) || initgroups(pw->pw_name, (int)pw->pw_gid) || setuid(pw->pw_uid) || getuid() != pw->pw_uid) {
        fprintf(stderr, "permanent: cannot become %s (uid %u)\n", pw->pw_name, (unsigned)pw->pw_uid); return -1;
    }
    setenv("HOME", pw->pw_dir, 1); setenv("USER", pw->pw_name, 1); setenv("LOGNAME", pw->pw_name, 1);
    fprintf(stderr, "permanent: running as %s (uid %u) so the display prefs go to its ByHost store\n", pw->pw_name,
            (unsigned)pw->pw_uid);
    return 0;
}

int main(int argc, char **argv) {
    if (geteuid() == 0) {
        for (int i = 1; i < argc; ++i)
            if (!strcmp(argv[i], "permanent")) { if (becomeConsoleUser()) return 2; break; }
    }
    CGDirectDisplayID active[16];
    uint32_t activeCount = 0;
    if (CGGetActiveDisplayList(16, active, &activeCount) != kCGErrorSuccess) activeCount = 0;
    CGDirectDisplayID display = CGMainDisplayID();
    if (argc >= 3 && !strcmp(argv[1], "-d")) {
        const unsigned index = (unsigned)strtoul(argv[2], NULL, 10);
        if (index >= activeCount) { fprintf(stderr, "no active display %u (%u active)\n", index, activeCount); return 2; }
        display = active[index];
        argc -= 2; argv += 2;
    }
    if (argc < 2) { fprintf(stderr, "usage: setmode [-d N] list | [-d N] set WxH[@HZ] [session|permanent] [2x] [--depth 8|10] | displays\n"); return 2; }
    if (!strcmp(argv[1], "displays")) {
        for (uint32_t i = 0; i < activeCount; ++i) {
            const CGDirectDisplayID d = active[i];
            const CGRect b = CGDisplayBounds(d);
            printf("display %u 0x%x main %d builtin %d mirror-of 0x%x origin %.0f,%.0f size %.0fx%.0f vendor 0x%x model 0x%x serial 0x%x\n",
                   i, d, CGDisplayIsMain(d), CGDisplayIsBuiltin(d), CGDisplayMirrorsDisplay(d), b.origin.x, b.origin.y,
                   b.size.width, b.size.height, CGDisplayVendorNumber(d), CGDisplayModelNumber(d), CGDisplaySerialNumber(d));
        }
        return 0;
    }
    CFArrayRef modes = copyModes(display);
    if (!modes) { fprintf(stderr, "no modes (no WindowServer connection?)\n"); return 2; }
    CGDisplayModeRef current = CGDisplayCopyDisplayMode(display);
    int32_t currentId = current ? CGDisplayModeGetIODisplayModeID(current) : -1;
    resolvePrivate();
    if (!strcmp(argv[1], "list")) {
        int n = 0, currentNum = -1;
        ModeDescription *all = copyDescriptions(display, &n);
        if (sls.missing) fprintf(stderr, "SkyLight symbol %s missing: bps/encoding are the public (constant) ones\n", sls.missing);
        else if (!all) fprintf(stderr, "SkyLight mode descriptions unavailable: bps/encoding are the public (constant) ones\n");
        if (all && sls.current(display, &currentNum) != kCGErrorSuccess) currentNum = -1;
        unsigned char *used = all ? calloc((size_t)n, 1) : NULL;
        printf("display 0x%x current %zux%zu id %d", display, current ? CGDisplayModeGetWidth(current) : 0,
               current ? CGDisplayModeGetHeight(current) : 0, currentId);
        if (all && currentNum >= 0 && currentNum < n)
            printf(" num %d cgsdepth %u bps %u", currentNum, all[currentNum].depth, all[currentNum].bitsPerSample);
        printf("\n");
        for (CFIndex i = 0; i < CFArrayGetCount(modes); ++i) {
            CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
            printf("mode %d %zux%zu pixels %zux%zu hz %.3f flags 0x%x usable %d", CGDisplayModeGetIODisplayModeID(m),
                   CGDisplayModeGetWidth(m), CGDisplayModeGetHeight(m), CGDisplayModeGetPixelWidth(m),
                   CGDisplayModeGetPixelHeight(m), CGDisplayModeGetRefreshRate(m), CGDisplayModeGetIOFlags(m),
                   CGDisplayModeIsUsableForDesktopGUI(m));
            const int k = used ? matchDescription(m, all, n, used) : -1;
            if (k >= 0) {
                printf(" bps %u encoding %.*s num %d cgsdepth %u%s\n", all[k].bitsPerSample, 0x80, all[k].encoding, k,
                       all[k].depth, k == currentNum ? " current" : "");
            } else {
                char enc[64];
                int bps;
                encodingOf(m, enc, sizeof enc, &bps);
                printf(" bps %d encoding %s%s%s\n", bps, enc, all ? " num none" : "", isCurrent(current, m) ? " current" : "");
            }
        }
        free(used);
        free(all);
        return 0;
    }
    if (!strcmp(argv[1], "set-id")) {
        char *end = NULL;
        const unsigned long id = argc >= 3 ? strtoul(argv[2], &end, 0) : 0;
        if (argc < 3 || !end || *end || end == argv[2] || id > 0xffffffffUL) {
            fprintf(stderr, "usage: setmode set-id IOMODEID [session|permanent]\n"); return 2;
        }
        CGConfigureOption option = kCGConfigureForSession;
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "permanent")) option = kCGConfigurePermanently;
            else if (!strcmp(argv[i], "session")) option = kCGConfigureForSession;
            else { fprintf(stderr, "bad argument %s\n", argv[i]); return 2; }
        }
        if (sls.missing) { fprintf(stderr, "SkyLight symbol %s missing: set-id needs it\n", sls.missing); return 1; }
        int n = 0, cur = -1;
        ModeDescription *all = copyDescriptions(display, &n);
        if (!all) { fprintf(stderr, "no SkyLight mode descriptions for display 0x%x\n", display); return 1; }
        if (sls.current(display, &cur) != kCGErrorSuccess || cur < 0 || cur >= n) {
            free(all); fprintf(stderr, "no current SkyLight mode for display 0x%x\n", display); return 1;
        }
        const ModeDescription was = all[cur];
        int target = -1;
        for (int i = 0; i < n && target < 0; ++i) {
            const ModeDescription *d = &all[i];
            if (d->ioModeID == (uint32_t)id && d->width == was.width && d->height == was.height &&
                d->pixelWidth == was.pixelWidth && d->pixelHeight == was.pixelHeight && d->depth == was.depth)
                target = i;
        }
        free(all);
        if (target < 0) {
            printf("set-id 0x%lx result none (no mode with that ID at %ux%u pixels %ux%u cgsdepth %u)\n", id, was.width,
                   was.height, was.pixelWidth, was.pixelHeight, was.depth);
            return 1;
        }
        CGDisplayConfigRef config = NULL;
        const double started = nowMs();
        CGError error = CGBeginDisplayConfiguration(&config);
        if (error == kCGErrorSuccess) error = sls.configure(config, display, target);
        if (error == kCGErrorSuccess) error = CGCompleteDisplayConfiguration(config, option);
        else if (config) CGCancelDisplayConfiguration(config);
        const double elapsed = nowMs() - started;
        int num = -1;
        ModeDescription now;
        memset(&now, 0, sizeof now);
        const int haveNow = sls.current(display, &num) == kCGErrorSuccess && num >= 0 &&
                            sls.desc(display, num, &now, (int)sizeof now) == kCGErrorSuccess;
        printf("set-id 0x%lx result %d ms %.1f now %ux%u id 0x%x hz %.3f num %d cgsdepth %u\n", id, error, elapsed,
               now.width, now.height, haveNow ? now.ioModeID : 0, haveNow ? descRate(&now) : 0, num, now.depth);
        return error == kCGErrorSuccess && haveNow && now.ioModeID == (uint32_t)id ? 0 : 1;
    }
    if (strcmp(argv[1], "set") || argc < 3) { fprintf(stderr, "usage: setmode set WxH[@HZ] [session|permanent] [2x] [--depth 8|10] | set-id IOMODEID [session|permanent]\n"); return 2; }
    unsigned width = 0, height = 0, hz = 0;
    char at = 0, tail = 0;
    const int fields = sscanf(argv[2], "%ux%u%c%u%c", &width, &height, &at, &hz, &tail);
    if (!(fields == 2 || (fields == 4 && at == '@' && hz)) || !width || !height) {
        fprintf(stderr, "bad size %s (WxH or WxH@HZ)\n", argv[2]); return 2;
    }
    CGConfigureOption option = kCGConfigureForSession;
    unsigned scale = 1, depth = 0;
    for (int i = 3; i < argc; ++i) {
        if (!strcmp(argv[i], "permanent")) option = kCGConfigurePermanently;
        else if (!strcmp(argv[i], "session")) option = kCGConfigureForSession;
        else if (!strcmp(argv[i], "2x")) scale = 2;
        else if (!strcmp(argv[i], "--depth") && i + 1 < argc) {
            depth = (unsigned)strtoul(argv[++i], NULL, 10);
            if (depth != 8 && depth != 10) { fprintf(stderr, "bad depth %s (8 or 10)\n", argv[i]); return 2; }
        }
        else { fprintf(stderr, "bad argument %s\n", argv[i]); return 2; }
    }
    char asked[32];
    if (hz) snprintf(asked, sizeof(asked), "%ux%u@%u", width, height, hz);
    else snprintf(asked, sizeof(asked), "%ux%u", width, height);
    if (depth) {
        if (sls.missing) { fprintf(stderr, "SkyLight symbol %s missing: --depth needs it\n", sls.missing); return 1; }
        int n = 0;
        ModeDescription *all = copyDescriptions(display, &n);
        if (!all) { fprintf(stderr, "no SkyLight mode descriptions for display 0x%x\n", display); return 1; }
        int target = -1;
        for (int i = 0; i < n && target < 0; ++i) {
            const ModeDescription *d = &all[i];
            if (d->width == width && d->height == height && d->pixelWidth == scale * width &&
                d->pixelHeight == scale * height && (!hz || sameRate(descRate(d), hz)) && d->bitsPerSample == depth)
                target = i;
        }
        free(all);
        if (target < 0) {
            printf("set %s result none (no mode with that depth)\n", asked);
            fprintf(stderr, "no %ux%u%s mode at %u bits per sample on display 0x%x\n", width, height,
                    scale == 2 ? " 2x" : "", depth, display);
            return 1;
        }
        CGDisplayConfigRef config = NULL;
        const double started = nowMs();
        CGError error = CGBeginDisplayConfiguration(&config);
        if (error == kCGErrorSuccess) error = sls.configure(config, display, target);
        if (error == kCGErrorSuccess) error = CGCompleteDisplayConfiguration(config, option);
        else if (config) CGCancelDisplayConfiguration(config);
        const double elapsed = nowMs() - started;
        int num = -1;
        ModeDescription now;
        memset(&now, 0, sizeof now);
        const int haveNow = sls.current(display, &num) == kCGErrorSuccess && num >= 0 &&
                            sls.desc(display, num, &now, (int)sizeof now) == kCGErrorSuccess;
        const double rate = haveNow ? descRate(&now) : 0;
        printf("set %s result %d ms %.1f now %ux%u id %d hz %.3f num %d cgsdepth %u bps %u encoding %.*s\n", asked, error,
               elapsed, now.width, now.height, haveNow ? (int)now.ioModeID : -1, rate, num, now.depth, now.bitsPerSample,
               0x80, now.encoding);
        if (now.bitsPerSample != depth) fprintf(stderr, "depth is %u bits per sample after the set, wanted %u\n", now.bitsPerSample, depth);
        return error == kCGErrorSuccess && haveNow && now.bitsPerSample == depth && now.width == width &&
               now.pixelWidth == scale * width && (!hz || sameRate(rate, hz)) ? 0 : 1;
    }
    CGDisplayModeRef target = NULL;
    for (CFIndex i = 0; i < CFArrayGetCount(modes) && !target; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        const double rate = CGDisplayModeGetRefreshRate(m);
        if (CGDisplayModeGetWidth(m) == width && CGDisplayModeGetHeight(m) == height &&
            CGDisplayModeGetPixelWidth(m) == scale * width && CGDisplayModeGetPixelHeight(m) == scale * height &&
            (!hz || (rate > hz - 0.5 && rate < hz + 0.5)))
            target = m;
    }
    if (!target) { printf("set %s result none\n", asked); return 1; }
    CGDisplayConfigRef config = NULL;
    const double started = nowMs();
    CGError error = CGBeginDisplayConfiguration(&config);
    if (error == kCGErrorSuccess) error = CGConfigureDisplayWithDisplayMode(config, display, target, NULL);
    if (error == kCGErrorSuccess) error = CGCompleteDisplayConfiguration(config, option);
    else if (config) CGCancelDisplayConfiguration(config);
    const double elapsed = nowMs() - started;
    CGDisplayModeRef after = CGDisplayCopyDisplayMode(display);
    const double rate = after ? CGDisplayModeGetRefreshRate(after) : 0;
    char enc[64];
    int bps;
    encodingOf(after, enc, sizeof enc, &bps);
    printf("set %s result %d ms %.1f now %zux%zu id %d hz %.3f bps %d encoding %s\n", asked, error, elapsed,
           after ? CGDisplayModeGetWidth(after) : 0, after ? CGDisplayModeGetHeight(after) : 0,
           after ? CGDisplayModeGetIODisplayModeID(after) : -1, rate, bps, enc);
    return error == kCGErrorSuccess && after && CGDisplayModeGetWidth(after) == width &&
           (!hz || (rate > hz - 0.5 && rate < hz + 0.5)) ? 0 : 1;
}
