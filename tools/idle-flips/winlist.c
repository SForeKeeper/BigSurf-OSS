// SPDX-License-Identifier: BSD-3-Clause
// winlist: every window WindowServer knows, one tab-separated line each, for the idle-flip bisect.
// Run it as the console user (launchctl asuser UID); window names
// need the Screen Recording grant and print empty without it, owner, layer and bounds do not.
//
// Columns: onscreen id pid owner name layer x y w h alpha sharing store mem display
//   display = index into CGGetActiveDisplayList of the display holding the window's centre, -1 none.
// Usage: winlist [-a]   (-a: off-screen windows too; default on-screen only, desktop elements included)
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <string.h>

static long num(CFDictionaryRef d, CFStringRef k) {
    CFNumberRef n = CFDictionaryGetValue(d, k);
    long v = 0;
    if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberLongType, &v);
    return v;
}

static double dbl(CFDictionaryRef d, CFStringRef k) {
    CFNumberRef n = CFDictionaryGetValue(d, k);
    double v = -1;
    if (n && CFGetTypeID(n) == CFNumberGetTypeID()) CFNumberGetValue(n, kCFNumberDoubleType, &v);
    return v;
}

static void str(CFDictionaryRef d, CFStringRef k, char *out, size_t len) {
    CFStringRef s = CFDictionaryGetValue(d, k);
    out[0] = 0;
    if (s && CFGetTypeID(s) == CFStringGetTypeID()) CFStringGetCString(s, out, (CFIndex)len, kCFStringEncodingUTF8);
    for (char *p = out; *p; p++)
        if (*p == '\t' || *p == '\n') *p = ' ';
}

int main(int argc, char **argv) {
    const int all = argc > 1 && !strcmp(argv[1], "-a");
    CGDirectDisplayID ids[8];
    uint32_t nd = 0;
    if (CGGetActiveDisplayList(8, ids, &nd) != kCGErrorSuccess) nd = 0;
    for (uint32_t i = 0; i < nd; i++) {
        const CGRect b = CGDisplayBounds(ids[i]);
        printf("# display %u id %u builtin %d bounds %.0f %.0f %.0f %.0f\n", i, ids[i], CGDisplayIsBuiltin(ids[i]),
               b.origin.x, b.origin.y, b.size.width, b.size.height);
    }
    CFArrayRef list = CGWindowListCopyWindowInfo(all ? kCGWindowListOptionAll : kCGWindowListOptionOnScreenOnly,
                                                 kCGNullWindowID);
    if (!list) { fprintf(stderr, "winlist: CGWindowListCopyWindowInfo returned NULL (no GUI session?)\n"); return 1; }
    printf("# onscreen\tid\tpid\towner\tname\tlayer\tx\ty\tw\th\talpha\tsharing\tstore\tmem\tdisplay\n");
    for (CFIndex i = 0; i < CFArrayGetCount(list); i++) {
        CFDictionaryRef w = CFArrayGetValueAtIndex(list, i);
        char owner[256], name[256];
        str(w, kCGWindowOwnerName, owner, sizeof owner);
        str(w, kCGWindowName, name, sizeof name);
        CGRect r = CGRectZero;
        CFDictionaryRef bd = CFDictionaryGetValue(w, kCGWindowBounds);
        if (bd) CGRectMakeWithDictionaryRepresentation(bd, &r);
        int disp = -1;
        const CGPoint c = CGPointMake(CGRectGetMidX(r), CGRectGetMidY(r));
        for (uint32_t k = 0; k < nd; k++)
            if (CGRectContainsPoint(CGDisplayBounds(ids[k]), c)) { disp = (int)k; break; }
        CFBooleanRef on = CFDictionaryGetValue(w, kCGWindowIsOnscreen);
        printf("%d\t%ld\t%ld\t%s\t%s\t%ld\t%.0f\t%.0f\t%.0f\t%.0f\t%.2f\t%ld\t%ld\t%ld\t%d\n",
               on ? CFBooleanGetValue(on) : 0, num(w, kCGWindowNumber), num(w, kCGWindowOwnerPID), owner, name,
               num(w, kCGWindowLayer), r.origin.x, r.origin.y, r.size.width, r.size.height, dbl(w, kCGWindowAlpha),
               num(w, kCGWindowSharingState), num(w, kCGWindowStoreType), num(w, kCGWindowMemoryUsage), disp);
    }
    CFRelease(list);
    return 0;
}
