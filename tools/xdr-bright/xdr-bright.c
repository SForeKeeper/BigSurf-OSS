/*
 * #107: read and set an Apple external display's brightness over its USB HID "monitor control" interface, the way
 * macOS 26.7.1 (25G241) does it, and show each link of macOS's own brightness chain for that display.
 *
 * The chain (25G241, read from the binaries):
 *   corebrightnessd: -[BLControl updateDisplaySet:] makes a CBDisplayContainerMacOS per online display;
 *     -[CBDisplayModuleMacOS initWithDisplayID:andQueue:] -> DSDeviceNew(displayID): DSGetCGSService
 *     (CoreDisplay_GetServiceIDForDisplayID -> IOFramebuffer), then DSIICDeviceNew (IODisplayCopyParameters on that
 *     framebuffer's IODisplay; kept only when it maps at least one report), else DSHIDDeviceNew ->
 *     CoreDisplay_CopyDisplayContainerID(framebuffer) -> DSHIDDeviceNewExt(containerID): IOHIDDevice matching
 *     DeviceUsagePage 0x80 / DeviceUsage 0x01 whose kUSBContainerID (searched up the IOService plane) equals the
 *     container ID; IOHIDDeviceOpen; the Feature element 0x82/0x10 (VESA virtual controls, brightness).
 *     DisplayServicesCanChangeBrightness = DSDeviceHasReport(device, 0x82, 0x10).
 *   CoreDisplay (WindowServer): CoreDisplay::Display::InitializeBrightnessControl -> CoreDisplay_CopyDisplayContainerID
 *     -> DSBrightnessExternalCreate(containerID) (DSExternalDisplay.framework): the same HID lookup (30 tries,
 *     100 ms apart), brightness Feature element 0x82/0x10 and duration Feature element 0x0F/0x50, set and read
 *     through IOHIDTransactions.
 *   The container ID is CoreDisplay's _IODisplayCreateInfoDictionary "ContainerID": the 16-byte payload of the
 *     DisplayID (extension tag 0x70) Container ID data block (tag 0x29, revision 0, length 16) in IODisplayEDID.
 *
 * This tool uses the same lookup and the same elements. For the Studio Display XDR (05ac:1116, interface 14) the
 * descriptor makes Feature report 1 seven bytes: report ID 1, brightness u32 LE (logical 400..60000, unit cd/m^2,
 * exponent -2), transition duration u16 LE (0..20000 ms). The kernel builds the report from the element values.
 *
 * usage: xdr-bright probe            every link above, read-only (run in the console user's session for the
 *                                    CoreGraphics/DisplayServices part: sudo launchctl asuser <uid> ./xdr-bright probe)
 *        xdr-bright get              "brightness <raw> min <min> max <max> nits <n> percent <p>"
 *        xdr-bright set <P>%|raw:<N> [ms:<D>]
 *                                    sets the brightness (percent of the logical range, or a raw value) with a
 *                                    transition of D ms (default 0), then prints the "get" line read back
 *        xdr-bright usb-status       read-only, no root: every USB device with the display's container ID (and 05ac
 *                                    devices on the same root port), the chain up to the host controller's PCI
 *                                    function, each hub port's port-status decoded with its statistics and child, a
 *                                    hub GET_PORT_STATUS for a connected port without a device ("stuck"), and the
 *                                    monitor-control HID devices
 *        xdr-bright usb-recover [--method=1|2|3]
 *                                    when the HID device is missing behind a stuck port of a hub with the display's
 *                                    container ID: 1 re-enumerate that hub (capture + release), 2 power-cycle (or
 *                                    reset) the stuck port on the captured hub, 3 re-enumerate the display's USB
 *                                    device above the hub; least invasive first, stops when a device appears behind
 *                                    the port (10 s poll, then 10 s for the HID). Methods that act need root. Refuses
 *                                    ("no matching hub") unless the hub's own kUSBContainerID is the display's and
 *                                    nothing below it has another container ID or is block storage.
 *        xdr-bright preset-reports [dir]  read-only, no root: #595, each {0xFF00,0x02} preset device's container, its
 *                                    0xFF20 element count and one GET_REPORT of Feature reports 3, 4, 5 and 14
 * Exit 0 on success, 1 when the device, its element or a call fails (usb-recover: no HID device at the end), 2 on
 * usage errors.
 *
 * build: tools/xdr-bright/build.sh (x86_64, macOS 26.0, ad-hoc signed; no developer tools needed where it runs)
 */
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#include <IOKit/usb/IOUSBLib.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { kPageMonitor = 0x80, kUsageMonitorControl = 0x01, kPageVesa = 0x82, kUsageBrightness = 0x10,
       kPagePid = 0x0F, kUsageDuration = 0x50 };

typedef struct {
    IOHIDDeviceRef dev;
    io_service_t service;
    IOHIDElementRef brightness; /* Feature 0x82/0x10 */
    IOHIDElementRef duration;   /* Feature 0x0F/0x50, may be NULL */
    CFUUIDRef container;
} Hid;

static void *sym(const char *lib, const char *name) {
    void *h = dlopen(lib, RTLD_LAZY);
    return h ? dlsym(h, name) : NULL;
}
#define CD "/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay"
#define DS "/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices"

static void printCF(const char *label, CFTypeRef v) {
    char buf[512] = "(null)";
    if (v) {
        CFStringRef s = CFGetTypeID(v) == CFUUIDGetTypeID() ? CFUUIDCreateString(NULL, v) : CFCopyDescription(v);
        CFStringGetCString(s, buf, sizeof buf, kCFStringEncodingUTF8);
        CFRelease(s);
    }
    printf("%s%s", label, buf);
}

static CFUUIDRef usbContainer(io_service_t s) {
    CFTypeRef v = IORegistryEntrySearchCFProperty(s, kIOServicePlane, CFSTR("kUSBContainerID"), NULL,
                                                  kIORegistryIterateRecursively | kIORegistryIterateParents);
    CFUUIDRef u = NULL;
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) u = CFUUIDCreateFromString(NULL, v);
    if (v) CFRelease(v);
    return u;
}

static int exponent(IOHIDElementRef e) {
    int x = (int)(IOHIDElementGetUnitExponent(e) & 0xF);
    return x > 7 ? x - 16 : x;
}

/* The elements DSBrightnessExternalCreate keeps; returns 0 when the brightness element is missing. */
static int findElements(Hid *h, int verbose) {
    CFArrayRef els = IOHIDDeviceCopyMatchingElements(h->dev, NULL, kIOHIDOptionsTypeNone);
    if (!els) return 0;
    for (CFIndex i = 0; i < CFArrayGetCount(els); ++i) {
        IOHIDElementRef e = (IOHIDElementRef)CFArrayGetValueAtIndex(els, i);
        uint32_t page = IOHIDElementGetUsagePage(e), usage = IOHIDElementGetUsage(e);
        IOHIDElementType type = IOHIDElementGetType(e);
        int want = (page == kPageVesa && usage == kUsageBrightness) || (page == kPagePid && usage == kUsageDuration);
        if (verbose && want)
            printf("  element page 0x%x usage 0x%x type %d report %u size %u min %ld max %ld unit 0x%x exp %d\n",
                   page, usage, (int)type, IOHIDElementGetReportID(e), IOHIDElementGetReportSize(e),
                   (long)IOHIDElementGetLogicalMin(e), (long)IOHIDElementGetLogicalMax(e),
                   IOHIDElementGetUnit(e), exponent(e));
        if (type != kIOHIDElementTypeFeature) continue;
        if (page == kPageVesa && usage == kUsageBrightness && !h->brightness) h->brightness = (IOHIDElementRef)CFRetain(e);
        if (page == kPagePid && usage == kUsageDuration && !h->duration) h->duration = (IOHIDElementRef)CFRetain(e);
    }
    CFRelease(els);
    return h->brightness != NULL;
}

