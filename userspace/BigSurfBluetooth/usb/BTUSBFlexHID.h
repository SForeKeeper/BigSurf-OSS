/* SPDX-License-Identifier: GPL-2.0-or-later */
/* In-process Flex pairing-channel watcher (BTUSBFlexHID.m). Production only. */
#ifndef BIGSURF_BTUSB_FLEX_HID_H
#define BIGSURF_BTUSB_FLEX_HID_H
#include "BTUSBCore.h"
#include <dispatch/dispatch.h>
struct btusb_flex_hid;
/* Call outside coreQueue after btusb_start; NULL in dummy mode. */
struct btusb_flex_hid *btusb_flex_hid_start(struct btusb *core, dispatch_queue_t coreQueue);
/* Call outside both queues before the core is destroyed. */
void btusb_flex_hid_stop(struct btusb_flex_hid *h);
#endif
