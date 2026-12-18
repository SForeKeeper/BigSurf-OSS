// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Bounded child-process controller for the Flex CoreBluetooth helper.
 * bigsurf-btusb calls start/cancel from its serial core queue; process state is
 * isolated on a private queue so termination and escalation continue while the
 * core is stopping. Completion returns to the caller-supplied queue.
 */
#ifndef BIGSURF_BTUSB_FLEX_PROCESS_H
#define BIGSURF_BTUSB_FLEX_PROCESS_H
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef void (^BTUSBFlexProcessCompletion)(unsigned generation, int result);

@interface BTUSBFlexProcess : NSObject
- (instancetype)initWithHelperPath:(NSString *)helperPath
                     callbackQueue:(dispatch_queue_t)callbackQueue
                        completion:(BTUSBFlexProcessCompletion)completion;
/* Starts one child when no running or cancelling child is tracked. timeoutMs is
 * the bridge's outer deadline; the helper receives an earlier deadline that
 * leaves time for orderly termination. Returns 0 or -1 on overlap/launch error. */
- (int)startAddress:(const uint8_t *)address
               type:(unsigned)type
         generation:(unsigned)generation
          timeoutMs:(unsigned)timeoutMs;
/* Cancellation is idempotent. The task remains occupied until NSTask reports
 * termination; a child that ignores SIGTERM is killed after the grace period. */
- (void)cancelGeneration:(unsigned)generation;
- (void)cancelAll;
/* Teardown calls cancelAll first, then waits off the callback queue. */
- (BOOL)waitUntilIdleMs:(unsigned)timeoutMs;
- (BOOL)isIdle;
@end

NS_ASSUME_NONNULL_END
#endif
