/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "BTUSBFlexWatch.h"
#include "BTUSBSmp.h"
#include <stdlib.h>
#include <string.h>

void btusb_flex_host_report(uint8_t out[BTUSB_FLEX_HOST_REPORT], const uint8_t host[6]) {
    out[0] = BTUSB_FLEX_RID_HOST;
    memcpy(out + 1, host, 6);
    out[7] = 0; /* public */
}
int btusb_flex_parse_device_report(const uint8_t *b, size_t n, uint32_t reportId, struct btusb_flex_report *r) {
    if (!b || reportId != BTUSB_FLEX_RID_DEVICE)
        return -1;
    /* IOHID includes the ID byte for devices with report IDs; accept both. */
    if (n >= 8 && b[0] == BTUSB_FLEX_RID_DEVICE) {
        ++b;
        --n;
    }
    if (n < 7)
        return -1;
    memcpy(r->address, b, 6);
    r->random = b[6] & 1;
    r->pairingExists = (b[6] >> 1) & 1;
    return 0;
}
void btusb_flex_key_report(uint8_t out[BTUSB_FLEX_KEY_REPORT], const struct btusb_flex_report *r,
                           const uint8_t tk[16]) {
    out[0] = BTUSB_FLEX_RID_KEY;
    memcpy(out + 1, r->address, 6);
    out[7] = (uint8_t)r->random;
    memcpy(out + 8, tk, 16);
}
int btusb_flex_capability(const uint8_t *b, size_t n) {
    if (!b || n < 1)
        return -1;
    if (n >= 2 && b[0] == BTUSB_FLEX_RID_CAPABILITY)
        return b[1] & 1;
    return n == 1 ? b[0] & 1 : -1;
}
void btusb_flex_watch_attached(struct btusb_flex_watch *w) {
    btusb_flex_watch_release(w);
    ++w->attach;
    w->present = 1;
    w->pairedThisAttach = 0;
    w->heldBack = 0;
}
void btusb_flex_watch_removed(struct btusb_flex_watch *w) {
    btusb_flex_watch_release(w);
    w->present = 0;
    w->heldBack = 0;
    w->hostAsked = 0;
}
static enum btusb_flex_decision decide(struct btusb_flex_watch *w, const struct btusb_flex_report *r,
                                      const struct btusb_flex_status *s, uint64_t now) {
    if (!s->publicValid)
        return BTUSB_FLEX_SKIP_NO_ADDRESS;
    if (w->hostAsked && s->state != BTUSB_FLEX_PAIRING)
        return BTUSB_FLEX_PAIR_HOST_REQUEST;
    if (w->pairedThisAttach)
        return BTUSB_FLEX_SKIP_ALREADY;
    if (w->failures >= BTUSB_FLEX_FAILURE_LIMIT) {
        if (now < w->backoffUntil)
            return BTUSB_FLEX_SKIP_BACKOFF;
        w->failures = 0;
    }
    if (s->state == BTUSB_FLEX_PAIRING)
        return BTUSB_FLEX_SKIP_BUSY;
    int same = s->recordValid && s->recordType == r->random && !memcmp(s->recordAddress, r->address, 6);
    if (!r->pairingExists)
        return BTUSB_FLEX_PAIR_NO_HOST_PAIRING;
    if (!s->recordValid)
        return BTUSB_FLEX_PAIR_OTHER_OS;
    if (!same)
        return BTUSB_FLEX_PAIR_OTHER_KEYBOARD;
    if (s->recordStale)
        return BTUSB_FLEX_PAIR_STALE;
    return BTUSB_FLEX_SKIP_BONDED;
}
enum btusb_flex_decision btusb_flex_watch_decide(struct btusb_flex_watch *w, const struct btusb_flex_report *r,
                                                 const struct btusb_flex_status *s, uint64_t now) {
    enum btusb_flex_decision d = decide(w, r, s, now);
    w->heldBack = btusb_flex_decision_pairs(d) && w->autoPairOff && !w->requested;
    return w->heldBack ? BTUSB_FLEX_SKIP_DISABLED : d;
}
int btusb_flex_decision_pairs(enum btusb_flex_decision d) { return d >= BTUSB_FLEX_PAIR_NO_HOST_PAIRING; }
int btusb_flex_decision_connects(enum btusb_flex_decision d) { return d == BTUSB_FLEX_PAIR_STALE; }
int btusb_flex_watch_set_automatic(struct btusb_flex_watch *w, int on) {
    w->autoPairOff = !on;
    int again = on && w->present && w->heldBack;
    if (on)
        w->heldBack = 0;
    return again;
}
void btusb_flex_watch_request(struct btusb_flex_watch *w) {
    w->requested = 1;
    w->pairedThisAttach = 0;
}
void btusb_flex_watch_host_request(struct btusb_flex_watch *w) { w->hostAsked = 1; }
enum btusb_flex_link_gate btusb_flex_watch_link_gate(const struct btusb_flex_watch *w,
                                                     const struct btusb_flex_status *s) {
    (void)w;
    if (!s->keyboardConnected)
        return BTUSB_FLEX_LINK_EXCHANGE;
    return s->keyboardBonded ? BTUSB_FLEX_LINK_BONDED : BTUSB_FLEX_LINK_WAIT;
}
const char *btusb_flex_decision_text(enum btusb_flex_decision d) {
    switch (d) {
    case BTUSB_FLEX_SKIP_NO_ADDRESS: return "skip: controller public address not known yet";
    case BTUSB_FLEX_SKIP_ALREADY: return "skip: already paired once during this attach";
    case BTUSB_FLEX_SKIP_BACKOFF: return "skip: backing off after repeated failures";
    case BTUSB_FLEX_SKIP_BUSY: return "skip: a pairing is in progress";
    case BTUSB_FLEX_SKIP_BONDED: return "skip: bonded; the keyboard reconnects over Bluetooth on detach";
    case BTUSB_FLEX_SKIP_DISABLED:
        return "skip: automatic pairing is off (FlexAutomaticPairing); Pair the Flex keyboard again in Ace pairs it once";
    case BTUSB_FLEX_PAIR_NO_HOST_PAIRING: return "pair: keyboard holds no pairing for this host";
    case BTUSB_FLEX_PAIR_OTHER_OS:
        return "pair: keyboard is paired to this host address but macOS has no bond (another OS such as Windows paired it)";
    case BTUSB_FLEX_PAIR_OTHER_KEYBOARD: return "pair: a different keyboard than the recorded one";
    case BTUSB_FLEX_PAIR_STALE:
        return "pair: recorded bond was rejected on reconnect (the keyboard was re-paired elsewhere, e.g. by Windows)";
    case BTUSB_FLEX_PAIR_HOST_REQUEST:
        return "pair: bluetoothd asked to pair the attached keyboard; its request waits for this key";
    }
    return "skip: unknown";
}
void btusb_flex_watch_begin(struct btusb_flex_watch *w) {
    arc4random_buf(w->tk, sizeof(w->tk));
    w->tkHeld = 1;
    w->pairedThisAttach = 1;
    w->requested = 0;
    w->hostAsked = 0;
}
void btusb_flex_watch_release(struct btusb_flex_watch *w) {
    btusb_smp_wipe(w->tk, sizeof(w->tk));
    w->tkHeld = 0;
}
int btusb_flex_watch_result(struct btusb_flex_watch *w, enum btusb_flex_result r, uint64_t now) {
    if (r == BTUSB_FLEX_RESULT_BONDED) {
        w->failures = 0;
        return 0;
    }
    if (r == BTUSB_FLEX_RESULT_CANCELLED || r == BTUSB_FLEX_RESULT_NONE)
        return 0;
    if (++w->failures >= BTUSB_FLEX_FAILURE_LIMIT)
        w->backoffUntil = now + BTUSB_FLEX_BACKOFF_MS;
    return 1;
}
