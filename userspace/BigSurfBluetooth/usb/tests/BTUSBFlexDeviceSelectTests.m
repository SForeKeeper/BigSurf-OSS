// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Production-selector tests for CoreBluetooth device arrays. Public and random
 * requests accept one byte match; duplicate daemon records are rejected because
 * macOS 26.7.1 exposes no verified CBDevice address-type getter.
 */
#import <Foundation/Foundation.h>
#import "BTUSBFlexDeviceSelect.h"

static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

@interface TestDevice : NSObject <BTUSBFlexAddressDevice>
@property(nonatomic, copy) NSData *bleAddressData;
@end
@implementation TestDevice
@end

static TestDevice *device(const uint8_t address[6]) {
    TestDevice *result = [TestDevice new];
    result.bleAddressData = [NSData dataWithBytes:address length:6];
    return result;
}

int main(void) {
    @autoreleasepool {
        const uint8_t targetBytes[6] = {1, 2, 3, 4, 5, 0xc6};
        const uint8_t otherBytes[6] = {6, 5, 4, 3, 2, 1};
        NSData *target = [NSData dataWithBytes:targetBytes length:6];
        TestDevice *match = device(targetBytes);
        TestDevice *other = device(otherBytes);
        id<BTUSBFlexAddressDevice> selected = nil;
        CHECK(btusb_flex_select_device(@[other, match], target, 0, &selected) == BTUSB_FLEX_DEVICE_UNIQUE);
        CHECK(selected == match);
        selected = nil;
        CHECK(btusb_flex_select_device(@[match], target, 1, &selected) == BTUSB_FLEX_DEVICE_UNIQUE);
        CHECK(selected == match);
        selected = match;
        CHECK(btusb_flex_select_device(@[other], target, 0, &selected) == BTUSB_FLEX_DEVICE_NONE);
        CHECK(selected == nil);
        TestDevice *duplicate = device(targetBytes);
        CHECK(btusb_flex_select_device(@[match, other, duplicate], target, 1, &selected) ==
              BTUSB_FLEX_DEVICE_AMBIGUOUS);
        CHECK(selected == nil);
        printf("BTUSBFlexDeviceSelectTests: %u checks passed\n", checks);
    }
    return 0;
}
