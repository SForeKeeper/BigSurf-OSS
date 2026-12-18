// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Process lifetime half of Flex stale-bond repair. The Bluetooth state machine
 * authorizes requests; this module guarantees that at most one helper process
 * exists, including the interval between SIGTERM and observed termination.
 */
#import "BTUSBFlexProcess.h"
#include "BTUSBFlex.h"
#include "BTUSBStore.h"
#include <signal.h>

@interface BTUSBFlexProcess ()
@property(nonatomic, copy) NSString *helperPath;
@property(nonatomic) dispatch_queue_t callbackQueue;
@property(nonatomic) dispatch_queue_t stateQueue;
@property(nonatomic) dispatch_group_t activeGroup;
@property(nonatomic, copy) BTUSBFlexProcessCompletion completion;
@property(nonatomic, strong, nullable) NSTask *task;
@property(nonatomic) unsigned generation;
@end

@implementation BTUSBFlexProcess
- (instancetype)initWithHelperPath:(NSString *)helperPath
                     callbackQueue:(dispatch_queue_t)callbackQueue
                        completion:(BTUSBFlexProcessCompletion)completion {
    self = [super init];
    if (self) {
        _helperPath = [helperPath copy];
        _callbackQueue = callbackQueue;
        _completion = [completion copy];
        _stateQueue = dispatch_queue_create("org.bigsurf.flex-connect.process", DISPATCH_QUEUE_SERIAL);
        _activeGroup = dispatch_group_create();
    }
    return self;
}

- (int)startAddress:(const uint8_t *)address
               type:(unsigned)type
         generation:(unsigned)generation
          timeoutMs:(unsigned)timeoutMs {
    char text[18], timeout[16];
    btusb_address_text(address, text);
    unsigned helperTimeout = timeoutMs > BTUSB_FLEX_CONNECT_PROCESS_GRACE_MS
                                 ? timeoutMs - BTUSB_FLEX_CONNECT_PROCESS_GRACE_MS
                                 : (timeoutMs > 1 ? timeoutMs / 2 : 1);
    (void)snprintf(timeout, sizeof(timeout), "%u", helperTimeout);
    NSString *addressText = [NSString stringWithUTF8String:text];
    NSString *timeoutText = [NSString stringWithUTF8String:timeout];
    __block int result = -1;
    dispatch_sync(self.stateQueue, ^{
        /* A cancelling task still owns the slot. Clearing it before its
         * termination callback would permit two bluetoothd XPC clients. */
        if (self.task)
            return;
        NSTask *task = [NSTask new];
        task.executableURL = [NSURL fileURLWithPath:self.helperPath];
        task.arguments = @[@"--address", addressText, @"--type", type ? @"random" : @"public",
                           @"--timeout-ms", timeoutText];
        task.standardOutput = NSFileHandle.fileHandleWithStandardOutput;
        task.standardError = NSFileHandle.fileHandleWithStandardError;
        self.task = task;
        self.generation = generation;
        dispatch_group_enter(self.activeGroup);
        __weak BTUSBFlexProcess *weakSelf = self;
        task.terminationHandler = ^(NSTask *finished) {
            BTUSBFlexProcess *strongSelf = weakSelf;
            if (!strongSelf)
                return;
            int childResult = finished.terminationReason == NSTaskTerminationReasonExit
                                  ? finished.terminationStatus
                                  : 128 + finished.terminationStatus;
            dispatch_async(strongSelf.stateQueue, ^{
                if (strongSelf.task != finished)
                    return;
                finished.terminationHandler = nil;
                strongSelf.task = nil;
                dispatch_group_leave(strongSelf.activeGroup);
                dispatch_async(strongSelf.callbackQueue, ^{
                    strongSelf.completion(generation, childResult);
                });
            });
        };
        NSError *error = nil;
        if (![task launchAndReturnError:&error]) {
            fprintf(stderr, "bigsurf-btusb: Flex connect helper did not start: %s\n",
                    error.localizedDescription.UTF8String ?: "unknown error");
            task.terminationHandler = nil;
            self.task = nil;
            dispatch_group_leave(self.activeGroup);
            return;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeoutMs * NSEC_PER_MSEC),
                       self.stateQueue, ^{
            if (self.task == task)
                [self cancelTask:task];
        });
        result = 0;
    });
    return result;
}

- (void)cancelTask:(NSTask *)task {
    if (task.running)
        [task terminate];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                 (int64_t)BTUSB_FLEX_CONNECT_TERMINATE_GRACE_MS * NSEC_PER_MSEC),
                   self.stateQueue, ^{
        if (self.task == task && task.running)
            (void)kill(task.processIdentifier, SIGKILL);
    });
}

- (void)cancelGeneration:(unsigned)generation {
    dispatch_sync(self.stateQueue, ^{
        if (self.task && self.generation == generation)
            [self cancelTask:self.task];
    });
}

- (void)cancelAll {
    dispatch_sync(self.stateQueue, ^{
        if (self.task)
            [self cancelTask:self.task];
    });
}

- (BOOL)waitUntilIdleMs:(unsigned)timeoutMs {
    return dispatch_group_wait(self.activeGroup,
                               dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeoutMs * NSEC_PER_MSEC)) == 0;
}

- (BOOL)isIdle {
    __block BOOL idle;
    dispatch_sync(self.stateQueue, ^{ idle = self.task == nil; });
    return idle;
}
@end
