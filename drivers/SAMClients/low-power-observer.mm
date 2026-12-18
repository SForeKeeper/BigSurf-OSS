// Explicit opt-in only; no launchd installation. Build command in README.
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include "LowPowerPolicy.hpp"

static BigSurfSAM::LowPowerPolicy policy;
static bool exiting = false;
static unsigned attempts = 0;
static dispatch_source_t timerSource, terminateSource, interruptSource;

static void poll() {
    @autoreleasepool {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("SAMTelemetry"));
        bool available = false;
        uint32_t observed = 0;
        if (service) {
            CFTypeRef valid = IORegistryEntryCreateCFProperty(service, CFSTR("PlatformProfileValid"), kCFAllocatorDefault, 0);
            CFTypeRef value = IORegistryEntryCreateCFProperty(service, CFSTR("PlatformProfile"), kCFAllocatorDefault, 0);
            available = valid && CFGetTypeID(valid) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)valid);
            if (value && CFGetTypeID(value) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)value, kCFNumberSInt32Type, &observed);
            if (valid) CFRelease(valid);
            if (value) CFRelease(value);
        }
        uint32_t target = policy.step(NSProcessInfo.processInfo.lowPowerModeEnabled, available, observed, exiting);
        if (target) {
            NSDictionary *request = @{ @"PlatformProfile": @(target), @"ExpectedPlatformProfile": @(observed) };
            kern_return_t result = IORegistryEntrySetCFProperties(service, (__bridge CFTypeRef)request);
            policy.complete(result == KERN_SUCCESS);
            if (result == kIOReturnBusy) { policy.owns = false; policy.relinquished = true; }
            fprintf(stderr, "SAM low-power profile %u expected %u result 0x%x\n", target, observed, result);
            if (result == KERN_SUCCESS) attempts = 0;
            else ++attempts;
        } else if (!available || !observed) ++attempts;
        else attempts = 0;
        if (service) IOObjectRelease(service);
        if (exiting && (!policy.owns || attempts >= 6)) {
            if (policy.owns) fprintf(stderr, "SAM profile restoration unavailable; restore recorded profile %u manually\n", policy.previous);
            exit(policy.owns ? 1 : 0);
        }
        // Six bounded retries per notification. A new OS policy notification
        // or a fresh explicit process invocation can retry after exhaustion.
        dispatch_source_set_timer(timerSource, attempts >= 6 ? DISPATCH_TIME_FOREVER : dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), DISPATCH_TIME_FOREVER, NSEC_PER_SEC / 10);
    }
}
int main(int argc, const char **argv) {
    @autoreleasepool {
        if (argc != 2 || strcmp(argv[1], "--enable") != 0) {
            fprintf(stderr, "Usage: sudo sam-low-power-observer --enable\nNo policy is changed without explicit enable. SIGTERM/Ctrl-C attempts conditional restoration.\n");
            return 2;
        }
        if (geteuid() != 0) { fprintf(stderr, "Administrator privileges required\n"); return 2; }
        dispatch_queue_t queue = dispatch_get_main_queue();
        timerSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
        dispatch_source_set_event_handler(timerSource, ^{ poll(); });
        dispatch_resume(timerSource);
        signal(SIGTERM, SIG_IGN); signal(SIGINT, SIG_IGN);
        terminateSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, queue);
        interruptSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, queue);
        dispatch_source_set_event_handler(terminateSource, ^{ exiting = true; attempts = 0; poll(); });
        dispatch_source_set_event_handler(interruptSource, ^{ exiting = true; attempts = 0; poll(); });
        dispatch_resume(terminateSource); dispatch_resume(interruptSource);
        [[NSNotificationCenter defaultCenter] addObserverForName:NSProcessInfoPowerStateDidChangeNotification object:nil queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *) { attempts = 0; poll(); }];
        poll();
        dispatch_main();
    }
}
