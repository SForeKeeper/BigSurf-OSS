// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise Apple's actual state machine without creating a controller interface.
#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#include <stdio.h>
#include <stdlib.h>
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
@interface BTUSBInterruptSink : NSObject
@property(nonatomic) unsigned interrupts;
@property(nonatomic) IOUSBHostCIMessage last;
@property(nonatomic) IOUSBHostCIMessage frameNumberMessage;
@property(nonatomic) IOUSBHostCIMessage frameTimestampMessage;
@end
@implementation BTUSBInterruptSink
- (BOOL)enqueueInterrupt:(const IOUSBHostCIMessage *)message error:(NSError **)error {
    (void)error; _last = *message; ++_interrupts;
    unsigned type = message->control & IOUSBHostCIMessageControlType;
    if (type == IOUSBHostCIMessageTypeFrameNumberUpdate) _frameNumberMessage = *message;
    if (type == IOUSBHostCIMessageTypeFrameTimestampUpdate) _frameTimestampMessage = *message;
    return YES;
}
- (BOOL)enqueueInterrupts:(const IOUSBHostCIMessage *)messages count:(NSUInteger)count error:(NSError **)error {
    for (NSUInteger i = 0; i < count; ++i) [self enqueueInterrupt:messages + i error:error];
    return YES;
}
- (BOOL)enqueueInterrupt:(const IOUSBHostCIMessage *)message expedite:(BOOL)expedite error:(NSError **)error {
    (void)expedite; return [self enqueueInterrupt:message error:error];
}
@end
static IOUSBHostCIMessage command(unsigned type) {
    return (IOUSBHostCIMessage){ .control = type | IOUSBHostCIMessageControlValid, .data0 = 1 | (0x82 << 8), .data1 = 0 };
}
static IOUSBHostCIEndpointStateMachine *endpoint(BTUSBInterruptSink *sink, IOUSBHostCIMessage *messages) {
    IOUSBHostCIMessage c = command(IOUSBHostCIMessageTypeEndpointCreate);
    const uint8_t descriptor[] = {7, 5, 0x82, 2, 64, 0, 0};
    c.data1 = (uint64_t)(uintptr_t)descriptor;
    NSError *error = nil;
    IOUSBHostCIEndpointStateMachine *ep = [[IOUSBHostCIEndpointStateMachine alloc] initWithInterface:(IOUSBHostControllerInterface *)sink command:&c error:&error];
    CHECK(ep != nil); CHECK([ep respondToCommand:&c status:IOUSBHostCIMessageStatusSuccess error:&error]);
    CHECK(ep.endpointState == IOUSBHostCIEndpointStatePaused);
    c = command(IOUSBHostCIMessageTypeEndpointSetNextTransfer); c.data1 = (uint64_t)(uintptr_t)messages;
    CHECK([ep respondToCommand:&c status:IOUSBHostCIMessageStatusSuccess error:&error]);
    CHECK([ep processDoorbell:1 | (0x82 << 8) error:&error]);
    CHECK(ep.endpointState == IOUSBHostCIEndpointStateActive);
    return ep;
}
// This isolates the userspace state machine; it does not exercise kernel pipe creation.
static void isochronous_endpoints(BTUSBInterruptSink *sink) {
    const uint8_t sizes[] = {0, 9, 17, 25, 33, 49};
    const uint8_t addresses[] = {0x83, 0x03};
    for (unsigned a = 0; a < sizeof(addresses); ++a) {
        for (unsigned i = 0; i < sizeof(sizes); ++i) {
            uint8_t address = addresses[a];
            uint8_t descriptor[] = {7, 5, address, 1, sizes[i], 0, 1};
            IOUSBHostCIMessage c = command(IOUSBHostCIMessageTypeEndpointCreate);
            c.data0 = 1 | (address << 8); c.data1 = (uint64_t)(uintptr_t)descriptor;
            IOUSBHostCIEndpointStateMachine *ep = [[IOUSBHostCIEndpointStateMachine alloc]
                initWithInterface:(IOUSBHostControllerInterface *)sink command:&c error:NULL];
            CHECK(ep != nil);
            CHECK([ep respondToCommand:&c status:IOUSBHostCIMessageStatusSuccess error:NULL]);
            CHECK(ep.endpointState == IOUSBHostCIEndpointStatePaused);
            IOUSBHostCIMessage transfer[2] = {{.control = IOUSBHostCIMessageTypeIsochronousTransfer | IOUSBHostCIMessageControlValid, .data0 = sizes[i]}, {0}};
            c = command(IOUSBHostCIMessageTypeEndpointSetNextTransfer);
            c.data0 = 1 | (address << 8); c.data1 = (uint64_t)(uintptr_t)transfer;
            CHECK([ep respondToCommand:&c status:IOUSBHostCIMessageStatusSuccess error:NULL]);
            CHECK([ep processDoorbell:1 | (address << 8) error:NULL]);
            CHECK(ep.currentTransferMessage == transfer);
            unsigned before = sink.interrupts;
            CHECK([ep enqueueTransferCompletionForMessage:transfer status:IOUSBHostCIMessageStatusSuccess transferLength:sizes[i] error:NULL]);
            CHECK(sink.interrupts == before + 1);
            CHECK(sink.last.data1 == (uint64_t)(uintptr_t)transfer);
        }
    }
}
int main(void) {
    @autoreleasepool {
        BTUSBInterruptSink *sink = [BTUSBInterruptSink new];
        IOUSBHostCIControllerStateMachine *controller = [[IOUSBHostCIControllerStateMachine alloc] initWithInterface:(IOUSBHostControllerInterface *)sink error:NULL];
        CHECK(controller != nil);
        IOUSBHostCIMessage cc = command(IOUSBHostCIMessageTypeControllerPowerOn);
        CHECK([controller inspectCommand:&cc error:NULL]);
        CHECK([controller respondToCommand:&cc status:IOUSBHostCIMessageStatusSuccess error:NULL]);
        cc = command(IOUSBHostCIMessageTypeControllerStart);
        CHECK([controller respondToCommand:&cc status:IOUSBHostCIMessageStatusSuccess error:NULL]);
        CHECK(controller.controllerState == IOUSBHostCIControllerStateActive);
        // x86 mach absolute ticks are nanoseconds: two frame samples 1 ms apart.
        cc = command(IOUSBHostCIMessageTypeControllerFrameNumber);
        CHECK([controller inspectCommand:&cc error:NULL]);
        unsigned frameBefore = sink.interrupts;
        CHECK([controller respondToCommand:&cc status:IOUSBHostCIMessageStatusSuccess frame:100 timestamp:100000000 error:NULL]);
        CHECK(sink.interrupts == frameBefore + 3);
        CHECK(sink.frameNumberMessage.data1 == 100);
        CHECK(sink.frameTimestampMessage.data1 == 100000000);
        CHECK([controller respondToCommand:&cc status:IOUSBHostCIMessageStatusSuccess frame:101 timestamp:101000000 error:NULL]);
        CHECK(sink.frameNumberMessage.data1 == 101);
        CHECK(sink.frameTimestampMessage.data1 == 101000000);
        IOUSBHostCIPortStateMachine *port = [[IOUSBHostCIPortStateMachine alloc] initWithInterface:(IOUSBHostControllerInterface *)sink portNumber:1 error:NULL];
        CHECK(port != nil);
        IOUSBHostCIMessage pc = command(IOUSBHostCIMessageTypePortPowerOn);
        pc.data0 = 1;
        CHECK([port inspectCommand:&pc error:NULL]);
        port.powered = YES;
        CHECK([port respondToCommand:&pc status:IOUSBHostCIMessageStatusSuccess error:NULL]);
        CHECK(port.powered);
        CHECK([port updateLinkState:IOUSBHostCILinkStateRxDetect speed:IOUSBHostCIDeviceSpeedFull inhibitLinkStateChange:YES error:NULL]);
        port.connected = YES;
        CHECK(port.connected);
        IOUSBHostCIMessage dc = command(IOUSBHostCIMessageTypeDeviceCreate);
        IOUSBHostCIDeviceStateMachine *device = [[IOUSBHostCIDeviceStateMachine alloc] initWithInterface:(IOUSBHostControllerInterface *)sink command:&dc error:NULL];
        CHECK(device != nil);
        CHECK([device respondToCommand:&dc status:IOUSBHostCIMessageStatusSuccess deviceAddress:1 error:NULL]);
        CHECK(device.deviceAddress == 1);
        dc = command(IOUSBHostCIMessageTypeDeviceDestroy);
        CHECK([device respondToCommand:&dc status:IOUSBHostCIMessageStatusSuccess error:NULL]);
        IOUSBHostCIMessage m[4] = {
            { .control = IOUSBHostCIMessageTypeNormalTransfer | IOUSBHostCIMessageControlValid | IOUSBHostCIMessageControlNoResponse, .data0 = 1 },
            { .control = IOUSBHostCIMessageTypeNormalTransfer | IOUSBHostCIMessageControlValid, .data0 = 2 }, {0}, {0}
        };
        IOUSBHostCIEndpointStateMachine *ep = endpoint(sink, m);
        CHECK(ep.currentTransferMessage == m);
        unsigned before = sink.interrupts;
        // Completion skips preceding NoResponse entries and matches the final entry.
        CHECK([ep enqueueTransferCompletionForMessage:m + 1 status:IOUSBHostCIMessageStatusSuccess transferLength:2 error:NULL]);
        CHECK(sink.interrupts == before + 1); CHECK(ep.currentTransferMessage == m + 2);
        CHECK(sink.last.data0 == 2); CHECK(sink.last.data1 == (uint64_t)(uintptr_t)(m + 1));
        // Passing the NoResponse entry itself advances it but fails pointer matching.
        ep = endpoint(sink, m); before = sink.interrupts;
        CHECK(![ep enqueueTransferCompletionForMessage:m status:IOUSBHostCIMessageStatusSuccess transferLength:1 error:NULL]);
        CHECK(sink.interrupts == before); CHECK(ep.currentTransferMessage == m + 1);
        // A doorbell follows leading Link entries.
        IOUSBHostCIMessage linked[2] = { m[1], {0} };
        m[0].control = IOUSBHostCIMessageTypeLink | IOUSBHostCIMessageControlValid | IOUSBHostCIMessageControlNoResponse;
        m[0].data1 = (uint64_t)(uintptr_t)linked;
        ep = endpoint(sink, m); CHECK(ep.currentTransferMessage == linked);
        CHECK([ep enqueueTransferCompletionForMessage:linked status:IOUSBHostCIMessageStatusSuccess transferLength:2 error:NULL]);
        CHECK(ep.currentTransferMessage == linked + 1);
        // A completion length describes the final structure, not skipped entries.
        m[0].control = IOUSBHostCIMessageTypeNormalTransfer | IOUSBHostCIMessageControlValid;
        m[0].data0 = 8;
        ep = endpoint(sink, m);
        CHECK([ep enqueueTransferCompletionForMessage:m status:IOUSBHostCIMessageStatusSuccess transferLength:3 error:NULL]);
        CHECK(sink.last.data0 == 3);
        // EndpointStopped preserves Active and its cursor until Pause is answered.
        ep = endpoint(sink, m);
        CHECK([ep enqueueTransferCompletionForMessage:m status:IOUSBHostCIMessageStatusEndpointStopped transferLength:0 error:NULL]);
        CHECK(ep.endpointState == IOUSBHostCIEndpointStateActive);
        CHECK(ep.currentTransferMessage == m);
        IOUSBHostCIMessage pause = command(IOUSBHostCIMessageTypeEndpointPause);
        CHECK([ep inspectCommand:&pause error:NULL]);
        CHECK([ep respondToCommand:&pause status:IOUSBHostCIMessageStatusSuccess error:NULL]);
        CHECK(ep.endpointState == IOUSBHostCIEndpointStatePaused);
        isochronous_endpoints(sink);
        printf("BTUSBSDKTests: %u checks passed\n", checks);
    }
    return 0;
}
