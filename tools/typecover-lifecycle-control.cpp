// Build: c++ -arch x86_64 -std=c++14 -framework IOKit -framework CoreFoundation tools/typecover-lifecycle-control.cpp -o /tmp/typecover-lifecycle-control
// Device-local only. Does not simulate physical hotplug or inject HID reports.
#include <IOKit/IOKitLib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <cstdio>
#include <cstring>
int main(int argc, char **argv) {
    if (argc != 2 || (std::strcmp(argv[1], "off") && std::strcmp(argv[1], "on") && std::strcmp(argv[1], "requery") &&
                      std::strcmp(argv[1], "off-keep-uart") && std::strcmp(argv[1], "off-no-notify") && std::strcmp(argv[1], "off-d0-exit"))) {
        std::fprintf(stderr, "usage: sudo typecover-lifecycle-control off|off-d0-exit|off-keep-uart|off-no-notify|on|requery\n");
        return 2;
    }
    io_service_t hub = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("SurfaceSerialHubDriver"));
    if (!hub) { std::fprintf(stderr, "SAM service absent\n"); return 1; }
    CFStringRef operation = CFStringCreateWithCString(nullptr, argv[1], kCFStringEncodingUTF8);
    const void *key = CFSTR("TypeCoverDeviceControl");
    const void *value = operation;
    CFDictionaryRef properties = CFDictionaryCreate(nullptr, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    kern_return_t status = IORegistryEntrySetCFProperties(hub, properties);
    CFRelease(properties);
    CFRelease(operation);
    IOObjectRelease(hub);
    std::printf("device-local %s: 0x%08x\n", argv[1], static_cast<unsigned>(status));
    return status == KERN_SUCCESS ? 0 : 1;
}
