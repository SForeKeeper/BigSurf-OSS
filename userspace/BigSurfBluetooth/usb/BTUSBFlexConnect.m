// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * One-shot Flex connection client for the bridge's stale-bond repair path.
 * bigsurf-btusb starts it only after status 0x06, disconnect reason 0x16 and
 * the wired pairing exchange have armed split SMP. The helper asks bluetoothd
 * to own the link through CoreBluetooth and exits when pairing completes or a
 * bounded deadline expires; it never opens the HCI controller.
 *
 * GameControllerSettingsUI BluetoothManager.connect(to:) in macOS 26.7.1
 * 25G241 constructs CBConnection, installs pairing prompt/completion handlers,
 * sets its CBDevice with setPeerDevice:, and calls activateWithCompletion:.
 * bluetoothd CBDaemonXPCConnection::_entitledAndReturnError: in the same build
 * requires com.apple.bluetooth.system or com.apple.bluetooth.internal plus an
 * approved signing identity. The build signs this private helper with the
 * minimal first entitlement and the approved com.apple.BluetoothSettings
 * identity; this repository's private Surface boots with AMFI enforcement
 * bypassed for such ad-hoc signatures.
 */
#import <Foundation/Foundation.h>
#include "BTUSBFlex.h"
#import "BTUSBFlexDeviceSelect.h"
#import "BTUSBFlexConnectSession.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <signal.h>

@interface CBDevice : NSObject <BTUSBFlexAddressDevice>
@property(nonatomic, copy) NSUUID *identifier;
@property(nonatomic, copy) NSData *bleAddressData;
@property(nonatomic) uint64_t deviceFlags;
@end

@interface CBController : NSObject <BTUSBFlexPairingController>
@property(nonatomic) dispatch_queue_t dispatchQueue;
- (void)activateWithCompletion:(void (^)(NSError *error))completion;
- (void)getDevicesWithFlags:(unsigned)flags completionHandler:(void (^)(NSArray<CBDevice *> *devices, NSError *error))completion;
- (void)invalidate;
@end

@interface CBConnection : NSObject <BTUSBFlexPairingConnection>
@property(nonatomic) dispatch_queue_t dispatchQueue;
@property(nonatomic, strong) CBDevice *peerDevice;
@property(nonatomic, copy, nullable) void (^pairingPromptHandler)(id pairingInfo);
@property(nonatomic, copy, nullable) void (^pairingCompletedHandler)(id device, NSError *error);
- (void)activateWithCompletion:(void (^)(NSError *error))completion;
- (void)pairingPerformAction:(unsigned)action completionHandler:(void (^)(NSError *error))completion;
- (void)invalidate;
@end

static void usage(void) {
    fputs("usage: bigsurf-flex-connect --address XX:XX:XX:XX:XX:XX --type public|random --timeout-ms N\n", stderr);
}

/* Converts the bridge's displayed address back to the HCI byte order carried
 * by CBDevice's bleAddressData. */
static int parse_address(const char *text, uint8_t address[6]) {
    unsigned octets[6];
    char extra;
    if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x%c", &octets[5], &octets[4], &octets[3],
               &octets[2], &octets[1], &octets[0], &extra) != 6)
        return -1;
    for (unsigned i = 0; i < 6; ++i)
        address[i] = (uint8_t)octets[i];
    return 0;
}

static int parse_timeout(const char *text, unsigned *timeoutMs) {
    char *end = NULL;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || !text[0] || *end || !value || value > 60000)
        return -1;
    *timeoutMs = (unsigned)value;
    return 0;
}

static volatile sig_atomic_t requestedSignal;
static void request_signal(int number) { requestedSignal = number; }

static void finish_once(_Atomic int *result, dispatch_semaphore_t done, int value, const char *message) {
    int pending = -1;
    if (!atomic_compare_exchange_strong(result, &pending, value))
        return;
    fprintf(stderr, "bigsurf-flex-connect: %s\n", message);
    dispatch_semaphore_signal(done);
}

