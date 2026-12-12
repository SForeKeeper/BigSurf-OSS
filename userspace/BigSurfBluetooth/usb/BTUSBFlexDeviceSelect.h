// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * CoreBluetooth device-array selection for the one-shot Flex helper. The local
 * macOS 26.7.1 CoreBluetooth binary establishes CBDevice.bleAddressData but no
 * CBDevice address-type getter, so callers may select only an unambiguous byte
 * match and must reject duplicate daemon records.
 */
#ifndef BIGSURF_BTUSB_FLEX_DEVICE_SELECT_H
#define BIGSURF_BTUSB_FLEX_DEVICE_SELECT_H
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@protocol BTUSBFlexAddressDevice <NSObject>
@property(nonatomic, copy) NSData *bleAddressData;
@end

enum btusb_flex_device_match {
    BTUSB_FLEX_DEVICE_NONE = 0,
    BTUSB_FLEX_DEVICE_UNIQUE,
    BTUSB_FLEX_DEVICE_AMBIGUOUS,
};

/* targetType is the HCI public/random identity retained for a future verified
 * daemon interface. It is validated by the caller but cannot disambiguate
 * CBDevice records on macOS 26.7.1 25G241. */
enum btusb_flex_device_match btusb_flex_select_device(
    NSArray<id<BTUSBFlexAddressDevice>> *devices,
    NSData *targetAddress,
    unsigned targetType,
    id<BTUSBFlexAddressDevice> _Nullable * _Nonnull selected);

NS_ASSUME_NONNULL_END
#endif
