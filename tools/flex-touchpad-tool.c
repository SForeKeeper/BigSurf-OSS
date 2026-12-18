// Flex touchpad operator tool (#372, #288, #403, #603). Runs on the Surface as root.
//
// Build on the host (the Surface has no developer tools):
//   mkdir -p build/flex-touchpad-tool-NNN
//   clang -arch x86_64 -mmacosx-version-min=11.0 -fblocks -Wall -Wextra -Werror \
//     -framework IOKit -framework CoreFoundation tools/flex-touchpad-tool.c \
//     -o build/flex-touchpad-tool-NNN/flex-touchpad-tool
//   codesign -f -s - --entitlements tools/flex-touchpad-tool.entitlements \
//     build/flex-touchpad-tool-NNN/flex-touchpad-tool
// ble-sim needs com.apple.hid.manager.user-access-device: without it IOHIDResourceDeviceUserClient leaves the
// device unprivileged (IOHIDResourceUserClient.cpp:124-139, :512) and IOHIDUserDevice::newTransportString reports
// Transport "Virtual" (IOHIDUserDevice.cpp:137-148), so no Bluetooth LE personality matches.
// com.apple.developer.hid.virtual.device (:132) alone only allows a virtual device. An ad-hoc signature carries
// these restricted entitlements only when AMFI stamps the binary as a platform binary. The everyday boot-args have
// no amfi_get_out_of_my_way; BigSurfAMFI (kexts/BigSurfAMFI) stamps only root-owned, not group- or other-writable
// files under /Library/Application Support/BigSurf/Bluetooth/bin/, so install the signed tool there (root:wheel,
// mode 755) for ble-sim. AMFI kills a copy run from a build directory at exec.
//
//   flex-touchpad-tool set <Key> <value>
//     Writes one #372 setting (TouchpadHapticIntensity 0..100, TouchpadButtonPressThreshold 1..3,
//     QuietTimeAfterTyping 0..2000) to every VoodooI2CPrecisionTouchpadHIDEventDriver, as aced does.
//   flex-touchpad-tool ble-sim <descriptor.hex> [hold-seconds] [cycles]
//     Publishes an IOHIDUserDevice with the detached Flex touchpad's identity (045E:0C7A, Transport
//     "Bluetooth Low Energy") and its recorded descriptor (drivers/TypeCover/fixtures/flex-ble-touchpad.hex),
//     answers feature writes as the Flex does (accepted), waits for the precision touchpad driver to bind and
//     configure, holds, then cancels the device: the same IOHIDUserDevice teardown as a Bluetooth disconnect
//     or bridge restart (kit 123's panic), without the keyboard or an owner step.
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDManager.h>
#include <mach/mach_time.h>
#include <IOKit/hidsystem/IOHIDUserDevice.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *kDriverClass = "VoodooI2CPrecisionTouchpadHIDEventDriver";

static int set_setting(const char *key, const char *text) {
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (!*text || *end || value < 0 || value > 2000) { fprintf(stderr, "bad value %s\n", text); return 2; }
    io_iterator_t it = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching(kDriverClass), &it) != KERN_SUCCESS) return 1;
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    int n = (int)value;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &n);
    const void *keys[] = { k }, *values[] = { v };
    CFDictionaryRef dict = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    int count = 0, failed = 0;
    for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
        uint64_t id = 0;
        IORegistryEntryGetRegistryEntryID(s, &id);
        kern_return_t status = IORegistryEntrySetCFProperties(s, dict);
        printf("set %s=%ld on 0x%llx: 0x%08x\n", key, value, (unsigned long long)id, status);
        ++count; if (status != KERN_SUCCESS) ++failed;
    }
    CFRelease(dict); CFRelease(v); CFRelease(k); IOObjectRelease(it);
    if (!count) printf("set %s: no %s\n", key, kDriverClass);
    return count && !failed ? 0 : 1;
}

static CFDataRef read_hex(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return NULL;
    CFMutableDataRef data = CFDataCreateMutable(NULL, 0);
    char line[512];
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#') continue;
        int half = -1;
        for (char *p = line; *p; ++p) {
            int digit = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
            if (digit < 0) continue;
            if (half < 0) { half = digit; continue; }
            UInt8 b = (UInt8)(half << 4 | digit);
            CFDataAppendBytes(data, &b, 1);
            half = -1;
        }
    }
    fclose(f);
    return data;
}

static void put_number(CFMutableDictionaryRef d, CFStringRef key, int value) {
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    CFDictionarySetValue(d, key, n);
    CFRelease(n);
}

