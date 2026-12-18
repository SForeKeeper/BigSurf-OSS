/*
 * #595: build the Studio Display XDR's preset objects in this process, the way WindowServer does, and print what
 * each layer answers. No injection, no entitlements: the classes are loaded from the system's own frameworks.
 *
 * 25G241 path (SkyLight): -[SLDisplayPresetDeviceManager _serviceAdded:] -> +[SLDisplayPresetDevice
 * presetDeviceWithService:] -> -initWithService: (HIDDisplayCreatePresetInterfaceWithService, HIDDisplayGetContainerID)
 * -> -resetProController (ProDisplayController(0x610, 0xae40, container) -> ProDisplayLibrary ProDisplay).
 * CoreDisplay's GetPresetCount is -[SLDisplayPresetDevice presetCount]: 0 without a ProDisplay, else its list's count.
 *
 * Layers printed, for each IOHIDDevice with usage pair {0xFF00, 0x02} and vendor 0x5AC:
 *   hid:  HIDDisplay's own preset interface (HIDDisplayCreatePresetInterfaceWithService): factory-default and active
 *         index with their NSError, the number of preset objects, and per preset valid/writable/uniqueID.
 *         With --hid-get also -[HIDDisplayPresetData get:] per preset, which SETs the current-preset selector
 *         (report 4) and reads report 5, as WindowServer's own reads do.
 *   sl:   SkyLight's SLDisplayPresetDevice: description, presetCount, activePresetIndex, factoryDefaultPresetIndex,
 *         isPresetValidAtIndex: and copyPresetAtIndex: per index.
 * Run with OS_ACTIVITY_DT_MODE=1 so the frameworks' os_log lines are mirrored to stderr from this process.
 * Exit 0 when SkyLight's presetCount is above 0.
 *
 * --manager (#595): WindowServer's lookup instead of a device built from the service. CoreDisplay's GetPresetCount
 * (0x7ff8053b85f8) asks GetPresetDevice (0x7ff8053b8634) for [pdm copyDeviceForContainer:<Display+0x380 as
 * CFUUIDBytes>] (SkyLight 0x7ff8092b5473: NSUUID from the bytes, objectForKey: on the manager's device dictionary);
 * Display+0x380 is set in complete_connect_change (0x7ff8053f02d6) from CoreDisplay_Display_CopyContainerID, the
 * "ContainerID" of __IODisplayCreateInfoDictionary = the DisplayID tag-0x29 payload of IODisplayEDID. Devices enter
 * the dictionary only from the manager's IOHIDDevice {0xFF00,0x02} match notifications (_serviceAdded:). This mode
 * starts its own +[SLDisplayPresetDeviceManager instance] the same way (startWithBlock:onQueue:), waits for the
 * arrivals, then for each Apple display prints the container WindowServer reports for it
 * (CoreDisplay_Display_CopyDisplayContainerID -> SLSCopyDisplayInfoDictionary "ContainerID"), each manager device's
 * own container, whether they match byte for byte, copyDeviceForContainer:'s result and its presetCount, and
 * WindowServer's own SLSDisplayGetPresetCount for the display. Needs the console user's session (launchctl asuser).
 * --reenumerate (with --manager): afterwards re-enumerates the display's USB device (05ac:1116 with the display's
 * kUSBContainerID; USBDeviceReEnumerate, no capture), which terminates and re-matches its HID services, the only
 * event that makes WindowServer's manager build a new preset device; then waits 20 s and prints
 * SLSDisplayGetPresetCount again. The display's USB functions (brightness, ALS, camera, audio) drop for a few
 * seconds; video is on the DisplayPort tunnel and is not touched.
 *
 * usage: sudo OS_ACTIVITY_DT_MODE=1 xdr-presets [--hid-get] 2>&1
 *        sudo launchctl asuser <uid> xdr-presets --manager [--reenumerate]
 */
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

#define SKYLIGHT "/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight"
#define HIDDISPLAY "/System/Library/PrivateFrameworks/HIDDisplay.framework/HIDDisplay"

