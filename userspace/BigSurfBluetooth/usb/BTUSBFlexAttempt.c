/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "BTUSBFlexAttempt.h"
#include <limits.h>
#include <string.h>

static unsigned le16(const uint8_t *p) { return p[0] | ((unsigned)p[1] << 8); }
static void increment(uint32_t *n) { if (*n != UINT32_MAX) ++*n; }
static int matches(struct btusb_flex_attempt *o, unsigned type, const uint8_t *a) {
    return type <= 3 && o->match && o->match(o->context, type, a);
}
static void publish(struct btusb_flex_attempt *o, enum btusb_flex_attempt_update why,
                    struct btusb_flex_attempt_record *r) {
    r->visibility_seen |= o->visibility;
    r->visibility_last = o->visibility;
    if (r->flex_candidate && o->report) o->report(o->context, why, r);
}
static struct btusb_flex_attempt_record *active(struct btusb_flex_attempt *o) {
    struct btusb_flex_attempt_record *r = NULL;
    for (unsigned i = 0; i < 4; ++i)
        if (o->records[i].used && !o->records[i].terminal &&
            (!r || o->records[i].id < r->id)) r = &o->records[i];
    return r;
}
static struct btusb_flex_attempt_record *waiting(struct btusb_flex_attempt *o, unsigned op) {
    struct btusb_flex_attempt_record *r = NULL;
    for (unsigned i = 0; i < 4; ++i) {
        struct btusb_flex_attempt_record *p = &o->records[i];
        if (p->used && (op == 0x200e ? p->cancel_wait : p->create_wait && p->opcode == op) &&
            (!r || p->id < r->id)) r = p;
    }
    return r;
}
void btusb_flex_attempt_init(struct btusb_flex_attempt *o, void *context,
                             btusb_flex_attempt_match match, btusb_flex_attempt_report report) {
    memset(o, 0, sizeof(*o));
    o->context = context; o->match = match; o->report = report;
    o->visibility = BTUSB_ATTEMPT_INITIATOR_MAY_HIDE_REPORTS;
}
void btusb_flex_attempt_reset(struct btusb_flex_attempt *o) {
    for (unsigned i = 0; i < 4; ++i) {
        struct btusb_flex_attempt_record *r = &o->records[i];
        if (r->used && (!r->terminal || r->cancel_wait || r->create_wait)) {
            r->terminal = 1;
            publish(o, BTUSB_ATTEMPT_RESET, r);
        }
    }
    void *ctx = o->context;
    btusb_flex_attempt_match match = o->match;
    btusb_flex_attempt_report report = o->report;
    uint64_t id = o->next_id;
    uint32_t dropped = o->dropped_commands;
    btusb_flex_attempt_init(o, ctx, match, report);
    o->next_id = id; o->dropped_commands = dropped;
}
void btusb_flex_attempt_command(struct btusb_flex_attempt *o, const uint8_t *b, size_t n,
                                int accept_has_flex, int accept_only_flex) {
    if (!b || n < 3 || n != (size_t)b[2] + 3) return;
    unsigned op = le16(b), len = b[2];
    const uint8_t *p = b + 3;
    if ((op == 0x200c && len == 2) || (op == 0x2042 && len == 6)) {
        o->scan_pending = 1; o->scan_opcode = (uint16_t)op; o->scan_value = p[0];
    } else if (op == 0x2001 && len == 8) {
        o->le_mask_pending = 1; memcpy(o->le_mask, p, 8);
    } else if (op == 0x0c01 && len == 8) {
        o->event_mask_pending = 1; memcpy(o->event_mask, p, 8);
    } else if (op == 0x200e && !len) {
        struct btusb_flex_attempt_record *r = active(o);
        if (r && !r->cancel_wait) {
            r->cancelled = r->cancel_wait = 1; r->cancel_tx = 1;
            publish(o, BTUSB_ATTEMPT_CANCEL, r);
        }
    } else if (op == 0x200d || op == 0x2043) {
        unsigned filter, own, peer;
        if (op == 0x200d) {
            if (len != 25) return;
            filter = 4; peer = 5; own = 12;
        } else {
            if (len < 10 || !p[9] || (p[9] & ~7)) return;
            unsigned sets = !!(p[9] & 1) + !!(p[9] & 2) + !!(p[9] & 4);
            if (len != 10 + 16 * sets) return;
            filter = 0; own = 1; peer = 2;
        }
        if (p[filter] > 1) return;
        struct btusb_flex_attempt_record *r = NULL;
        for (unsigned i = 0; i < 4; ++i) {
            struct btusb_flex_attempt_record *v = &o->records[i];
            if (!v->used) { r = v; break; }
            if (v->terminal && !v->create_wait && !v->cancel_wait && (!r || v->id < r->id)) r = v;
        }
        if (!r) { increment(&o->dropped_commands); return; }
        memset(r, 0, sizeof(*r));
        r->used = r->create_wait = r->create_tx = 1; r->id = ++o->next_id; r->opcode = (uint16_t)op;
        r->filter_policy = p[filter]; r->own_type = p[own]; r->peer_type = p[peer];
        memcpy(r->peer, p + peer + 1, 6);
        r->flex_candidate = p[filter] ? !!accept_has_flex : !!matches(o, r->peer_type, r->peer);
        r->flex_only = r->flex_candidate && (!p[filter] || accept_only_flex);
        r->visibility_start = o->visibility;
        publish(o, BTUSB_ATTEMPT_CREATE, r);
    }
}
void btusb_flex_attempt_tx(struct btusb_flex_attempt *o, unsigned opcode, int success) {
    struct btusb_flex_attempt_record *found = NULL;
    for (unsigned i = 0; i < 4; ++i) {
        struct btusb_flex_attempt_record *r = &o->records[i];
        int pending = opcode == 0x200e ? r->cancel_tx == 1 : r->opcode == opcode && r->create_tx == 1;
        if (r->used && pending && (!found || r->id > found->id)) found = r;
    }
    if (!found) return;
    if (opcode == 0x200e) found->cancel_tx = success ? 2 : 3;
    else found->create_tx = success ? 2 : 3;
    if (!success) { found->terminal = 1; found->create_wait = found->cancel_wait = 0; }
    publish(o, BTUSB_ATTEMPT_TRANSMIT, found);
}
/* Commit visibility only on a successful controller acknowledgement. */
static void visibility_reply(struct btusb_flex_attempt *o, unsigned op, unsigned status) {
    if (o->scan_pending && op == o->scan_opcode) {
        o->scan_pending = 0;
        if (!status) {
            o->visibility &= ~BTUSB_ATTEMPT_SCAN_ENABLED;
            o->visibility |= BTUSB_ATTEMPT_SCAN_KNOWN;
            if (o->scan_value) o->visibility |= BTUSB_ATTEMPT_SCAN_ENABLED;
        }
    }
    if (o->le_mask_pending && op == 0x2001) {
        o->le_mask_pending = 0;
        if (!status) {
            o->visibility &= ~(BTUSB_ATTEMPT_LEGACY_VISIBLE | BTUSB_ATTEMPT_DIRECT_VISIBLE |
                               BTUSB_ATTEMPT_EXTENDED_VISIBLE);
            o->visibility |= BTUSB_ATTEMPT_LE_MASK_KNOWN;
            if (o->le_mask[0] & 2) o->visibility |= BTUSB_ATTEMPT_LEGACY_VISIBLE;
            if (o->le_mask[1] & 4) o->visibility |= BTUSB_ATTEMPT_DIRECT_VISIBLE;
            if (o->le_mask[1] & 16) o->visibility |= BTUSB_ATTEMPT_EXTENDED_VISIBLE;
        }
    }
    if (o->event_mask_pending && op == 0x0c01) {
        o->event_mask_pending = 0;
        if (!status) {
            o->visibility &= ~BTUSB_ATTEMPT_LE_META_VISIBLE;
            o->visibility |= BTUSB_ATTEMPT_EVENT_MASK_KNOWN;
            if (o->event_mask[7] & 0x20) o->visibility |= BTUSB_ATTEMPT_LE_META_VISIBLE;
        }
    }
    for (unsigned i = 0; i < 4; ++i)
        if (o->records[i].used && !o->records[i].terminal) {
            o->records[i].visibility_seen |= o->visibility;
            o->records[i].visibility_last = o->visibility;
        }
}
/* Layouts match Linux include/net/bluetooth/hci.h and hci_event.c. Visits
 * complete reports only; a truncated later report never reads beyond input. */
