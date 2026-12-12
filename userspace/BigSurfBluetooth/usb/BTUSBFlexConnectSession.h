// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Pairing-callback arbitration for the one-shot CoreBluetooth helper. Private
 * objects feed this class on one serial queue; observing any UI prompt makes
 * success impossible, while terminal cleanup clears handlers before invalidating
 * the connection and controller.
 */
#ifndef BIGSURF_BTUSB_FLEX_CONNECT_SESSION_H
#define BIGSURF_BTUSB_FLEX_CONNECT_SESSION_H
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@protocol BTUSBFlexPairingConnection <NSObject>
@property(nonatomic, copy, nullable) void (^pairingPromptHandler)(id pairingInfo);
@property(nonatomic, copy, nullable) void (^pairingCompletedHandler)(id device, NSError * _Nullable error);
- (void)pairingPerformAction:(unsigned)action completionHandler:(void (^)(NSError * _Nullable error))completion;
- (void)invalidate;
@end

@protocol BTUSBFlexPairingController <NSObject>
- (void)invalidate;
@end

typedef void (^BTUSBFlexPairingFinish)(int result);

@interface BTUSBFlexConnectSession : NSObject
- (instancetype)initWithConnection:(id<BTUSBFlexPairingConnection>)connection
                        controller:(id<BTUSBFlexPairingController>)controller
                            finish:(BTUSBFlexPairingFinish)finish;
- (void)installHandlers;
- (void)cleanup;
@end

NS_ASSUME_NONNULL_END
#endif