/* Every IOHIDDevice DSHIDDeviceNewExt would consider (usage page 0x80, usage 1). */
static int monitorDevices(Hid *out, int max) {
    CFMutableDictionaryRef m = IOServiceMatching(kIOHIDDeviceKey);
    int page = kPageMonitor, usage = kUsageMonitorControl, n = 0;
    CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page), u = CFNumberCreate(NULL, kCFNumberIntType, &usage);
    CFDictionarySetValue(m, CFSTR(kIOHIDDeviceUsagePageKey), p);
    CFDictionarySetValue(m, CFSTR(kIOHIDDeviceUsageKey), u);
    CFRelease(p); CFRelease(u);
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, m, &it) != KERN_SUCCESS) return 0;
    io_service_t s;
    while ((s = IOIteratorNext(it))) {
        if (n == max) { IOObjectRelease(s); continue; }
        memset(&out[n], 0, sizeof out[n]);
        out[n].service = s;
        out[n].container = usbContainer(s);
        ++n;
    }
    IOObjectRelease(it);
    return n;
}

static int openHid(Hid *h, int verbose) {
    h->dev = IOHIDDeviceCreate(NULL, h->service);
    if (!h->dev) { printf("  IOHIDDeviceCreate failed\n"); return 0; }
    IOReturn r = IOHIDDeviceOpen(h->dev, kIOHIDOptionsTypeNone);
    if (verbose || r) printf("  IOHIDDeviceOpen 0x%x\n", r);
    if (r) return 0;
    if (!findElements(h, verbose)) { printf("  no Feature element 0x82/0x10\n"); return 0; }
    return 1;
}

static int readBrightness(Hid *h, long *raw) {
    IOHIDTransactionRef t = IOHIDTransactionCreate(NULL, h->dev, kIOHIDTransactionDirectionTypeInput, 0);
    if (!t) return 0;
    IOHIDTransactionAddElement(t, h->brightness);
    IOReturn r = IOHIDTransactionCommit(t);
    IOHIDValueRef v = r ? NULL : IOHIDTransactionGetValue(t, h->brightness, 0);
    if (v) *raw = (long)IOHIDValueGetIntegerValue(v);
    CFRelease(t);
    if (r) printf("  input transaction 0x%x\n", r);
    return v != NULL;
}

static void printGet(Hid *h, long raw) {
    long lo = (long)IOHIDElementGetLogicalMin(h->brightness), hi = (long)IOHIDElementGetLogicalMax(h->brightness);
    double scale = 1.0;
    for (int x = exponent(h->brightness); x < 0; ++x) scale /= 10.0;
    for (int x = exponent(h->brightness); x > 0; --x) scale *= 10.0;
    printf("brightness %ld min %ld max %ld nits %.2f percent %.1f\n", raw, lo, hi, raw * scale,
           hi > lo ? 100.0 * (double)(raw - lo) / (double)(hi - lo) : 0.0);
}

static int writeBrightness(Hid *h, long raw, long ms) {
    IOHIDTransactionRef t = IOHIDTransactionCreate(NULL, h->dev, kIOHIDTransactionDirectionTypeOutput, 0);
    if (!t) return 0;
    uint64_t now = mach_absolute_time();
    IOHIDTransactionAddElement(t, h->brightness);
    IOHIDValueRef v = IOHIDValueCreateWithIntegerValue(NULL, h->brightness, now, raw);
    IOHIDTransactionSetValue(t, h->brightness, v, 0);
    CFRelease(v);
    if (h->duration) {
        IOHIDTransactionAddElement(t, h->duration);
        v = IOHIDValueCreateWithIntegerValue(NULL, h->duration, now, ms);
        IOHIDTransactionSetValue(t, h->duration, v, 0);
        CFRelease(v);
    }
    IOReturn r = IOHIDTransactionCommit(t);
    CFRelease(t);
    printf("set %ld ms %ld result 0x%x\n", raw, ms, r);
    return r == kIOReturnSuccess;
}

/* The device for the display: the one whose kUSBContainerID equals a display's container ID, else the only one. */
static int pickDevice(Hid *h) {
    Hid all[8];
    int n = monitorDevices(all, 8), pick = -1;
    CFUUIDRef (*copyFb)(io_service_t) = (CFUUIDRef (*)(io_service_t))sym(CD, "CoreDisplay_CopyDisplayContainerID");
    io_iterator_t it;
    if (copyFb && IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it) == KERN_SUCCESS) {
        io_service_t fb;
        while ((fb = IOIteratorNext(it))) {
            CFUUIDRef c = copyFb(fb);
            for (int i = 0; c && i < n && pick < 0; ++i)
                if (all[i].container && CFEqual(all[i].container, c)) pick = i;
            if (c) CFRelease(c);
            IOObjectRelease(fb);
        }
        IOObjectRelease(it);
    }
    if (pick < 0 && n == 1) pick = 0;
    for (int i = 0; i < n; ++i)
        if (i != pick) { IOObjectRelease(all[i].service); if (all[i].container) CFRelease(all[i].container); }
    if (pick < 0) { printf("no monitor-control HID device (%d found)\n", n); return 0; }
    *h = all[pick];
    return openHid(h, 0);
}

