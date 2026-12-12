/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Only the helper's result codes are shared with the standalone session.
 * The bridge consumes these values as process exit statuses. */
#ifndef BTUSB_FLEX_H
#define BTUSB_FLEX_H
enum btusb_flex_connect_result {
    BTUSB_FLEX_CONNECT_RESULT_PAIRED = 0,
    BTUSB_FLEX_CONNECT_RESULT_USER_DISCONNECT = 20,
};
#endif