int main(int argc, char **argv) {
    /* NSTask cancellation uses SIGTERM. Ignore its default disposition before
     * constructing Objective-C state; dispatch sources below turn it into the
     * same invalidation path as every other helper result. */
    signal(SIGTERM, request_signal);
    signal(SIGINT, request_signal);
    @autoreleasepool {
        const char *addressText = NULL, *typeText = NULL, *timeoutText = NULL;
        for (int i = 1; i < argc; ++i) {
            if ((!strcmp(argv[i], "--address") || !strcmp(argv[i], "--type") || !strcmp(argv[i], "--timeout-ms")) &&
                i + 1 < argc) {
                const char *value = argv[++i];
                if (!strcmp(argv[i - 1], "--address")) addressText = value;
                else if (!strcmp(argv[i - 1], "--type")) typeText = value;
                else timeoutText = value;
            } else {
                usage();
                return 2;
            }
        }
        unsigned timeoutMs = 0, type = 0;
        uint8_t address[6];
        if (!addressText || !typeText || !timeoutText || parse_address(addressText, address) ||
            parse_timeout(timeoutText, &timeoutMs) ||
            (strcmp(typeText, "public") && strcmp(typeText, "random"))) {
            usage();
            return 2;
        }
        type = !strcmp(typeText, "random");

        Class controllerClass = NSClassFromString(@"CBController");
        Class connectionClass = NSClassFromString(@"CBConnection");
        if (!controllerClass || !connectionClass) {
            fputs("bigsurf-flex-connect: private CoreBluetooth classes unavailable\n", stderr);
            return 3;
        }
        CBController *controller = [controllerClass new];
        if (!controller) {
            fputs("bigsurf-flex-connect: CoreBluetooth controller construction failed\n", stderr);
            return 3;
        }

        NSData *targetAddress = [NSData dataWithBytes:address length:sizeof(address)];
        dispatch_queue_t queue = dispatch_queue_create("org.bigsurf.flex-connect", DISPATCH_QUEUE_SERIAL);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block _Atomic int result = -1;
        __block CBConnection *connection = nil;
        __block BTUSBFlexConnectSession *session = nil;
        dispatch_source_t terminateSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, queue);
        dispatch_source_t interruptSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, queue);
        dispatch_source_set_event_handler(terminateSource, ^{
            finish_once(&result, done, 128 + SIGTERM, "termination requested");
        });
        dispatch_source_set_event_handler(interruptSource, ^{
            finish_once(&result, done, 128 + SIGINT, "interrupt requested");
        });
        dispatch_resume(terminateSource);
        dispatch_resume(interruptSource);
        if (requestedSignal)
            finish_once(&result, done, 128 + requestedSignal, "termination requested before helper setup");
        controller.dispatchQueue = queue;
        [controller activateWithCompletion:^(NSError *error) {
            if (error) {
                fprintf(stderr, "bigsurf-flex-connect: controller activation failed: %s\n",
                        error.localizedDescription.UTF8String);
                finish_once(&result, done, 3, "CBController activation failed");
                return;
            }
            /* A bonded peer already has bluetoothd-owned identity and flags.
             * Querying with zero omits gDvF from CBController's macOS 26.7.1
             * GtDv request and asks for bluetoothd's default device array;
             * inventing a UUID here would discard the daemon's device state. */
            [controller getDevicesWithFlags:0 completionHandler:^(NSArray<CBDevice *> *devices, NSError *queryError) {
                if (queryError) {
                    fprintf(stderr, "bigsurf-flex-connect: device query failed: %s\n",
                            queryError.localizedDescription.UTF8String);
                    finish_once(&result, done, 7, "CBController device query failed");
                    return;
                }
                id<BTUSBFlexAddressDevice> selected = nil;
                enum btusb_flex_device_match match = btusb_flex_select_device(
                    (NSArray<id<BTUSBFlexAddressDevice>> *)devices, targetAddress, type, &selected);
                if (match == BTUSB_FLEX_DEVICE_AMBIGUOUS) {
                    finish_once(&result, done, 7,
                                "multiple bonded devices share the Flex address; address type is not verifiable");
                    return;
                }
                if (match == BTUSB_FLEX_DEVICE_NONE) {
                    finish_once(&result, done, 7, "bonded Flex device not found by Bluetooth address");
                    return;
                }
                CBDevice *device = (CBDevice *)selected;
                /* CBDeviceFlagsToString in 25G241 names bit 18 UserConnected.
                 * bluetoothd's separate DoNotAutoConnect state has no verified
                 * CBDevice getter, so absence of this bit is telemetry only and
                 * must not be treated as a user-disconnect veto. */
                fprintf(stderr, "bigsurf-flex-connect: device flags=0x%llx user-connected=%s\n",
                        (unsigned long long)device.deviceFlags,
                        (device.deviceFlags & (UINT64_C(1) << 18)) ? "yes" : "no");

                connection = [connectionClass new];
                if (!connection) {
                    finish_once(&result, done, 3, "CBConnection construction failed");
                    return;
                }
                connection.dispatchQueue = queue;
                session = [[BTUSBFlexConnectSession alloc]
                    initWithConnection:connection controller:controller finish:^(int sessionResult) {
                        finish_once(&result, done, sessionResult,
                                    sessionResult == BTUSB_FLEX_CONNECT_RESULT_PAIRED
                                        ? "pairing completed"
                                        : sessionResult == 5 ? "pairing requested UI input and was canceled"
                                                             : "pairing did not complete");
                    }];
                [session installHandlers];
                connection.peerDevice = device;
                [connection activateWithCompletion:^(NSError *activationError) {
                    if (activationError) {
                        fprintf(stderr, "bigsurf-flex-connect: activation failed: %s\n",
                                activationError.localizedDescription.UTF8String);
                        finish_once(&result, done, 4, "CBConnection activation failed");
                    } else {
                        fprintf(stderr, "bigsurf-flex-connect: CBConnection activated for %s (%s)\n", addressText,
                                type ? "random" : "public");
                    }
                }];
            }];
        }];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeoutMs * NSEC_PER_MSEC)))
            finish_once(&result, done, 124, "pairing deadline expired");
        dispatch_sync(queue, ^{
            dispatch_source_cancel(terminateSource);
            dispatch_source_cancel(interruptSource);
            if (session)
                [session cleanup];
            else
                [controller invalidate];
        });
        return atomic_load(&result);
    }
}
