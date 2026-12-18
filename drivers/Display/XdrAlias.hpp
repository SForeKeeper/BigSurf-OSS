// SPDX-License-Identifier: MIT
// The product ID under which the Studio Display XDR is served to macOS on a head that offers HDR10 (#1028).
// KmsHead::latch applies it to the copy of the EDID that IODisplay and CoreDisplay read (getDDCBlock); the bridge's
// connector, and so Linux, keeps the sink's own EDID.
//
// Why: CoreDisplay's Display::SupportsHDRMode (25G241) refuses HDR modes to Apple displays (vendor 0x610) with
// product 0xae21-23, 0xae2d-2f, 0xae38-3f and 0xae42-47; the XDR's EDID says 0xae42, so macOS never offers it the
// HDR10 it declares (CTA-861 HDR static metadata: ST 2084, BT.2020 RGB, 2030 cd/m2). macOS takes a display's
// product from EDID bytes 10-11: IODisplay publishes DisplayProductID from them (IOGraphicsFamily IODisplay.cpp)
// and looks its override up under DisplayVendorID-610/DisplayProductID-<product>.
//
// The alias is 0xae40, for three reasons read from macOS 26.7.1 (25G241):
// - it is outside that exclusion list;
// - it is an ID of the same model: ProDisplayLibrary's model check takes products 0xae40-0xae43 as one model, and
//   SkyLight names the display behind the XDR's USB HID device (05ac:1116) as (0x610, 0xae40) when it builds its
//   preset controller, so the preset path names this product already;
// - /System/Library/Displays/Contents/Resources/Overrides/DisplayVendorID-610 has no DisplayProductID-ae40 (it has
//   ae42 and ae43), so no other display's name or resolution list is applied. The ae42 override (name, scaled
//   resolutions, rotation and refresh policy) no longer applies either; tools/xdr-default-resolution.py
//   --product ae40 writes the same override for the alias, to be installed under /Library/Displays.
// Only bytes 10-11 and the base block's checksum change. The DisplayID tiled-topology block, which names product
// 0xae43, and every other byte stay as the sink sent them.
#pragma once
#include <stdint.h>

namespace xdralias {
constexpr uint8_t kVendor[2] = {0x06, 0x10};        // EDID bytes 8-9: Apple, PnP "APP"
constexpr uint8_t kProduct[2] = {0x42, 0xae};       // bytes 10-11, little-endian 0xae42
constexpr uint8_t kAlias[2] = {0x40, 0xae};         // 0xae40
// True when edid (bytes long, at least the 128-byte base block) is the XDR's and now carries the alias.
inline bool apply(uint8_t *edid, unsigned bytes)
{
    if (bytes < 128 || edid[8] != kVendor[0] || edid[9] != kVendor[1] || edid[10] != kProduct[0] || edid[11] != kProduct[1])
        return false;
    // The checksum byte makes the block sum to 0 mod 256; a block whose sum is already off stays off by the same amount.
    edid[127] = uint8_t(edid[127] + (kProduct[0] - kAlias[0]) + (kProduct[1] - kAlias[1]));
    edid[10] = kAlias[0];
    edid[11] = kAlias[1];
    return true;
}
}