static void probe(void) {
    CFUUIDRef (*copyFb)(io_service_t) = (CFUUIDRef (*)(io_service_t))sym(CD, "CoreDisplay_CopyDisplayContainerID");
    CFUUIDRef (*copyId)(CGDirectDisplayID) =
        (CFUUIDRef (*)(CGDirectDisplayID))sym(CD, "CoreDisplay_Display_CopyDisplayContainerID");
    uint64_t (*serviceId)(CGDirectDisplayID) = (uint64_t (*)(CGDirectDisplayID))sym(CD, "CoreDisplay_GetServiceIDForDisplayID");
    bool (*canChange)(CGDirectDisplayID) = (bool (*)(CGDirectDisplayID))sym(DS, "DisplayServicesCanChangeBrightness");
    int (*getB)(CGDirectDisplayID, float *) = (int (*)(CGDirectDisplayID, float *))sym(DS, "DisplayServicesGetBrightness");
    printf("symbols CopyDisplayContainerID %d Display_CopyDisplayContainerID %d GetServiceIDForDisplayID %d "
           "CanChangeBrightness %d GetBrightness %d\n", !!copyFb, !!copyId, !!serviceId, !!canChange, !!getB);

    /* 1. Framebuffers as corebrightnessd sees them: container ID from the EDID, IODisplay parameters (IIC path). */
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it) == KERN_SUCCESS) {
        io_service_t fb;
        while ((fb = IOIteratorNext(it))) {
            io_name_t cls;
            uint64_t id = 0;
            IOObjectGetClass(fb, cls);
            IORegistryEntryGetRegistryEntryID(fb, &id);
            printf("framebuffer %s id 0x%llx", cls, (unsigned long long)id);
            CFUUIDRef c = copyFb ? copyFb(fb) : NULL;
            printCF(" container ", c);
            if (c) CFRelease(c);
            io_service_t disp = IODisplayForFramebuffer(fb, kNilOptions);
            CFTypeRef params = disp ? IORegistryEntryCreateCFProperty(disp, CFSTR(kIODisplayParametersKey), NULL, 0) : NULL;
            CFTypeRef edid = disp ? IORegistryEntryCreateCFProperty(disp, CFSTR(kIODisplayEDIDKey), NULL, 0) : NULL;
            printf(" display %d edid-bytes %ld parameters", disp != 0,
                   edid && CFGetTypeID(edid) == CFDataGetTypeID() ? (long)CFDataGetLength(edid) : -1L);
            if (params && CFGetTypeID(params) == CFDictionaryGetTypeID()) {
                CFIndex k = CFDictionaryGetCount(params);
                const void **keys = calloc((size_t)k + 1, sizeof *keys);
                CFDictionaryGetKeysAndValues(params, keys, NULL);
                for (CFIndex i = 0; i < k; ++i) printCF(" ", keys[i]);
                free(keys);
            } else {
                printf(" none");
            }
            printf("\n");
            if (params) CFRelease(params);
            if (edid) CFRelease(edid);
            if (disp) IOObjectRelease(disp);
            IOObjectRelease(fb);
        }
        IOObjectRelease(it);
    }

    /* 2. Online displays (needs the console session): service, container ID, DisplayServices' answer. */
    CGDirectDisplayID ids[8];
    uint32_t count = 0;
    CGError e = CGGetOnlineDisplayList(8, ids, &count);
    printf("online displays %u (CGError %d)\n", count, e);
    for (uint32_t i = 0; i < count; ++i) {
        float b = -1;
        int rb = getB ? getB(ids[i], &b) : -1;
        printf("display 0x%08x vendor 0x%x product 0x%x serial 0x%x builtin %d service 0x%llx", ids[i],
               CGDisplayVendorNumber(ids[i]), CGDisplayModelNumber(ids[i]), CGDisplaySerialNumber(ids[i]),
               CGDisplayIsBuiltin(ids[i]), serviceId ? (unsigned long long)serviceId(ids[i]) : 0ULL);
        CFUUIDRef c = copyId ? copyId(ids[i]) : NULL;
        printCF(" container ", c);
        if (c) CFRelease(c);
        printf(" can-change %d get %d brightness %.3f\n", canChange ? canChange(ids[i]) : -1, rb, b);
    }

    /* 3. HID devices DSHIDDeviceNewExt/DSBrightnessExternalCreate match, with their elements and current value. */
    Hid all[8];
    int n = monitorDevices(all, 8);
    printf("monitor-control HID devices %d\n", n);
    for (int i = 0; i < n; ++i) {
        uint64_t id = 0;
        IORegistryEntryGetRegistryEntryID(all[i].service, &id);
        CFTypeRef prod = IORegistryEntryCreateCFProperty(all[i].service, CFSTR(kIOHIDProductKey), NULL, 0);
        printf("hid id 0x%llx", (unsigned long long)id);
        printCF(" product ", prod);
        printCF(" kUSBContainerID ", all[i].container);
        printf("\n");
        if (prod) CFRelease(prod);
        long raw;
        if (openHid(&all[i], 1) && readBrightness(&all[i], &raw)) { printf("  "); printGet(&all[i], raw); }
        uint8_t rep[64] = {0};
        CFIndex len = sizeof rep;
        IOReturn r = all[i].dev ? IOHIDDeviceGetReport(all[i].dev, kIOHIDReportTypeFeature, 1, rep, &len) : kIOReturnNoDevice;
        printf("  feature report 1: 0x%x len %ld bytes", r, r ? 0L : (long)len);
        for (CFIndex j = 0; !r && j < len; ++j) printf(" %02x", rep[j]);
        printf("\n");
    }
}

/* ---- The display's USB functions: usb-status (read-only) and usb-recover (root for every method that acts) ---- */

typedef IOUSBDeviceInterface650 **UsbDev;
enum { kHubClass = 9, kMaxDisp = 8, kPollMs = 10000 };
/* USB 2.0 11.24: hub class requests and features. */
enum { kReqGetStatus = 0, kReqClearFeature = 1, kReqSetFeature = 3, kReqGetDescriptor = 6, kFeatPortReset = 4,
       kFeatPortPower = 8, kDescHub = 0x29, kTypeHubGet = 0xA0, kTypePortGet = 0xA3, kTypePortSet = 0x23 };

typedef struct { CFUUIDRef id[kMaxDisp]; int n; } Disp;
typedef struct {
    long hubLoc, portNum, portLoc; /* the first stuck port: connected, no device, on a hub with the display's container */
    int usb2, stuck, matched, hid;
} Scan;

static long regNum(io_registry_entry_t e, CFStringRef key, long dflt) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, key, NULL, 0);
    long r = dflt;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) {
        CFNumberGetValue(v, kCFNumberLongType, &r);
    } else if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength(v) > 0 && CFDataGetLength(v) <= 8) {
        const UInt8 *b = CFDataGetBytePtr(v);
        r = 0;
        for (CFIndex i = CFDataGetLength(v); i-- > 0;) r = (long)((unsigned long)r << 8 | b[i]); /* little endian */
    }
    if (v) CFRelease(v);
    return r;
}

static long dictNum(CFDictionaryRef d, CFStringRef key) {
    CFTypeRef v = d ? CFDictionaryGetValue(d, key) : NULL;
    long r = -1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberLongType, &r);
    return r;
}

static void regStr(io_registry_entry_t e, CFStringRef key, char *buf, size_t n) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, key, NULL, 0);
    buf[0] = 0;
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) CFStringGetCString(v, buf, (CFIndex)n, kCFStringEncodingUTF8);
    if (v) CFRelease(v);
}

static void nodeName(io_registry_entry_t e, char *buf, size_t n) {
    io_name_t name, loc;
    IORegistryEntryGetName(e, name);
    if (IORegistryEntryGetLocationInPlane(e, kIOServicePlane, loc) == KERN_SUCCESS) snprintf(buf, n, "%s@%s", name, loc);
    else snprintf(buf, n, "%s", name);
}

/* kUSBContainerID of this entry only (not searched up), the property IOUSBHostDevice publishes. */
static CFUUIDRef ownContainer(io_service_t s) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(s, CFSTR("kUSBContainerID"), NULL, 0);
    CFUUIDRef u = NULL;
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) u = CFUUIDCreateFromString(NULL, v);
    if (v) CFRelease(v);
    return u;
}

