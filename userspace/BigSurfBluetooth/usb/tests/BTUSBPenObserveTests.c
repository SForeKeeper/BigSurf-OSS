/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Runs BTUSBPenObserve's production parser with controller-valid HCI events:
 * named and unrelated advertisements, pairing encryption, reset/reconnect,
 * detach, duplicate events and truncated reports. */
#include "../BTUSBPenObserve.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks, logs;
#define CHECK(x) do { ++checks; assert(x); } while (0)
static void log_line(void *ctx, const char *line) {
    (void)ctx;
    CHECK(strstr(line, "slim pen BLE readout:") == line);
    ++logs;
}

static size_t legacy(uint8_t *out, const uint8_t address[6], const char *name) {
    size_t name_length = strlen(name);
    size_t data_length = name_length + 2;
    size_t total = 3 + 1 + 1 + 1 + 6 + 1 + data_length + 1;
    out[0] = 0x3e; out[1] = (uint8_t)(total - 2); out[2] = 0x02; out[3] = 1;
    out[4] = 0; out[5] = 1; memcpy(out + 6, address, 6); out[12] = (uint8_t)data_length;
    out[13] = (uint8_t)(name_length + 1); out[14] = 0x09; memcpy(out + 15, name, name_length);
    out[15 + name_length] = (uint8_t)-42;
    return total;
}

static void identity_and_reconnect(void) {
    struct btusb_pen_observer p;
    struct btusb_pen_status s;
    uint8_t address[6] = {1, 2, 3, 4, 5, 0xc6};
    uint8_t event[96];
    btusb_pen_init(&p, NULL, log_line);

    size_t n = legacy(event, address, "Other keyboard");
    btusb_pen_event(&p, event, n);
    btusb_pen_get_status(&p, &s);
    CHECK(!s.identity_known && s.named_advertisements == 0);

    n = legacy(event, address, "Surface Slim Pen");
    btusb_pen_event(&p, event, n);
    n = legacy(event, address, "Surface Slim Pen 2 Extra");
    btusb_pen_event(&p, event, n);
    btusb_pen_get_status(&p, &s);
    CHECK(!s.identity_known && s.named_advertisements == 0);

    n = legacy(event, address, "Surface Slim Pen 2");
    btusb_pen_event(&p, event, n);
    btusb_pen_get_status(&p, &s);
    CHECK(s.identity_known && s.named_advertisements == 1 && logs == 1);

    /* LE Connection Complete, then Encryption Change: bluetoothd owns the
     * pairing and bond; the observer only exposes their controller boundary. */
    uint8_t connected[] = {0x3e, 19, 0x01, 0, 0x34, 0x02, 0, 1, 1, 2, 3, 4, 5, 0xc6,
                           24, 0, 0, 0, 200, 0, 0};
    btusb_pen_event(&p, connected, sizeof(connected));
    uint8_t encrypted[] = {0x08, 4, 0, 0x34, 0x02, 1};
    btusb_pen_event(&p, encrypted, sizeof(encrypted));
    btusb_pen_get_status(&p, &s);
    CHECK(s.connected && s.connections == 1 && s.encrypted == 1 && s.reconnects == 0);

    btusb_pen_reset(&p);
    btusb_pen_get_status(&p, &s);
    CHECK(!s.connected && s.resets == 1);
    btusb_pen_event(&p, event, n);
    btusb_pen_event(&p, connected, sizeof(connected));
    btusb_pen_event(&p, encrypted, sizeof(encrypted));
    btusb_pen_get_status(&p, &s);
    CHECK(s.connected && s.connections == 2 && s.reconnects == 1 && s.encrypted == 2);

    uint8_t disconnected[] = {0x05, 4, 0, 0x34, 0x02, 0x13};
    btusb_pen_event(&p, disconnected, sizeof(disconnected));
    btusb_pen_event(&p, disconnected, sizeof(disconnected));
    btusb_pen_get_status(&p, &s);
    CHECK(!s.connected && s.disconnects == 1);
}

static void malformed_and_extended(void) {
    struct btusb_pen_observer p;
    struct btusb_pen_status s;
    btusb_pen_init(&p, NULL, log_line);
    uint8_t malformed[] = {0x3e, 5, 0x02, 1, 0, 1};
    btusb_pen_event(&p, malformed, sizeof(malformed));
    uint8_t wrong_length[] = {0x3e, 2, 0x02};
    btusb_pen_event(&p, wrong_length, sizeof(wrong_length));
    btusb_pen_get_status(&p, &s);
    CHECK(!s.identity_known);

    const char *name = "Surface Slim Pen 2";
    unsigned nl = (unsigned)strlen(name), dl = nl + 2;
    uint8_t e[64] = {0x3e, 0, 0x0d, 1};
    e[4] = 0x13; e[5] = 0; e[6] = 0; e[7] = 0xaa; e[8] = 0xbb; e[9] = 0xcc;
    e[10] = 0xdd; e[11] = 0xee; e[12] = 0xff; e[13] = 1; e[14] = 0; e[15] = 0;
    e[16] = 0; e[17] = (uint8_t)-35; e[18] = 0; e[19] = 0; e[20] = 0;
    memset(e + 21, 0, 6); e[27] = (uint8_t)dl; e[28] = (uint8_t)(nl + 1); e[29] = 0x08;
    memcpy(e + 30, name, nl);
    size_t n = 30u + nl;
    e[1] = (uint8_t)(n - 2);
    btusb_pen_event(&p, e, n);
    btusb_pen_get_status(&p, &s);
    CHECK(s.identity_known && s.named_advertisements == 1);
}

int main(void) {
    identity_and_reconnect();
    malformed_and_extended();
    printf("BTUSBPenObserveTests: %u checks passed\n", checks);
    return 0;
}
