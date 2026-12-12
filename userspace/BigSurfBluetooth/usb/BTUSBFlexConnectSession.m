// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * CoreBluetooth pairing callback ordering for the Flex helper. The production
 * helper and host doubles use the same handlers, action value, and cleanup path.
 */
#import "BTUSBFlexConnectSession.h"
#include "BTUSBFlex.h"

@interface BTUSBFlexConnectSession ()
@property(nonatomic, strong) id<BTUSBFlexPairingConnection> connection;
@property(nonatomic, strong) id<BTUSBFlexPairingController> controller;
@property(nonatomic, copy) BTUSBFlexPairingFinish finishBlock;
@property(nonatomic) BOOL promptObserved;
@property(nonatomic) BOOL finished;
@end

@implementation BTUSBFlexConnectSession
- (instancetype)initWithConnection:(id<BTUSBFlexPairingConnection>)connection
                        controller:(id<BTUSBFlexPairingController>)controller
                            finish:(BTUSBFlexPairingFinish)finish {
    self = [super init];
    if (self) {
        _connection = connection;
        _controller = controller;
        _finishBlock = [finish copy];
    }
    return self;
}

- (void)finish:(int)result {
    if (self.finished)
        return;
    self.finished = YES;
    self.finishBlock(result);
}

- (void)installHandlers {
    __weak BTUSBFlexConnectSession *weakSelf = self;
    self.connection.pairingPromptHandler = ^(id pairingInfo) {
        (void)pairingInfo;
        BTUSBFlexConnectSession *strongSelf = weakSelf;
        if (!strongSelf || strongSelf.finished || strongSelf.promptObserved)
            return;
        /* CoreBluetooth CBConnection::_pairingPerformActionBLE: maps action 3
         * to "User canceled pairing" on macOS 26.7.1 25G241. Observation is
         * permanent before the asynchronous action starts: a racing pairing
         * completion therefore cannot report success. */
        strongSelf.promptObserved = YES;
        [strongSelf.connection pairingPerformAction:3 completionHandler:^(NSError *cancelError) {
            if (cancelError)
                fprintf(stderr, "bigsurf-flex-connect: pairing cancel failed: %s\n",
                        cancelError.localizedDescription.UTF8String);
            [strongSelf finish:5];
        }];
    };
    self.connection.pairingCompletedHandler = ^(id device, NSError *pairingError) {
        (void)device;
        BTUSBFlexConnectSession *strongSelf = weakSelf;
        if (!strongSelf || strongSelf.finished || strongSelf.promptObserved)
            return;
        if (pairingError) {
            fprintf(stderr, "bigsurf-flex-connect: pairing failed: %s\n",
                    pairingError.localizedDescription.UTF8String);
            [strongSelf finish:6];
        } else {
            [strongSelf finish:BTUSB_FLEX_CONNECT_RESULT_PAIRED];
        }
    };
}

- (void)cleanup {
    self.connection.pairingPromptHandler = nil;
    self.connection.pairingCompletedHandler = nil;
    [self.connection invalidate];
    [self.controller invalidate];
}
@end