// Readings from the precision driver under the simulated device: 1 when it is attached and
// TouchpadConfigured is Yes; *simulators counts VoodooInput's simulator and actuator children.
static int driver_state(io_service_t device, int *attached, int *simulators) {
    *attached = 0; *simulators = 0;
    int configured = 0;
    io_iterator_t it = IO_OBJECT_NULL;
    if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively, &it) != KERN_SUCCESS) return 0;
    for (io_registry_entry_t e; (e = IOIteratorNext(it)); IOObjectRelease(e)) {
        io_name_t cls;
        if (IOObjectGetClass(e, cls) != KERN_SUCCESS) continue;
        if (!strcmp(cls, kDriverClass)) {
            *attached = 1;
            CFTypeRef c = IORegistryEntryCreateCFProperty(e, CFSTR("TouchpadConfigured"), NULL, 0);
            configured = c == kCFBooleanTrue;
            if (c) CFRelease(c);
        }
        if (!strcmp(cls, "VoodooInputSimulatorDevice") || !strcmp(cls, "VoodooInputActuatorDevice")) ++*simulators;
    }
    IOObjectRelease(it);
    return configured;
}

static int ble_sim(const char *path, int hold, int cycles) {
    CFDataRef descriptor = read_hex(path);
    if (!descriptor || CFDataGetLength(descriptor) < 16) { fprintf(stderr, "no descriptor in %s\n", path); return 2; }
    int failures = 0;
    for (int cycle = 1; cycle <= cycles; ++cycle) {
        CFMutableDictionaryRef p = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(p, CFSTR(kIOHIDReportDescriptorKey), descriptor);
        put_number(p, CFSTR(kIOHIDVendorIDKey), 0x045E);
        put_number(p, CFSTR(kIOHIDProductIDKey), 0x0C7A);
        put_number(p, CFSTR(kIOHIDVersionNumberKey), 257);
        put_number(p, CFSTR(kIOHIDReportIntervalKey), 8000);
        put_number(p, CFSTR(kIOHIDCountryCodeKey), 0);
        CFDictionarySetValue(p, CFSTR(kIOHIDTransportKey), CFSTR("Bluetooth Low Energy"));
        // bluetoothd's device reads HIDVirtualDevice No (kit44 swap/flex-bt-touchpad.txt:11); a privileged
        // creator keeps this value (IOHIDUserDevice.cpp:83-90), an unprivileged one gets Yes.
        CFDictionarySetValue(p, CFSTR("HIDVirtualDevice"), kCFBooleanFalse);
        CFDictionarySetValue(p, CFSTR(kIOHIDManufacturerKey), CFSTR("Microsoft"));
        CFDictionarySetValue(p, CFSTR(kIOHIDProductKey), CFSTR("BigSurf simulated Flex BLE touchpad"));
        char serial[64];
        snprintf(serial, sizeof serial, "bigsurf-ble-sim-%d-%d", (int)getpid(), cycle);
        CFStringRef serial_cf = CFStringCreateWithCString(NULL, serial, kCFStringEncodingUTF8);
        CFDictionarySetValue(p, CFSTR(kIOHIDSerialNumberKey), serial_cf);
        IOHIDUserDeviceRef device = IOHIDUserDeviceCreateWithProperties(NULL, p, 0);
        CFRelease(p);
        if (!device) { printf("cycle %d: IOHIDUserDeviceCreateWithProperties failed (entitlement or AMFI)\n", cycle); return 1; }
        dispatch_queue_t queue = dispatch_queue_create("bigsurf.ble-sim", DISPATCH_QUEUE_SERIAL);
        dispatch_semaphore_t cancelled = dispatch_semaphore_create(0);
        __block unsigned feature_writes = 0, feature_reads = 0;
        IOHIDUserDeviceRegisterSetReportBlock(device, ^IOReturn(IOHIDReportType type, uint32_t id, const uint8_t *report, CFIndex length) {
            (void)report;
            if (type == kIOHIDReportTypeFeature) ++feature_writes;
            printf("cycle %d: setReport type %d id 0x%02x length %ld\n", cycle, (int)type, id, (long)length);
            return kIOReturnSuccess;
        });
        IOHIDUserDeviceRegisterGetReportBlock(device, ^IOReturn(IOHIDReportType type, uint32_t id, uint8_t *report, CFIndex *length) {
            (void)type; (void)id; (void)report; (void)length;
            ++feature_reads;
            return kIOReturnUnsupported;
        });
        IOHIDUserDeviceSetDispatchQueue(device, queue);
        IOHIDUserDeviceSetCancelHandler(device, ^{ dispatch_semaphore_signal(cancelled); });
        IOHIDUserDeviceActivate(device);
        // IOHIDUserDeviceCopyService is not in the SDK header: find the device by its serial number.
        io_service_t service = IO_OBJECT_NULL;
        for (int i = 0; i < 50 && !service; ++i) {
            CFMutableDictionaryRef m = IOServiceMatching("IOHIDUserDevice");
            const void *pk[] = { CFSTR(kIOHIDSerialNumberKey) }, *pv[] = { serial_cf };
            CFDictionaryRef props = CFDictionaryCreate(NULL, pk, pv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            CFDictionarySetValue(m, CFSTR(kIOPropertyMatchKey), props);
            CFRelease(props);
            service = IOServiceGetMatchingService(MACH_PORT_NULL, m);
            if (!service) usleep(100000);
        }
        CFRelease(serial_cf);
        if (!service) { printf("cycle %d: device %s not found in the registry\n", cycle, serial); IOHIDUserDeviceCancel(device); CFRelease(device); return 1; }
        uint64_t id = 0;
        IORegistryEntryGetRegistryEntryID(service, &id);
        CFTypeRef transport = IORegistryEntryCreateCFProperty(service, CFSTR(kIOHIDTransportKey), NULL, 0);
        char transport_text[64] = "(none)";
        if (transport && CFGetTypeID(transport) == CFStringGetTypeID())
            CFStringGetCString(transport, transport_text, sizeof transport_text, kCFStringEncodingUTF8);
        if (transport) CFRelease(transport);
        CFTypeRef virt = IORegistryEntryCreateCFProperty(service, CFSTR("HIDVirtualDevice"), NULL, 0);
        printf("cycle %d: device 0x%llx transport \"%s\" virtual %s\n", cycle, (unsigned long long)id, transport_text,
               virt == kCFBooleanTrue ? "yes" : virt == kCFBooleanFalse ? "no" : "(none)");
        if (virt) CFRelease(virt);
        int attached = 0, sims = 0, configured = 0, waited = 0;
        for (; waited < 200 && !(configured = driver_state(service, &attached, &sims)); ++waited) usleep(100000);
        printf("cycle %d: device 0x%llx driver %s configured %s after %d ms; simulator+actuator %d; feature writes %u reads %u\n",
               cycle, (unsigned long long)id, attached ? "attached" : "absent", configured ? "yes" : "no", waited * 100, sims,
               feature_writes, feature_reads);
        if (!configured) ++failures;
        sleep((unsigned)hold);
        driver_state(service, &attached, &sims);
        printf("cycle %d: before cancel simulator+actuator %d\n", cycle, sims);
        IOHIDUserDeviceCancel(device);
        long late = dispatch_semaphore_wait(cancelled, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
        int gone = 0;
        for (int i = 0; i < 100 && !gone; ++i) {
            CFMutableDictionaryRef m = IORegistryEntryIDMatching(id);
            io_service_t still = IOServiceGetMatchingService(MACH_PORT_NULL, m);
            gone = !still;
            if (still) { IOObjectRelease(still); usleep(100000); }
        }
        printf("cycle %d: cancelled %s; device %s\n", cycle, late ? "timeout" : "yes", gone ? "removed" : "still registered after 10 s");
        if (late || !gone) ++failures;
        IOObjectRelease(service);
        CFRelease(device);
        if (cycle < cycles) sleep(2);
    }
    CFRelease(descriptor);
    printf("ble-sim: %d cycles, %d failures\n", cycles, failures);
    return failures ? 1 : 0;
}

// Passive, bounded report observer. IOHIDManager opens non-exclusively.
static void observe_report(void *context, IOReturn result, void *sender,
                           IOHIDReportType type, uint32_t report_id,
                           uint8_t *report, CFIndex length, uint64_t report_timestamp) {
    (void)context;
    if (result != kIOReturnSuccess || type != kIOHIDReportTypeInput || report_id != 0x81)
        return;
    IOHIDDeviceRef device = (IOHIDDeviceRef)sender;
    CFTypeRef transport = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDTransportKey));
    if (!transport || CFGetTypeID(transport) != CFStringGetTypeID() ||
        !CFStringFind((CFStringRef)transport, CFSTR("Bluetooth"), kCFCompareCaseInsensitive).length)
        return;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    uint64_t now = mach_absolute_time();
    uint64_t us = (uint64_t)((__uint128_t)now * tb.numer / tb.denom / 1000);
    uint64_t source_us = (uint64_t)((__uint128_t)report_timestamp * tb.numer / tb.denom / 1000);
    printf("report uptime_us=%llu callback_us=%llu id=%u length=%ld bytes=", (unsigned long long)source_us, (unsigned long long)us, report_id, (long)length);
    for (CFIndex i = 0; i < length && i < 64; ++i) printf("%02x", report[i]);
    if (length > 64) printf("...");
    putchar('\n');
}
static unsigned observed_matches;
static void observe_match(void *context, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)context; (void)sender;
    if (result != kIOReturnSuccess) return;
    CFTypeRef transport = IOHIDDeviceGetProperty(device, CFSTR(kIOHIDTransportKey));
    if (transport && CFGetTypeID(transport) == CFStringGetTypeID() &&
        CFStringFind((CFStringRef)transport, CFSTR("Bluetooth"), kCFCompareCaseInsensitive).length) {
        ++observed_matches;
        printf("matched Flex BLE touchpad device\n");
    }
}
static void observe_stop(CFRunLoopTimerRef timer, void *info) {
    (void)timer; (void)info; CFRunLoopStop(CFRunLoopGetCurrent());
}
static int observe(int seconds) {
    IOHIDManagerRef manager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    if (!manager) return 1;
    int vid = 0x045e, pid = 0x0c7a, page = 0x0d, usage = 0x05;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &vid);
    CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFNumberRef pg = CFNumberCreate(NULL, kCFNumberIntType, &page);
    CFNumberRef usg = CFNumberCreate(NULL, kCFNumberIntType, &usage);
    const void *keys[] = {CFSTR(kIOHIDVendorIDKey), CFSTR(kIOHIDProductIDKey), CFSTR(kIOHIDDeviceUsagePageKey), CFSTR(kIOHIDDeviceUsageKey)};
    const void *values[] = {v, p, pg, usg};
    CFDictionaryRef match = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!v || !p || !pg || !usg || !match) { if (v) CFRelease(v); if (p) CFRelease(p); if (pg) CFRelease(pg); if (usg) CFRelease(usg); if (match) CFRelease(match); CFRelease(manager); return 1; }
    IOHIDManagerSetDeviceMatching(manager, match);
    IOHIDManagerRegisterDeviceMatchingCallback(manager, observe_match, NULL);
    IOHIDManagerRegisterInputReportWithTimeStampCallback(manager, observe_report, NULL);
    IOHIDManagerScheduleWithRunLoop(manager, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOReturn result = IOHIDManagerOpen(manager, kIOHIDOptionsTypeNone);
    if (result != kIOReturnSuccess) { fprintf(stderr, "observer open failed: 0x%x\n", result); CFRelease(match); CFRelease(v); CFRelease(p); CFRelease(pg); CFRelease(usg); CFRelease(manager); return 1; }
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + seconds, 0, 0, 0, observe_stop, NULL);
    if (!timer) { IOHIDManagerClose(manager, 0); CFRelease(match); CFRelease(v); CFRelease(p); CFRelease(pg); CFRelease(usg); CFRelease(manager); return 1; }
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
    printf("observing Flex BLE report 0x81 for %d seconds\n", seconds);
    CFRunLoopRun();
    if (!observed_matches) fprintf(stderr, "no matching Flex BLE touchpad found\n");
    CFRunLoopTimerInvalidate(timer); CFRelease(timer);
    IOHIDManagerUnscheduleFromRunLoop(manager, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDManagerClose(manager, 0); CFRelease(match); CFRelease(v); CFRelease(p); CFRelease(pg); CFRelease(usg); CFRelease(manager);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "observe")) {
        char *end = NULL; long seconds = strtol(argv[2], &end, 10);
        if (!*argv[2] || *end || seconds < 1 || seconds > 120) return 2;
        return observe((int)seconds);
    }
    if (argc == 4 && !strcmp(argv[1], "set")) return set_setting(argv[2], argv[3]);
    if (argc >= 3 && argc <= 5 && !strcmp(argv[1], "ble-sim")) {
        int hold = argc > 3 ? atoi(argv[3]) : 10, cycles = argc > 4 ? atoi(argv[4]) : 1;
        if (hold < 0 || hold > 600 || cycles < 1 || cycles > 50) { fprintf(stderr, "hold 0..600 s, cycles 1..50\n"); return 2; }
        return ble_sim(argv[2], hold, cycles);
    }
    fprintf(stderr, "usage: sudo flex-touchpad-tool set <Key> <value>\n"
                    "       sudo flex-touchpad-tool observe <seconds: 1..120>\n"
                    "       sudo flex-touchpad-tool ble-sim <descriptor.hex> [hold-seconds] [cycles]\n");
    return 2;
}
