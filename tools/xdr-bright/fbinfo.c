/* #595: for every IOFramebuffer, what CoreDisplay's connect path reads as the preset container now:
 * IODisplayForFramebuffer (first IODisplay in the framebuffer's IOService subtree) and
 * IODisplayCreateInfoDictionary(framebuffer, 0x400)["ContainerID"], the call CoreDisplay_Display_CopyContainerID makes
 * (25G241 0x7ff805394396). Read-only. */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <string.h>
#include <stdio.h>
typedef CFDictionaryRef (*InfoFn)(io_service_t framebuffer, IOOptionBits options);
typedef io_service_t (*ForFbFn)(io_service_t framebuffer, IOOptionBits options);
int main(void) {
    /* CoreDisplay's internal copies, the ones CoreDisplay_Display_CopyContainerID calls (25G241 0x7ff8053710fd and
     * 0x7ff805371040); the exported names resolve to IOKit's. Called by address plus this boot's CoreDisplay slide. */
    if (!dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_LAZY)) return 1;
    intptr_t slide = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "CoreDisplay.framework/")) slide = _dyld_get_image_vmaddr_slide(i);
    if (!slide) { printf("CoreDisplay slide not found\n"); return 1; }
    InfoFn IODisplayCreateInfoDictionary = (InfoFn)(0x7ff8053710fdUL + slide);
    ForFbFn IODisplayForFramebuffer = (ForFbFn)(0x7ff805371040UL + slide);
    printf("CoreDisplay slide 0x%lx (25G241 addresses)\n", (unsigned long)slide);
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it)) return 1;
    for (io_service_t fb; (fb = IOIteratorNext(it)); IOObjectRelease(fb)) {
        io_name_t cls = "", name = "";
        IOObjectGetClass(fb, cls);
        IORegistryEntryGetName(fb, name);
        uint64_t id = 0;
        IORegistryEntryGetRegistryEntryID(fb, &id);
        const io_service_t disp = IODisplayForFramebuffer(fb, 0);
        uint64_t did = 0;
        if (disp) IORegistryEntryGetRegistryEntryID(disp, &did);
        CFTypeRef edid = disp ? IORegistryEntryCreateCFProperty(disp, CFSTR("IODisplayEDID"), NULL, 0) : NULL;
        CFDictionaryRef info = IODisplayCreateInfoDictionary(fb, 0x400);
        CFTypeRef c = info ? CFDictionaryGetValue(info, CFSTR("ContainerID")) : NULL;
        char s[64] = "nil";
        if (c && CFGetTypeID(c) == CFUUIDGetTypeID()) {
            CFStringRef str = CFUUIDCreateString(NULL, c);
            CFStringGetCString(str, s, sizeof s, kCFStringEncodingUTF8);
            CFRelease(str);
        } else if (c) snprintf(s, sizeof s, "type %lu", (unsigned long)CFGetTypeID(c));
        printf("fb %s/%s id 0x%llx IODisplay 0x%llx EDID %ld info %s ContainerID %s\n", cls, name,
               (unsigned long long)id, (unsigned long long)did,
               edid && CFGetTypeID(edid) == CFDataGetTypeID() ? (long)CFDataGetLength(edid) : -1L,
               info ? "yes" : "nil", s);
        if (info && disp) {
            const CFIndex n = CFDictionaryGetCount(info);
            const void *k[256], *v[256];
            if (n <= 256) {
                CFDictionaryGetKeysAndValues(info, k, v);
                for (CFIndex i = 0; i < n; ++i) {
                    char ks[96] = "";
                    if (CFGetTypeID(k[i]) == CFStringGetTypeID()) CFStringGetCString(k[i], ks, sizeof ks, kCFStringEncodingUTF8);
                    printf("  key %s type %lu%s\n", ks, (unsigned long)CFGetTypeID(v[i]),
                           CFGetTypeID(v[i]) == CFUUIDGetTypeID() ? " (CFUUID)" : "");
                }
            }
        }
        if (edid) CFRelease(edid);
        if (info) CFRelease(info);
        if (disp) IOObjectRelease(disp);
    }
    IOObjectRelease(it);
    return 0;
}
