/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Automatic Flex pairing: the attach-time decision and the wired pairing
 * channel's report layouts (045E:0C8F "Surface Flex Pairing", usage page
 * 0xFFF4; refs/sp11-linux rootfs/usr/local/bin/sp11-flex-pair):
 *   feature 0x70 capability, bit 0 Seamless Pair Capable
 *   feature 0x56 host address, 6 bytes LE + type (0 public)
 *   input   0x6E keyboard address, 6 bytes LE + flags (bit 0 random,
 *                bit 1 HostPairingExists)
 *   output  0x6F keyboard address + type + 16-byte TK
 * Pure C: the bigsurf-btusb wrapper drives it from IOHIDManager callbacks on
 * its HID queue; bigsurf-flex-oob status uses the report helpers.
 */
#ifndef BIGSURF_BTUSB_FLEX_WATCH_H
#define BIGSURF_BTUSB_FLEX_WATCH_H
#include "BTUSBFlex.h"
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BTUSB_FLEX_VID 0x045eu
#define BTUSB_FLEX_PID 0x0c8fu
#define BTUSB_FLEX_RID_CAPABILITY 0x70u
#define BTUSB_FLEX_RID_HOST 0x56u
#define BTUSB_FLEX_RID_DEVICE 0x6eu
#define BTUSB_FLEX_RID_KEY 0x6fu
#define BTUSB_FLEX_HOST_REPORT 8u
#define BTUSB_FLEX_KEY_REPORT 24u
#define BTUSB_FLEX_REPORT_WAIT_MS 20000u
#define BTUSB_FLEX_FAILURE_LIMIT 3u
#define BTUSB_FLEX_BACKOFF_MS (10u * 60u * 1000u)

struct btusb_flex_report {
    uint8_t address[6];
    unsigned random, pairingExists;
};
/* {0x56, host[6] LE, 0 (public)}. */
void btusb_flex_host_report(uint8_t out[BTUSB_FLEX_HOST_REPORT], const uint8_t host[6]);
/* Accepts the report with or without its leading ID byte. 0 or -1. */
int btusb_flex_parse_device_report(const uint8_t *b, size_t n, uint32_t reportId, struct btusb_flex_report *r);
/* {0x6F, address[6], type, TK[16]}. */
void btusb_flex_key_report(uint8_t out[BTUSB_FLEX_KEY_REPORT], const struct btusb_flex_report *r,
                           const uint8_t tk[16]);
/* Seamless Pair Capable bit from a feature 0x70 read, or -1. */
int btusb_flex_capability(const uint8_t *b, size_t n);

enum btusb_flex_decision {
    BTUSB_FLEX_SKIP_NO_ADDRESS = 0, /* controller public address not known yet */
    BTUSB_FLEX_SKIP_ALREADY,        /* one pairing per attach */
    BTUSB_FLEX_SKIP_BACKOFF,
    BTUSB_FLEX_SKIP_BUSY,           /* a split pairing is in progress */
    BTUSB_FLEX_SKIP_BONDED,
    BTUSB_FLEX_SKIP_DISABLED,       /* would pair, automatic pairing is off */
    BTUSB_FLEX_PAIR_NO_HOST_PAIRING, /* keyboard: HostPairingExists=0 */
    BTUSB_FLEX_PAIR_OTHER_OS,        /* keyboard paired to this address, macOS has no bond */
    BTUSB_FLEX_PAIR_OTHER_KEYBOARD,  /* our record names a different keyboard */
    BTUSB_FLEX_PAIR_STALE,           /* bond rejected on reconnect */
    BTUSB_FLEX_PAIR_HOST_REQUEST,    /* bluetoothd's Pairing Request is held for this arm */
};
/* Zero-initialised is today's behaviour: automatic pairing on. autoPairOff
 * holds back every pairing decision except one asked for (requested, set by
 * SIGUSR1 and kept until a pairing begins); heldBack records that this attach
 * decided SKIP_DISABLED, so turning automatic pairing on decides again. */