static int respond(id o, const char *sel) { return o && [o respondsToSelector:sel_registerName(sel)]; }

static void hidLayer(io_service_t s, int get) {
    typedef CFTypeRef (*CreateFn)(io_service_t);
    CreateFn create = (CreateFn)dlsym(dlopen(HIDDISPLAY, RTLD_LAZY), "HIDDisplayCreatePresetInterfaceWithService");
    if (!create) { printf("hid: HIDDisplayCreatePresetInterfaceWithService missing\n"); return; }
    id iface = (__bridge_transfer id)create(s);
    printf("hid: interface %s\n", iface ? [[iface description] UTF8String] : "nil");
    if (!iface) return;
    NSError *e = nil;
    if (respond(iface, "getFactoryDefaultPresetIndex:")) {
        NSInteger v = ((NSInteger (*)(id, SEL, NSError **))objc_msgSend)(iface, sel_registerName("getFactoryDefaultPresetIndex:"), &e);
        printf("hid: factory-default %ld error %s\n", (long)v, e ? [[e description] UTF8String] : "nil");
    }
    e = nil;
    if (respond(iface, "getActivePresetIndex:")) {
        NSInteger v = ((NSInteger (*)(id, SEL, NSError **))objc_msgSend)(iface, sel_registerName("getActivePresetIndex:"), &e);
        printf("hid: active %ld error %s\n", (long)v, e ? [[e description] UTF8String] : "nil");
    }
    NSArray *presets = respond(iface, "presets") ? ((id (*)(id, SEL))objc_msgSend)(iface, sel_registerName("presets")) : nil;
    printf("hid: presets %lu\n", (unsigned long)presets.count);
    for (NSUInteger i = 0; i < presets.count; ++i) {
        id p = presets[i];
        BOOL valid = respond(p, "valid") && ((BOOL (*)(id, SEL))objc_msgSend)(p, sel_registerName("valid"));
        BOOL writable = respond(p, "writable") && ((BOOL (*)(id, SEL))objc_msgSend)(p, sel_registerName("writable"));
        id uid = respond(p, "uniqueID") ? ((id (*)(id, SEL))objc_msgSend)(p, sel_registerName("uniqueID")) : nil;
        printf("hid: preset %lu valid %d writable %d uniqueID %s\n", (unsigned long)i, valid, writable,
               uid ? [[uid description] UTF8String] : "nil");
        if (get && respond(p, "get:")) {
            NSError *ge = nil;
            id d = ((id (*)(id, SEL, NSError **))objc_msgSend)(p, sel_registerName("get:"), &ge);
            printf("hid: preset %lu get keys %s error %s\n", (unsigned long)i,
                   d ? [[[(NSDictionary *)d allKeys] componentsJoinedByString:@","] UTF8String] : "nil",
                   ge ? [[ge description] UTF8String] : "nil");
        }
    }
}

static int slLayer(io_service_t s) {
    dlopen(SKYLIGHT, RTLD_LAZY);
    Class c = objc_getClass("SLDisplayPresetDevice");
    if (!c) { printf("sl: SLDisplayPresetDevice missing\n"); return 0; }
    id dev = ((id (*)(Class, SEL, io_service_t))objc_msgSend)(c, sel_registerName("presetDeviceWithService:"), s);
    printf("sl: device %s\n", dev ? [[dev description] UTF8String] : "nil");
    if (!dev) return 0;
    const int count = ((int (*)(id, SEL))objc_msgSend)(dev, sel_registerName("presetCount"));
    const int active = ((int (*)(id, SEL))objc_msgSend)(dev, sel_registerName("activePresetIndex"));
    const int factory = ((int (*)(id, SEL))objc_msgSend)(dev, sel_registerName("factoryDefaultPresetIndex"));
    printf("sl: presetCount %d activePresetIndex %d factoryDefaultPresetIndex %d\n", count, active, factory);
    for (int i = 0; i < count; ++i) {
        BOOL valid = ((BOOL (*)(id, SEL, long))objc_msgSend)(dev, sel_registerName("isPresetValidAtIndex:"), (long)i);
        CFTypeRef p = ((CFTypeRef (*)(id, SEL, long))objc_msgSend)(dev, sel_registerName("copyPresetAtIndex:"), (long)i);
        NSString *desc = p ? [(__bridge id)p description] : @"nil";
        printf("sl: preset %d valid %d %s\n", i, valid, [[desc stringByReplacingOccurrencesOfString:@"\n" withString:@" "] UTF8String]);
        if (p) CFRelease(p);
    }
    return count;
}

