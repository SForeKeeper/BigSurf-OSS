/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * USB descriptors of the synthetic device (USB 2.0 §9.6, full speed).
 *
 * Bluetooth mode follows the Bluetooth Core spec Vol 4 Part B §2.1 (USB
 * transport) layout that Linux drivers/bluetooth/btusb.c also expects:
 * device class 0xE0/0x01/0x01; interface 0 with interrupt IN 0x81 (HCI events,
 * 16 bytes), bulk IN 0x82 and bulk OUT 0x02 (ACL, 64 bytes); interface 1 with
 * isochronous 0x83/0x03 alternates 0..5 of 0, 9, 17, 25, 33 and 49 bytes for
 * SCO. HCI commands are class requests on EP0, not an endpoint.
 *
 * The product string is deliberately not "Bluetooth USB Host Controller".
 * macOS 26 (25G241) bluetoothd does pick the USB transport for a device of
 * that name and accepts it as the internal controller, but Found_USB_Dongle
 * then skips it (CFStringCompare at x86_64 0x1000e9821), so the chipset stays
 * BCM_4350C2 and HCI initialization fails on Broadcom VSC 0xfc79 (STATUS 701).
 * The working path is the third-party dongle one: a distinct name, with
 * BlueToolFixup's board-id (-btlfxboardid), vendor and chipset patches.
 * Surface E2 runs 005-007, 2026-11-03.
 *
 * Dummy mode (E1b) is a vendor-specific class 0xFF device with VID 0x1209
 * PID 0x0001 and one interface without endpoints; bluetoothd ignores it.
 */
#include "BTUSBCore.h"
#include <string.h>

#define MANUFACTURER "BigSurf"
#define PRODUCT_BT "BigSurf BE201 PCIe Bluetooth bridge (synthetic USB)"
#define PRODUCT_DUMMY "BigSurf synthetic USB test device (E1b)"

const uint8_t btusb_sco_mps[BTUSB_SCO_ALTS] = {0, 9, 17, 25, 33, 49};

static size_t put(uint8_t *out, size_t capacity, size_t at, const uint8_t *bytes, size_t length) {
    if (at + length <= capacity) memcpy(out + at, bytes, length);
    return at + length;
}

size_t btusb_device_descriptor(const struct btusb_options *o, uint8_t *out, size_t capacity) {
    const uint8_t cls = o->dummy ? 0xff : 0xe0, sub = o->dummy ? 0x00 : 0x01, proto = o->dummy ? 0x00 : 0x01;
    const uint8_t d[18] = {
        18, 0x01,                     /* bLength, DEVICE */
        0x00, 0x02,                   /* bcdUSB 2.00 */
        cls, sub, proto,              /* bDeviceClass/SubClass/Protocol */
        BTUSB_EP0_MPS,                /* bMaxPacketSize0 */
        (uint8_t)(o->vid & 0xff), (uint8_t)(o->vid >> 8),
        (uint8_t)(o->pid & 0xff), (uint8_t)(o->pid >> 8),
        0x01, 0x00,                   /* bcdDevice 0.01 */
        1, 2, 0,                      /* iManufacturer, iProduct, no serial */
        1                             /* bNumConfigurations */
    };
    if (capacity < sizeof(d)) return 0;
    memcpy(out, d, sizeof(d));
    return sizeof(d);
}

size_t btusb_config_descriptor(const struct btusb_options *o, uint8_t *out, size_t capacity) {
    size_t n = 0;
    uint8_t config[9] = {9, 0x02, 0, 0, o->dummy ? 1 : 2, 1, 0, 0x80, 50}; /* bus powered, 100 mA */
    n = put(out, capacity, n, config, sizeof(config));
    if (o->dummy) {
        static const uint8_t iface[9] = {9, 0x04, 0, 0, 0, 0xff, 0x00, 0x00, 0};
        n = put(out, capacity, n, iface, sizeof(iface));
    } else {
        static const uint8_t iface0[9] = {9, 0x04, 0, 0, 3, 0xe0, 0x01, 0x01, 0};
        static const uint8_t ep81[7] = {7, 0x05, BTUSB_EVENT_EP, 0x03, BTUSB_EVENT_MPS, 0, 1};  /* interrupt, 1 ms */
        static const uint8_t ep82[7] = {7, 0x05, BTUSB_ACL_IN_EP, 0x02, BTUSB_ACL_MPS, 0, 0};  /* bulk */
        static const uint8_t ep02[7] = {7, 0x05, BTUSB_ACL_OUT_EP, 0x02, BTUSB_ACL_MPS, 0, 0};
        n = put(out, capacity, n, iface0, sizeof(iface0));
        n = put(out, capacity, n, ep81, sizeof(ep81));
        n = put(out, capacity, n, ep82, sizeof(ep82));
        n = put(out, capacity, n, ep02, sizeof(ep02));
        for (unsigned alt = 0; alt < BTUSB_SCO_ALTS; ++alt) {
            const uint8_t iface1[9] = {9, 0x04, 1, (uint8_t)alt, 2, 0xe0, 0x01, 0x01, 0};
            const uint8_t ep83[7] = {7, 0x05, BTUSB_SCO_IN_EP, 0x01, btusb_sco_mps[alt], 0, 1}; /* isochronous */
            const uint8_t ep03[7] = {7, 0x05, BTUSB_SCO_OUT_EP, 0x01, btusb_sco_mps[alt], 0, 1};
            n = put(out, capacity, n, iface1, sizeof(iface1));
            n = put(out, capacity, n, ep83, sizeof(ep83));
            n = put(out, capacity, n, ep03, sizeof(ep03));
        }
    }
    if (n > capacity || n > 0xffff) return 0;
    out[2] = (uint8_t)(n & 0xff);
    out[3] = (uint8_t)(n >> 8);
    return n;
}

size_t btusb_string_descriptor(const struct btusb_options *o, unsigned index, uint8_t *out, size_t capacity) {
    if (index == 0) {
        static const uint8_t languages[4] = {4, 0x03, 0x09, 0x04}; /* en-US */
        if (capacity < sizeof(languages)) return 0;
        memcpy(out, languages, sizeof(languages));
        return sizeof(languages);
    }
    const char *text = index == 1 ? MANUFACTURER : index == 2 ? (o->dummy ? PRODUCT_DUMMY : PRODUCT_BT) : NULL;
    if (!text) return 0;
    const size_t chars = strlen(text), length = 2 + 2 * chars;
    if (length > 255 || capacity < length) return 0;
    out[0] = (uint8_t)length;
    out[1] = 0x03;
    for (size_t i = 0; i < chars; ++i) { /* ASCII to UTF-16LE */
        out[2 + 2 * i] = (uint8_t)text[i];
        out[3 + 2 * i] = 0;
    }
    return length;
}
