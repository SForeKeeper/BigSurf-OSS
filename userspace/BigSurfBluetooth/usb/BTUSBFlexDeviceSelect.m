// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Pure selection half of the private CoreBluetooth helper. Keeping it separate
 * lets host tests exercise the exact production ambiguity rule without loading
 * private classes or contacting bluetoothd.
 */
#import "BTUSBFlexDeviceSelect.h"

enum btusb_flex_device_match btusb_flex_select_device(
    NSArray<id<BTUSBFlexAddressDevice>> *devices,
    NSData *targetAddress,
    unsigned targetType,
    id<BTUSBFlexAddressDevice> _Nullable * _Nonnull selected) {
    (void)targetType;
    *selected = nil;
    for (id<BTUSBFlexAddressDevice> candidate in devices) {
        if (![candidate.bleAddressData isEqualToData:targetAddress])
            continue;
        if (*selected) {
            *selected = nil;
            return BTUSB_FLEX_DEVICE_AMBIGUOUS;
        }
        *selected = candidate;
    }
    return *selected ? BTUSB_FLEX_DEVICE_UNIQUE : BTUSB_FLEX_DEVICE_NONE;
}