struct btusb_flex_watch {
    unsigned attach;
    int present, pairedThisAttach, tkHeld;
    int autoPairOff, requested, heldBack;
    int hostAsked; /* the core holds bluetoothd's Pairing Request (#410) */
    unsigned failures;
    uint64_t backoffUntil;
    uint8_t tk[16];
};
void btusb_flex_watch_attached(struct btusb_flex_watch *w);
/* The pairing channel disappeared (detach or teardown): drops any TK not yet
 * handed to the core. */
void btusb_flex_watch_removed(struct btusb_flex_watch *w);
enum btusb_flex_decision btusb_flex_watch_decide(struct btusb_flex_watch *w, const struct btusb_flex_report *r,
                                                 const struct btusb_flex_status *s, uint64_t now);
int btusb_flex_decision_pairs(enum btusb_flex_decision d);
/* 1 when this decision needs a new connection after the wired arm: a stale
 * bond, where bluetoothd dropped the keyboard and will not reconnect it. The
 * caller records the automatic-connect decision after output 0x6F succeeds. */
int btusb_flex_decision_connects(enum btusb_flex_decision d);
/* The FlexAutomaticPairing setting. Returns 1 when the caller should run the
 * attach exchange again now: pairing was turned on while the keyboard is
 * attached and this attach's decision was held back by the setting. */
int btusb_flex_watch_set_automatic(struct btusb_flex_watch *w, int on);
/* A pairing asked for by hand (SIGUSR1): the next pairing decision is not
 * held back by the setting. */
void btusb_flex_watch_request(struct btusb_flex_watch *w);
/* The core holds bluetoothd's Pairing Request for the attached keyboard:
 * the next decision pairs (also when bonded or backing off) unless automatic
 * pairing is off. Cleared when a pairing begins or the channel goes. */
void btusb_flex_watch_host_request(struct btusb_flex_watch *w);
const char *btusb_flex_decision_text(enum btusb_flex_decision d);
/* Whether the attach exchange runs now (#633, #403, #790). A keyboard link
 * up and encrypted with the stored bond needs no exchange: the bond is
 * healthy, as Omarchy's autopair finds it. Any other link up (not yet
 * encrypted, bond stale or rejected) waits for the link to go down: 0x56
 * written while the keyboard holds a link got no 0x6E (2 of 2), and the one
 * at 2026-11-18 11:18:23 left the channel answering 0x70 in 9-16 s and then
 * not at all. That holds for bluetoothd's held Pairing Request too (#410): it
 * always arrives over the link, so its exchange waits and the held request
 * goes on unchanged at BTUSB_FLEX_HOLD_MS. Omarchy never writes 0x56 with a
 * link up: a stale bond is removed, dropping the link, first
 * (surface-pro-11-flex-autopair:101, then the exchange at :116). */
enum btusb_flex_link_gate {
    BTUSB_FLEX_LINK_EXCHANGE = 0,
    BTUSB_FLEX_LINK_WAIT,
    BTUSB_FLEX_LINK_BONDED,
};
enum btusb_flex_link_gate btusb_flex_watch_link_gate(const struct btusb_flex_watch *w,
                                                     const struct btusb_flex_status *s);
/* Draws a fresh TK into w->tk and records the attempt for this attach. */
void btusb_flex_watch_begin(struct btusb_flex_watch *w);
/* The TK went to the keyboard and the core (or the attempt was abandoned). */
void btusb_flex_watch_release(struct btusb_flex_watch *w);
/* A session result; failures accumulate toward the backoff. CANCELLED (the
 * arm was superseded by a re-arm, a reattach or SIGUSR1, or the 0x6F write
 * failed) is no pairing attempt and leaves the count alone (#633). Returns 1
 * when the result counted as a failure. */
int btusb_flex_watch_result(struct btusb_flex_watch *w, enum btusb_flex_result r, uint64_t now);

#ifdef __cplusplus
}
#endif
#endif