static int inDisp(const Disp *d, CFUUIDRef c) {
    for (int i = 0; c && i < d->n; ++i)
        if (CFEqual(d->id[i], c)) return 1;
    return 0;
}

static int ownMatch(const Disp *d, io_service_t s) {
    CFUUIDRef c = ownContainer(s);
    int m = inDisp(d, c);
    if (c) CFRelease(c);
    return m;
}

/* The container IDs of the external displays, found as probe and pickDevice find them (CoreDisplay, from the EDID).
   The internal panel has none, or the all-ones UUID; neither names a USB device. */
static void displayIds(Disp *d, int print) {
    CFUUIDRef (*copyFb)(io_service_t) = (CFUUIDRef (*)(io_service_t))sym(CD, "CoreDisplay_CopyDisplayContainerID");
    io_iterator_t it;
    d->n = 0;
    if (copyFb && IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it) == KERN_SUCCESS) {
        io_service_t fb;
        while ((fb = IOIteratorNext(it))) {
            CFUUIDRef c = copyFb(fb);
            CFUUIDBytes b = c ? CFUUIDGetUUIDBytes(c) : (CFUUIDBytes){0};
            int ones = 1, zeros = 1;
            for (int i = 0; i < 16; ++i) { ones &= ((UInt8 *)&b)[i] == 0xff; zeros &= ((UInt8 *)&b)[i] == 0; }
            if (c && !ones && !zeros && !inDisp(d, c) && d->n < kMaxDisp) {
                io_name_t cls;
                uint64_t id = 0;
                IOObjectGetClass(fb, cls);
                IORegistryEntryGetRegistryEntryID(fb, &id);
                if (print) { printCF("display container ", c); printf(" framebuffer %s id 0x%llx\n", cls, (unsigned long long)id); }
                d->id[d->n++] = (CFUUIDRef)CFRetain(c);
            }
            if (c) CFRelease(c);
            IOObjectRelease(fb);
        }
        IOObjectRelease(it);
    }
    if (print && !d->n) printf("display containers 0 (no external display with a DisplayID container ID)\n");
}

/* IOUSBHostFamilyDefinitions.h tIOUSBHostPortStatus, the value IOUSBHostPort publishes as "port-status". It has no
   power bit; the hub's own wPortStatus (GET_PORT_STATUS, printed for stuck ports) has one. */
static void printPortStatus(long st) {
    static const char *type[] = {"standard", "captive", "internal", "accessory", "expresscard", "type-c", "unknown"};
    static const char *speed[] = {"none", "full", "low", "high", "super", "super+", "super+x2", "other"};
    if (st < 0) { printf(" port-status none"); return; }
    unsigned t = (unsigned)(st & kIOUSBHostPortStatusPortTypeMask) >> kIOUSBHostPortStatusPortTypePhase;
    unsigned s = (unsigned)(st & kIOUSBHostPortStatusConnectedSpeedMask) >> kIOUSBHostPortStatusConnectedSpeedPhase;
    printf(" port-status %ld (0x%04lx: type %s, connected %s, enabled %d, suspended %d, over-current %d, resetting %d,"
           " test-mode %d)", st, st, t < 7 ? type[t] : "?", speed[s & 7], !!(st & kIOUSBHostPortStatusEnabled),
           !!(st & kIOUSBHostPortStatusSuspended), !!(st & kIOUSBHostPortStatusOvercurrent),
           !!(st & kIOUSBHostPortStatusResetting), !!(st & kIOUSBHostPortStatusTestMode));
}

static int isPort(io_registry_entry_t e) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, CFSTR(kUSBHostPortPropertyStatus), NULL, 0);
    if (v) CFRelease(v);
    return v != NULL;
}

static void printPort(io_registry_entry_t p, const char *indent) {
    char nm[160];
    io_name_t cls;
    nodeName(p, nm, sizeof nm);
    IOObjectGetClass(p, cls);
    printf("%sport %s (%s) number %ld location 0x%08lx", indent, nm, cls, regNum(p, CFSTR("port"), -1),
           regNum(p, CFSTR("locationID"), -1));
    printPortStatus(regNum(p, CFSTR(kUSBHostPortPropertyStatus), -1));
    CFTypeRef st = IORegistryEntryCreateCFProperty(p, CFSTR("port-statistics"), NULL, 0);
    if (st && CFGetTypeID(st) == CFDictionaryGetTypeID())
        printf(" connects %ld address-failures %ld enumeration-failures %ld over-currents %ld",
               dictNum(st, CFSTR("kPortStatConnectCount")), dictNum(st, CFSTR("kPortStatAddressFailureCount")),
               dictNum(st, CFSTR("kPortStatEnumerationFailureCount")), dictNum(st, CFSTR("kPortStatOverCurrentCount")));
    if (st) CFRelease(st);
    printf("\n");
}

static void printDevice(io_service_t s, const char *indent, const char *why) {
    char nm[160];
    nodeName(s, nm, sizeof nm);
    printf("%sdevice %s %04lx:%04lx location 0x%08lx class %ld address %ld link %ld Mbps", indent, nm,
           regNum(s, CFSTR("idVendor"), 0), regNum(s, CFSTR("idProduct"), 0), regNum(s, CFSTR("locationID"), -1),
           regNum(s, CFSTR("bDeviceClass"), -1), regNum(s, CFSTR("kUSBAddress"), -1),
           regNum(s, CFSTR("UsbLinkSpeed"), 0) / 1000000);
    CFUUIDRef c = ownContainer(s);
    printCF(" container ", c);
    if (c) CFRelease(c);
    printf("%s\n", why);
}

/* The first IOUSBHostDevice child of a port (the device behind it), retained, or 0. */
static io_service_t childDevice(io_registry_entry_t port) {
    io_iterator_t it;
    io_registry_entry_t c, found = 0;
    if (IORegistryEntryGetChildIterator(port, kIOServicePlane, &it) != KERN_SUCCESS) return 0;
    while ((c = IOIteratorNext(it))) {
        if (!found && IOObjectConformsTo(c, "IOUSBHostDevice")) found = c;
        else IOObjectRelease(c);
    }
    IOObjectRelease(it);
    return found;
}

/* The chain from a device to its host controller's PCI function. Returns the first USB device above it (retained)
   in *up when asked: the "one level up" of usb-recover's method 3. */
static void walkUp(io_service_t dev, int print, io_service_t *up) {
    io_registry_entry_t e = dev, p;
    IOObjectRetain(e);
    if (up) *up = 0;
    for (int hop = 0; hop < 12 && IORegistryEntryGetParentEntry(e, kIOServicePlane, &p) == KERN_SUCCESS; ++hop) {
        IOObjectRelease(e);
        e = p;
        char nm[160], dbg[64], acpi[160];
        io_name_t cls;
        nodeName(e, nm, sizeof nm);
        IOObjectGetClass(e, cls);
        if (IOObjectConformsTo(e, "IOPCIDevice")) {
            regStr(e, CFSTR("pcidebug"), dbg, sizeof dbg);
            regStr(e, CFSTR("acpi-path"), acpi, sizeof acpi);
            if (print) printf("    up pci %s (%s) bus:dev:fn %s acpi %s\n", nm, cls, dbg, acpi);
            break;
        }
        if (isPort(e)) { if (print) printPort(e, "    up "); continue; }
        if (IOObjectConformsTo(e, "IOUSBHostDevice")) {
            if (up && !*up) { IOObjectRetain(e); *up = e; }
            if (print) printDevice(e, "    up ", "");
            continue;
        }
        long loc = regNum(e, CFSTR("locationID"), -1);
        if (print) printf("    up %s (%s) location 0x%08lx\n", nm, cls, loc);
        if (loc == -1) break; /* left the USB tree without a PCI function (not a PCI host controller) */
    }
    IOObjectRelease(e);
}