#define COREDISPLAY "/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay"

static void uuidBytes(CFUUIDRef u, uint8_t out[16]) {
    CFUUIDBytes b = CFUUIDGetUUIDBytes(u);
    memcpy(out, &b, 16);
}
static void printBytes(const char *label, const uint8_t b[16]) {
    printf("%s", label);
    for (int i = 0; i < 16; ++i) printf("%02x", b[i]);
}
static CFUUIDRef asUuid(CFTypeRef v) {
    if (!v) return NULL;
    if (CFGetTypeID(v) == CFUUIDGetTypeID()) return (CFUUIDRef)CFRetain(v);
    if (CFGetTypeID(v) == CFStringGetTypeID()) return CFUUIDCreateFromString(NULL, (CFStringRef)v);
    id o = (__bridge id)v;
    if ([o isKindOfClass:[NSUUID class]]) return CFUUIDCreateFromString(NULL, (__bridge CFStringRef)[o UUIDString]);
    return NULL;
}
static int wsPresetCount(CGDirectDisplayID d) {
    typedef int (*Fn)(CGDirectDisplayID);
    Fn f = (Fn)dlsym(dlopen(SKYLIGHT, RTLD_LAZY), "SLSDisplayGetPresetCount");
    return f ? f(d) : -2;
}

/* The display's USB device: IOUSBHostDevice 05ac:1116 whose own kUSBContainerID is `want`. */
static IOReturn reenumerate(const uint8_t want[16]) {
    NSDictionary *m = @{@kIOProviderClassKey: @"IOUSBHostDevice", @"idVendor": @0x5AC, @"idProduct": @0x1116};
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, (__bridge_retained CFDictionaryRef)m, &it)) return kIOReturnNotFound;
    io_service_t s;
    IOReturn r = kIOReturnNotFound;
    while ((s = IOIteratorNext(it))) {
        CFTypeRef c = IORegistryEntryCreateCFProperty(s, CFSTR("kUSBContainerID"), NULL, 0);
        CFUUIDRef u = asUuid(c);
        uint8_t b[16] = {0};
        if (u) uuidBytes(u, b);
        if (u && !memcmp(b, want, 16) && r == kIOReturnNotFound) {
            IOCFPlugInInterface **plug = NULL;
            SInt32 score = 0;
            IOUSBDeviceInterface650 **dev = NULL;
            r = IOCreatePlugInInterfaceForService(s, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
            if (!r && plug) {
                (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&dev);
                IODestroyPlugInInterface(plug);
            }
            if (dev) {
                IOReturn o = (*dev)->USBDeviceOpen(dev);
                r = (*dev)->USBDeviceReEnumerate(dev, 0);
                printf("reenumerate: open 0x%x USBDeviceReEnumerate 0x%x\n", o, r);
                if (!o) (*dev)->USBDeviceClose(dev);
                (*dev)->Release(dev);
            } else if (!r) {
                r = kIOReturnUnsupported;
            }
        }
        if (u) CFRelease(u);
        if (c) CFRelease(c);
        IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return r;
}

/* The step the _windowserver uid could fail at: opening the preset HID device and reading report 3 as this uid. */
static void uidStep(void) {
    printf("uid %u euid %u\n", getuid(), geteuid());
    NSDictionary *match = @{@kIOProviderClassKey: @kIOHIDDeviceKey, @kIOHIDDeviceUsagePageKey: @0xFF00,
                            @kIOHIDDeviceUsageKey: @0x02, @kIOHIDVendorIDKey: @0x5AC};
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, (__bridge_retained CFDictionaryRef)match, &it)) return;
    for (io_service_t s; (s = IOIteratorNext(it)); IOObjectRelease(s)) {
        IOHIDDeviceRef h = IOHIDDeviceCreate(kCFAllocatorDefault, s);
        const IOReturn open = h ? IOHIDDeviceOpen(h, kIOHIDOptionsTypeNone) : kIOReturnNoDevice;
        uint8_t buf[16] = {0};
        CFIndex len = sizeof buf;
        const IOReturn get = open ? open : IOHIDDeviceGetReport(h, kIOHIDReportTypeFeature, 3, buf, &len);
        printf("uid-step service 0x%x create %s open 0x%x report3 0x%x len %ld\n", s, h ? "ok" : "nil", open, get,
               (long)(get ? 0 : len));
        if (h && !open) IOHIDDeviceClose(h, kIOHIDOptionsTypeNone);
        if (h) CFRelease(h);
    }
    IOObjectRelease(it);
}

