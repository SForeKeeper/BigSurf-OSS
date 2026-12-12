// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Production callback-arbitration tests for the private CoreBluetooth helper.
 * The doubles deliver the two races around action-3 completion and record the
 * same handler clearing and invalidation calls used during helper teardown.
 */
#import <Foundation/Foundation.h>
#import "BTUSBFlexConnectSession.h"
#include "BTUSBFlex.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

@interface TestConnection : NSObject <BTUSBFlexPairingConnection>
@property(nonatomic, copy, nullable) void (^pairingPromptHandler)(id pairingInfo);
@property(nonatomic, copy, nullable) void (^pairingCompletedHandler)(id device, NSError *error);
@property(nonatomic, copy, nullable) void (^cancelCompletion)(NSError *error);
@property(nonatomic) unsigned action;
@property(nonatomic) BOOL invalidated;
@end
@implementation TestConnection
- (void)pairingPerformAction:(unsigned)action completionHandler:(void (^)(NSError *error))completion {
    self.action = action;
    self.cancelCompletion = completion;
}
- (void)invalidate { self.invalidated = YES; }
@end

@interface TestController : NSObject <BTUSBFlexPairingController>
@property(nonatomic) BOOL invalidated;
@end
@implementation TestController
- (void)invalidate { self.invalidated = YES; }
@end

static void verify_cleanup(BTUSBFlexConnectSession *session, TestConnection *connection,
                           TestController *controller) {
    [session cleanup];
    CHECK(connection.pairingPromptHandler == nil);
    CHECK(connection.pairingCompletedHandler == nil);
    CHECK(connection.invalidated);
    CHECK(controller.invalidated);
}

static void completion_before_cancel(void) {
    TestConnection *connection = [TestConnection new];
    TestController *controller = [TestController new];
    __block unsigned finishes = 0;
    __block int result = -1;
    BTUSBFlexConnectSession *session = [[BTUSBFlexConnectSession alloc]
        initWithConnection:connection controller:controller finish:^(int value) {
            ++finishes;
            result = value;
        }];
    [session installHandlers];
    connection.pairingPromptHandler(@{});
    CHECK(connection.action == 3 && connection.cancelCompletion != nil);
    connection.pairingCompletedHandler(nil, nil);
    CHECK(finishes == 0 && result == -1);
    connection.cancelCompletion(nil);
    CHECK(finishes == 1 && result == 5);
    verify_cleanup(session, connection, controller);
}

static void cancel_before_completion(void) {
    TestConnection *connection = [TestConnection new];
    TestController *controller = [TestController new];
    __block unsigned finishes = 0;
    __block int result = -1;
    BTUSBFlexConnectSession *session = [[BTUSBFlexConnectSession alloc]
        initWithConnection:connection controller:controller finish:^(int value) {
            ++finishes;
            result = value;
        }];
    [session installHandlers];
    connection.pairingPromptHandler(@{});
    CHECK(connection.action == 3 && connection.cancelCompletion != nil);
    connection.cancelCompletion(nil);
    CHECK(finishes == 1 && result == 5);
    connection.pairingCompletedHandler(nil, nil);
    CHECK(finishes == 1 && result == 5);
    verify_cleanup(session, connection, controller);
}

static void ordinary_completion(void) {
    TestConnection *connection = [TestConnection new];
    TestController *controller = [TestController new];
    __block int result = -1;
    BTUSBFlexConnectSession *session = [[BTUSBFlexConnectSession alloc]
        initWithConnection:connection controller:controller finish:^(int value) { result = value; }];
    [session installHandlers];
    connection.pairingCompletedHandler(nil, nil);
    CHECK(result == BTUSB_FLEX_CONNECT_RESULT_PAIRED && connection.action == 0);
    verify_cleanup(session, connection, controller);
}

int main(void) {
    @autoreleasepool {
        completion_before_cancel();
        cancel_before_completion();
        ordinary_completion();
        printf("BTUSBFlexConnectSessionTests: %u checks passed\n", checks);
    }
    return 0;
}
