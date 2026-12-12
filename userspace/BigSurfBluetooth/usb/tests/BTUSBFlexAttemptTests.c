/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Standalone production parser test; no USB, IOKit, controller or log parser. */
#include "BTUSBFlexAttempt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static unsigned checks;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
struct fixture {
    struct btusb_flex_attempt o;
    struct btusb_flex_attempt_record last;
    unsigned updates;
    enum btusb_flex_attempt_update why;
};
static const uint8_t identity[6] = {1,2,3,4,5,6};
static const uint8_t resolved_rpa[6] = {9,8,7,6,5,0x40};
static int match(void *ctx, unsigned type, const uint8_t a[6]) {
    (void)ctx;
    /* Stand-in for integration's proven identity + IRK resolution callback.
     * The parser must pass the real advertiser and preserve address type. */
    return ((type == 0 || type == 2) && !memcmp(a, identity, 6)) ||
           (type == 1 && !memcmp(a, resolved_rpa, 6));
}
static void report(void *ctx, enum btusb_flex_attempt_update why,
                   const struct btusb_flex_attempt_record *r) {
    struct fixture *f = ctx;
    f->last = *r; f->why = why; ++f->updates;
}
static void init(struct fixture *f) {
    memset(f, 0, sizeof(*f)); btusb_flex_attempt_init(&f->o, f, match, report);
}
static void command(struct fixture *f, unsigned op, const uint8_t *p, size_t n, int list) {
    uint8_t b[258]; b[0] = (uint8_t)(op); b[1] = (uint8_t)(op >> 8); b[2] = (uint8_t)(n);
    if (n) memcpy(b + 3, p, n);
    btusb_flex_attempt_command(&f->o, b, n + 3, list != 0, list == 1);
}
static void event(struct fixture *f, unsigned code, const uint8_t *p, size_t n) {
    uint8_t b[257]; b[0] = (uint8_t)(code); b[1] = (uint8_t)(n);
    if (n) memcpy(b + 2, p, n);
    btusb_flex_attempt_event(&f->o, b, n + 2);
}
static void reply(struct fixture *f, unsigned op, unsigned status, int complete) {
    uint8_t p[4];
    if (complete) { p[0] = 1; p[1] = (uint8_t)(op); p[2] = (uint8_t)(op >> 8); p[3] = (uint8_t)(status); }
    else { p[0] = (uint8_t)(status); p[1] = 1; p[2] = (uint8_t)(op); p[3] = (uint8_t)(op >> 8); }
    event(f, complete ? 0x0e : 0x0f, p, 4);
}
static void create(struct fixture *f, int extended, int list, int flex) {
    uint8_t p[42] = {0}; unsigned op;
    if (extended) {
        op = 0x2043; p[0] = !!list; p[1] = 3; p[2] = 0; p[9] = 5;
        memcpy(p + 3, identity, 6); if (!flex) p[3] = 77;
        command(f, op, p, sizeof(p), list);
    } else {
        op = 0x200d; p[4] = !!list; p[5] = 0; p[12] = 2;
        memcpy(p + 6, identity, 6); if (!flex) p[6] = 77;
        command(f, op, p, 25, list);
    }
}
static void connection(struct fixture *f, unsigned status, unsigned role, int enhanced, int flex) {
    uint8_t p[31] = {0}; p[0] = enhanced ? 0x0a : 1;
    p[1] = (uint8_t)(status); p[4] = (uint8_t)(role); p[5] = 0;
    memcpy(p + 6, identity, 6); if (!flex) p[6] = 77;
    event(f, 0x3e, p, enhanced ? 31 : 19);
}
/* Fill one report, with nonempty variable data to exercise report strides. */
static size_t adv(uint8_t *p, unsigned sub, int rpa, int directed, int rssi, int flex) {
    size_t n = sub == 2 ? 12 : sub == 0x0b ? 16 : 26;
    memset(p, 0, n);
    unsigned type = sub == 0x0d ? 2 : 1, addr = sub == 0x0d ? 3 : 2;
    p[type] = rpa ? 1 : 2; memcpy(p + addr, rpa ? resolved_rpa : identity, 6);
    if (!flex) p[addr] = 77;
    if (sub == 2) { p[0] = directed ? 1 : 0; p[8] = 2; p[9] = 0xab; p[10] = 0xcd; p[11] = (uint8_t)(rssi); }
    else if (sub == 0x0b) { p[15] = (uint8_t)(rssi); memcpy(p + 9, identity, 6); }
    else { p[0] = directed ? 4 : 0; p[13] = (uint8_t)(rssi); p[23] = 2; p[24] = 0xab; p[25] = 0xcd;
           memcpy(p + 17, identity, 6); }
    return n;
}
static void advertising(struct fixture *f, unsigned sub, int rssi) {
    uint8_t p[90] = {0}; p[0] = (uint8_t)(sub); p[1] = 3;
    size_t n = 2;
    n += adv(p + n, sub, 0, 1, -45, 1);
    n += adv(p + n, sub, 1, 0, rssi, 1);
    n += adv(p + n, sub, 0, 1, -20, 0); /* directed TO Flex is not FROM Flex */
    event(f, 0x3e, p, n);
}
static void lifecycle(void) {
    struct fixture f; init(&f); create(&f, 0, 0, 1);
    CHECK(f.updates == 1 && f.last.opcode == 0x200d && f.last.flex_only);
    CHECK(!f.last.filter_policy && f.last.own_type == 2 && f.last.peer_type == 0);
    CHECK(!memcmp(f.last.peer, identity, 6));
    CHECK(f.last.visibility_start == BTUSB_ATTEMPT_INITIATOR_MAY_HIDE_REPORTS);
    reply(&f, 0x200d, 0, 0);
    CHECK(f.last.create_reply.status_seen && !f.last.create_reply.status);
    advertising(&f, 2, -67);
    CHECK(f.last.advertisements == 2 && f.last.legacy_reports == 2);
    CHECK(f.last.last_rssi_valid && f.last.last_rssi == -67);
    advertising(&f, 0x0b, -68);
    CHECK(f.last.advertisements == 4 && f.last.directed_reports == 3);
    advertising(&f, 0x0d, 127);
    CHECK(f.last.advertisements == 6 && f.last.extended_reports == 2 && f.last.directed_reports == 4);
    CHECK(!f.last.last_rssi_valid && f.last.last_rssi == 127);
    command(&f, 0x200e, NULL, 0, 0);
    CHECK(f.last.cancelled && f.why == BTUSB_ATTEMPT_CANCEL);
    unsigned updates = f.updates;
    advertising(&f, 2, -30); CHECK(f.updates == updates);
    /* Terminal failure arrives BEFORE cancel completion; role and address
     * deliberately invalid. Cancellation's 0x02 belongs to this attempt. */
    connection(&f, 2, 255, 0, 0);
    CHECK(f.last.terminal && f.last.connection_seen && f.last.connection_status == 2);
    reply(&f, 0x200e, 0, 0);
    reply(&f, 0x200e, 0, 1);
    CHECK(f.last.cancel_reply.status_seen && f.last.cancel_reply.complete_seen);
    CHECK(!f.last.cancel_reply.complete && f.last.connection_status == 2);
    updates = f.updates;
    connection(&f, 2, 255, 0, 0); CHECK(f.updates == updates);
    create(&f, 1, 1, 0);
    CHECK(f.last.id == 2 && f.last.opcode == 0x2043 && f.last.filter_policy && f.last.flex_only);
    CHECK(f.last.own_type == 3 && !f.last.advertisements);
    reply(&f, 0x2043, 0, 0);
    updates = f.updates;
    connection(&f, 0, 1, 1, 1); CHECK(f.updates == updates); /* peripheral */
    connection(&f, 0, 0, 1, 1);
    CHECK(f.last.terminal && f.last.connection_peer_flex);
}
static void isolation_and_overlap(void) {
    struct fixture f; init(&f);
    create(&f, 0, 0, 0); reply(&f, 0x200d, 0, 0);
    advertising(&f, 2, -30); command(&f, 0x200e, NULL, 0, 0);
    reply(&f, 0x200e, 0, 1); connection(&f, 2, 255, 0, 0);
    CHECK(!f.updates);
    create(&f, 0, 0, 1); reply(&f, 0x200d, 0, 0);
    uint64_t first = f.last.id;
    create(&f, 1, 0, 1); reply(&f, 0x2043, 0x0c, 0);
    CHECK(f.last.terminal && f.last.create_reply.status == 0x0c);
    advertising(&f, 2, -30); CHECK(f.last.id == first && f.last.advertisements == 2);
    connection(&f, 0x3e, 255, 1, 0);
    CHECK(f.last.id == first && f.last.terminal && f.last.connection_status == 0x3e);
    create(&f, 1, 2, 0); reply(&f, 0x2043, 0, 1);
    CHECK(f.last.flex_candidate && !f.last.flex_only && f.last.create_reply.complete_seen);
    connection(&f, 0, 0, 1, 0);
    CHECK(f.last.terminal && !f.last.connection_peer_flex);
    create(&f, 0, 0, 1); reply(&f, 0x200d, 0, 0);
    command(&f, 0x200e, NULL, 0, 0); reply(&f, 0x200e, 0x0c, 1);
    CHECK(f.last.cancel_reply.complete == 0x0c && !f.last.terminal);
    connection(&f, 0, 0, 0, 1); CHECK(f.last.connection_peer_flex);
    /* Constant storage under hostile overlapping commands. */
    init(&f);
    for (unsigned i = 0; i < 12; ++i) create(&f, 0, 0, 1);
    CHECK(f.updates == 4 && f.o.dropped_commands == 8);
    btusb_flex_attempt_reset(&f.o);
    CHECK(f.last.terminal && f.why == BTUSB_ATTEMPT_RESET);
    create(&f, 0, 0, 1); CHECK(f.last.id == 5);
}
static void visibility(void) {
    struct fixture f; init(&f);
    uint8_t scan[6] = {1}, lemask[8] = {2, 0x14}, mask[8] = {0}; mask[7] = 0x20;
    command(&f, 0x2042, scan, 6, 0); reply(&f, 0x2042, 0x0c, 1);
    CHECK(!(f.o.visibility & BTUSB_ATTEMPT_SCAN_KNOWN));
    command(&f, 0x200c, scan, 2, 0); reply(&f, 0x200c, 0, 1);
    command(&f, 0x2001, lemask, 8, 0); reply(&f, 0x2001, 0, 1);
    command(&f, 0x0c01, mask, 8, 0); reply(&f, 0x0c01, 0, 1);
    create(&f, 0, 0, 1);
    CHECK(f.last.visibility_start == 0x1ff);
    memset(lemask, 0, 8); command(&f, 0x2001, lemask, 8, 0); reply(&f, 0x2001, 0, 1);
    scan[0] = 0; command(&f, 0x2042, scan, 6, 0); reply(&f, 0x2042, 0, 1);
    CHECK(!(f.o.visibility & BTUSB_ATTEMPT_SCAN_ENABLED));
    connection(&f, 2, 255, 0, 0);
    CHECK(!f.last.advertisements && f.last.visibility_seen == 0x1ff);
    CHECK(!(f.last.visibility_last & BTUSB_ATTEMPT_SCAN_ENABLED));
    CHECK(!(f.last.visibility_last & BTUSB_ATTEMPT_EXTENDED_VISIBLE));
    reply(&f, 0x0c03, 0, 1);
    CHECK(f.o.visibility == BTUSB_ATTEMPT_INITIATOR_MAY_HIDE_REPORTS);
    create(&f, 0, 0, 1);
    scan[0] = 1; command(&f, 0x200c, scan, 2, 0); reply(&f, 0x200c, 0, 1);
    scan[0] = 0; command(&f, 0x200c, scan, 2, 0); reply(&f, 0x200c, 0, 1);
    connection(&f, 2, 255, 0, 0);
    CHECK(!(f.last.visibility_start & BTUSB_ATTEMPT_SCAN_ENABLED));
    CHECK(f.last.visibility_seen & BTUSB_ATTEMPT_SCAN_ENABLED);
    CHECK(!(f.last.visibility_last & BTUSB_ATTEMPT_SCAN_ENABLED));
}
static void late_cancel_and_rpa(void) {
    struct fixture f; init(&f);
    create(&f, 0, 0, 1); reply(&f, 0x200d, 0, 0);
    command(&f, 0x200e, NULL, 0, 0);
    connection(&f, 2, 255, 1, 0);
    uint64_t cancelled = f.last.id;
    create(&f, 1, 0, 1); reply(&f, 0x2043, 0, 0);
    uint64_t next = f.last.id;
    reply(&f, 0x200e, 0, 1);
    CHECK(f.last.id == cancelled && f.last.connection_status == 2);
    advertising(&f, 2, -40); CHECK(f.last.id == next && !f.last.cancelled);
    uint8_t p[31] = {0x0a}; p[6] = 77;
    memcpy(p + 18, resolved_rpa, 6);
    event(&f, 0x3e, p, sizeof(p));
    CHECK(f.last.id == next && f.last.terminal && f.last.connection_peer_flex);
    /* Unknown RSSI does not leave a prior known reading marked valid. A
     * following known reading restores validity. */
    create(&f, 0, 0, 1); reply(&f, 0x200d, 0, 0);
    advertising(&f, 2, 127); CHECK(!f.last.last_rssi_valid);
    advertising(&f, 2, -100); CHECK(f.last.last_rssi_valid && f.last.last_rssi == -100);
}
static void truncations(void) {
    /* Every prefix of an otherwise valid HCI packet is rejected, both when
     * the outer declared size stays original and when adjusted to the prefix. */
    for (unsigned subindex = 0; subindex < 3; ++subindex) {
        unsigned sub = (unsigned[]){2, 0x0b, 0x0d}[subindex];
        uint8_t b[80] = {0x3e, 0, 0, 1}; b[2] = (uint8_t)(sub);
        size_t size = 4 + adv(b + 4, sub, 0, 1, -40, 1); b[1] = (uint8_t)(size - 2);
        for (size_t n = 0; n < size; ++n) {
            struct fixture f; init(&f); create(&f, 0, 0, 1);
            unsigned before = f.updates;
            b[1] = (uint8_t)(size - 2); btusb_flex_attempt_event(&f.o, b, n);
            CHECK(f.updates == before);
            if (n >= 2) { b[1] = (uint8_t)(n - 2); btusb_flex_attempt_event(&f.o, b, n); CHECK(f.updates == before); }
        }
        /* A complete first report followed by truncated second: count first. */
        struct fixture f; init(&f); create(&f, 0, 0, 1);
        b[1] = (uint8_t)(size - 2); b[3] = 2; btusb_flex_attempt_event(&f.o, b, size);
        CHECK(f.last.advertisements == 1);
    }
    uint8_t b[29] = {0x0d, 0x20, 25}; memcpy(b + 9, identity, 6);
    for (size_t n = 0; n < 28; ++n) {
        struct fixture f; init(&f);
        btusb_flex_attempt_command(&f.o, b, n, 0, 0); CHECK(!f.updates);
    }
    struct fixture f; init(&f); create(&f, 0, 0, 1);
    uint8_t short_failure[] = {0x3e, 2, 1, 2};
    unsigned before = f.updates;
    btusb_flex_attempt_event(&f.o, short_failure, sizeof(short_failure)); CHECK(f.updates == before);
    connection(&f, 2, 255, 0, 0); CHECK(f.last.terminal);
    init(&f); create(&f, 0, 0, 1);
    uint8_t anonymous[28] = {0x0d, 1}; adv(anonymous + 2, 0x0d, 0, 0, -30, 1);
    anonymous[4] = 0xff; event(&f, 0x3e, anonymous, 28);
    CHECK(!f.last.advertisements);
}
static void enhanced_v2(void) {
    /* Zephyr's primary v2 wire struct has a 33-byte body, excluding subevent:
     * v1 fields plus Advertising_Handle (1), Sync_Handle (2). */
    uint8_t b[36] = {0x3e, 34, 0x29};
    b[7] = 0; memcpy(b + 8, identity, 6);
    b[33] = 0xff; b[34] = 0xff; b[35] = 0xff; /* no PAwR handles */
    for (size_t n = 0; n < sizeof(b); ++n) {
        struct fixture f; init(&f); create(&f, 1, 0, 1); reply(&f, 0x2043, 0, 0);
        unsigned before = f.updates;
        b[1] = 34; btusb_flex_attempt_event(&f.o, b, n); CHECK(f.updates == before);
        if (n >= 2) {
            b[1] = (uint8_t)(n - 2); btusb_flex_attempt_event(&f.o, b, n); CHECK(f.updates == before);
        }
    }
    b[1] = 34;
    struct fixture f; init(&f); create(&f, 1, 0, 1); reply(&f, 0x2043, 0, 0);
    b[6] = 1; /* successful peripheral connection must not consume initiation */
    unsigned before = f.updates;
    btusb_flex_attempt_event(&f.o, b, sizeof(b)); CHECK(f.updates == before);
    b[6] = 0;
    btusb_flex_attempt_event(&f.o, b, sizeof(b));
    CHECK(f.last.terminal && !f.last.connection_status && f.last.connection_peer_flex);
    create(&f, 1, 0, 1); reply(&f, 0x2043, 0, 0);
    b[8] = 77; memcpy(b + 20, resolved_rpa, 6); /* peer RPA */
    btusb_flex_attempt_event(&f.o, b, sizeof(b)); CHECK(f.last.connection_peer_flex);
    create(&f, 1, 0, 1); reply(&f, 0x2043, 0, 0);
    command(&f, 0x200e, NULL, 0, 0); reply(&f, 0x200e, 0, 1);
    memset(b + 3, 0xff, sizeof(b) - 3); b[3] = 2; /* undefined role/address */
    btusb_flex_attempt_event(&f.o, b, sizeof(b));
    CHECK(f.last.terminal && f.last.connection_status == 2 && f.last.cancel_reply.complete_seen);
    before = f.updates;
    btusb_flex_attempt_event(&f.o, b, sizeof(b)); CHECK(f.updates == before);
}
static void tx_outcomes(void) {
    struct fixture f; init(&f); create(&f,0,0,1);
    CHECK(f.last.create_tx == 1 && !f.last.terminal);
    btusb_flex_attempt_tx(&f.o,0x200d,1);
    CHECK(f.last.create_tx == 2 && !f.last.terminal && f.why == BTUSB_ATTEMPT_TRANSMIT);
    command(&f,0x200e,NULL,0,0); CHECK(f.last.cancel_tx == 1);
    btusb_flex_attempt_tx(&f.o,0x200e,0);
    CHECK(f.last.cancel_tx == 3 && f.last.terminal && !f.last.cancel_wait);
    init(&f); create(&f,1,0,1); reply(&f,0x2043,0,0);
    CHECK(f.last.create_reply.status_seen && f.last.create_tx == 1);
    btusb_flex_attempt_tx(&f.o,0x2043,1);
    CHECK(f.last.create_reply.status_seen && f.last.create_tx == 2);
    init(&f); create(&f,0,0,1); btusb_flex_attempt_tx(&f.o,0x200d,0);
    CHECK(f.last.create_tx == 3 && f.last.terminal && !f.last.create_wait);
}
int main(void) {
    lifecycle(); isolation_and_overlap(); visibility(); late_cancel_and_rpa(); truncations(); enhanced_v2(); tx_outcomes();
    printf("BTUSBFlexAttemptTests: %u checks passed\n", checks);
    return 0;
}