void btusb_flex_reports_visit(unsigned sub, const uint8_t *p, size_t n, btusb_flex_report_visit fn, void *ctx) {
    if (!n || !fn || (sub != 2 && sub != 0x0b && sub != 0x0d)) return;
    unsigned count = *p++; --n;
    while (count--) {
        size_t size; unsigned type, addr, rssi, directed;
        if (sub == 2) {
            if (n < 10) return;
            size = 10 + p[8]; type = p[1]; addr = 2; rssi = 9 + p[8]; directed = p[0] == 1;
        } else if (sub == 0x0b) {
            if (n < 16) return;
            size = 16; type = p[1]; addr = 2; rssi = 15; directed = 1;
        } else {
            if (n < 24) return;
            size = 24 + p[23]; type = p[2]; addr = 3; rssi = 13; directed = !!(le16(p) & 4);
        }
        if (size > n) return;
        /* The advertiser only, never the directed-to address. */
        if (!fn(ctx, sub, type, p + addr, (int)directed, (int8_t)p[rssi])) return;
        p += size; n -= size;
    }
}
struct ad_count { struct btusb_flex_attempt *o; struct btusb_flex_attempt_record *r; };
static int count_ad(void *ctx, unsigned sub, unsigned type, const uint8_t address[6], int directed, int8_t rssi) {
    struct ad_count *c = ctx;
    if (matches(c->o, type, address)) {
        increment(&c->r->advertisements);
        if (sub == 2) increment(&c->r->legacy_reports);
        if (sub == 0x0d) increment(&c->r->extended_reports);
        if (directed) increment(&c->r->directed_reports);
        c->r->last_rssi = rssi; c->r->last_rssi_valid = rssi != 127;
        publish(c->o, BTUSB_ATTEMPT_ADVERTISEMENT, c->r);
    }
    return 1;
}
static void advertisements(struct btusb_flex_attempt *o, unsigned sub, const uint8_t *p, size_t n) {
    struct btusb_flex_attempt_record *r = active(o);
    if (!r || r->cancelled) return;
    struct ad_count c = {o, r};
    btusb_flex_reports_visit(sub, p, n, count_ad, &c);
}
void btusb_flex_attempt_event(struct btusb_flex_attempt *o, const uint8_t *b, size_t n) {
    if (!b || n < 2 || n != (size_t)b[1] + 2) return;
    const uint8_t *p = b + 2; size_t len = b[1];
    if ((b[0] == 0x0e && len >= 4) || (b[0] == 0x0f && len == 4)) {
        int complete = b[0] == 0x0e;
        unsigned op = le16(p + (complete ? 1 : 2)), status = p[complete ? 3 : 0];
        if (complete && op == 0x0c03 && !status) { btusb_flex_attempt_reset(o); return; }
        if (complete) visibility_reply(o, op, status);
        if (op != 0x200d && op != 0x2043 && op != 0x200e) return;
        struct btusb_flex_attempt_record *r = waiting(o, op);
        if (!r) return;
        struct btusb_flex_attempt_reply *reply = op == 0x200e ? &r->cancel_reply : &r->create_reply;
        if (complete) { reply->complete_seen = 1; reply->complete = (uint8_t)status; }
        else { reply->status_seen = 1; reply->status = (uint8_t)status; }
        if (op == 0x200e) {
            /* Successful Command Status is not completion of a cancel. */
            if (complete || status) r->cancel_wait = 0;
        } else {
            r->create_wait = 0;
            if (status) r->terminal = 1;
        }
        publish(o, BTUSB_ATTEMPT_COMMAND, r);
    } else if (b[0] == 0x3e && len) {
        unsigned sub = *p++; --len;
        if (sub == 2 || sub == 0x0b || sub == 0x0d) advertisements(o, sub, p, len);
        /* Enhanced v2 appends Advertising_Handle (1) and Sync_Handle (2)
         * to v1's 30-byte body; all fields used here retain their offsets.
         * Primary source: Zephyr v4.2.1 include/zephyr/bluetooth/hci_types.h,
         * bt_hci_evt_le_enh_conn_complete_v2 (BT_HCI_EVT_LE_ENH_CONN_COMPLETE_V2).
         */
        else if ((sub == 1 && len == 18) || (sub == 0x0a && len == 30) ||
                 (sub == 0x29 && len == 33)) {
            struct btusb_flex_attempt_record *r = active(o);
            if (!r) return;
            /* On failure the role/address fields are undefined; consume the
             * outstanding initiation regardless, including cancel's 0x02.
             * A successful peripheral link does not consume an initiation. */
            if (!p[0] && p[3] != 0) return;
            r->connection_seen = 1; r->connection_status = p[0];
            if (!p[0]) r->connection_peer_flex = matches(o, p[4], p + 5) ||
                (sub != 1 && matches(o, 1, p + 17));
            if (r->connection_peer_flex) r->flex_candidate = 1;
            r->terminal = 1;
            publish(o, BTUSB_ATTEMPT_CONNECTION, r);
        }
    }
}
