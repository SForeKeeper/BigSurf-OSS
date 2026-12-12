/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef BTUSB_FLEX_ATTEMPT_H
#define BTUSB_FLEX_ATTEMPT_H
#include <stddef.h>
#include <stdint.h>

/* Passive, serial-queue observer. Bytes exclude the H4 packet-type byte.
 * match must return true ONLY for a proven Flex identity or an IRK-resolved
 * RPA (types 0..3). No address heuristics belong here. accept_has_flex and
 * accept_only_flex describe the acknowledged controller accept list at submit.
 * A mixed-list attempt is a Flex candidate, not a proven Flex connection.
 * All inputs are const; callbacks must neither reenter nor retain pointers.
 */
enum btusb_flex_attempt_update {
    BTUSB_ATTEMPT_CREATE, BTUSB_ATTEMPT_COMMAND, BTUSB_ATTEMPT_ADVERTISEMENT,
    BTUSB_ATTEMPT_CANCEL, BTUSB_ATTEMPT_CONNECTION, BTUSB_ATTEMPT_RESET, BTUSB_ATTEMPT_TRANSMIT
};
enum btusb_flex_attempt_visibility {
    BTUSB_ATTEMPT_SCAN_KNOWN = 1u << 0,
    BTUSB_ATTEMPT_SCAN_ENABLED = 1u << 1,
    BTUSB_ATTEMPT_LE_MASK_KNOWN = 1u << 2,
    BTUSB_ATTEMPT_LEGACY_VISIBLE = 1u << 3,
    BTUSB_ATTEMPT_DIRECT_VISIBLE = 1u << 4,
    BTUSB_ATTEMPT_EXTENDED_VISIBLE = 1u << 5,
    BTUSB_ATTEMPT_EVENT_MASK_KNOWN = 1u << 6,
    BTUSB_ATTEMPT_LE_META_VISIBLE = 1u << 7,
    /* Always set: an initiating controller need not forward advertisements.
     * Even a fully enabled mask/scan cannot turn zero into RF-silence proof. */
    BTUSB_ATTEMPT_INITIATOR_MAY_HIDE_REPORTS = 1u << 8
};
struct btusb_flex_attempt_reply {
    uint8_t status_seen, status, complete_seen, complete;
};
struct btusb_flex_attempt_record {
    uint64_t id;
    uint16_t opcode;
    /* Types/address from the observed transmitted command, after any rewrite.
     * Original host types are not available here; integration logs them
     * separately if both original and sent values are required. */
    uint8_t filter_policy, own_type, peer_type, peer[6];
    uint8_t flex_candidate, flex_only, cancelled, terminal;
    /* USB submission is not proof of transmission. 1=submitted, 2=TX confirmed,
     * 3=TX failed/uncertain; controller replies independently prove receipt. */
    uint8_t create_tx, cancel_tx;
    uint8_t connection_seen, connection_status, connection_peer_flex;
    struct btusb_flex_attempt_reply create_reply, cancel_reply;
    uint32_t advertisements, legacy_reports, directed_reports, extended_reports;
    int8_t last_rssi;
    uint8_t last_rssi_valid;
    uint32_t visibility_start, visibility_seen, visibility_last;
    /* Internal bounded command bookkeeping. */
    uint8_t used, create_wait, cancel_wait;
};
typedef int (*btusb_flex_attempt_match)(void *, unsigned, const uint8_t[6]);
typedef void (*btusb_flex_attempt_report)(void *, enum btusb_flex_attempt_update,
                                         const struct btusb_flex_attempt_record *);
struct btusb_flex_attempt {
    void *context;
    btusb_flex_attempt_match match;
    btusb_flex_attempt_report report;
    struct btusb_flex_attempt_record records[4];
    uint64_t next_id;
    uint32_t visibility, dropped_commands;
    uint16_t scan_opcode;
    uint8_t scan_pending, scan_value, le_mask_pending, event_mask_pending;
    uint8_t le_mask[8], event_mask[8];
};
void btusb_flex_attempt_init(struct btusb_flex_attempt *, void *,
                             btusb_flex_attempt_match, btusb_flex_attempt_report);
void btusb_flex_attempt_command(struct btusb_flex_attempt *, const uint8_t *, size_t,
                                int accept_has_flex, int accept_only_flex);
void btusb_flex_attempt_event(struct btusb_flex_attempt *, const uint8_t *, size_t);
/* One in-flight USB submission, reported by its original opcode. */
void btusb_flex_attempt_tx(struct btusb_flex_attempt *, unsigned opcode, int success);
/* Visits each complete report of an LE Advertising Report (subevent 0x02),
 * Directed Advertising Report (0x0b) or Extended Advertising Report (0x0d);
 * p/n are the event body after the subevent code. The visitor returns 0 to
 * stop. */
typedef int (*btusb_flex_report_visit)(void *, unsigned sub, unsigned type, const uint8_t address[6], int directed,
                                       int8_t rssi);
void btusb_flex_reports_visit(unsigned sub, const uint8_t *p, size_t n, btusb_flex_report_visit, void *);
/* Call on transport/controller reset, including resets not visible as HCI. */
void btusb_flex_attempt_reset(struct btusb_flex_attempt *);
#endif