static UsbDev usbIface(io_service_t s, IOReturn *err) {
    IOCFPlugInInterface **plug = NULL;
    SInt32 score = 0;
    UsbDev u = NULL;
    *err = IOCreatePlugInInterfaceForService(s, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plug, &score);
    if (*err || !plug) { if (!*err) *err = kIOReturnError; return NULL; }
    HRESULT h = (*plug)->QueryInterface(plug, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID650), (LPVOID *)&u);
    IODestroyPlugInInterface(plug);
    if (h || !u) { *err = kIOReturnUnsupported; return NULL; }
    return u;
}

static IOReturn devReq(UsbDev u, UInt8 type, UInt8 req, UInt16 val, UInt16 idx, void *buf, UInt16 len, UInt32 *got) {
    IOUSBDevRequestTO r = {.bmRequestType = type, .bRequest = req, .wValue = val, .wIndex = idx, .wLength = len,
                           .pData = buf, .noDataTimeout = 1000, .completionTimeout = 1000};
    IOReturn e = (*u)->DeviceRequestTO(u, &r);
    if (got) *got = r.wLenDone;
    return e;
}

/* GET_PORT_STATUS on a USB 2.0 hub (a read; IOUSBLib.h: DeviceRequest needs no open). */
static void hubPortStatus(UsbDev u, long port, const char *label) {
    UInt8 b[4] = {0};
    UInt32 got = 0;
    IOReturn r = devReq(u, kTypePortGet, kReqGetStatus, 0, (UInt16)port, b, 4, &got);
    unsigned st = (unsigned)(b[0] | b[1] << 8), ch = (unsigned)(b[2] | b[3] << 8);
    printf("      %s hub GET_PORT_STATUS port %ld 0x%x", label, port, r);
    if (!r && got == 4)
        printf(" wPortStatus 0x%04x (connection %u enable %u suspend %u over-current %u reset %u power %u low-speed %u"
               " high-speed %u) wPortChange 0x%04x (c-connection %u c-enable %u c-suspend %u c-over-current %u"
               " c-reset %u)", st, st & 1, st >> 1 & 1, st >> 2 & 1, st >> 3 & 1, st >> 4 & 1, st >> 8 & 1,
               st >> 9 & 1, st >> 10 & 1, ch, ch & 1, ch >> 1 & 1, ch >> 2 & 1, ch >> 3 & 1, ch >> 4 & 1);
    printf("\n");
}

/* One port of a hub: its line, its device, and when it is stuck (connected, no device) a GET_PORT_STATUS. */
static void hubPort(io_service_t hub, io_registry_entry_t e, int match, int print, Scan *sc, UsbDev *u) {
    io_service_t c = childDevice(e);
    long st = regNum(e, CFSTR(kUSBHostPortPropertyStatus), -1);
    int connected = st > 0 && (st & kIOUSBHostPortStatusConnectedSpeedMask);
    int usb2 = IOObjectConformsTo(e, "AppleUSB20HubPort");
    if (print) printPort(e, "  ");
    if (c) {
        if (print) printDevice(c, "    -> ", "");
        IOObjectRelease(c);
    } else if (connected) {
        if (print) printf("    -> no device: STUCK (connected, %s, no device)\n",
                          st & kIOUSBHostPortStatusEnabled ? "enabled" : "not enabled");
        if (match && !sc->stuck++) {
            sc->hubLoc = regNum(hub, CFSTR("locationID"), -1);
            sc->portNum = regNum(e, CFSTR("port"), -1);
            sc->portLoc = regNum(e, CFSTR("locationID"), -1);
            sc->usb2 = usb2;
        }
        if (print && match && usb2) {
            IOReturn err = 0;
            if (!*u) *u = usbIface(hub, &err);
            if (*u) hubPortStatus(*u, regNum(e, CFSTR("port"), -1), "now");
            else printf("      hub user client 0x%x\n", err);
        }
    } else if (print) {
        printf("    -> no device\n");
    }
}

/* Prints the ports of a hub device (children of its hub driver) and notes the first stuck one in *sc. */
static void hubPorts(io_service_t hub, int match, int print, Scan *sc) {
    io_iterator_t it, it2;
    io_registry_entry_t e, p;
    UsbDev u = NULL;
    if (IORegistryEntryGetChildIterator(hub, kIOServicePlane, &it) != KERN_SUCCESS) return;
    while ((e = IOIteratorNext(it))) {
        if (isPort(e)) {
            hubPort(hub, e, match, print, sc, &u);
        } else if (IORegistryEntryGetChildIterator(e, kIOServicePlane, &it2) == KERN_SUCCESS) {
            while ((p = IOIteratorNext(it2))) {
                if (isPort(p)) hubPort(hub, p, match, print, sc, &u);
                IOObjectRelease(p);
            }
            IOObjectRelease(it2);
        }
        IOObjectRelease(e);
    }
    IOObjectRelease(it);
    if (u) (*u)->Release(u);
}

/* Monitor-control HID devices whose kUSBContainerID (searched up, as DSHIDDeviceNewExt does) is the display's. */
static int hidCount(const Disp *d, int *all) {
    Hid h[8];
    int n = monitorDevices(h, 8), m = 0;
    for (int i = 0; i < n; ++i) {
        m += inDisp(d, h[i].container);
        IOObjectRelease(h[i].service);
        if (h[i].container) CFRelease(h[i].container);
    }
    if (all) *all = n;
    return m;
}

/* Every IOUSBHostDevice with the display's container ID, and every 05ac device on the same root port. */
static void scanUsb(const Disp *d, Scan *sc, int print) {
    memset(sc, 0, sizeof *sc);
    long roots[32];
    int nroots = 0;
    for (int pass = 0; pass < 2; ++pass) {
        io_iterator_t it;
        io_service_t s;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &it) != KERN_SUCCESS)
            break;
        while ((s = IOIteratorNext(it))) {
            long loc = regNum(s, CFSTR("locationID"), -1), root = (long)((unsigned long)loc >> 20);
            int match = ownMatch(d, s), same = 0;
            for (int i = 0; i < nroots; ++i) same |= roots[i] == root;
            if (pass == 0 && match) {
                if (!same && nroots < 32) roots[nroots++] = root;
                ++sc->matched;
                if (print) {
                    printDevice(s, "", " [display container]");
                    walkUp(s, 1, NULL);
                }
                if (regNum(s, CFSTR("bDeviceClass"), -1) == kHubClass) hubPorts(s, 1, print, sc);
            } else if (pass == 1 && !match && same && regNum(s, CFSTR("idVendor"), 0) == 0x05ac) {
                if (print) {
                    printDevice(s, "", " [vendor 05ac, same root port]");
                    walkUp(s, 1, NULL);
                }
                if (regNum(s, CFSTR("bDeviceClass"), -1) == kHubClass) hubPorts(s, 0, print, sc);
            }
            IOObjectRelease(s);
        }
        IOObjectRelease(it);
    }
    int all = 0;
    sc->hid = hidCount(d, &all);
    if (print) {
        printf("usb devices with the display's container %d\n", sc->matched);
        printf("monitor-control HID devices %d (%d with the display's container)\n", all, sc->hid);
        if (sc->stuck)
            printf("stuck ports %d: first hub 0x%08lx port %ld location 0x%08lx\n", sc->stuck, sc->hubLoc, sc->portNum,
                   sc->portLoc);
        else
            printf("stuck ports 0\n");
    }
}

