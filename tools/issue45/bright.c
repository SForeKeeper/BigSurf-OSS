/*
 * #45 G3: read and set the built-in display's brightness through the IODisplay parameter path CoreBrightness takes
 * (IODisplaySetIntegerParameter -> IODisplay::setProperties under the framebuffer's fbLock -> BigSurfBacklight ->
 * the bridge's backlight op -> intel_backlight_set_acpi). The display is the IODisplay whose provider chain reaches
 * BigSurfIntelFramebuffer. Unlike tools/issue103/setmode (a CoreGraphics client of WindowServer), this is a registry
 * property write the kernel handles, so it needs no GUI session and raises no prompt: run it as root over ssh on the
 * Surface (sudo ./bright ...).
 *
 * usage: bright get
 *        bright set N
 * get: "brightness <value> min <min> max <max>", plus "blank <value>" when the display has
 *      audio-mute-and-screen-blank.
 * set: "set <N> result 0x<IOReturn> commit 0x<IOReturn> us <us> brightness <value> min <min> max <max>": the
 *      parameter as IODisplay holds it afterwards (BigSurfBacklight writes back the level the bridge stored).
 * Exit 0 on success, 1 when the display or its brightness is missing or a call fails, 2 on usage errors.
 *
 * cc -arch x86_64 -mmacosx-version-min=26.0 -O2 -Wall bright.c -o bright -framework IOKit -framework CoreFoundation
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The IODisplay (AppleDisplay) under BigSurfIntelFramebuffer: AppleDisplay -> IODisplayConnect -> framebuffer. */
static io_service_t builtinDisplay(void) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IODisplay"), &it) != KERN_SUCCESS)
        return IO_OBJECT_NULL;
    io_service_t found = IO_OBJECT_NULL, display;
    while (!found && (display = IOIteratorNext(it))) {
        io_registry_entry_t entry = display;
        IOObjectRetain(entry);
        for (int depth = 0; depth < 4 && !found; ++depth) {
            io_registry_entry_t parent = IO_OBJECT_NULL;
            kern_return_t kr = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
            IOObjectRelease(entry);
            entry = IO_OBJECT_NULL;
            if (kr != KERN_SUCCESS) break;
            entry = parent;
            if (IOObjectConformsTo(entry, "BigSurfIntelFramebuffer")) found = display;
        }
        if (entry) IOObjectRelease(entry);
        if (!found) IOObjectRelease(display);
    }
    IOObjectRelease(it);
    return found;
}

static int printParameter(io_service_t display, const char *prefix) {
    SInt32 value = 0, min = 0, max = 0;
    IOReturn r = IODisplayGetIntegerRangeParameter(display, kNilOptions, CFSTR(kIODisplayBrightnessKey), &value, &min, &max);
    if (r != kIOReturnSuccess) { printf("%sbrightness missing result 0x%x\n", prefix, r); return 1; }
    printf("%sbrightness %d min %d max %d", prefix, (int)value, (int)min, (int)max);
    SInt32 blank = 0, bmin = 0, bmax = 0;
    if (IODisplayGetIntegerRangeParameter(display, kNilOptions, CFSTR(kIODisplayAudioMuteAndScreenBlankKey), &blank,
                                          &bmin, &bmax) == kIOReturnSuccess)
        printf(" blank 0x%x", (unsigned)blank);
    printf("\n");
    return 0;
}

static double nowUs(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

int main(int argc, char **argv) {
    const int get = argc == 2 && !strcmp(argv[1], "get"), set = argc == 3 && !strcmp(argv[1], "set");
    char *end = NULL;
    long level = set ? strtol(argv[2], &end, 0) : 0;
    if ((!get && !set) || (set && (!end || *end || level < 0 || level > 0x7fffffff))) {
        fprintf(stderr, "usage: bright get | set N\n");
        return 2;
    }
    io_service_t display = builtinDisplay();
    if (!display) { printf("no IODisplay under BigSurfIntelFramebuffer\n"); return 1; }
    int rc;
    if (get) {
        rc = printParameter(display, "");
    } else {
        const double t0 = nowUs();
        IOReturn r = IODisplaySetIntegerParameter(display, kNilOptions, CFSTR(kIODisplayBrightnessKey), (SInt32)level);
        IOReturn c = r == kIOReturnSuccess ? IODisplayCommitParameters(display, kNilOptions) : r;
        const double us = nowUs() - t0;
        char prefix[96];
        snprintf(prefix, sizeof prefix, "set %ld result 0x%x commit 0x%x us %.0f ", level, r, c, us);
        rc = printParameter(display, prefix) || r != kIOReturnSuccess || c != kIOReturnSuccess;
    }
    IOObjectRelease(display);
    return rc;
}
