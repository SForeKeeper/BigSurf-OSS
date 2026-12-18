// SPDX-License-Identifier: GPL-2.0-or-later
// bigsurf-flex-oob: drive the Surface Flex Keyboard's wired "Bluetooth OOB
// Coupling" HID collection (045E:0C8F, usage page 0xFFF4, SAM KIP HID
// instance 9) exposed by TypeCoverHID's "Surface Flex Pairing" device.
// Protocol as used by refs/sp11-linux rootfs/usr/local/bin/sp11-flex-pair:
//   feature 0x70 capability (bit0 Seamless Pair Capable)
//   feature 0x56 host BT address, 6 bytes little-endian + 1 type byte (0 public)
//   input   0x6E keyboard address (6 bytes LE) + flags (bit0 random, bit1 HostPairingExists)
//   output  0x6F keyboard address + type + 16-byte TK (pair command only)
// `status` writes only the host address (as the Linux --status does) and never
// sends a key. Pairing itself is automatic inside bigsurf-btusb --service
// (usb/BTUSBFlexHID.m), which keeps the TK in process; this tool is a
// diagnostic. Without HOST_PUBLIC_ADDRESS it reads the controller address the
// bridge recorded in /Library/Application Support/BigSurf/Bluetooth/state.
// Note: its 0x56 write makes the keyboard send 0x6E, which the bridge ignores
// outside its own attach exchange.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/hid/IOHIDManager.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "BTUSBFlexWatch.h"
#include "BTUSBStore.h"

enum { RID_CAPABILITY = 0x70, RID_HOST_BT = 0x56, RID_DEVICE_BT = 0x6E, RID_PAIRING_KEY = 0x6F };

static uint8_t g_input[64];
static int g_have_device_report;
static uint8_t g_kbd[6];
static int g_kbd_random, g_pairing_exists;

static void input_cb(void *ctx, IOReturn result, void *sender, IOHIDReportType type, uint32_t id,
                     uint8_t *report, CFIndex length) {
    (void)ctx; (void)sender; (void)type;
    struct btusb_flex_report r;
    if (result != kIOReturnSuccess || btusb_flex_parse_device_report(report, (size_t)length, id, &r)) return;
    memcpy(g_kbd, r.address, 6);
    g_kbd_random = (int)r.random;
    g_pairing_exists = (int)r.pairingExists;
    g_have_device_report = 1;
    CFRunLoopStop(CFRunLoopGetCurrent());
}

static int parse_addr(const char *s, uint8_t out_le[6]) {
    return strlen(s) == 17 ? btusb_address_parse(s, out_le) : -1;
}
static int recorded_addr(uint8_t out_le[6], char text[18]) {
    int dir = btusb_store_open(BTUSB_STATE_ROOT);
    if (dir < 0) return -1;
    char line[32];
    int rc = btusb_store_read(dir, BTUSB_STORE_PUBLIC, line, sizeof(line), NULL);
    close(dir);
    if (rc || strlen(line) != 18 || line[17] != '\n') return -1;
    line[17] = 0;
    if (btusb_address_parse(line, out_le)) return -1;
    memcpy(text, line, 18);
    return 0;
}

static IOHIDDeviceRef find_device(IOHIDManagerRef m) {
    CFMutableDictionaryRef match = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
    int vid = 0x045e, pid = 0x0c8f;
    CFNumberRef v = CFNumberCreate(NULL, kCFNumberIntType, &vid), p = CFNumberCreate(NULL, kCFNumberIntType, &pid);
    CFDictionarySetValue(match, CFSTR(kIOHIDVendorIDKey), v);
    CFDictionarySetValue(match, CFSTR(kIOHIDProductIDKey), p);
    CFRelease(v); CFRelease(p);
    IOHIDManagerSetDeviceMatching(m, match);
    CFRelease(match);
    CFSetRef set = IOHIDManagerCopyDevices(m);
    if (!set || CFSetGetCount(set) == 0) { if (set) CFRelease(set); return NULL; }
    const void *first = NULL;
    CFSetGetValues(set, &first);
    IOHIDDeviceRef d = (IOHIDDeviceRef)CFRetain(first);
    CFRelease(set);
    return d;
}