/* The IOUSBHostDevice at loc with the display's container ID (a hub when wantHub), retained, or 0. */
static io_service_t findDev(const Disp *d, long loc, int wantHub) {
    io_iterator_t it;
    io_service_t s, found = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOUSBHostDevice"), &it) != KERN_SUCCESS) return 0;
    while ((s = IOIteratorNext(it))) {
        if (!found && regNum(s, CFSTR("locationID"), -1) == loc && ownMatch(d, s) &&
            (!wantHub || regNum(s, CFSTR("bDeviceClass"), -1) == kHubClass))
            found = s;
        else
            IOObjectRelease(s);
    }
    IOObjectRelease(it);
    return found;
}

/* The safety check: the device and every USB device below it carry the display's container ID, and nothing below it
   is block storage. A capture or reset of it then reaches only the display's own functions. */
static int safeTarget(const Disp *d, io_service_t s) {
    if (!ownMatch(d, s)) { printf("  refused: target's kUSBContainerID is not the display's\n"); return 0; }
    io_iterator_t it;
    io_registry_entry_t e;
    int ok = 1;
    if (IORegistryEntryCreateIterator(s, kIOServicePlane, kIORegistryIterateRecursively, &it) != KERN_SUCCESS) return 0;
    while ((e = IOIteratorNext(it))) {
        char nm[160];
        nodeName(e, nm, sizeof nm);
        if (IOObjectConformsTo(e, "IOUSBHostDevice") && !ownMatch(d, e)) {
            printf("  refused: %s below the target has another container ID\n", nm);
            ok = 0;
        }
        if (IOObjectConformsTo(e, "IOBlockStorageDevice") || IOObjectConformsTo(e, "IOMedia")) {
            printf("  refused: block storage %s below the target\n", nm);
            ok = 0;
        }
        IOObjectRelease(e);
    }
    IOObjectRelease(it);
    return ok;
}

/* A fresh user client for the device at loc (a capture may replace the IOService). */
static UsbDev reopen(const Disp *d, long loc, int wantHub) {
    io_service_t s = findDev(d, loc, wantHub);
    IOReturn err = kIOReturnNoDevice;
    UsbDev u = NULL;
    if (s && safeTarget(d, s)) u = usbIface(s, &err);
    if (s) IOObjectRelease(s);
    if (!u) printf("  device 0x%08lx: no user client (0x%x)\n", loc, err);
    return u;
}

/* IOUSBLib.h USBDeviceReEnumerate: kUSBReEnumerateCaptureDeviceMask terminates the kernel drivers of the device
   (for a hub: the hub driver and its ports), kUSBReEnumerateReleaseDeviceMask returns it to the OS and reloads its
   driver, which powers and enumerates its ports again. Both need root (or the com.apple.vm.device-access entitlement).
   whileCaptured runs with the device open, between the two. Returns 1 when the capture succeeded. */
static int captureRelease(const Disp *d, long loc, int wantHub, void (*whileCaptured)(UsbDev, void *), void *arg) {
    if (geteuid()) { printf("  capture needs root: skipped (run with sudo)\n"); return 0; }
    UsbDev u = reopen(d, loc, wantHub);
    if (!u) return 0;
    IOReturn r = (*u)->USBDeviceReEnumerate(u, kUSBReEnumerateCaptureDeviceMask);
    printf("  USBDeviceReEnumerate(capture) 0x%x\n", r);
    if (r) { (*u)->Release(u); return 0; }
    usleep(500000);
    if (whileCaptured) {
        r = (*u)->USBDeviceOpen(u);
        printf("  USBDeviceOpen (captured) 0x%x\n", r);
        if (r) {
            (*u)->Release(u);
            if ((u = reopen(d, loc, wantHub))) {
                r = (*u)->USBDeviceOpen(u);
                printf("  USBDeviceOpen (captured, fresh user client) 0x%x\n", r);
            }
        }
        if (u && !r) {
            whileCaptured(u, arg);
            printf("  USBDeviceClose 0x%x\n", (*u)->USBDeviceClose(u));
        }
    }
    r = u ? (*u)->USBDeviceReEnumerate(u, kUSBReEnumerateReleaseDeviceMask) : kIOReturnNoDevice;
    printf("  USBDeviceReEnumerate(release) 0x%x\n", r);
    if (r) {
        if (u) (*u)->Release(u);
        if ((u = reopen(d, loc, wantHub))) {
            r = (*u)->USBDeviceReEnumerate(u, kUSBReEnumerateReleaseDeviceMask);
            printf("  USBDeviceReEnumerate(release, fresh user client) 0x%x\n", r);
        }
        if (r) printf("  RELEASE FAILED: the device stays captured; xdr-bright usb-recover --method=1 releases it again\n");
    }
    if (u) (*u)->Release(u);
    return 1;
}

/* Method 1: re-enumerate the hub. Without root only an open would allow it, and the kernel hub driver holds the hub
   exclusively (IOUSBHostDevice "UsbExclusiveOwner" = AppleUSB20Hub), so the open is expected to fail. */
static int method1(const Disp *d, const Scan *s) {
    UsbDev u = reopen(d, s->hubLoc, 1);
    if (!u) return 0;
    IOReturn r = (*u)->USBDeviceOpen(u);
    printf("  USBDeviceOpen 0x%x%s\n", r, r == kIOReturnExclusiveAccess ? " (exclusive access: the hub driver owns it)" : "");
    if (!r) {
        r = (*u)->USBDeviceReEnumerate(u, 0);
        printf("  USBDeviceReEnumerate(0) 0x%x\n", r);
        (*u)->USBDeviceClose(u);
        (*u)->Release(u);
        return 1;
    }
    (*u)->Release(u);
    return captureRelease(d, s->hubLoc, 1, NULL, NULL);
}

/* Method 2, on the captured hub (the hub driver detached, so the hub's state is ours): power-cycle the stuck port
   (every port when the hub gangs power; they all belong to the display, see safeTarget), or reset it when the hub has
   no power switching; then the release lets the hub driver enumerate it. */
