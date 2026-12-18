/*
 * #128 X6b: Night Shift on and off from the command line, for the gate-open runbook check (with the HDR gate open
 * CoreDisplay's AllowMatrixNightShift moves Night Shift to the pipe colour matrix, GATE.md reader 6). CoreBrightness's
 * CBBlueLightClient (25G241 CoreBrightness exports _OBJC_CLASS_$_CBBlueLightClient; selectors setEnabled:,
 * getBlueLightStatus:, getStrength:), looked up at run time.
 *
 * usage: nightshift get | on | off      (as the console user: sudo launchctl asuser <uid> ./nightshift ...)
 * Prints "nightshift active <0|1> enabled <0|1> mode <n> strength <f>" (after the change for on/off).
 * Exit 0 on success, 1 when the class or a call fails, 2 on usage errors.
 * build: tools/nightshift/build.sh (x86_64, macOS 26.0, ad-hoc signed)
 */
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <stdio.h>
#include <string.h>

// The status record getBlueLightStatus: fills: active, enabled, sun schedule permitted (BOOLs), mode (int), the
// schedule and flags after; a larger zeroed buffer than the record so a longer layout is harmless.
typedef struct { BOOL active, enabled, sunSchedulePermitted; int mode; uint8_t rest[56]; } Status;

static int print(id client)
{
    Status s; memset(&s, 0, sizeof s);
    float strength = -1;
    BOOL ok = ((BOOL (*)(id, SEL, Status *))objc_msgSend)(client, sel_registerName("getBlueLightStatus:"), &s);
    ((BOOL (*)(id, SEL, float *))objc_msgSend)(client, sel_registerName("getStrength:"), &strength);
    printf("nightshift active %d enabled %d mode %d strength %.3f status-call %d\n", s.active, s.enabled, s.mode,
           (double)strength, ok);
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc != 2 || (strcmp(argv[1], "get") && strcmp(argv[1], "on") && strcmp(argv[1], "off"))) {
            printf("usage: nightshift get|on|off\n");
            return 2;
        }
        dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_LAZY);
        Class cls = NSClassFromString(@"CBBlueLightClient");
        id client = cls ? [[cls alloc] init] : nil;
        if (!client) { printf("CBBlueLightClient missing\n"); return 1; }
        if (strcmp(argv[1], "get")) {
            BOOL on = !strcmp(argv[1], "on");
            BOOL ok = ((BOOL (*)(id, SEL, BOOL))objc_msgSend)(client, sel_registerName("setEnabled:"), on);
            printf("setEnabled %d result %d\n", on, ok);
            [NSThread sleepForTimeInterval:1.0];
            if (!ok) return 1;
        }
        return print(client);
    }
}
