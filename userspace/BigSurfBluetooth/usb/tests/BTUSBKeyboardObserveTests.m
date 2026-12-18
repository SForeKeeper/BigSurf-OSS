// SPDX-License-Identifier: BSD-3-Clause
// Compile the production platform callbacks against IOKit-shaped device doubles.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDLib.h>
#include <IOKit/hidsystem/IOHIDLib.h>
#include <assert.h>
static IOHIDDeviceRef fake_device = (IOHIDDeviceRef)(uintptr_t)0x123;
static int access_calls, resolve_calls, opens, schedules, closes, registrations;
static int granted = 1, open_ok = 1;
static IOOptionBits open_options;
static IOHIDValueCallback registered_value;
static IOHIDCallback registered_remove;
static void *registered_ctx;
struct fake_value { uint64_t ticks; unsigned page, usage; CFIndex value; int valid; };
static IOHIDAccessType fake_check(IOHIDRequestType t) { assert(t == kIOHIDRequestTypeListenEvent); ++access_calls; return granted == 1 ? kIOHIDAccessTypeGranted : granted == 0 ? kIOHIDAccessTypeDenied : kIOHIDAccessTypeUnknown; }
static IOHIDDeviceRef fake_create(CFAllocatorRef a, io_service_t s) { (void)a; (void)s; assert(access_calls); return fake_device; }
static IOReturn fake_open(IOHIDDeviceRef d, IOOptionBits opts) { assert(d == fake_device); assert(access_calls); ++opens; open_options = opts; return open_ok ? kIOReturnSuccess : kIOReturnNotPermitted; }
static void fake_register(IOHIDDeviceRef d, IOHIDValueCallback cb, void *ctx) { assert(d == fake_device); registered_value = cb; registered_ctx = ctx; ++registrations; }
static void fake_removal(IOHIDDeviceRef d, IOHIDCallback cb, void *ctx) { assert(d == fake_device && ctx == registered_ctx); registered_remove = cb; ++registrations; }
static void fake_schedule(IOHIDDeviceRef d, CFRunLoopRef r, CFStringRef m) { assert(d == fake_device && r && m); ++schedules; }
static void fake_unschedule(IOHIDDeviceRef d, CFRunLoopRef r, CFStringRef m) { assert(d == fake_device && r && m); --schedules; }
static IOReturn fake_close(IOHIDDeviceRef d, IOOptionBits opts) { assert(d == fake_device && opts == kIOHIDOptionsTypeNone); ++closes; return kIOReturnSuccess; }
static IOHIDElementRef fake_element(IOHIDValueRef v) { return (IOHIDElementRef)v; }
static IOHIDDeviceRef fake_element_device(IOHIDElementRef e) { (void)e; return fake_device; }
static IOHIDElementType fake_type(IOHIDElementRef e) { return ((struct fake_value *)e)->valid ? kIOHIDElementTypeInput_Button : kIOHIDElementTypeOutput; }
static uint32_t fake_page(IOHIDElementRef e) { return ((struct fake_value *)e)->page; }
static uint32_t fake_usage(IOHIDElementRef e) { return ((struct fake_value *)e)->usage; }
static uint64_t fake_time(IOHIDValueRef v) { return ((struct fake_value *)v)->ticks; }
static CFIndex fake_integer(IOHIDValueRef v) { return ((struct fake_value *)v)->value; }
static CFIndex fake_length(IOHIDValueRef v) { return ((struct fake_value *)v)->valid == 2 ? sizeof(CFIndex) + 1 : 1; }
#define IOHIDCheckAccess fake_check
#define IOHIDDeviceCreate fake_create
#define IOHIDDeviceOpen fake_open
#define IOHIDDeviceRegisterInputValueCallback fake_register
#define IOHIDDeviceRegisterRemovalCallback fake_removal
#define IOHIDDeviceScheduleWithRunLoop fake_schedule
#define IOHIDDeviceUnscheduleFromRunLoop fake_unschedule
#define IOHIDDeviceClose fake_close
#define IOHIDValueGetElement fake_element
#define IOHIDElementGetDevice fake_element_device
#define IOHIDElementGetType fake_type
#define IOHIDElementGetUsagePage fake_page
#define IOHIDElementGetUsage fake_usage
#define IOHIDValueGetTimeStamp fake_time
#define IOHIDValueGetIntegerValue fake_integer
#define IOHIDValueGetLength fake_length
#define main unused_observer_main
#include "../BTUSBKeyboardObserve.m"
#undef main
static struct ko_identity candidate;
static int derived, up_events;
static int fake_resolve(void *p, struct ko_identity *i) { (void)p; assert(access_calls); ++resolve_calls; *i = candidate; return 1; }
static void quiet_emit(void *p, const char *kind, uint64_t t, unsigned u, int64_t v) { (void)p; (void)t; (void)u; (void)v; if (!strcmp(kind, "derived-neutral")) ++derived; if (!strcmp(kind, "up")) ++up_events; }
static struct ko_ops ops = {access_granted, fake_resolve, open_device, subscribe, close_device, quiet_emit};
static void reset(void) {
    access_calls = resolve_calls = opens = schedules = closes = registrations = derived = up_events = 0;
    granted = open_ok = 1; registered_value = NULL; registered_remove = NULL;
    candidate = (struct ko_identity){100, 101, 1118, 3194, 1, 6, 0, 1, 1};
}
static void event(unsigned page, unsigned usage, int value, uint64_t t) {
    struct fake_value v = {t, page, usage, value, 1};
    registered_value(registered_ctx, kIOReturnSuccess, fake_device, (IOHIDValueRef)&v);
}
static int start(struct ko_observer *o, struct platform *p, int ble) {
    memset(p, 0, sizeof(*p)); p->tb.numer = p->tb.denom = 1;
    int result = ko_start(o, ops, p, ble, 100, 101);
    p->armed_ns = 1; /* Synthetic callback timestamps use this same synthetic clock. */
    return result;
}
int main(void) {
    struct ko_observer o; struct platform p;
    reset(); granted = 0; assert(!start(&o, &p, 1));
    assert(access_calls == 1 && resolve_calls == 0 && opens == 0 && registrations == 0); assert(!ko_finish(&o));
    reset(); granted = -1; assert(!start(&o, &p, 1)); assert(!resolve_calls && !opens && !registrations);
    reset(); candidate.product = 3215; assert(!start(&o, &p, 1)); assert(!opens);
    reset(); candidate.usage = 2; assert(!start(&o, &p, 1)); assert(!opens);
    reset(); candidate.event_is_descendant = 0; assert(!start(&o, &p, 1)); assert(!opens);
    reset(); candidate.event_id = 102; assert(!start(&o, &p, 1)); assert(!opens);
    reset(); assert(!start(&o, &p, 0)); assert(!opens);
    reset(); open_ok = 0; assert(!start(&o, &p, 1)); assert(opens == 1 && !registrations && !o.ready);
    reset(); assert(start(&o, &p, 1)); assert(o.ready && registrations == 2 && schedules == 1 && open_options == kIOHIDOptionsTypeNone);
    event(7, 4, 1, 10); event(7, 4, 1, 11); assert(o.held_count == 1);
    event(12, 4, 0, 12); assert(!derived && o.held_count == 1);
    event(7, 4, 0, 13); assert(derived == 1 && up_events == 1 && !o.held_count);
    registered_remove(registered_ctx, kIOReturnSuccess, fake_device); assert(o.removed && !o.gap); assert(ko_finish(&o)); assert(!schedules && closes == 1); ko_finish(&o); assert(closes == 1);
    reset(); assert(start(&o, &p, 1)); event(7, 4, 1, 10); registered_remove(registered_ctx, kIOReturnSuccess, fake_device); assert(o.held_count == 1 && !derived && !up_events && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1)); event(7, 4, 1, 10); event(7, 4, 0, 9); assert(o.gap && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1)); registered_value(registered_ctx, kIOReturnError, fake_device, (IOHIDValueRef)fake_device); assert(o.gap && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1));
    struct fake_value wrong = {10, 7, 4, 1, 1};
    registered_value(registered_ctx, kIOReturnSuccess, (void *)(uintptr_t)0x456, (IOHIDValueRef)&wrong);
    assert(o.gap && !o.held_count && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1)); wrong.valid = 0;
    registered_value(registered_ctx, kIOReturnSuccess, fake_device, (IOHIDValueRef)&wrong);
    assert(o.gap && !o.held_count && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1)); wrong.valid = 2; /* over-wide scalar */
    registered_value(registered_ctx, kIOReturnSuccess, fake_device, (IOHIDValueRef)&wrong);
    assert(o.gap && !o.held_count && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1)); p.armed_ns = 20; event(7, 4, 1, 10); assert(o.gap && !ko_finish(&o));
    reset(); assert(start(&o, &p, 1)); event(7, 4, 1, 10); assert(!ko_finish(&o)); /* timeout held */
    reset(); assert(start(&o, &p, 1)); assert(!ko_finish(&o)); /* timeout missing down */
    reset(); candidate.wired_ancestor = 1; candidate.ble_transport = 0; candidate.product = 3215;
    assert(start(&o, &p, 0)); event(7, 4, 1, 10); event(7, 5, 1, 11); event(7, 4, 0, 12); assert(!derived); event(7, 5, 0, 13); assert(derived == 1 && ko_finish(&o));
    /* New invocation/epoch cannot inherit or clear previous held evidence. */
    reset(); assert(start(&o, &p, 1)); event(7, 4, 0, 10); assert(!o.saw_up && !ko_finish(&o));
    puts("keyboard observer production callback tests passed"); return 0;
}