static void portCycle(UsbDev u, void *arg) {
    long port = *(long *)arg;
    UInt8 hd[16] = {0};
    UInt32 got = 0;
    IOReturn r = devReq(u, kTypeHubGet, kReqGetDescriptor, kDescHub << 8, 0, hd, sizeof hd, &got);
    int ok = !r && got >= 7, mode = ok ? (hd[3] & 3) : -1, nports = ok ? hd[2] : 0;
    unsigned good = ok ? 2u * hd[5] : 100u;
    printf("  hub descriptor 0x%x len %u ports %d characteristics 0x%04x power-switching %s power-on-to-good %u ms\n", r,
           (unsigned)got, nports, ok ? (unsigned)(hd[3] | hd[4] << 8) : 0u,
           mode == 0 ? "ganged" : mode == 1 ? "per-port" : mode > 1 ? "none" : "?", good);
    hubPortStatus(u, port, "before");
    if (mode == 0 || mode == 1) {
        int lo = mode ? (int)port : 1, hi = mode ? (int)port : nports;
        for (int p = lo; p <= hi; ++p)
            printf("  CLEAR_FEATURE(PORT_POWER) port %d 0x%x\n", p,
                   devReq(u, kTypePortSet, kReqClearFeature, kFeatPortPower, (UInt16)p, NULL, 0, NULL));
        usleep(1000000);
        hubPortStatus(u, port, "off");
        for (int p = lo; p <= hi; ++p)
            printf("  SET_FEATURE(PORT_POWER) port %d 0x%x\n", p,
                   devReq(u, kTypePortSet, kReqSetFeature, kFeatPortPower, (UInt16)p, NULL, 0, NULL));
        usleep(1000u * good + 100000u);
        hubPortStatus(u, port, "on");
    } else {
        printf("  SET_FEATURE(PORT_RESET) port %ld 0x%x\n", port,
               devReq(u, kTypePortSet, kReqSetFeature, kFeatPortReset, (UInt16)port, NULL, 0, NULL));
        usleep(100000);
        hubPortStatus(u, port, "reset");
    }
}

static int method2(const Disp *d, const Scan *s) {
    if (!s->usb2) { printf("  skipped: not a USB 2.0 hub port (the USB 3 hub class requests differ)\n"); return 0; }
    long port = s->portNum;
    return captureRelease(d, s->hubLoc, 1, portCycle, &port);
}

/* Method 3: re-enumerate the USB device above the hub, only when it is one of the display's own. */
static int method3(const Disp *d, const Scan *s) {
    io_service_t hub = findDev(d, s->hubLoc, 1), up = 0;
    if (!hub) { printf("  hub 0x%08lx gone\n", s->hubLoc); return 0; }
    walkUp(hub, 0, &up);
    IOObjectRelease(hub);
    if (!up) {
        printf("  not applicable: the hub hangs off a root port; the next level up is the host controller, which also"
               " serves other devices (the boot disk): left alone\n");
        return 0;
    }
    long loc = regNum(up, CFSTR("locationID"), -1);
    int ok = ownMatch(d, up);
    printDevice(up, "  upstream ", ok ? "" : " (not the display's container: left alone)");
    IOObjectRelease(up);
    return ok ? captureRelease(d, loc, 0, NULL, NULL) : 0;
}

/* After an attempt: up to 10 s for a device behind the stuck port, then up to 10 s for the monitor-control HID. */
static int waitUp(const Disp *d, long portLoc) {
    int ms = 0, dev = 0;
    for (; ms <= kPollMs && !dev; ms += 250) {
        io_service_t s = findDev(d, portLoc, 0);
        if (s) { dev = 1; IOObjectRelease(s); } else usleep(250000);
    }
    printf("  device behind port 0x%08lx: %s after %d ms\n", portLoc, dev ? "present" : "none", ms > kPollMs ? kPollMs : ms);
    if (!dev) return 0;
    int hid = 0;
    for (ms = 0; ms <= kPollMs && !hid; ms += 250)
        if (!(hid = hidCount(d, NULL))) usleep(250000);
    printf("  monitor-control HID device: %s after %d ms\n", hid ? "present" : "none", ms > kPollMs ? kPollMs : ms);
    return 1;
}

static int usbRecover(int only) {
    static int (*const method[])(const Disp *, const Scan *) = {NULL, method1, method2, method3};
    static const char *const what[] = {NULL, "re-enumerate the hub", "power-cycle or reset the hub port",
                                       "re-enumerate the USB device above the hub"};
    Disp d;
    Scan s;
    printf("== before (euid %d)\n", (int)geteuid());
    displayIds(&d, 1);
    scanUsb(&d, &s, 1);
    if (s.hid) { printf("monitor-control HID device present: nothing to do\n"); return 0; }
    io_service_t hub = s.stuck ? findDev(&d, s.hubLoc, 1) : 0;
    if (!hub) { printf("no matching hub: refusing (needs a hub with the display's container ID and a stuck port)\n"); return 1; }
    int safe = safeTarget(&d, hub);
    IOObjectRelease(hub);
    if (!safe) return 1;
    int up = 0;
    for (int m = 1; m <= 3 && !up; ++m) {
        if (only && m != only) continue;
        printf("== method %d: %s (hub 0x%08lx port %ld)\n", m, what[m], s.hubLoc, s.portNum);
        if (method[m](&d, &s)) up = waitUp(&d, s.portLoc);
    }
    Scan a;
    printf("== after\n");
    scanUsb(&d, &a, 1);
    for (int i = 0; i < d.n; ++i) CFRelease(d.id[i]);
    return a.hid ? 0 : 1;
}

/* #595: the reads behind ProDisplayLibrary's preset list. SkyLight's preset device is the IOHIDDevice with usage pair
 * {0xFF00, 0x02} and vendor 0x5AC (copy_preset_device_matching_dict, 25G241); HIDDisplayPresetInterface needs its
 * page-0xFF20 elements. On the Studio Display XDR (Relay@d) those are Feature reports 3 (8 B), 4 (4 B), 5 (5136 B)
 * and 14 (13538 B), sizes without the ID byte. Read-only: one GET_REPORT each, the exact descriptor size plus the
 * ID byte, as IOHIDFamily sends it. Prints per device the container and the 0xFF20 element count, per report the
 * IOReturn, the returned length and the first 16 bytes. Exit 0 when every report on a device read in full.
 * Layouts (Relay@d descriptor; usages as HIDDisplay 25G241 maps them: its NSNumber keys 2/3/4 for
 * getFactoryDefaultPresetIndex/getActivePresetIndex/getCurrentPresetIndex, HIDDisplayPresetData writable 5, valid 6,
 * uniqueID 0xe): report 3 = u32 factory-default index (0x02), u32 active index (0x03); report 4 = u32 current index
 * (0x04), the selector report 5 describes; report 5 = writable u8 (0x05), valid u8 (0x06), name 256 B UTF-16LE
 * (0x08), description 764 B (0x09), u16 (0x0f), data 4096 B (0x10), unique ID 16 B (0x0e); report 14 = u16 length
 * (0x11), preset list 13536 B (0x12). With a directory argument each report read in full is also written to
 * <dir>/report-<id>.bin. */
