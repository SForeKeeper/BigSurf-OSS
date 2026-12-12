/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Passive Slim Pen BLE link readout for bigsurf-btusb. Microsoft Support's
 * "Use Surface Slim Pen" names the pairing entry "Surface Slim Pen 2" but
 * publishes no controller address, VID/PID or HID input report. The observer
 * therefore recognizes only a complete or shortened local-name AD field whose
 * value is exactly "Surface Slim Pen 2". It never rewrites HCI traffic and does
 * not infer an identity from an address prefix.
 */
#include "BTUSBPenObserve.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define PEN_NAME "Surface Slim Pen 2"
#define PEN_AD_LOG_LIMIT 8u
#define HCI_EVENT_DISCONNECTION_COMPLETE 0x05u
#define HCI_EVENT_ENCRYPTION_CHANGE 0x08u
#define HCI_EVENT_COMMAND_COMPLETE 0x0eu
#define HCI_EVENT_LE_META 0x3eu
#define HCI_EVENT_ENCRYPTION_KEY_REFRESH 0x30u
#define HCI_LE_CONNECTION_COMPLETE 0x01u
#define HCI_LE_ENHANCED_CONNECTION_COMPLETE 0x0au
#define HCI_LE_ADVERTISING_REPORT 0x02u
#define HCI_LE_EXTENDED_ADVERTISING_REPORT 0x0du

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }

static void note(struct btusb_pen_observer *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(struct btusb_pen_observer *p, const char *fmt, ...) {
    if (!p || !p->log)
        return;
    char line[256];
    va_list a;
    va_start(a, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    p->log(p->context, line);
}

static void address_text(const uint8_t address[6], char out[18]) {
    (void)snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
                   address[5], address[4], address[3], address[2], address[1], address[0]);
}

/* AD structures are length, type, value. A malformed trailing structure proves
 * nothing about identity, so the whole report is ignored rather than scanning
 * beyond its declared boundary. */
static int pen_name(const uint8_t *data, size_t length) {
    size_t at = 0;
    while (at < length) {
        unsigned field = data[at++];
        if (!field || field > length - at)
            return 0;
        unsigned type = data[at];
        const uint8_t *value = data + at + 1;
        size_t value_length = field - 1u;
        if ((type == 0x08u || type == 0x09u) && value_length == sizeof(PEN_NAME) - 1u &&
            !memcmp(value, PEN_NAME, sizeof(PEN_NAME) - 1u))
            return 1;
        at += field;
    }
    return 0;
}

static void advertisement(struct btusb_pen_observer *p, unsigned address_type,
                          const uint8_t address[6], const uint8_t *data, size_t length) {
    if (!pen_name(data, length))
        return;
    int changed = !p->address_known || p->address_type != address_type || memcmp(p->address, address, 6);
    memcpy(p->address, address, 6);
    p->address_type = (uint8_t)address_type;
    p->address_known = 1;
    p->status.identity_known = 1;
    ++p->status.named_advertisements;
    if (changed && p->advertisement_logs < PEN_AD_LOG_LIMIT) {
        char text[18];
        address_text(address, text);
        ++p->advertisement_logs;
        note(p, "slim pen BLE readout: named advertisement %u address=%s type=%u",
             p->status.named_advertisements, text, address_type);
    }
}

static void legacy_reports(struct btusb_pen_observer *p, const uint8_t *b, size_t n) {
    if (!n)
        return;
    unsigned reports = *b++;
    --n;
    for (unsigned i = 0; i < reports; ++i) {
        if (n < 9)
            return;
        unsigned address_type = b[1];
        const uint8_t *address = b + 2;
        unsigned data_length = b[8];
        if (n < 10u + data_length)
            return;
        advertisement(p, address_type, address, b + 9, data_length);
        b += 10u + data_length;
        n -= 10u + data_length;
    }
}

static void extended_reports(struct btusb_pen_observer *p, const uint8_t *b, size_t n) {
    if (!n)
        return;
    unsigned reports = *b++;
    --n;
    for (unsigned i = 0; i < reports; ++i) {
        if (n < 24)
            return;
        unsigned address_type = b[2];
        const uint8_t *address = b + 3;
        unsigned data_length = b[23];
        if (n < 24u + data_length)
            return;
        advertisement(p, address_type, address, b + 24, data_length);
        b += 24u + data_length;
        n -= 24u + data_length;
    }
}

static int known_peer(const struct btusb_pen_observer *p, unsigned type, const uint8_t address[6]) {
    return p->address_known && p->address_type == type && !memcmp(p->address, address, 6);
}

static void connection_complete(struct btusb_pen_observer *p, const uint8_t *b, size_t n) {
    /* Status, handle, role, peer address type and peer address are common to
     * LE Connection Complete and Enhanced Connection Complete. */
    if (n < 11 || b[0] != 0 || !known_peer(p, b[4], b + 5))
        return;
    p->status.handle = (uint16_t)(le16(b + 1) & 0x0fffu);
    p->status.connected = 1;
    ++p->status.connections;
    if (p->status.connections > 1 || p->reset_since_connection)
        ++p->status.reconnects;
    p->reset_since_connection = 0;
    note(p, "slim pen BLE readout: connected handle=0x%03x connections=%u reconnects=%u",
         p->status.handle, p->status.connections, p->status.reconnects);
}

void btusb_pen_init(struct btusb_pen_observer *p, void *context, btusb_pen_log log) {
    if (!p)
        return;
    memset(p, 0, sizeof(*p));
    p->context = context;
    p->log = log;
}

void btusb_pen_event(struct btusb_pen_observer *p, const uint8_t *b, size_t n) {
    if (!p || !b || n < 2 || (size_t)b[1] + 2u != n)
        return;
    if (b[0] == HCI_EVENT_LE_META && n >= 3) {
        unsigned subevent = b[2];
        if (subevent == HCI_LE_ADVERTISING_REPORT)
            legacy_reports(p, b + 3, n - 3);
        else if (subevent == HCI_LE_EXTENDED_ADVERTISING_REPORT)
            extended_reports(p, b + 3, n - 3);
        else if (subevent == HCI_LE_CONNECTION_COMPLETE || subevent == HCI_LE_ENHANCED_CONNECTION_COMPLETE)
            connection_complete(p, b + 3, n - 3);
        return;
    }
    if (b[0] == HCI_EVENT_COMMAND_COMPLETE && n == 6 && le16(b + 3) == 0x0c03u && b[5] == 0) {
        btusb_pen_reset(p);
    } else if (b[0] == HCI_EVENT_ENCRYPTION_CHANGE && n == 6 && b[2] == 0 &&
        p->status.connected && (le16(b + 3) & 0x0fffu) == p->status.handle && b[5]) {
        ++p->status.encrypted;
        note(p, "slim pen BLE readout: encrypted handle=0x%03x count=%u",
             p->status.handle, p->status.encrypted);
    } else if (b[0] == HCI_EVENT_ENCRYPTION_KEY_REFRESH && n == 5 && b[2] == 0 &&
               p->status.connected && (le16(b + 3) & 0x0fffu) == p->status.handle) {
        ++p->status.encrypted;
        note(p, "slim pen BLE readout: encryption refreshed handle=0x%03x count=%u",
             p->status.handle, p->status.encrypted);
    } else if (b[0] == HCI_EVENT_DISCONNECTION_COMPLETE && n == 6 && p->status.connected &&
               (le16(b + 3) & 0x0fffu) == p->status.handle) {
        ++p->status.disconnects;
        p->status.connected = 0;
        note(p, "slim pen BLE readout: disconnected handle=0x%03x reason=0x%02x count=%u",
             p->status.handle, b[5], p->status.disconnects);
    }
}

void btusb_pen_reset(struct btusb_pen_observer *p) {
    if (!p)
        return;
    if (p->status.identity_known) {
        ++p->status.resets;
        note(p, "slim pen BLE readout: controller reset connected=%u resets=%u",
             p->status.connected, p->status.resets);
    }
    if (p->status.connected)
        p->reset_since_connection = 1;
    p->status.connected = 0;
    p->status.handle = 0;
}

void btusb_pen_get_status(const struct btusb_pen_observer *p, struct btusb_pen_status *status) {
    if (p && status)
        *status = p->status;
}
