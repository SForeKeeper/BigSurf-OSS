/* #595: runtime image bases and slides of CoreDisplay, SkyLight and ProDisplayLibrary, from this process. The dyld
 * shared cache has one slide per boot for every process, so they equal WindowServer's (vmmap is a developer-tool shim
 * on the Surface). Prints "<name> <header> <slide>" per image and "slide <hex>" when all three agree. */
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <string.h>
int main(void) {
    static const char *const paths[] = {"/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay",
                                        "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight",
                                        "/System/Library/PrivateFrameworks/ProDisplayLibrary.framework/ProDisplayLibrary"};
    static const char *const keys[] = {"CoreDisplay.framework/", "SkyLight.framework/", "ProDisplayLibrary.framework/"};
    long slide[3] = {0, 0, 0};
    for (int k = 0; k < 3; ++k) {
        if (!dlopen(paths[k], RTLD_LAZY)) { printf("dlopen %s failed: %s\n", paths[k], dlerror()); return 1; }
        for (uint32_t i = 0; i < _dyld_image_count(); i++) {
            const char *n = _dyld_get_image_name(i);
            if (n && strstr(n, keys[k])) {
                slide[k] = (long)_dyld_get_image_vmaddr_slide(i);
                printf("%s %lx %lx\n", keys[k], (unsigned long)_dyld_get_image_header(i), (unsigned long)slide[k]);
                break;
            }
        }
        if (!slide[k]) { printf("%s not found\n", keys[k]); return 1; }
    }
    if (slide[0] != slide[1] || slide[1] != slide[2]) { printf("slides differ\n"); return 1; }
    printf("slide %lx\n", (unsigned long)slide[0]);
    return 0;
}