static void utf16(const uint8_t *p, unsigned bytes) {
    for (unsigned i = 0; i + 1 < bytes && (p[i] || p[i + 1]); i += 2) putchar(p[i + 1] || p[i] > 0x7e || p[i] < 0x20 ? '?' : p[i]);
}
static void decodePresetReport(uint32_t id, const uint8_t *b) {
    const uint8_t *d = b + 1;
    if (id == 3) printf("    factory-default %u active %u\n", d[0] | d[1] << 8 | d[2] << 16 | (unsigned)d[3] << 24,
                        d[4] | d[5] << 8 | d[6] << 16 | (unsigned)d[7] << 24);
    if (id == 5) {
        printf("    writable %u valid %u name \"", d[0], d[1]);
        utf16(d + 2, 256);
        printf("\" u16 0x%04x unique-id", d[2 + 256 + 764] | d[2 + 256 + 764 + 1] << 8);
        for (unsigned i = 0; i < 16; ++i) printf(" %02x", d[5136 - 16 + i]);
        printf("\n");
    }
    if (id == 14) printf("    list-length %u of 13536\n", d[0] | d[1] << 8);
}
static int presetReports(const char *dir) {
    static const struct { uint32_t id, bytes; } reports[] = {{3, 8}, {4, 4}, {5, 5136}, {14, 13538}};
    CFMutableDictionaryRef m = IOServiceMatching(kIOHIDDeviceKey);
    int page = 0xFF00, usage = 0x02, vendor = 0x5AC, devices = 0, full = 0;
    CFNumberRef p = CFNumberCreate(NULL, kCFNumberIntType, &page), u = CFNumberCreate(NULL, kCFNumberIntType, &usage),
                v = CFNumberCreate(NULL, kCFNumberIntType, &vendor);
    CFDictionarySetValue(m, CFSTR(kIOHIDDeviceUsagePageKey), p);
    CFDictionarySetValue(m, CFSTR(kIOHIDDeviceUsageKey), u);
    CFDictionarySetValue(m, CFSTR(kIOHIDVendorIDKey), v);
    CFRelease(p); CFRelease(u); CFRelease(v);
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, m, &it) != KERN_SUCCESS) return 1;
    static uint8_t buf[13538 + 1];
    io_service_t s;
    while ((s = IOIteratorNext(it))) {
        uint64_t rid = 0;
        IORegistryEntryGetRegistryEntryID(s, &rid);
        CFUUIDRef c = usbContainer(s);
        printf("preset-device 0x%llx", (unsigned long long)rid);
        printCF(" container ", c);
        if (c) CFRelease(c);
        IOHIDDeviceRef dev = IOHIDDeviceCreate(NULL, s);
        IOReturn r = dev ? IOHIDDeviceOpen(dev, kIOHIDOptionsTypeNone) : kIOReturnNoDevice;
        int ff20 = 0;
        if (!r) {
            CFArrayRef els = IOHIDDeviceCopyMatchingElements(dev, NULL, kIOHIDOptionsTypeNone);
            for (CFIndex i = 0; els && i < CFArrayGetCount(els); ++i)
                ff20 += IOHIDElementGetUsagePage((IOHIDElementRef)CFArrayGetValueAtIndex(els, i)) == 0xFF20;
            if (els) CFRelease(els);
        }
        printf(" open 0x%x ff20-elements %d\n", r, ff20);
        int ok = !r;
        for (unsigned k = 0; !r && k < sizeof reports / sizeof reports[0]; ++k) {
            CFIndex len = (CFIndex)reports[k].bytes + 1;
            memset(buf, 0, sizeof buf);
            const uint64_t t0 = mach_absolute_time();
            IOReturn g = IOHIDDeviceGetReport(dev, kIOHIDReportTypeFeature, reports[k].id, buf, &len);
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            const double ms = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
            printf("  report %u want %u rc 0x%x len %ld ms %.1f data", reports[k].id, reports[k].bytes + 1, g, (long)len, ms);
            for (CFIndex b = 0; !g && b < len && b < 16; ++b) printf(" %02x", buf[b]);
            printf("\n");
            const int whole = !g && len == (CFIndex)reports[k].bytes + 1;
            if (whole) decodePresetReport(reports[k].id, buf);
            if (whole && dir) {
                char path[1024];
                mkdir(dir, 0755);   /* one level, like mkdir -p for /tmp/595 */
                snprintf(path, sizeof path, "%s/report-%u.bin", dir, reports[k].id);
                FILE *f = fopen(path, "wb");
                const int w = f && fwrite(buf, 1, (size_t)len, f) == (size_t)len;
                if (f) fclose(f);
                printf("    %s %s\n", w ? "wrote" : "could not write", path);
            }
            ok &= whole;
        }
        if (dev && !r) IOHIDDeviceClose(dev, kIOHIDOptionsTypeNone);
        if (dev) CFRelease(dev);
        IOObjectRelease(s);
        ++devices;
        full += ok;
    }
    IOObjectRelease(it);
    printf("preset-devices %d read-in-full %d\n", devices, full);
    return devices && full == devices ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "probe")) { probe(); return 0; }
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "preset-reports")) return presetReports(argc == 3 ? argv[2] : NULL);
    if (argc == 2 && !strcmp(argv[1], "usb-status")) {
        Disp d;
        Scan s;
        displayIds(&d, 1);
        scanUsb(&d, &s, 1);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "usb-recover")) {
        int only = 0;
        if (argc > 3 || (argc == 3 && (strncmp(argv[2], "--method=", 9) || argv[2][9] < '1' || argv[2][9] > '3' ||
                                       argv[2][10]))) {
            fprintf(stderr, "usage: xdr-bright usb-recover [--method=1|2|3]\n");
            return 2;
        }
        if (argc == 3) only = argv[2][9] - '0';
        return usbRecover(only);
    }
    if (argc < 2 || (strcmp(argv[1], "get") && strcmp(argv[1], "set")) || (!strcmp(argv[1], "set") && argc < 3)) {
        fprintf(stderr, "usage: xdr-bright probe | get | set <P>%%|raw:<N> [ms:<D>] | usb-status | usb-recover [--method=N] | preset-reports [dir]\n");
        return 2;
    }
    Hid h;
    if (!pickDevice(&h)) return 1;
    long raw = 0;
    if (!strcmp(argv[1], "set")) {
        long lo = (long)IOHIDElementGetLogicalMin(h.brightness), hi = (long)IOHIDElementGetLogicalMax(h.brightness);
        long ms = 0, want;
        char *end;
        if (!strncmp(argv[2], "raw:", 4)) {
            want = strtol(argv[2] + 4, &end, 10);
            if (*end) return 2;
        } else {
            double p = strtod(argv[2], &end);
            if (strcmp(end, "%") || p < 0 || p > 100) return 2;
            want = lo + (long)((double)(hi - lo) * p / 100.0 + 0.5);
        }
        if (argc > 3) {
            if (strncmp(argv[3], "ms:", 3)) return 2;
            ms = strtol(argv[3] + 3, &end, 10);
            if (*end || ms < 0) return 2;
        }
        if (want < lo || want > hi) { fprintf(stderr, "raw %ld outside %ld..%ld\n", want, lo, hi); return 2; }
        if (!writeBrightness(&h, want, ms)) return 1;
    }
    if (!readBrightness(&h, &raw)) return 1;
    printGet(&h, raw);
    return 0;
}
