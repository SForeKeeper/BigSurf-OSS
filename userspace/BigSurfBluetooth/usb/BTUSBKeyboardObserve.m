// SPDX-License-Identifier: BSD-3-Clause
// Read-only, exact-source, single-window keyboard observer (#703).
#include "BTUSBKeyboardObserve.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
struct platform {
    IOHIDDeviceRef device;
    io_service_t source;
    struct ko_observer *observer;
    uint64_t armed_ns;
    mach_timebase_info_data_t tb;
};
static volatile sig_atomic_t interrupted;
static void stopped(int s) { (void)s; interrupted = 1; }
static uint64_t ns(struct platform *p, uint64_t ticks) {
    return (uint64_t)((__uint128_t)ticks * p->tb.numer / p->tb.denom);
}
static int access_granted(void *ctx) {
    (void)ctx;
    /* Check only: never IOHIDRequestAccess, never open on unknown/denied. */
    return IOHIDCheckAccess(kIOHIDRequestTypeListenEvent) == kIOHIDAccessTypeGranted;
}
static unsigned number(io_registry_entry_t node, CFStringRef key) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(node, key, kCFAllocatorDefault, 0);
    int n = 0;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue(v, kCFNumberIntType, &n);
    if (v) CFRelease(v);
    return (unsigned)n;
}
static int keyboard(io_registry_entry_t node) {
    if (number(node, CFSTR("PrimaryUsagePage")) == 1 && number(node, CFSTR("PrimaryUsage")) == 6) return 1;
    CFTypeRef pairs = IORegistryEntryCreateCFProperty(node, CFSTR("DeviceUsagePairs"), kCFAllocatorDefault, 0);
    int found = 0;
    if (pairs && CFGetTypeID(pairs) == CFArrayGetTypeID()) {
        for (CFIndex j = 0; j < CFArrayGetCount(pairs); ++j) {
            CFTypeRef pair = CFArrayGetValueAtIndex(pairs, j);
            if (CFGetTypeID(pair) != CFDictionaryGetTypeID()) continue;
            CFTypeRef page = CFDictionaryGetValue(pair, CFSTR("DeviceUsagePage"));
            CFTypeRef usage = CFDictionaryGetValue(pair, CFSTR("DeviceUsage"));
            int a = 0, b = 0;
            if (page && usage && CFGetTypeID(page) == CFNumberGetTypeID() && CFGetTypeID(usage) == CFNumberGetTypeID()) {
                CFNumberGetValue(page, kCFNumberIntType, &a); CFNumberGetValue(usage, kCFNumberIntType, &b);
                if (a == 1 && b == 6) found = 1;
            }
        }
    }
    if (pairs) CFRelease(pairs);
    return found;
}
static int bluetooth(io_registry_entry_t node) {
    CFTypeRef v = IORegistryEntryCreateCFProperty(node, CFSTR("Transport"), kCFAllocatorDefault, 0);
    int yes = v && CFGetTypeID(v) == CFStringGetTypeID() &&
        (CFEqual(v, CFSTR("Bluetooth")) || CFEqual(v, CFSTR("Bluetooth Low Energy")));
    if (v) CFRelease(v);
    return yes;
}
static int resolve(void *ctx, struct ko_identity *i) {
    struct platform *p = ctx;
    p->source = IOServiceGetMatchingService(MACH_PORT_NULL, IORegistryEntryIDMatching(i->device_id));
    io_service_t event = IOServiceGetMatchingService(MACH_PORT_NULL, IORegistryEntryIDMatching(i->event_id));
    if (!p->source || !event) { if (event) IOObjectRelease(event); return 0; }
    if (!IOObjectConformsTo(event, "IOHIDEventService") || !keyboard(event) || !keyboard(p->source)) {
        IOObjectRelease(event); return 0;
    }
    i->vendor = number(p->source, CFSTR("VendorID"));
    i->product = number(p->source, CFSTR("ProductID"));
    i->usage_page = 1; i->usage = 6; i->ble_transport = bluetooth(p->source);
    /* Walk this one selected event's ancestors, never enumerate all keyboards. */
    io_registry_entry_t current = event;
    for (unsigned depth = 0; current && depth < 64; ++depth) {
        uint64_t id = 0; IORegistryEntryGetRegistryEntryID(current, &id);
        if (id == i->device_id) i->event_is_descendant = 1;
        if (IOObjectConformsTo(current, "SurfaceHIDDriver")) i->wired_ancestor = 1;
        io_registry_entry_t parent = 0;
        IOReturn r = IORegistryEntryGetParentEntry(current, kIOServicePlane, &parent);
        IOObjectRelease(current); current = r == kIOReturnSuccess ? parent : 0;
    }
    if (current) IOObjectRelease(current);
    return 1;
}
static int open_device(void *ctx) {
    struct platform *p = ctx;
    p->device = IOHIDDeviceCreate(kCFAllocatorDefault, p->source);
    return p->device && IOHIDDeviceOpen(p->device, kIOHIDOptionsTypeNone) == kIOReturnSuccess;
}
static void value_callback(void *ctx, IOReturn result, void *sender, IOHIDValueRef value) {
    struct platform *p = ctx;
    struct ko_value v = {0};
    if (result == kIOReturnSuccess && sender == p->device && value) {
        IOHIDElementRef e = IOHIDValueGetElement(value);
        if (e && IOHIDElementGetDevice(e) == p->device) {
            IOHIDElementType type = IOHIDElementGetType(e);
            v.time_ns = ns(p, IOHIDValueGetTimeStamp(value));
            v.page = IOHIDElementGetUsagePage(e); v.usage = IOHIDElementGetUsage(e);
            /* Non-keyboard elements are intentionally outside this observer. */
            if (v.page != 7) return;
            CFIndex length = IOHIDValueGetLength(value);
            v.valid = (type == kIOHIDElementTypeInput_Button || type == kIOHIDElementTypeInput_ScanCodes) &&
                length > 0 && length <= (CFIndex)sizeof(CFIndex) && v.time_ns >= p->armed_ns;
            if (v.valid) v.value = IOHIDValueGetIntegerValue(value);
        }
    }
    ko_value_callback(p->observer, &v);
}
static void removed_callback(void *ctx, IOReturn result, void *sender) {
    struct platform *p = ctx;
    if (result != kIOReturnSuccess || sender != p->device) {
        struct ko_value invalid = {0}; ko_value_callback(p->observer, &invalid);
    }
    ko_remove_callback(p->observer);
}
static void subscribe(void *ctx, struct ko_observer *o) {
    struct platform *p = ctx; p->observer = o;
    p->armed_ns = ns(p, mach_absolute_time());
    IOHIDDeviceRegisterInputValueCallback(p->device, value_callback, p);
    IOHIDDeviceRegisterRemovalCallback(p->device, removed_callback, p);
    IOHIDDeviceScheduleWithRunLoop(p->device, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
}
static void close_device(void *ctx) {
    struct platform *p = ctx;
    IOHIDDeviceUnscheduleFromRunLoop(p->device, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(p->device, kIOHIDOptionsTypeNone);
}
static void emit(void *ctx, const char *kind, uint64_t device_ns, unsigned usage, int64_t value) {
    struct platform *p = ctx;
    printf("time_ns=%llu device_time_ns=%llu event=%s page=7 usage=%u value=%lld\n",
           (unsigned long long)ns(p, mach_absolute_time()), (unsigned long long)device_ns,
           kind, usage, (long long)value);
    fflush(stdout);
}
static int parse(const char *s, uint64_t *v) {
    char *end = NULL; errno = 0;
    if (!s[0] || s[0] == '-') return 0;
    *v = strtoull(s, &end, 0);
    return !errno && end && !*end && *v;
}
int main(int argc, char **argv) {
    uint64_t device, event, duration;
    if (argc != 5 || (strcmp(argv[1], "wired") && strcmp(argv[1], "ble")) ||
        !parse(argv[2], &device) || !parse(argv[3], &event) || !parse(argv[4], &duration) || duration > 120000 || duration < 1000) {
        fprintf(stderr, "usage: bigsurf-keyboard-observe wired|ble DEVICE_ID EVENT_SERVICE_ID DURATION_MS(1000..120000)\n"); return 64;
    }
    if (geteuid() != 0) { fprintf(stderr, "root required\n"); return 77; }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, stopped); signal(SIGINT, stopped);
    struct platform p = {0}; mach_timebase_info(&p.tb);
    struct ko_observer o;
    struct ko_ops ops = {access_granted, resolve, open_device, subscribe, close_device, emit};
    printf("window source=%s device_id=%llu event_service_id=%llu duration_ms=%llu pid=%d\n",
           argv[1], (unsigned long long)device, (unsigned long long)event, (unsigned long long)duration, getpid());
    int started = ko_start(&o, ops, &p, !strcmp(argv[1], "ble"), device, event);
    printf("identity vendor=%u product=%u usage_page=%u usage=%u ble_transport=%d wired_ancestor=%d descendant=%d\n",
           o.identity.vendor, o.identity.product, o.identity.usage_page, o.identity.usage,
           o.identity.ble_transport, o.identity.wired_ancestor, o.identity.event_is_descendant);
    if (started) {
        uint64_t end = ns(&p, mach_absolute_time()) + duration * 1000000;
        while (!interrupted && ns(&p, mach_absolute_time()) < end && !o.removed && !o.gap &&
               !(o.saw_down && o.saw_up && !o.held_count)) {
            SInt32 result = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
            if ((result == kCFRunLoopRunFinished || result == kCFRunLoopRunStopped) &&
                !o.removed && !(o.saw_down && o.saw_up && !o.held_count)) {
                o.gap = 1;
                emit(&p, "observation-unavailable", 0, 0, 0);
            }
        }
        if (interrupted) o.gap = 1;
    }
    int ok = ko_finish(&o);
    if (p.device) CFRelease(p.device);
    if (p.source) IOObjectRelease(p.source);
    return ok ? 0 : 2;
}