static int managerMode(int reenum) {
    uidStep();
    dlopen(SKYLIGHT, RTLD_LAZY);
    typedef CFUUIDRef (*CopyFn)(CGDirectDisplayID);
    typedef CFDictionaryRef (*InfoFn)(CGDirectDisplayID);
    CopyFn copyContainer = (CopyFn)dlsym(dlopen(COREDISPLAY, RTLD_LAZY), "CoreDisplay_Display_CopyDisplayContainerID");
    InfoFn info = (InfoFn)dlsym(dlopen(SKYLIGHT, RTLD_LAZY), "SLSCopyDisplayInfoDictionary");
    Class mc = objc_getClass("SLDisplayPresetDeviceManager");
    id mgr = mc ? ((id (*)(Class, SEL))objc_msgSend)(mc, sel_registerName("instance")) : nil;
    printf("manager: %s\n", mgr ? [[mgr description] UTF8String] : "missing");
    if (!mgr) return 1;
    __block int arrivals = 0;
    void (^block)(id, BOOL) = ^(id dev, BOOL added) {
        ++arrivals;
        printf("manager: device %s %s\n", added ? "added" : "removed", dev ? [[dev description] UTF8String] : "nil");
    };
    ((void (*)(id, SEL, id, dispatch_queue_t))objc_msgSend)(mgr, sel_registerName("startWithBlock:onQueue:"), block,
                                                             dispatch_get_main_queue());
    for (int i = 0; i < 50; ++i) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
    NSArray *devs = respond(mgr, "copyDevices") ? ((id (*)(id, SEL))objc_msgSend)(mgr, sel_registerName("copyDevices")) : nil;
    if ([devs isKindOfClass:[NSDictionary class]]) devs = [(NSDictionary *)devs allValues];
    printf("manager: arrivals %d devices %lu\n", arrivals, (unsigned long)devs.count);
    uint32_t n = 0;
    CGDirectDisplayID ids[8];
    CGGetOnlineDisplayList(8, ids, &n);
    int found = 0, wsBefore = -1;
    uint8_t want[16] = {0};
    for (uint32_t k = 0; k < n; ++k) {
        if (CGDisplayVendorNumber(ids[k]) != 0x610) continue;
        CFTypeRef raw = copyContainer ? (CFTypeRef)copyContainer(ids[k]) : NULL;
        CFUUIDRef c = asUuid(raw);
        if (raw) printf("display 0x%x CopyDisplayContainerID type %s\n", ids[k],
                        [NSStringFromClass([(__bridge id)raw class]) UTF8String]);
        if (raw) CFRelease(raw);
        CFDictionaryRef d = info ? info(ids[k]) : NULL;
        CFUUIDRef ci = d ? asUuid(CFDictionaryGetValue(d, CFSTR("ContainerID"))) : NULL;
        uint8_t a[16] = {0}, b[16] = {0};
        if (c) uuidBytes(c, a);
        if (ci) uuidBytes(ci, b);
        printf("display 0x%x product 0x%x", ids[k], CGDisplayModelNumber(ids[k]));
        printBytes(" ws-container ", a);
        printBytes(" info-container ", b);
        printf(" %s\n", c ? "" : "(CopyDisplayContainerID nil)");
        for (id dev in devs) {
            CFTypeRef dc = respond(dev, "copyCFContainerId")
                               ? ((CFTypeRef (*)(id, SEL))objc_msgSend)(dev, sel_registerName("copyCFContainerId")) : NULL;
            CFUUIDRef du = asUuid(dc);
            uint8_t e[16] = {0};
            if (du) uuidBytes(du, e);
            printBytes("  device-container ", e);
            printf(" match %s\n", c && du && !memcmp(a, e, 16) ? "yes" : "no");
            if (du) CFRelease(du);
            if (dc) CFRelease(dc);
        }
        id hit = nil;
        if (c) {
            CFUUIDBytes ub = CFUUIDGetUUIDBytes(c);
            hit = ((id (*)(id, SEL, CFUUIDBytes))objc_msgSend)(mgr, sel_registerName("copyDeviceForContainer:"), ub);
        }
        const int cnt = hit ? ((int (*)(id, SEL))objc_msgSend)(hit, sel_registerName("presetCount")) : -1;
        wsBefore = wsPresetCount(ids[k]);
        printf("  copyDeviceForContainer %s presetCount %d; WindowServer SLSDisplayGetPresetCount %d\n",
               hit ? "found" : "nil", cnt, wsBefore);
        if (cnt > 0) found = 1;
        if (c) { memcpy(want, a, 16); CFRelease(c); }
        if (ci) CFRelease(ci);
        if (d) CFRelease(d);
        if (reenum && want[0] | want[1] | want[2]) {
            printf("reenumerate: rc 0x%x\n", reenumerate(want));
            for (int i = 0; i < 200; ++i) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
            printf("  after re-enumeration: WindowServer SLSDisplayGetPresetCount %d (was %d), arrivals here %d\n",
                   wsPresetCount(ids[k]), wsBefore, arrivals);
        }
    }
    return found ? 0 : 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 2 && !strcmp(argv[1], "--manager")) {
            if (argc > 3 || (argc == 3 && strcmp(argv[2], "--reenumerate"))) {
                fprintf(stderr, "usage: xdr-presets --manager [--reenumerate]\n");
                return 2;
            }
            setvbuf(stdout, NULL, _IOLBF, 0);
            return managerMode(argc == 3);
        }
        int get = argc == 2 && !strcmp(argv[1], "--hid-get");
        if (argc > 2 || (argc == 2 && !get)) { fprintf(stderr, "usage: xdr-presets [--hid-get] | --manager [--reenumerate]\n"); return 2; }
        setvbuf(stdout, NULL, _IOLBF, 0);
        NSDictionary *match = @{@kIOProviderClassKey: @kIOHIDDeviceKey, @kIOHIDDeviceUsagePageKey: @0xFF00,
                                @kIOHIDDeviceUsageKey: @0x02, @kIOHIDVendorIDKey: @0x5AC};
        io_iterator_t it;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, (__bridge_retained CFDictionaryRef)match, &it)) return 1;
        io_service_t s;
        int devices = 0, best = 0;
        while ((s = IOIteratorNext(it))) {
            uint64_t rid = 0;
            IORegistryEntryGetRegistryEntryID(s, &rid);
            printf("preset-device 0x%llx\n", (unsigned long long)rid);
            hidLayer(s, get);
            const int n = slLayer(s);
            if (n > best) best = n;
            IOObjectRelease(s);
            ++devices;
        }
        IOObjectRelease(it);
        printf("preset-devices %d sl-presetCount-max %d\n", devices, best);
        return best > 0 ? 0 : 1;
    }
}