static void usage(void) {
    fprintf(stderr, "usage: bigsurf-flex-oob status [HOST_PUBLIC_ADDRESS] [--wait SECONDS]\n"
                    "  reads capability 0x70, writes host address feature 0x56, waits for report 0x6E\n"
                    "  (default address: the one bigsurf-btusb recorded from Read BD_ADDR)\n"
                    "Pairing is automatic in bigsurf-btusb --service; this tool never sends a key.\n");
}

int main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "status")) { usage(); return 1; }
    uint8_t host[6];
    char hostText[18] = "";
    int next = 2;
    if (argc > 2 && strcmp(argv[2], "--wait")) {
        if (parse_addr(argv[2], host)) { fprintf(stderr, "bad address %s\n", argv[2]); return 1; }
        snprintf(hostText, sizeof(hostText), "%s", argv[2]);
        next = 3;
    } else if (recorded_addr(host, hostText)) {
        fprintf(stderr, "no recorded controller address; pass HOST_PUBLIC_ADDRESS\n");
        return 1;
    }
    double wait = 20;
    if (argc == next + 2 && !strcmp(argv[next], "--wait")) wait = atof(argv[next + 1]);
    else if (argc != next) { usage(); return 1; }
    if (wait < 1 || wait > 120) wait = 20;
    if (geteuid() != 0) { fprintf(stderr, "must run as root\n"); return 2; }

    IOHIDManagerRef m = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    IOHIDDeviceRef d = find_device(m);
    if (!d) { fprintf(stderr, "no 045E:0C8F device (Surface Flex Pairing); is the Flex attached?\n"); return 3; }
    IOReturn r = IOHIDDeviceOpen(d, kIOHIDOptionsTypeNone);
    printf("open: 0x%08x\n", r);
    if (r != kIOReturnSuccess) return 3;

    uint8_t cap[2] = {RID_CAPABILITY, 0};
    CFIndex len = sizeof(cap);
    r = IOHIDDeviceGetReport(d, kIOHIDReportTypeFeature, RID_CAPABILITY, cap, &len);
    printf("feature 0x70: result=0x%08x length=%ld bytes=%02x %02x -> Seamless Pair Capable=%d\n", r, (long)len,
           cap[0], len > 1 ? cap[1] : 0, r == kIOReturnSuccess ? btusb_flex_capability(cap, (size_t)len) : -1);

    IOHIDDeviceRegisterInputReportCallback(d, g_input, sizeof(g_input), input_cb, NULL);
    IOHIDDeviceScheduleWithRunLoop(d, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);

    uint8_t hostReport[BTUSB_FLEX_HOST_REPORT];
    btusb_flex_host_report(hostReport, host);
    r = IOHIDDeviceSetReport(d, kIOHIDReportTypeFeature, RID_HOST_BT, hostReport, sizeof(hostReport));
    printf("feature 0x56 (host %s public): result=0x%08x\n", hostText, r);

    CFRunLoopRunInMode(kCFRunLoopDefaultMode, wait, false);
    if (g_have_device_report)
        printf("report 0x6E: keyboard %02X:%02X:%02X:%02X:%02X:%02X (%s) HostPairingExists=%d\n", g_kbd[5], g_kbd[4],
               g_kbd[3], g_kbd[2], g_kbd[1], g_kbd[0], g_kbd_random ? "random" : "public", g_pairing_exists);
    else
        printf("report 0x6E: none within %.0f s (Linux note: sent only when the keyboard has something to report; "
               "try detach/reattach)\n", wait);
    IOHIDDeviceUnscheduleFromRunLoop(d, CFRunLoopGetCurrent(), kCFRunLoopDefaultMode);
    IOHIDDeviceClose(d, kIOHIDOptionsTypeNone);
    CFRelease(d);
    CFRelease(m);
    printf("(status only: no pairing key sent)\n");
    return g_have_device_report ? 0 : 4;
}
