/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTUSB_PEN_OBSERVE_H
#define BTUSB_PEN_OBSERVE_H
#include <stddef.h>
#include <stdint.h>

/* Passive HCI observer for the Slim Pen's BLE side. The bridge still forwards
 * every byte to bluetoothd; this state exists only to make discovery, link,
 * encryption, disconnect and controller-reset boundaries visible. */
struct btusb_pen_status {
    uint32_t named_advertisements;
    uint32_t connections;
    uint32_t reconnects;
    uint32_t encrypted;
    uint32_t disconnects;
    uint32_t resets;
    uint16_t handle;
    uint8_t identity_known;
    uint8_t connected;
};

typedef void (*btusb_pen_log)(void *, const char *);
struct btusb_pen_observer {
    void *context;
    btusb_pen_log log;
    struct btusb_pen_status status;
    uint8_t address[6];
    uint8_t address_type;
    uint8_t address_known;
    uint8_t reset_since_connection;
    uint8_t advertisement_logs;
};

void btusb_pen_init(struct btusb_pen_observer *, void *, btusb_pen_log);
void btusb_pen_event(struct btusb_pen_observer *, const uint8_t *, size_t);
void btusb_pen_reset(struct btusb_pen_observer *);
void btusb_pen_get_status(const struct btusb_pen_observer *, struct btusb_pen_status *);
#endif
