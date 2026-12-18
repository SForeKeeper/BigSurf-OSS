/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Surface Flex Keyboard policy on the bridge core's serial queue. Host HCI and
 * ACL packets enter through the public hooks; controller events update the one
 * recorded keyboard link and emit bounded host-side compatibility traffic.
 */
#include "BTUSBFlex.h"
#include "BTUSBFlexAttempt.h"
#include "BTUSBFlexGATT.h"
#include "BTUSBSmp.h"
#include "BTUSBStore.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Session steps; each names what the bridge waits for next. */
enum step {
    S_IDLE = 0,
    S_ARMED,      /* bluetoothd's Pairing Request */
    S_RESPONSE,   /* keyboard's Pairing Response */
    S_MCONFIRM,   /* bluetoothd's Pairing Confirm */
    S_SCONFIRM,   /* keyboard's Pairing Confirm */
    S_MRANDOM,    /* bluetoothd's Pairing Random */
    S_SRANDOM,    /* keyboard's Pairing Random */
    S_ENCRYPT,    /* bluetoothd's LE Enable Encryption with the STK */
    S_ENCRYPTING, /* Encryption Change */
    S_DISTRIBUTE, /* key distribution in both directions */
};
/* #703: one ATT handle the keyboard notifies on. */
struct report_slot {
    unsigned handle, length;
    int hid;  /* a HID input report characteristic (discovery or the store) */
    int held; /* the last value was not empty */
    /* #403 readout: notifications since the last input line, when the last
     * one arrived and its place in the link's notification sequence. */
    unsigned count;
    uint64_t lastAt;
    unsigned lastSeq;
};
struct candidate {
    uint8_t type, address[6];
    const char *name;
};
struct btusb_flex {
    struct btusb_flex_env env;
    int stateDir;
    int publicValid, injectedValid, hostRandomValid;
    uint8_t publicAddress[6], injected[6], hostRandom[6];
    struct btusb_keyboard_record record;
    /* Armed target and its secrets. */
    enum step step;
    uint8_t target[6], targetType;
    enum btusb_flex_mode mode;
    uint64_t expiresAt, stepAt;
    uint32_t passkey;
    uint8_t tk[16], tkHost[16];
    uint8_t preqB[7], presB[7], preqK[7], presK[7];
    uint8_t mconfirmB[16], mrandK[16], srandB[16], sconfirmK[16], srandK[16], stk[16];
    struct candidate guess;
    unsigned keySize, needIn, needOut, seenIn, seenOut;
    uint8_t identity[6], identityType;
    int identityValid;
    enum btusb_flex_result lastResult;
    unsigned lastReason;
    /* Pending central connection and the keyboard's link. */
    int pending, pendingKeyboard;
    uint8_t pendingHostOwn, pendingSentOwn;
    int connected;
    unsigned handle;
    uint8_t peer[6], peerType, hostOwn, sentOwn, localRpa[6];
    int localRpaValid, reconnectEncrypting, linkEncrypted;
    unsigned linkInterval, linkLatency, linkTimeout;
    unsigned selectedLatency;
    int honorPeer, peerRequest, peerAccepted;
    uint8_t peerId, peerParameters[8];
    uint64_t peerAt;
    /* #633 attach-time bond check: window end (0: none), bluetoothd's
     * connection attempts to the keyboard and the links they produced. */
    uint64_t checkUntil, checkStarted;
    unsigned checkAttempts, checkLinks;
    /* Armed link: when to prompt bluetoothd to pair, and how often it was. */
    uint64_t securityAt;
    unsigned securitySent;
    /* The core queue owns the helper request, its generation and its timeout.
     * The wrapper only starts/cancels the process and reports its exit back. */
    unsigned autoConnectGeneration, autoConnectReportedGeneration, autoConnectRequestGeneration;
    unsigned autoConnectRequested, autoConnectSucceeded, autoConnectFailed, autoConnectSkipped;
    unsigned autoConnectReason16, autoConnectBonded, autoConnectLatencyMs;
    uint64_t autoConnectRequestedAt, autoConnectDeadline, autoConnectBackoffUntil;
    int autoConnectInFlight;
    enum btusb_flex_connect_skip autoConnectLastSkip;
    /* The opt-in fallback redirects bluetoothd's accept-list connection for the
     * bounded window; without the option these fields stay clear. */
    int connectWanted;
    uint64_t connectUntil;
    unsigned connectCarried;
    /* A key failure can authorize a token only when reason 0x16 closes the
     * same keyboard link. Complete tokens live in record.repairReady so a
     * bridge restart between the wireless failure and wired attach retains it. */
    uint64_t linkGeneration, staleCandidateLink, disconnectForwardedGeneration;
    /* #410/#633: cover attached (wired); bluetoothd's unarmed Pairing
     * Request to the recorded keyboard, held until an arm or the deadline. */
    int wired;
    uint8_t held[64];
    unsigned heldLength, heldHandle;
    uint64_t heldAt;
    int acceptHasKeyboard;
    unsigned acceptCount; /* accept-list entries since the last clear */
    /* ATT notifications on the keyboard's link: logged count and when. */
    unsigned notifications, notificationsLogged;
    uint64_t notificationsAt;
    /* Gaps between keyboard notifications inside activity (#603), since
     * the last input line: largest, and counts over 50/100/250/1000 ms. */
    uint64_t lastNotificationAt, maxGap;
    unsigned gapsOver[4];
    /* #403 silence readout: the last notification or indication (time,
     * handle, first payload bytes), a sequence number, the silence line
     * waiting for its burst count, and per-line counts of indications, host
     * reads and confirmations. */
    uint64_t lastInputAt, silenceAt;
    unsigned lastHandle, lastLength, lastHave, inputSeq, silenceBurst, indications, hostReads, hostConfirms;
    uint8_t lastPayload[BTUSB_FLEX_PAYLOAD_LOG];
    int silencePending;
    char silence[224], silenceNames[2 * BTUSB_FLEX_GATT_NAME_SIZE + 32];
    /* Synthetic advertising. */
    int scanEnabled, scanExtended, advertising;
    uint64_t advAt;
    unsigned advReports;
    /* #703 privacy: the keyboard's IRK (memory only) and the identity it
     * belongs to; the IRK from an armed pairing until it bonds. */
    uint8_t irk[16], irkAddress[6], irkType, pairIrk[16];
    int irkValid, pairIrkValid;
    enum btusb_flex_address_kind addressKind;
    int pendingKeyboardOnly; /* the pending connect can only reach the keyboard */
    /* #703 held input: report handles, bluetoothd's pending characteristic
     * discovery on the keyboard's link, and the releases made. */
    struct report_slot reports[BTUSB_FLEX_REPORT_SLOTS];
    unsigned reportCount;
    int charDiscovery;
    unsigned releases, releasedReports;
    struct btusb_flex_gatt *gatt;
    uint8_t gattPeer[6], gattPeerType;
    int gattPeerValid;
    struct btusb_flex_attempt attempt;
    /* Acknowledged accept-list evidence, separate from enqueue-time compat
     * counters. Unknown/overflowed evidence never means keyboard-only. */
    struct { uint8_t type, address[6]; } observedAccept[16];
    struct { uint16_t opcode; uint8_t type, address[6]; } acceptPending[16];
    unsigned observedAcceptCount, acceptPendingCount;
    int observedAcceptKnown, acceptEvidenceLost;
    /* #806 reconnect readout, from a host HCI Reset with a bonded keyboard
     * record to the keyboard's next link or RECONNECT_READOUT_MS: bluetoothd's
     * Disconnect of the keyboard before the Reset, its first connect that can
     * reach the keyboard and the first advertising report from it. */
    int rrActive, rrLinked, rrConnectAccept, rrAdDirected, rrDisconnectDropped;
    unsigned rrResets, rrAds, rrAdSub, rrConnectOpcode, rrDisconnectReason;
    uint64_t rrAt, rrConnectAt, rrAdAt, rrDisconnectAt;
};

static void flog(struct btusb_flex *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void flog(struct btusb_flex *f, const char *fmt, ...) {
    if (!f->env.log)
        return;
    char line[512];
    va_list a;
    va_start(a, fmt);
    (void)vsnprintf(line, sizeof(line), fmt, a);
    va_end(a);
    f->env.log(f->env.ctx, line);
}
static uint64_t now(struct btusb_flex *f) { return f->env.now_ms ? f->env.now_ms(f->env.ctx) : 0; }
static unsigned le16(const uint8_t *b) { return b[0] | ((unsigned)b[1] << 8); }
static void notify(struct btusb_flex *f, unsigned what) {
    if (f->env.notify)
        f->env.notify(f->env.ctx, what);
}
const char *btusb_flex_result_name(enum btusb_flex_result r) {
    static const char *const names[] = {"none", "bonded", "expired", "SMP timeout", "disconnected",
                                        "keyboard sent Pairing Failed", "bluetoothd sent Pairing Failed",
                                        "keyboard confirm mismatch (wrong TK)",
                                        "bluetoothd confirm matched no initiator address",
                                        "keyboard did not offer OOB", "malformed SMP PDU", "encryption failed",
                                        "controller reset", "cancelled", "crypto failure"};
    return (unsigned)r < sizeof(names) / sizeof(names[0]) ? names[r] : "unknown";
}
const char *btusb_flex_connect_skip_name(enum btusb_flex_connect_skip reason) {
    static const char *const names[] = {"none", "not armed", "keyboard link is up", "bond is not stale",
                                        "stale key failure 0x06 not observed", "disconnect reason 0x16 not observed",
                                        "helper backoff active", "signed helper unavailable",
                                        "repair token could not be persisted",
                                        "bluetoothd records user-disconnect intent"};
    return (unsigned)reason < sizeof(names) / sizeof(names[0]) ? names[reason] : "unknown";
}
static void wipe_secrets(struct btusb_flex *f) {
    btusb_smp_wipe(f->tk, sizeof(f->tk));
    btusb_smp_wipe(f->tkHost, sizeof(f->tkHost));
    btusb_smp_wipe(f->mconfirmB, sizeof(f->mconfirmB));
    btusb_smp_wipe(f->mrandK, sizeof(f->mrandK));
    btusb_smp_wipe(f->srandB, sizeof(f->srandB));
    btusb_smp_wipe(f->sconfirmK, sizeof(f->sconfirmK));
    btusb_smp_wipe(f->srandK, sizeof(f->srandK));
    btusb_smp_wipe(f->stk, sizeof(f->stk));
    btusb_smp_wipe(f->pairIrk, sizeof(f->pairIrk));
    f->pairIrkValid = 0;
    f->passkey = 0;
}
int btusb_flex_secrets_clear(const struct btusb_flex *f) {
    static const uint8_t zero[16];
    const uint8_t *all[] = {f->tk,      f->tkHost, f->mconfirmB, f->mrandK, f->srandB,
                            f->sconfirmK, f->srandK, f->stk,     f->pairIrk};
    for (unsigned i = 0; i < sizeof(all) / sizeof(all[0]); ++i)
        if (memcmp(all[i], zero, 16))
            return 0;
    return f->passkey == 0 || f->step != S_IDLE;
}
static int save_record(struct btusb_flex *f) {
    if (f->stateDir < 0)
        return 0;
    if (!btusb_store_save_keyboard(f->stateDir, &f->record))
        return 0;
    flog(f, "flex keyboard record write failed");
    return -1;
}
static void stale_candidate_clear(struct btusb_flex *f, const char *why) {
    if (!f->staleCandidateLink)
        return;
    f->staleCandidateLink = 0;
    flog(f, "flex stale repair candidate invalidated: %s", why);
}
static void save_reports(struct btusb_flex *f);
static int attempt_match(void *, unsigned, const uint8_t[6]);
static void attempt_report(void *, enum btusb_flex_attempt_update, const struct btusb_flex_attempt_record *);
static void gatt_select(struct btusb_flex *, unsigned, const uint8_t[6]);
static void gatt_map_log(struct btusb_flex *, const char *);
static void advertising_stop(struct btusb_flex *f) {
    if (f->advertising)
        flog(f, "flex synthetic advertising stop reports=%u", f->advReports);
    f->advertising = 0;
}
static void held_drop(struct btusb_flex *f, const char *why) {
    if (!f->heldLength)
        return;
    flog(f, "flex smp held Pairing Request dropped: %s", why);
    btusb_smp_wipe(f->held, sizeof(f->held));
    f->heldLength = 0;
}
/* Sends the held Pairing Request toward the keyboard: through split SMP
 * when armed for this link, else as bluetoothd sent it. */
static void held_release(struct btusb_flex *f) {
    uint8_t b[64];
    unsigned n = f->heldLength;
    memcpy(b, f->held, n);
    btusb_smp_wipe(f->held, sizeof(f->held));
    f->heldLength = 0;
    if (f->step == S_ARMED)
        n = btusb_flex_host_acl(f, b, n, sizeof(b));
    if (n == BTUSB_FLEX_ACL_HELD || !f->env.peer_acl(f->env.ctx, b, n))
        flog(f, "flex smp held Pairing Request could not be sent");
    btusb_smp_wipe(b, sizeof(b));
}
static void auto_connect_cancel(struct btusb_flex *f, const char *why) {
    if (!f->autoConnectInFlight)
        return;
    unsigned generation = f->autoConnectRequestGeneration;
    f->autoConnectInFlight = 0;
    f->autoConnectDeadline = 0;
    f->connectWanted = 0;
    if (f->env.auto_connect_cancel && !f->env.rawAutoConnect)
        f->env.auto_connect_cancel(f->env.ctx, generation);
    flog(f, "flex auto-connect cancelled generation=%u: %s", generation, why);
}
static void end(struct btusb_flex *f, enum btusb_flex_result r, unsigned reason) {
    if (f->step == S_IDLE)
        return;
    if (r != BTUSB_FLEX_RESULT_BONDED)
        auto_connect_cancel(f, "pairing ended");
    if (r == BTUSB_FLEX_RESULT_BONDED && f->pairIrkValid) {
        memcpy(f->irk, f->pairIrk, 16);
        memcpy(f->irkAddress, f->identityValid ? f->identity : f->target, 6);
        f->irkType = f->identityValid ? f->identityType : f->targetType;
        f->irkValid = 1;
        flog(f, "flex keyboard IRK held from the pairing (memory only)");
    }
    wipe_secrets(f);
    advertising_stop(f);
    f->step = S_IDLE;
    f->lastResult = r;
    f->lastReason = reason;
    if (r == BTUSB_FLEX_RESULT_BONDED) {
        if (f->autoConnectRequestedAt && f->autoConnectRequestGeneration == f->autoConnectGeneration) {
            ++f->autoConnectBonded;
            f->autoConnectLatencyMs = (unsigned)(now(f) - f->autoConnectRequestedAt);
        }
        f->record.valid = 1;
        f->record.stale = 0;
        f->record.repairReady = 0;
        f->staleCandidateLink = 0;
        memcpy(f->record.address, f->identityValid ? f->identity : f->target, 6);
        f->record.type = f->identityValid ? f->identityType : f->targetType;
        save_record(f);
        /* This pairing proves the identity of the already selected link. */
        if (f->gattPeerValid) {
            memcpy(f->gattPeer, f->record.address, 6); f->gattPeerType = f->record.type;
        }
        char text[18];
        btusb_address_text(f->record.address, text);
        flog(f, "flex pairing bonded keyboard %s (%s); bluetoothd holds the keyboard's distributed keys", text,
             f->record.type ? "random" : "public");
        save_reports(f);
    } else
        flog(f, "flex pairing ended: %s reason=0x%02x", btusb_flex_result_name(r), reason);
    notify(f, BTUSB_FLEX_NOTIFY_RESULT);
}

/* #703: the HID input report handles, tied to the recorded keyboard. */
static struct report_slot *slot_for(struct btusb_flex *f, unsigned handle, int add) {
    for (unsigned i = 0; i < f->reportCount; ++i)
        if (f->reports[i].handle == handle)
            return &f->reports[i];
    if (!add || f->reportCount == BTUSB_FLEX_REPORT_SLOTS)
        return NULL;
    struct report_slot *r = &f->reports[f->reportCount++];
    memset(r, 0, sizeof(*r));
    r->handle = handle;
    return r;
}
static unsigned hid_handles(const struct btusb_flex *f) {
    unsigned n = 0;
    for (unsigned i = 0; i < f->reportCount; ++i)
        n += f->reports[i].hid != 0;
    return n;
}
static void save_reports(struct btusb_flex *f) {
    if (f->stateDir < 0 || !f->record.valid || !hid_handles(f))
        return;
    char line[18 + BTUSB_FLEX_REPORT_SLOTS * 7 + 2];
    btusb_address_text(f->record.address, line);
    size_t at = strlen(line);
    for (unsigned i = 0; i < f->reportCount; ++i)
        if (f->reports[i].hid)
            at += (size_t)snprintf(line + at, sizeof(line) - at, " 0x%04x", f->reports[i].handle & 0xffff);
    (void)snprintf(line + at, sizeof(line) - at, "\n");
    if (btusb_store_write(f->stateDir, BTUSB_STORE_KEYBOARD_REPORTS, line))
        flog(f, "flex keyboard report handles write failed");
}
static void load_reports(struct btusb_flex *f) {
    char text[18 + BTUSB_FLEX_REPORT_SLOTS * 7 + 2];
    int absent = 0;
    uint8_t a[6];
    if (!f->record.valid ||
        btusb_store_read(f->stateDir, BTUSB_STORE_KEYBOARD_REPORTS, text, sizeof(text), &absent) || strlen(text) < 17)
        return;
    char address[18];
    memcpy(address, text, 17);
    address[17] = 0;
    if (btusb_address_parse(address, a) || memcmp(a, f->record.address, 6))
        return; /* another keyboard's handles */
    for (char *p = text + 17, *e; *p;) {
        unsigned long h = strtoul(p, &e, 16);
        if (e == p)
            break;
        struct report_slot *r = h && h <= 0xffff ? slot_for(f, (unsigned)h, 1) : NULL;
        if (r)
            r->hid = 1;
        p = e;
    }
    flog(f, "flex keyboard HID report handles %u (stored)", hid_handles(f));
}

struct btusb_flex *btusb_flex_create(const struct btusb_flex_env *env, int stateDir) {
    struct btusb_flex *f = calloc(1, sizeof(*f));
    if (!f)
        return NULL;
    f->gatt = btusb_flex_gatt_create();
    if (!f->gatt) { free(f); return NULL; }
    btusb_flex_attempt_init(&f->attempt, f, attempt_match, attempt_report);
    if (env)
        f->env = *env;
    f->stateDir = stateDir;
    f->selectedLatency = BTUSB_FLEX_CONN_LATENCY;
    if (stateDir >= 0 && !btusb_store_load_keyboard(stateDir, &f->record)) {
        char text[18];
        btusb_address_text(f->record.address, text);
        flog(f, "flex keyboard record %s (%s) %s%s", text, f->record.type ? "random" : "public",
             f->record.stale ? "stale" : "bonded", f->record.repairReady ? "; repair token ready" : "");
        load_reports(f);
    }
    return f;
}
void btusb_flex_destroy(struct btusb_flex *f) {
    if (!f)
        return;
    auto_connect_cancel(f, "bridge stopping");
    wipe_secrets(f);
    btusb_flex_gatt_destroy(f->gatt);
    btusb_smp_wipe(f, sizeof(*f));
    free(f);
}
void btusb_flex_set_injected_random(struct btusb_flex *f, const uint8_t a[6]) {
    memcpy(f->injected, a, 6);
    f->injectedValid = 1;
}
int btusb_flex_arm(struct btusb_flex *f, const uint8_t address[6], unsigned type, const uint8_t tk[16],
                   unsigned expirySeconds, enum btusb_flex_mode mode) {
    if (f->step > S_ARMED || !f->publicValid || type > 1 || (mode != BTUSB_FLEX_JUST_WORKS && mode != BTUSB_FLEX_PASSKEY))
        return -1;
    if (f->step == S_ARMED)
        end(f, BTUSB_FLEX_RESULT_CANCELLED, 0);
    if (!expirySeconds)
        expirySeconds = BTUSB_FLEX_EXPIRY_DEFAULT_S;
    if (expirySeconds > BTUSB_FLEX_EXPIRY_MAX_S)
        expirySeconds = BTUSB_FLEX_EXPIRY_MAX_S;
    gatt_select(f, type, address);
    memcpy(f->target, address, 6);
    f->targetType = (uint8_t)type;
    memcpy(f->tk, tk, 16);
    f->mode = mode;
    f->passkey = mode == BTUSB_FLEX_PASSKEY ? arc4random_uniform(1000000) : 0;
    f->expiresAt = now(f) + (uint64_t)expirySeconds * 1000;
    f->step = S_ARMED;
    f->identityValid = 0;
    f->lastResult = BTUSB_FLEX_RESULT_NONE;
    f->lastReason = 0;
    f->advAt = 0;
    f->advReports = 0;
    if (!++f->autoConnectGeneration)
        ++f->autoConnectGeneration;
    char text[18];
    btusb_address_text(address, text);
    flog(f, "flex armed keyboard %s (%s) mode=%s expiry=%us", text, type ? "random" : "public",
         mode == BTUSB_FLEX_PASSKEY ? "passkey" : "just-works", expirySeconds);
    if (f->heldLength) {
        flog(f, "flex smp held Pairing Request released into split SMP after %llu ms",
             (unsigned long long)(now(f) - f->heldAt));
        held_release(f);
    }
    return 0;
}
void btusb_flex_disarm(struct btusb_flex *f, const char *why) {
    if (f->step != S_IDLE)
        flog(f, "flex disarm: %s", why);
    end(f, BTUSB_FLEX_RESULT_CANCELLED, 0);
}
static void auto_connect_skip(struct btusb_flex *f, enum btusb_flex_connect_skip reason) {
    ++f->autoConnectSkipped;
    f->autoConnectLastSkip = reason;
    flog(f, "flex auto-connect skipped generation=%u: %s", f->autoConnectGeneration,
         btusb_flex_connect_skip_name(reason));
}
static void auto_connect_failed(struct btusb_flex *f, const char *why) {
    f->autoConnectInFlight = 0;
    f->autoConnectDeadline = 0;
    f->connectWanted = 0;
    ++f->autoConnectFailed;
    f->autoConnectBackoffUntil = now(f) + BTUSB_FLEX_CONNECT_BACKOFF_MS;
    flog(f, "flex auto-connect failed generation=%u: %s; later generations wait %u ms",
         f->autoConnectRequestGeneration, why, BTUSB_FLEX_CONNECT_BACKOFF_MS);
}
void btusb_flex_auto_connect_ready(struct btusb_flex *f) {
    if (f->step != S_ARMED) {
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_NOT_ARMED);
        return;
    }
    if (f->autoConnectReportedGeneration == f->autoConnectGeneration)
        return;
    f->autoConnectReportedGeneration = f->autoConnectGeneration;
    if (f->connected) {
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_LINK_UP);
        return;
    }
    if (!f->record.valid || !f->record.stale) {
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_BOND_NOT_STALE);
        return;
    }
    uint64_t t = now(f);
    if (t < f->autoConnectBackoffUntil) {
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_BACKOFF);
        return;
    }
    if (!f->record.repairReady) {
        auto_connect_skip(f, f->staleCandidateLink ? BTUSB_FLEX_CONNECT_SKIP_NO_REASON_16
                                                   : BTUSB_FLEX_CONNECT_SKIP_NO_KEY_FAILURE);
        return;
    }
    /* Clearing the persisted token is the request's commit point. A launch
     * failure, cancellation, detach or process restart cannot reuse the same
     * Windows stale-bond event. */
    f->record.repairReady = 0;
    if (save_record(f)) {
        f->record.repairReady = 1;
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_TOKEN_PERSIST);
        return;
    }
    f->autoConnectRequestGeneration = f->autoConnectGeneration;
    f->autoConnectRequestedAt = t;
    f->autoConnectLastSkip = BTUSB_FLEX_CONNECT_SKIP_NONE;
    f->autoConnectInFlight = 1;
    ++f->autoConnectRequested;
    if (f->env.rawAutoConnect) {
        f->connectWanted = 1;
        f->connectCarried = 0;
        f->connectUntil = t + BTUSB_FLEX_CONNECT_WINDOW_MS;
        f->autoConnectDeadline = f->connectUntil;
        flog(f, "flex auto-connect requested generation=%u route=raw-hci fallback window=%u ms",
             f->autoConnectGeneration, BTUSB_FLEX_CONNECT_WINDOW_MS);
        return;
    }
    /* GameControllerSettingsUI BluetoothManager.connect(to:) on macOS 26
     * 25G241 allocates CBConnection, installs pairing handlers, sets the peer
     * CBDevice and activates it. bluetoothd's
     * CBDaemonXPCConnection::_entitledAndReturnError: requires
     * com.apple.bluetooth.system or com.apple.bluetooth.internal and an
     * approved signing identity. The wrapper runs an ad-hoc helper carrying
     * that contract; the bridge remains the sole HCI controller owner. */
    if (!f->env.auto_connect_start) {
        f->autoConnectInFlight = 0;
        f->autoConnectRequestGeneration = 0;
        f->autoConnectRequestedAt = 0;
        --f->autoConnectRequested;
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_HELPER_UNAVAILABLE);
        return;
    }
    f->autoConnectDeadline = t + BTUSB_FLEX_CONNECT_HELPER_TIMEOUT_MS;
    if (f->env.auto_connect_start(f->env.ctx, f->target, f->targetType, f->autoConnectGeneration,
                                  BTUSB_FLEX_CONNECT_HELPER_TIMEOUT_MS)) {
        auto_connect_failed(f, "helper did not start");
        return;
    }
    flog(f, "flex auto-connect requested generation=%u route=CoreBluetooth helper timeout=%u ms",
         f->autoConnectGeneration, BTUSB_FLEX_CONNECT_HELPER_TIMEOUT_MS);
}
void btusb_flex_auto_connect_complete(struct btusb_flex *f, unsigned generation, int result) {
    if (!f->autoConnectInFlight || generation != f->autoConnectRequestGeneration)
        return;
    f->autoConnectInFlight = 0;
    f->autoConnectDeadline = 0;
    f->autoConnectLatencyMs = (unsigned)(now(f) - f->autoConnectRequestedAt);
    if (result == BTUSB_FLEX_CONNECT_RESULT_USER_DISCONNECT) {
        auto_connect_skip(f, BTUSB_FLEX_CONNECT_SKIP_USER_DISCONNECT);
        return;
    }
    if (result != BTUSB_FLEX_CONNECT_RESULT_PAIRED) {
        auto_connect_failed(f, "helper exited before pairing completed");
        return;
    }
    ++f->autoConnectSucceeded;
    flog(f, "flex auto-connect helper completed generation=%u latency=%u ms", generation,
         f->autoConnectLatencyMs);
}
void btusb_flex_forget(struct btusb_flex *f) {
    btusb_flex_gatt_reset(f->gatt); /* retain the identity binding, not its old database */
    if (f->connected) btusb_flex_gatt_link(f->gatt, (uint16_t)f->handle);
    if (!f->record.valid || f->record.stale)
        return;
    f->record.stale = 1;
    f->record.repairReady = 0;
    (void)save_record(f);
    flog(f, "flex keyboard record marked stale on request");
}
void btusb_flex_status(const struct btusb_flex *f, struct btusb_flex_status *s) {
    memset(s, 0, sizeof(*s));
    s->publicValid = f->publicValid;
    memcpy(s->publicAddress, f->publicAddress, 6);
    s->recordValid = f->record.valid;
    s->recordStale = f->record.stale;
    memcpy(s->recordAddress, f->record.address, 6);
    s->recordType = f->record.type;
    s->state = f->step == S_IDLE ? BTUSB_FLEX_IDLE : f->step == S_ARMED ? BTUSB_FLEX_ARMED : BTUSB_FLEX_PAIRING;
    s->lastResult = f->lastResult;
    s->lastReason = f->lastReason;
    s->passkey = f->step != S_IDLE ? f->passkey : 0;
    s->keyboardConnected = f->connected;
    s->keyboardBonded =
        f->connected && f->linkEncrypted && f->record.valid && !f->record.stale && f->step == S_IDLE;
    s->keyboardNotifications = f->notifications;
    s->bondCheck = f->checkUntil != 0;
    s->addressKind = f->connected ? f->addressKind : BTUSB_FLEX_ADDRESS_NONE;
    s->irkHeld = f->irkValid;
    s->reportHandles = hid_handles(f);
    for (unsigned i = 0; i < f->reportCount; ++i)
        s->heldReports += f->reports[i].held != 0;
    s->releases = f->releases;
    s->releasedReports = f->releasedReports;
    s->autoConnectGeneration = f->autoConnectGeneration;
    s->autoConnectRequested = f->autoConnectRequested;
    s->autoConnectSucceeded = f->autoConnectSucceeded;
    s->autoConnectFailed = f->autoConnectFailed;
    s->autoConnectSkipped = f->autoConnectSkipped;
    s->autoConnectReason16 = f->autoConnectReason16;
    s->autoConnectBonded = f->autoConnectBonded;
    s->autoConnectLatencyMs = f->autoConnectLatencyMs;
    s->autoConnectInFlight = f->autoConnectInFlight;
    s->autoConnectRawFallback = f->env.rawAutoConnect;
    s->autoConnectLastSkip = f->autoConnectLastSkip;
    if (f->connected) {
        s->linkInterval = f->linkInterval;
        s->linkLatency = f->linkLatency;
        s->linkTimeout = f->linkTimeout;
    }
}
void btusb_flex_link_readout(const struct btusb_flex *f, char *text, size_t capacity) {
    struct btusb_flex_status status;
    btusb_flex_status(f, &status);
    snprintf(text, capacity, "keyboardConnected=%d keyboardBonded=%d",
             status.keyboardConnected, status.keyboardBonded);
}
void btusb_flex_bond_check(struct btusb_flex *f, unsigned windowMs) {
    if (!f->record.valid || f->record.stale || f->step != S_IDLE)
        return;
    if (f->connected && f->linkEncrypted) {
        flog(f, "flex bond check: keyboard link already up encrypted handle=0x%03x; bond healthy", f->handle);
        return;
    }
    f->checkStarted = now(f);
    f->checkUntil = f->checkStarted + windowMs;
    /* bluetoothd's background connect may already be waiting for it. */
    f->checkAttempts = f->pending && f->pendingKeyboard;
    f->checkLinks = 0;
    flog(f, "flex bond check: waiting %u s for the attached keyboard's encrypted link", windowMs / 1000);
}
void btusb_flex_bond_check_cancel(struct btusb_flex *f) {
    if (!f->checkUntil)
        return;
    f->checkUntil = 0;
    flog(f, "flex bond check: cover detached after %u attempts; no verdict", f->checkAttempts);
}
/* The keyboard is the armed target or the recorded bond. Peer address types
 * 2/3 (identity) compare by their random bit. */
static int is_keyboard(const struct btusb_flex *f, unsigned type, const uint8_t *a) {
    if (f->step != S_IDLE && (type & 1) == f->targetType && !memcmp(a, f->target, 6))
        return 1;
    return f->record.valid && (type & 1) == f->record.type && !memcmp(a, f->record.address, 6);
}
/* Proven identities and the same IRK provenance as peer_address(); never an
 * address suffix/name heuristic or a directed advertisement's target address. */
static int attempt_match(void *ctx, unsigned type, const uint8_t address[6]) {
    struct btusb_flex *f = ctx;
    if (type > 3) return 0;
    if (is_keyboard(f, type, address)) return 1;
    return type == 1 && (address[5] & 0xc0) == 0x40 && f->irkValid &&
           is_keyboard(f, f->irkType, f->irkAddress) && btusb_smp_rpa_matches(f->irk, address);
}
static const char *tx_name(unsigned state) {
    return state == 2 ? "confirmed" : state == 3 ? "failed-uncertain" : state == 1 ? "submitted" : "unobserved";
}
static void attempt_report(void *ctx, enum btusb_flex_attempt_update why,
                           const struct btusb_flex_attempt_record *r) {
    struct btusb_flex *f = ctx;
    if (why == BTUSB_ATTEMPT_ADVERTISEMENT) return; /* Count only, no per-ad log. */
    static const char *const changes[] = {"create", "status", "advertisement", "cancel", "complete", "reset", "tx"};
    const char *change = (unsigned)why < sizeof(changes)/sizeof(changes[0]) ? changes[why] : "unknown";
    char peer[18], rssi[16];
    btusb_address_text(r->peer, peer);
    if (r->last_rssi_valid) (void)snprintf(rssi, sizeof(rssi), "%d", r->last_rssi);
    else (void)snprintf(rssi, sizeof(rssi), "unobserved");
    /* Three short lines form one bounded attempt update group. Missing status
     * bytes are separately marked by seen bits, not represented as success. */
    flog(f, "flex attempt %llu %s opcode=0x%04x path=%s sent_own_type=%u sent_peer_type=%u sent_peer=%s candidate=%u only=%u create_tx=%s cancel_tx=%s",
         (unsigned long long)r->id, change, r->opcode, r->filter_policy ? "accept-list" : "direct",
         r->own_type, r->peer_type, peer, r->flex_candidate, r->flex_only, tx_name(r->create_tx), tx_name(r->cancel_tx));
    flog(f, "flex attempt %llu replies create_status=%u:0x%02x create_complete=%u:0x%02x cancel_status=%u:0x%02x cancel_complete=%u:0x%02x connection=%u:0x%02x peer_flex=%u cancelled=%u terminal=%u",
         (unsigned long long)r->id, r->create_reply.status_seen, r->create_reply.status,
         r->create_reply.complete_seen, r->create_reply.complete, r->cancel_reply.status_seen, r->cancel_reply.status,
         r->cancel_reply.complete_seen, r->cancel_reply.complete, r->connection_seen, r->connection_status,
         r->connection_peer_flex, r->cancelled, r->terminal);
    flog(f, "flex attempt %llu observed_ads=%u legacy=%u directed=%u extended=%u last_rssi=%s visibility_start=0x%03x seen=0x%03x last=0x%03x accept_known=%u accept_pending=%u report_visibility=controller-may-hide-ads",
         (unsigned long long)r->id, r->advertisements, r->legacy_reports, r->directed_reports, r->extended_reports,
         rssi, r->visibility_start, r->visibility_seen, r->visibility_last,
         f->observedAcceptKnown, f->acceptPendingCount);
}
static void accept_submitted(struct btusb_flex *f, const uint8_t *b, unsigned n) {
    unsigned op = le16(b);
    if (f->acceptEvidenceLost) return;
    if (!((op == 0x2010 && n == 3) || ((op == 0x2011 || op == 0x2012) && n == 10 && b[3] <= 1))) return;
    if (f->acceptPendingCount == 16) {
        f->observedAcceptKnown = 0; f->acceptPendingCount = 0; f->acceptEvidenceLost = 1;
        flog(f, "flex attempt accept-list visibility unknown: pending evidence capacity (until reset)");
        return;
    }
    unsigned at = f->acceptPendingCount++;
    f->acceptPending[at].opcode = (uint16_t)op;
    f->acceptPending[at].type = n == 10 ? b[3] : 0;
    if (n == 10) memcpy(f->acceptPending[at].address, b+4, 6);
}
void btusb_flex_command_submitted(struct btusb_flex *f, const uint8_t *b, unsigned n) {
    if (!f || n < 3 || b[2]+3u != n) return;
    int has = 0;
    if (f->observedAcceptKnown && !f->acceptPendingCount)
        for (unsigned i = 0; i < f->observedAcceptCount; ++i)
            has |= attempt_match(f, f->observedAccept[i].type, f->observedAccept[i].address);
    btusb_flex_attempt_command(&f->attempt, b, n, has, has && f->observedAcceptCount == 1);
    accept_submitted(f, b, n);
}
void btusb_flex_command_tx(struct btusb_flex *f, unsigned opcode, int success) {
    if (!f) return;
    btusb_flex_attempt_tx(&f->attempt, opcode, success);
    if (!success && (opcode == 0x2010 || opcode == 0x2011 || opcode == 0x2012)) {
        f->observedAcceptKnown = 0; f->acceptPendingCount = 0;
    }
}
static void accept_reply(struct btusb_flex *f, unsigned op, unsigned status) {
    unsigned at;
    for (at = 0; at < f->acceptPendingCount; ++at)
        if (f->acceptPending[at].opcode == op) break;
    if (at == f->acceptPendingCount) return;
    if (!status) {
        if (op == 0x2010) { f->observedAcceptKnown = 1; f->observedAcceptCount = 0; }
        else if (f->observedAcceptKnown) {
            unsigned i;
            for (i = 0; i < f->observedAcceptCount; ++i)
                if (f->observedAccept[i].type == f->acceptPending[at].type &&
                    !memcmp(f->observedAccept[i].address, f->acceptPending[at].address, 6)) break;
            if (op == 0x2012 && i < f->observedAcceptCount)
                f->observedAccept[i] = f->observedAccept[--f->observedAcceptCount];
            else if (op == 0x2011 && i == f->observedAcceptCount) {
                if (i == 16) f->observedAcceptKnown = 0;
                else {
                    f->observedAccept[i].type = f->acceptPending[at].type;
                    memcpy(f->observedAccept[i].address, f->acceptPending[at].address, 6);
                    ++f->observedAcceptCount;
                }
            }
        }
    }
    memmove(f->acceptPending+at, f->acceptPending+at+1,
            (f->acceptPendingCount-at-1)*sizeof(f->acceptPending[0]));
    --f->acceptPendingCount;
}
void btusb_flex_observe_event(struct btusb_flex *f, const uint8_t *b, unsigned n) {
    if (!f || n < 2 || b[1]+2u != n) return;
    if ((b[0] == 0x0e && n >= 6) || (b[0] == 0x0f && n == 6)) {
        unsigned op = le16(b+(b[0] == 0x0e ? 3 : 4)), status = b[b[0] == 0x0e ? 5 : 2];
        if (b[0] == 0x0e && op == 0x0c03 && !status) {
            f->acceptEvidenceLost = 0;
            f->observedAcceptKnown = 1; f->observedAcceptCount = f->acceptPendingCount = 0;
        } else if (b[0] == 0x0e || status) accept_reply(f, op, status);
    }
    btusb_flex_attempt_event(&f->attempt, b, n);
}
int btusb_flex_attempt_readout(const struct btusb_flex *f, struct btusb_flex_attempt_record *out) {
    const struct btusb_flex_attempt_record *best = NULL;
    if (!f || !out) return 0;
    for (unsigned i = 0; i < 4; ++i)
        if (f->attempt.records[i].used && (!best || f->attempt.records[i].id > best->id)) best = &f->attempt.records[i];
    if (!best) return 0;
    *out = *best; return 1;
}
int btusb_flex_gatt_readout(const struct btusb_flex *f, unsigned h, struct btusb_flex_gatt_entry *out) {
    return f && h <= 0xffff && btusb_flex_gatt_lookup(f->gatt, (uint16_t)h, out);
}
static void gatt_select(struct btusb_flex *f, unsigned type, const uint8_t address[6]) {
    if (f->gattPeerValid && (f->gattPeerType != type || memcmp(f->gattPeer, address, 6)))
        btusb_flex_gatt_reset(f->gatt);
    memcpy(f->gattPeer,address,6); f->gattPeerType=(uint8_t)type; f->gattPeerValid=1;
}
static void gatt_map_log(struct btusb_flex *f, const char *source) {
    size_t count = btusb_flex_gatt_count(f->gatt);
    unsigned known=0, unresolved=0;
    struct btusb_flex_gatt_entry e;
    for (size_t i=0; i<count; ++i) {
        (void)btusb_flex_gatt_at(f->gatt,i,&e);
        if (e.uuid == 0x2a4d) { known += e.report_known != 0; unresolved += !e.report_known; }
    }
    flog(f, "flex GATT map source=%s entries=%zu reports_known=%u reports_unresolved=%u cached_hid_handles=%u overflow=%u visibility=observed-only%s",
         source,count,known,unresolved,hid_handles(f),btusb_flex_gatt_overflowed(f->gatt),
         count ? "" : " report_refs=unobserved");
    for (size_t i=0; i<count; ++i) {
        char name[BTUSB_FLEX_GATT_NAME_SIZE];
        (void)btusb_flex_gatt_at(f->gatt,i,&e);
        btusb_flex_gatt_name(f->gatt,e.value,name,sizeof(name));
        flog(f, "flex GATT value name=%s service_uuid=0x%04x declaration=0x%04x value=0x%04x uuid=0x%04x properties=0x%02x cccd=0x%04x reference=0x%04x report_known=%u id=%u type=%u",
             name,e.service_uuid,e.declaration,e.value,e.uuid,e.properties,e.cccd,e.reference,e.report_known,e.report_id,e.report_type);
        if (e.uuid == 0x2a04)
            flog(f, "flex GATT PPCP value=0x%04x known=%u interval=%u-%u latency=%u timeout=%u (1.25ms intervals,10ms timeout)",
                 e.value,e.ppcp_known,e.interval_min,e.interval_max,e.latency,e.supervision_timeout);
    }
}

/* #806: "N ms" after the readout's Reset, or "none". */
static const char *rr_ms(const struct btusb_flex *f, uint64_t at, char *text, size_t size) {
    if (!at) (void)snprintf(text, size, "none");
    else (void)snprintf(text, size, "%llu ms", (unsigned long long)(at - f->rrAt));
    return text;
}
static void rr_reset(struct btusb_flex *f) {
    uint64_t t = now(f);
    if (!f->record.valid) return;
    if (f->rrActive && !f->connected) {
        /* bluetoothd's own start resets again after its shutdown Reset: the
         * link went at the first one, so the timing stays from it. */
        ++f->rrResets;
        flog(f, "flex reconnect readout: host Reset again %llu ms after the first; times stay from the first",
             (unsigned long long)(t - f->rrAt));
        return;
    }
    int disconnected = f->rrDisconnectAt && t - f->rrDisconnectAt <= BTUSB_FLEX_RECONNECT_DISCONNECT_MS;
    f->rrActive = 1;
    f->rrLinked = f->connected;
    f->rrResets = 1;
    f->rrAt = t;
    f->rrConnectAt = f->rrAdAt = 0;
    f->rrAds = 0;
    if (!f->connected)
        flog(f, "flex reconnect readout: host Reset; keyboard link down");
    else if (f->rrDisconnectDropped)
        flog(f, "flex reconnect readout: host Reset; keyboard link up, reason-0x%02x Disconnect was held and dropped "
                "(the link ends at the Reset)", f->rrDisconnectReason);
    else if (disconnected)
        flog(f, "flex reconnect readout: host Reset; keyboard link up, bluetoothd disconnected it (reason 0x%02x) %llu ms "
                "before the Reset",
             f->rrDisconnectReason, (unsigned long long)(t - f->rrDisconnectAt));
    else
        flog(f, "flex reconnect readout: host Reset; keyboard link up, no host disconnect before it (the link ends at the "
                "Reset)");
    f->rrDisconnectAt = 0;
    f->rrDisconnectDropped = 0;
}
static void rr_connect(struct btusb_flex *f, unsigned opcode, int accept) {
    if (!f->rrActive || f->rrConnectAt) return;
    f->rrConnectAt = now(f);
    f->rrConnectOpcode = opcode;
    f->rrConnectAccept = accept;
    flog(f, "flex reconnect readout: connect that can reach the keyboard issued %llu ms after the host Reset (0x%04x %s)",
         (unsigned long long)(f->rrConnectAt - f->rrAt), opcode, accept ? "accept-list" : "direct");
}
static int rr_advertisement(void *ctx, unsigned sub, unsigned type, const uint8_t address[6], int directed, int8_t rssi) {
    struct btusb_flex *f = ctx;
    if (!attempt_match(f, type, address)) return 1;
    if (f->rrAds != UINT32_MAX) ++f->rrAds;
    if (f->rrAdAt) return 0;
    f->rrAdAt = now(f);
    f->rrAdSub = sub;
    f->rrAdDirected = directed;
    char connect[48];
    if (f->rrConnectAt)
        (void)snprintf(connect, sizeof(connect), "connect issued %llu ms before",
                       (unsigned long long)(f->rrAdAt - f->rrConnectAt));
    else
        (void)snprintf(connect, sizeof(connect), "no connect issued yet");
    flog(f, "flex reconnect readout: first advertisement from the keyboard %llu ms after the host Reset (%s%s, rssi %d; %s)",
         (unsigned long long)(f->rrAdAt - f->rrAt), sub == 2 ? "legacy" : sub == 0x0b ? "directed report" : "extended",
         directed ? " directed" : "", rssi, connect);
    return 0;
}
static void rr_linked(struct btusb_flex *f) {
    if (!f->rrActive) return;
    char connect[24], ad[24];
    flog(f, "flex reconnect readout: keyboard linked %llu ms after the host Reset; connect issued at %s, first "
            "advertisement report at %s, %u keyboard reports",
         (unsigned long long)(now(f) - f->rrAt), rr_ms(f, f->rrConnectAt, connect, sizeof(connect)),
         rr_ms(f, f->rrAdAt, ad, sizeof(ad)), f->rrAds);
    f->rrActive = 0;
}
static void rr_tick(struct btusb_flex *f, uint64_t t) {
    if (!f->rrActive || t - f->rrAt < BTUSB_FLEX_RECONNECT_READOUT_MS) return;
    char connect[24], ad[24];
    flog(f, "flex reconnect readout: no keyboard link %u s after the host Reset; connect issued at %s, first "
            "advertisement report at %s, %u keyboard reports, host scan %s",
         BTUSB_FLEX_RECONNECT_READOUT_MS / 1000, rr_ms(f, f->rrConnectAt, connect, sizeof(connect)),
         rr_ms(f, f->rrAdAt, ad, sizeof(ad)), f->rrAds, f->scanEnabled ? "on" : "off");
    f->rrActive = 0;
}

static void link_generation_next(struct btusb_flex *f) {
    if (!++f->linkGeneration)
        ++f->linkGeneration;
}
static void reset_links(struct btusb_flex *f) {
    held_drop(f, "links reset");
    stale_candidate_clear(f, "controller links reset");
    link_generation_next(f);
    btusb_flex_gatt_link(f->gatt, 0xffff);
    f->pending = f->pendingKeyboard = f->pendingKeyboardOnly = 0;
    f->addressKind = BTUSB_FLEX_ADDRESS_NONE;
    f->charDiscovery = 0;
    for (unsigned i = 0; i < f->reportCount; ++i)
        f->reports[i].held = 0;
    f->connected = 0;
    f->peerRequest = f->peerAccepted = 0;
    f->reconnectEncrypting = f->linkEncrypted = 0;
    f->acceptHasKeyboard = 0;
    f->acceptCount = 0;
    f->scanEnabled = 0;
    f->rrDisconnectAt = 0;
    f->rrDisconnectDropped = 0;
    f->disconnectForwardedGeneration = 0;
    advertising_stop(f);
}
void btusb_flex_controller_reset(struct btusb_flex *f) {
    if (f->step > S_ARMED)
        end(f, BTUSB_FLEX_RESULT_RESET, 0);
    auto_connect_cancel(f, "controller transport reset");
    reset_links(f);
    f->hostRandomValid = 0;
    btusb_flex_attempt_reset(&f->attempt);
    f->observedAcceptKnown = f->acceptEvidenceLost = 0; f->observedAcceptCount = f->acceptPendingCount = 0;
}

int btusb_flex_select_latency(struct btusb_flex *f, unsigned latency) {
    if (!f || (latency != 0 && latency != 4)) return -1;
    f->selectedLatency = latency;
    return 0;
}
int btusb_flex_honor_peer(struct btusb_flex *f, unsigned on) {
    if (!f || on > 1) return -1;
    f->honorPeer = (int)on;
    return 0;
}
/* Snapshot only on the serial bridge queue; never retain across disconnect. */
int btusb_flex_latency_command(struct btusb_flex *f, uint8_t command[17]) {
    if (!f || !f->connected) return 0;
    memset(command, 0, 17);
    command[0] = 0x13; command[1] = 0x20; command[2] = 14;
    command[3] = f->handle & 0xff; command[4] = (uint8_t)(f->handle >> 8);
    command[5] = BTUSB_FLEX_CONN_MIN; command[7] = BTUSB_FLEX_CONN_MAX;
    command[9] = (uint8_t)f->selectedLatency;
    command[11] = BTUSB_FLEX_CONN_TIMEOUT;
    return 1;
}
/* #422 default / #403 runtime policy: min, max, latency, timeout in LE units. */
static void rewrite_link(struct btusb_flex *f, uint8_t *link, unsigned opcode, int peer) {
    unsigned min = le16(link), max = le16(link + 2), latency = le16(link + 4), timeout = le16(link + 6);
    if (min == BTUSB_FLEX_CONN_MIN && max == BTUSB_FLEX_CONN_MAX && latency == f->selectedLatency &&
        timeout == BTUSB_FLEX_CONN_TIMEOUT)
        return;
    link[0] = BTUSB_FLEX_CONN_MIN;
    link[1] = 0;
    link[2] = BTUSB_FLEX_CONN_MAX;
    link[3] = 0;
    link[4] = (uint8_t)f->selectedLatency;
    link[5] = 0;
    link[6] = BTUSB_FLEX_CONN_TIMEOUT & 0xff;
    link[7] = BTUSB_FLEX_CONN_TIMEOUT >> 8;
    flog(f, "flex compat 0x%04x link interval %u-%u latency %u timeout %u -> %u-%u latency %u timeout %u (keyboard%s)",
         opcode, min, max, latency, timeout, BTUSB_FLEX_CONN_MIN, BTUSB_FLEX_CONN_MAX, f->selectedLatency,
         BTUSB_FLEX_CONN_TIMEOUT, peer ? ", accepted peer request" : "");
}
/* A create connection toward the keyboard: by its address, or through an
 * accept list that holds only the keyboard. With other devices on the list
 * the parameters would apply to whichever connects first: left alone. */
static void connect_parameters(struct btusb_flex *f, uint8_t *p, unsigned filter, unsigned sets, unsigned link,
                               unsigned stride, unsigned opcode) {
    if (p[filter] == 1 && f->acceptCount != 1) {
        flog(f, "flex 0x%04x link parameters kept: accept list holds %u devices besides the keyboard", opcode,
             f->acceptCount ? f->acceptCount - 1 : 0);
        return;
    }
    for (unsigned i = 0; i < sets; ++i)
        rewrite_link(f, p + link + i * stride, opcode, 0);
}
/* The explicit raw-HCI fallback preserves the original compatibility route:
 * an accept-list create connection that excludes the armed keyboard becomes a
 * same-length direct command. The default helper route never sets
 * connectWanted, so unrelated host commands are byte-for-byte unchanged. */
static void carry_connection(struct btusb_flex *f, uint8_t *p, unsigned filter, unsigned peerType, unsigned peer,
                             unsigned opcode) {
    if (!f->connectWanted || f->step != S_ARMED || f->connected || p[filter] != 1 || f->acceptHasKeyboard)
        return;
    p[filter] = 0;
    p[peerType] = f->targetType;
    memcpy(p + peer, f->target, 6);
    if (!f->connectCarried++) {
        char text[18];
        btusb_address_text(f->target, text);
        flog(f, "flex compat 0x%04x raw fallback sent the accept-list connection directly to armed keyboard %s",
             opcode, text);
    }
}

/* Rewrites Own_Address_Type at index own of a create-connection command. */
static void create_connection(struct btusb_flex *f, uint8_t *p, unsigned own, unsigned filter, unsigned peerType,
                              unsigned peer, unsigned opcode) {
    int keyboard = (p[filter] == 0 && is_keyboard(f, p[peerType], p + peer)) ||
                   (p[filter] == 1 && f->acceptHasKeyboard);
    f->pending = 1;
    f->pendingKeyboard = keyboard;
    f->pendingKeyboardOnly = keyboard && (p[filter] == 0 || f->acceptCount == 1);
    if (keyboard && f->checkUntil)
        ++f->checkAttempts;
    f->pendingHostOwn = p[own];
    if (keyboard && p[own] != 0) {
        flog(f, "flex compat 0x%04x own_address_type 0x%02x->0x00 (keyboard%s)", opcode, p[own],
             p[filter] ? " on accept list" : "");
        p[own] = 0;
    }
    f->pendingSentOwn = p[own];
    if (keyboard)
        rr_connect(f, opcode, p[filter] == 1);
}
void btusb_flex_host_command(struct btusb_flex *f, uint8_t *b, unsigned n) {
    if (n < 3 || b[2] + 3u != n)
        return;
    unsigned opcode = le16(b), plen = b[2];
    uint8_t *p = b + 3;
    switch (opcode) {
    case 0x0c03:
        /* Functional reset preparation stays at enqueue; passive receipt is
         * observed independently at submit/TX/the original reset reply. */
        if (f->step > S_ARMED) end(f, BTUSB_FLEX_RESULT_RESET, 0);
        auto_connect_cancel(f, "bluetoothd reset");
        rr_reset(f);
        reset_links(f); f->hostRandomValid = 0;
        break;
    case 0x0406: /* Disconnect: handle(0), reason(2) */
        if (plen == 3 && f->connected && (le16(p) & 0xfff) == f->handle) {
            f->rrDisconnectAt = now(f);
            f->rrDisconnectReason = p[2];
            flog(f, "flex keyboard disconnect requested by the host reason=0x%02x", p[2]);
        }
        break;
    case 0x2005:
        if (plen == 6) {
            memcpy(f->hostRandom, p, 6);
            f->hostRandomValid = 1;
        }
        break;
    case 0x200c:
        if (plen == 2) {
            f->scanEnabled = p[0] == 1;
            f->scanExtended = 0;
        }
        break;
    case 0x2042:
        if (plen == 6) {
            f->scanEnabled = p[0] == 1;
            f->scanExtended = 1;
        }
        break;
    case 0x2010:
        f->acceptHasKeyboard = 0;
        f->acceptCount = 0;
        break;
    case 0x2011:
    case 0x2012:
        if (plen == 7 && opcode == 0x2011)
            ++f->acceptCount;
        else if (plen == 7 && f->acceptCount)
            --f->acceptCount;
        if (plen == 7 && p[0] <= 1 && is_keyboard(f, p[0], p + 1)) {
            f->acceptHasKeyboard = opcode == 0x2011;
            flog(f, "flex keyboard %s accept list", opcode == 0x2011 ? "added to" : "removed from");
        }
        break;
    case 0x2027: /* LE Add Device To Resolving List: type(0), identity(1), peer IRK(7), local IRK(23) */
        if (plen == 39 && p[0] <= 1 && is_keyboard(f, p[0], p + 1)) {
            static const uint8_t zero[16];
            if (btusb_smp_equal(p + 7, zero, 16)) {
                flog(f, "flex keyboard added to the resolving list without an IRK");
                break;
            }
            memcpy(f->irk, p + 7, 16);
            memcpy(f->irkAddress, p + 1, 6);
            f->irkType = p[0];
            f->irkValid = 1;
            flog(f, "flex keyboard IRK held from LE Add Device To Resolving List (memory only)");
        }
        break;
    case 0x200d: /* interval, window, filter(4), peer type(5), peer(6), own(12), link(13) */
        if (plen == 25) {
            carry_connection(f, p, 4, 5, 6, opcode);
            create_connection(f, p, 12, 4, 5, 6, opcode);
            if (f->pendingKeyboard)
                connect_parameters(f, p, 4, 1, 13, 0, opcode);
        }
        break;
    case 0x2043: /* filter(0), own(1), peer type(2), peer(3), PHYs(9), per PHY: scan(4) link(12) */
        if (plen >= 10) {
            carry_connection(f, p, 0, 2, 3, opcode);
            create_connection(f, p, 1, 0, 2, 3, opcode);
            unsigned phys = (p[9] & 1u) + ((p[9] >> 1) & 1u) + ((p[9] >> 2) & 1u);
            if (f->pendingKeyboard && phys && plen == 10 + 16 * phys)
                connect_parameters(f, p, 0, phys, 14, 16, opcode);
        }
        break;
    case 0x2020: /* LE Remote Connection Parameter Request Reply: handle(0), link(2) */
        if (plen == 14 && f->connected && (le16(p) & 0xfff) == f->handle)
            flog(f, "flex host accepts the keyboard's link request: interval %u-%u latency %u timeout %u", le16(p + 2),
                 le16(p + 4), le16(p + 6), le16(p + 8));
        break;
    case 0x2021: /* negative reply: handle(0), reason(2) */
        if (plen == 3 && f->connected && (le16(p) & 0xfff) == f->handle)
            flog(f, "flex host rejects the keyboard's link request reason=0x%02x", p[2]);
        break;
    case 0x2022: /* LE Set Data Length: handle(0), octets(2), time(4) */
        if (plen == 6 && f->connected && (le16(p) & 0xfff) == f->handle)
            flog(f, "flex host data length request tx=%u octets %u us", le16(p + 2), le16(p + 4));
        break;
    case 0x2032: /* LE Set PHY: handle(0), all(2), tx(3), rx(4), options(5) */
        if (plen == 7 && f->connected && (le16(p) & 0xfff) == f->handle)
            flog(f, "flex host PHY request all=0x%02x tx=0x%02x rx=0x%02x", p[2], p[3], p[4]);
        break;
    case 0x2013: /* LE Connection Update: handle(0), link(2) */
        if (plen == 14 && f->connected && (le16(p) & 0xfff) == f->handle) {
            int peer = f->peerAccepted && now(f) - f->peerAt <= 30000 &&
                       !memcmp(p + 2, f->peerParameters, 8);
            /* Only the next host update can consume this accepted request.
             * An unrelated update replaces it, even if another later matches. */
            f->peerRequest = f->peerAccepted = 0;
            if (peer && f->honorPeer) break;
            rewrite_link(f, p + 2, opcode, peer);
        }
        break;
    case 0x2019: /* handle(2), Rand(8), EDIV(2), LTK(16) */
        if (plen != 28 || !f->connected || (le16(p) & 0xfff) != f->handle)
            break;
        if (f->step == S_ENCRYPT) {
            static const uint8_t zero[10];
            if (!btusb_smp_equal(p + 2, zero, 10)) {
                flog(f, "flex 0x2019 for the keyboard carries EDIV/Rand during STK encryption");
                end(f, BTUSB_FLEX_RESULT_ENCRYPTION, 0);
                break;
            }
            memcpy(p + 12, f->stk, 16);
            btusb_smp_wipe(f->stk, sizeof(f->stk));
            f->step = S_ENCRYPTING;
            f->stepAt = now(f);
            flog(f, "flex compat 0x2019 STK replaced for handle 0x%03x", f->handle);
        } else if (f->step == S_IDLE || f->step == S_ARMED) {
            /* Reconnect with a stored bond (possibly stale: still armed). */
            f->reconnectEncrypting = 1;
        } else {
            flog(f, "flex 0x2019 for the keyboard out of sequence");
            end(f, BTUSB_FLEX_RESULT_ENCRYPTION, 0);
        }
        break;
    default:
        break;
    }
}

int btusb_flex_defer_disconnect(const struct btusb_flex *f, const uint8_t *b, unsigned n,
                                uint64_t *generation) {
    if (!f || !b || !generation || n != 6 || le16(b) != 0x0406 || b[2] != 3 || b[5] != 0x13 ||
        !f->record.valid || f->record.stale || !f->connected || !f->linkGeneration ||
        f->disconnectForwardedGeneration == f->linkGeneration || (le16(b + 3) & 0xfff) != f->handle)
        return 0;
    *generation = f->linkGeneration;
    return 1;
}
int btusb_flex_disconnect_current(const struct btusb_flex *f, uint64_t generation) {
    return f && generation && f->record.valid && !f->record.stale && f->connected &&
           f->linkGeneration == generation;
}
void btusb_flex_disconnect_forwarded(struct btusb_flex *f, uint64_t generation) {
    if (f && generation && f->linkGeneration == generation)
        f->disconnectForwardedGeneration = generation;
}
void btusb_flex_disconnect_outcome(struct btusb_flex *f, enum btusb_flex_disconnect_outcome outcome,
                                   uint64_t elapsedMs, unsigned triggerOpcode) {
    if (!f)
        return;
    switch (outcome) {
    case BTUSB_FLEX_DISCONNECT_DEFERRED:
        flog(f, "flex keyboard host Disconnect deferred for up to %u ms", BTUSB_FLEX_DISCONNECT_HOLD_MS);
        break;
    case BTUSB_FLEX_DISCONNECT_DUPLICATE:
        flog(f, "flex keyboard deferred Disconnect duplicate acknowledged and coalesced");
        break;
    case BTUSB_FLEX_DISCONNECT_RESET_DROP:
        f->rrDisconnectDropped = 1;
        flog(f, "flex keyboard deferred Disconnect dropped: host Reset after %llu ms",
             (unsigned long long)elapsedMs);
        break;
    case BTUSB_FLEX_DISCONNECT_DEADLINE_FORWARD:
        flog(f, "flex keyboard deferred Disconnect forwarded after %llu ms without an in-window Reset",
             (unsigned long long)elapsedMs);
        break;
    case BTUSB_FLEX_DISCONNECT_EARLY_FORWARD:
        flog(f, "flex keyboard deferred Disconnect forwarded after %llu ms ahead of host opcode 0x%04x",
             (unsigned long long)elapsedMs, triggerOpcode);
        break;
    case BTUSB_FLEX_DISCONNECT_CANCELLED:
        f->rrDisconnectAt = 0;
        f->rrDisconnectDropped = 0;
        flog(f, "flex keyboard deferred Disconnect cancelled: bridge state ended or its recorded link is no longer current");
        break;
    }
}

static void mark_stale(struct btusb_flex *f, const char *why, unsigned code, int keyFailure) {
    f->staleCandidateLink = keyFailure && f->connected ? f->linkGeneration : 0;
    if (!f->record.valid)
        return;
    f->record.stale = 1;
    f->record.repairReady = 0;
    (void)save_record(f);
    f->checkUntil = 0;
    flog(f, "flex keyboard bond rejected on reconnect (%s 0x%02x); the next attach re-pairs "
            "(expected after Windows re-paired the keyboard)", why, code);
    notify(f, BTUSB_FLEX_NOTIFY_STALE);
}
/* LE Connection Complete or LE Connection Update Complete fields. */
static void link_parameters(struct btusb_flex *f, const uint8_t *b, const char *what) {
    f->linkInterval = le16(b);
    f->linkLatency = le16(b + 2);
    f->linkTimeout = le16(b + 4);
    unsigned us = f->linkInterval * 1250u;
    flog(f, "flex keyboard link %s interval=%u.%02u ms latency=%u timeout=%u ms", what, us / 1000, us % 1000 / 10,
         f->linkLatency, f->linkTimeout * 10);
}
/* #403/#603 input readout. A silence line waits BURST_MS after the silence
 * ends so it can say how many notifications followed at once: frames held
 * below the bridge arrive in a burst, frames never sent do not. */
static void hex_bytes(char *out, size_t cap, const uint8_t *b, unsigned n) {
    size_t at = 0;
    out[0] = 0;
    for (unsigned i = 0; i < n && at + 3 <= cap; ++i)
        at += (size_t)snprintf(out + at, cap - at, "%02x", b[i]);
    if (!n && cap > 1) {
        out[0] = '-';
        out[1] = 0;
    }
}
static void silence_flush(struct btusb_flex *f, uint64_t t) {
    if (!f->silencePending)
        return;
    f->silencePending = 0;
    flog(f, "%s; burst_%ums=%u (ended %llu ms before this line)%s", f->silence, BTUSB_FLEX_SILENCE_BURST_MS,
         f->silenceBurst, (unsigned long long)(t - f->silenceAt), f->silenceNames);
}
static void input_readout_reset(struct btusb_flex *f) {
    silence_flush(f, now(f));
    f->lastInputAt = 0;
    f->lastHandle = f->lastLength = f->lastHave = f->inputSeq = 0;
    f->indications = f->hostReads = f->hostConfirms = 0;
    for (unsigned i = 0; i < f->reportCount; ++i) {
        f->reports[i].count = f->reports[i].lastSeq = 0;
        f->reports[i].lastAt = 0;
    }
}
/* A Handle Value Notification (0x1b) or Indication (0x1d) start fragment on
 * the keyboard's link: handle at 9, value from 11. */
static void input_readout(struct btusb_flex *f, const uint8_t *b, unsigned n, uint64_t t) {
    if (f->silencePending && t - f->silenceAt >= BTUSB_FLEX_SILENCE_BURST_MS)
        silence_flush(f, t);
    if (f->silencePending)
        ++f->silenceBurst;
    unsigned handle = n >= 11 ? le16(b + 9) : 0, att = le16(b + 4);
    unsigned length = att >= 3 ? att - 3 : 0, have = n > 11 ? n - 11 : 0;
    if (have > length)
        have = length;
    if (have > BTUSB_FLEX_PAYLOAD_LOG)
        have = BTUSB_FLEX_PAYLOAD_LOG;
    if (b[8] == 0x1d)
        ++f->indications;
    if (f->lastInputAt && t - f->lastInputAt > BTUSB_FLEX_SILENCE_MS && t - f->lastInputAt < BTUSB_FLEX_SILENCE_MAX_MS) {
        char before[2 * BTUSB_FLEX_PAYLOAD_LOG + 2], after[2 * BTUSB_FLEX_PAYLOAD_LOG + 2];
        hex_bytes(before, sizeof(before), f->lastPayload, f->lastHave);
        hex_bytes(after, sizeof(after), b + 11, have);
        (void)snprintf(f->silence, sizeof(f->silence),
                       "flex keyboard silence %llu ms: before handle=0x%04x len=%u %s; after handle=0x%04x len=%u%s %s",
                       (unsigned long long)(t - f->lastInputAt), f->lastHandle, f->lastLength, before, handle, length,
                       b[8] == 0x1d ? " indication" : "", after);
        char beforeName[BTUSB_FLEX_GATT_NAME_SIZE], afterName[BTUSB_FLEX_GATT_NAME_SIZE];
        btusb_flex_gatt_name(f->gatt, (uint16_t)f->lastHandle, beforeName, sizeof(beforeName));
        btusb_flex_gatt_name(f->gatt, (uint16_t)handle, afterName, sizeof(afterName));
        (void)snprintf(f->silenceNames, sizeof(f->silenceNames), " names=%s,%s", beforeName, afterName);
        f->silencePending = 1;
        f->silenceAt = t;
        f->silenceBurst = 0;
    }
    char currentName[BTUSB_FLEX_GATT_NAME_SIZE], lastName[BTUSB_FLEX_GATT_NAME_SIZE];
    btusb_flex_gatt_name(f->gatt, (uint16_t)handle, currentName, sizeof(currentName));
    btusb_flex_gatt_name(f->gatt, (uint16_t)f->lastHandle, lastName, sizeof(lastName));
    struct report_slot *r = handle ? slot_for(f, handle, 1) : NULL;
    if (r) {
        /* This handle was quiet while others were not: which came last. */
        if (r->lastAt && t - r->lastAt > BTUSB_FLEX_SILENCE_MS && t - r->lastAt < BTUSB_FLEX_SILENCE_MAX_MS &&
            f->inputSeq != r->lastSeq)
            flog(f,
                 "flex keyboard handle 0x%04x silent %llu ms; %u notifications on other handles meanwhile, the last on "
                 "0x%04x %llu ms before it resumed names=%s,%s",
                 handle, (unsigned long long)(t - r->lastAt), f->inputSeq - r->lastSeq, f->lastHandle,
                 (unsigned long long)(t - f->lastInputAt), currentName, lastName);
        ++r->count;
        r->lastAt = t;
        r->lastSeq = f->inputSeq + 1;
    }
    ++f->inputSeq;
    f->lastInputAt = t;
    f->lastHandle = handle;
    f->lastLength = length;
    f->lastHave = have;
    if (have)
        memcpy(f->lastPayload, b + 11, have);
}
/* The per-handle counts since the last input line. */
static void input_per_handle(struct btusb_flex *f) {
    char line[512];
    size_t at = (size_t)snprintf(line, sizeof(line), "flex keyboard input per handle");
    unsigned unknown = 0;
    for (unsigned i = 0; i < f->reportCount; ++i) {
        struct report_slot *r = &f->reports[i];
        if (r->count) {
            char piece[BTUSB_FLEX_GATT_NAME_SIZE + 40], name[BTUSB_FLEX_GATT_NAME_SIZE];
            struct btusb_flex_gatt_entry e;
            if (btusb_flex_gatt_lookup(f->gatt,(uint16_t)r->handle,&e)) {
                btusb_flex_gatt_name(f->gatt,(uint16_t)r->handle,name,sizeof(name));
                (void)snprintf(piece,sizeof(piece)," 0x%04x=%u[%s]",r->handle,r->count,name);
                unknown += e.uuid == 0x2a4d && !e.report_known;
            } else { (void)snprintf(piece,sizeof(piece)," 0x%04x=%u",r->handle,r->count); ++unknown; }
            size_t length = strlen(piece);
            /* Reserve room for every summary counter; flush whole entries,
             * never truncate the last handle or omit the counters. */
            if (at + length + 128 >= sizeof(line)) {
                flog(f,"%s",line);
                at=(size_t)snprintf(line,sizeof(line),"flex keyboard input per handle (cont)");
            }
            memcpy(line+at,piece,length+1); at += length;
        }
        r->count = 0;
    }
    (void)snprintf(line + at, sizeof(line) - at,
                   " indications=%u host_reads=%u host_confirms=%u map_unknown_handles=%u", f->indications,
                   f->hostReads, f->hostConfirms,unknown);
    f->indications = f->hostReads = f->hostConfirms = 0;
    flog(f, "%s", line);
}
/* LE signalling (L2CAP CID 5) in one start fragment on the keyboard's link. */
static void le_signal(struct btusb_flex *f, const uint8_t *b, unsigned n, const char *from) {
    if (!f->connected || n < 12 || (le16(b) & 0xfff) != f->handle || ((b[1] >> 4) & 3) == 1 || le16(b + 6) != 5)
        return;
    /* Correlate complete signalling PDUs only. Linux sends the response
     * with the request's identifier before issuing hci_le_conn_update. */
    if (le16(b + 2) + 4u != n || le16(b + 4) + 8u != n) return;
    for (unsigned off = 8; off + 4 <= n;) {
        unsigned code = b[off], id = b[off + 1], length = le16(b + off + 2);
        const uint8_t *p = b + off + 4;
        if (off + 4 + length > n) return;
        if (code == 0x12 && !strcmp(from, "keyboard")) {
            f->peerRequest = f->peerAccepted = 0;
            if (length == 8 && id) {
                f->peerRequest = 1;
                f->peerId = (uint8_t)id;
                f->peerAt = now(f);
                memcpy(f->peerParameters, p, 8);
                flog(f, "flex keyboard L2CAP connection parameter update request from %s interval %u-%u latency %u timeout %u",
                     from, le16(p), le16(p + 2), le16(p + 4), le16(p + 6));
            }
        } else if (!strcmp(from, "host") && (code == 0x13 || code == 0x01)) {
            if ((f->peerRequest || f->peerAccepted) && id == f->peerId) {
                f->peerAccepted = f->peerRequest && code == 0x13 && length == 2 && !le16(p) && now(f) - f->peerAt <= 30000;
                f->peerRequest = 0;
            }
            if (code == 0x13 && length == 2)
                flog(f, "flex keyboard L2CAP connection parameter update response from %s result=%u", from, le16(p));
        } else
            flog(f, "flex keyboard L2CAP signal from %s code=0x%02x id=%u length=%u", from, code, id, length);
        off += 4 + length;
    }
}
/* #703 privacy. Peer address types 2/3 are identities the controller
 * resolved from an RPA (Linux ev_bdaddr_type); a type 1 RPA (top bits 01,
 * Linux hci_bdaddr_is_rpa) is resolved here with the keyboard's IRK, as
 * hci_get_irk -> smp_irk_matches does on LE Connection Complete. */
struct peer_address {
    const uint8_t *air; /* on-air address: the peer RPA for types 2/3 */
    uint8_t identity[6], identityType;
    enum btusb_flex_address_kind kind;
    const char *unresolved; /* why an RPA was not resolved */
};
const char *btusb_flex_address_kind_name(enum btusb_flex_address_kind k) {
    switch (k) {
    case BTUSB_FLEX_ADDRESS_NONE: return "none";
    case BTUSB_FLEX_ADDRESS_PUBLIC: return "public";
    case BTUSB_FLEX_ADDRESS_STATIC: return "static random";
    case BTUSB_FLEX_ADDRESS_RPA_CONTROLLER: return "resolvable private, resolved by the controller";
    case BTUSB_FLEX_ADDRESS_RPA_BRIDGE: return "resolvable private, resolved by the bridge with the IRK";
    }
    return "unknown";
}
static void peer_address(const struct btusb_flex *f, const uint8_t *b, int enhanced, struct peer_address *a) {
    static const uint8_t zero[6];
    unsigned type = b[7];
    const uint8_t *address = b + 8;
    memset(a, 0, sizeof(*a));
    a->air = address;
    memcpy(a->identity, address, 6);
    a->identityType = (uint8_t)(type & 1);
    if (type >= 2) {
        int rpa = enhanced && memcmp(b + 20, zero, 6);
        if (rpa)
            a->air = b + 20;
        a->kind = rpa ? BTUSB_FLEX_ADDRESS_RPA_CONTROLLER : (type & 1) ? BTUSB_FLEX_ADDRESS_STATIC : BTUSB_FLEX_ADDRESS_PUBLIC;
        return;
    }
    if (type == 0) {
        a->kind = BTUSB_FLEX_ADDRESS_PUBLIC;
        return;
    }
    switch (address[5] & 0xc0) {
    case 0xc0:
        a->kind = BTUSB_FLEX_ADDRESS_STATIC;
        return;
    case 0x40:
        if (!f->irkValid)
            a->unresolved = "resolvable private, no IRK held";
        else if (!btusb_smp_rpa_matches(f->irk, address))
            a->unresolved = "resolvable private, not resolved by the IRK";
        else {
            memcpy(a->identity, f->irkAddress, 6);
            a->identityType = f->irkType;
            a->kind = BTUSB_FLEX_ADDRESS_RPA_BRIDGE;
        }
        return;
    default:
        a->unresolved = "non-resolvable private";
        return;
    }
}
static void log_address(struct btusb_flex *f, const struct peer_address *a) {
    char air[18], identity[18];
    btusb_address_text(a->air, air);
    btusb_address_text(a->identity, identity);
    const char *bond = f->record.valid ? (f->record.stale ? "; bond stale" : "; bond kept") : "";
    if (a->kind == BTUSB_FLEX_ADDRESS_RPA_CONTROLLER || a->kind == BTUSB_FLEX_ADDRESS_RPA_BRIDGE)
        flog(f, "flex keyboard address %s kind=%s identity %s (%s)%s", air, btusb_flex_address_kind_name(a->kind),
             identity, a->identityType ? "random" : "public", bond);
    else
        flog(f, "flex keyboard address %s kind=%s (identity)%s", air, btusb_flex_address_kind_name(a->kind), bond);
}
/* A connect that could only reach the keyboard (by its identity, or an accept
 * list holding only the keyboard) came up with an address that is not the
 * keyboard's identity. Linux treats an address no IRK resolves as another
 * device: the link is not the keyboard's and the bond is kept. During the
 * attach bond check the attempt counts and no encrypted keyboard link
 * follows, so the check marks the bond stale at its window end. */
static void unmatched_address(struct btusb_flex *f, const struct peer_address *a) {
    char air[18], bond[18];
    btusb_address_text(a->air, air);
    btusb_address_text(f->record.valid ? f->record.address : f->target, bond);
    flog(f, "flex keyboard address changed: %s (%s), identity %s; bond kept, link not the keyboard's%s", air,
         a->unresolved ? a->unresolved : btusb_flex_address_kind_name(a->kind), bond,
         f->checkUntil ? "; the bond check marks the bond stale unless an encrypted link follows" : "");
}
static void connection_complete(struct btusb_flex *f, const uint8_t *b, unsigned n, int enhanced) {
    if (n < (enhanced ? 26u : 14u) || b[6] != 0)
        return; /* central role only */
    int keyboard = f->pending && f->pendingKeyboard, only = f->pending && f->pendingKeyboardOnly;
    uint8_t hostOwn = f->pendingHostOwn, sentOwn = f->pendingSentOwn;
    f->pending = f->pendingKeyboard = f->pendingKeyboardOnly = 0;
    if (b[3] != 0) {
        if (keyboard)
            flog(f, "flex keyboard connection failed status=0x%02x", b[3]);
        return;
    }
    struct peer_address a;
    peer_address(f, b, enhanced, &a);
    if (!is_keyboard(f, a.identityType, a.identity)) {
        if (only)
            unmatched_address(f, &a);
        return;
    }
    if (!keyboard) {
        /* Not created by a command we saw (or not recognised then). */
        hostOwn = sentOwn = 0xff;
    }
    stale_candidate_clear(f, "keyboard link replaced");
    link_generation_next(f);
    f->connected = 1;
    f->handle = le16(b + 4) & 0xfff;
    memcpy(f->peer, b + 8, 6);
    f->peerType = b[7] & 1;
    f->hostOwn = hostOwn;
    f->sentOwn = sentOwn;
    static const uint8_t zero[6];
    f->linkEncrypted = 0;
    if (f->checkUntil)
        ++f->checkLinks;
    f->localRpaValid = enhanced && memcmp(b + 14, zero, 6);
    if (f->localRpaValid)
        memcpy(f->localRpa, b + 14, 6);
    f->reconnectEncrypting = 0;
    f->notifications = f->notificationsLogged = 0;
    f->notificationsAt = now(f);
    f->lastNotificationAt = f->maxGap = 0;
    memset(f->gapsOver, 0, sizeof(f->gapsOver));
    input_readout_reset(f);
    gatt_select(f, a.identityType, a.identity);
    btusb_flex_gatt_link(f->gatt, (uint16_t)f->handle);
    gatt_map_log(f, btusb_flex_gatt_count(f->gatt) ? "cached-known" : "discovery-unobserved");
    /* Linux (omarchy surface-pro-11-flex-pair: btmgmt pair) pairs as soon
     * as the link is up; bluetoothd does not, and the keyboard gives up and
     * powers off after about 6 s. Prompt bluetoothd once the connection
     * event has reached it. */
    f->securityAt = f->step == S_ARMED ? now(f) + BTUSB_FLEX_SECURITY_DELAY_MS : 0;
    f->securitySent = 0;
    if (f->connectWanted) {
        f->connectWanted = 0;
        f->autoConnectInFlight = 0;
        f->autoConnectDeadline = 0;
        f->autoConnectLatencyMs = (unsigned)(now(f) - f->autoConnectRequestedAt);
        ++f->autoConnectSucceeded;
        flog(f, "flex auto-connect raw fallback linked generation=%u after %u ms using %u redirected commands",
             f->autoConnectRequestGeneration, f->autoConnectLatencyMs, f->connectCarried);
    }
    advertising_stop(f);
    flog(f, "flex keyboard connected handle=0x%03x host_own=0x%02x sent_own=0x%02x", f->handle, hostOwn, sentOwn);
    rr_linked(f);
    f->addressKind = a.kind;
    log_address(f, &a);
    unsigned at = enhanced ? 26u : 14u;
    if (n >= at + 6)
        link_parameters(f, b + at, "connected");
}
void btusb_flex_controller_event(struct btusb_flex *f, const uint8_t *b, unsigned n) {
    if (n < 2 || b[1] + 2u != n)
        return;
    if (b[0] == 0x0e && n >= 12 && le16(b + 3) == 0x1009 && b[5] == 0) {
        int changed = !f->publicValid || memcmp(f->publicAddress, b + 6, 6);
        memcpy(f->publicAddress, b + 6, 6);
        f->publicValid = 1;
        if (changed) {
            char text[18];
            btusb_address_text(f->publicAddress, text);
            flog(f, "flex controller public address %s", text);
            if (f->stateDir >= 0) {
                char line[20];
                (void)snprintf(line, sizeof(line), "%s\n", text);
                if (btusb_store_write(f->stateDir, BTUSB_STORE_PUBLIC, line))
                    flog(f, "flex controller address write failed");
            }
            notify(f, BTUSB_FLEX_NOTIFY_ADDRESS);
        }
    } else if (b[0] == 0x3e && n >= 3 && (b[2] == 0x01 || b[2] == 0x0a || b[2] == 0x29)) {
        connection_complete(f, b, n, b[2] != 0x01);
    } else if (b[0] == 0x3e && n >= 4 && (b[2] == 0x02 || b[2] == 0x0b || b[2] == 0x0d)) {
        if (f->rrActive)
            btusb_flex_reports_visit(b[2], b + 3, n - 3u, rr_advertisement, f);
    } else if (b[0] == 0x3e && n >= 12 && b[2] == 0x03 && f->connected && (le16(b + 4) & 0xfff) == f->handle) {
        if (b[3] == 0)
            link_parameters(f, b + 6, "updated");
        else
            flog(f, "flex keyboard link update failed status=0x%02x", b[3]);
    } else if (b[0] == 0x3e && n >= 13 && b[2] == 0x07 && f->connected && (le16(b + 3) & 0xfff) == f->handle) {
        flog(f, "flex keyboard data length tx=%u octets %u us rx=%u octets %u us", le16(b + 5), le16(b + 7), le16(b + 9),
             le16(b + 11));
    } else if (b[0] == 0x3e && n >= 8 && b[2] == 0x0c && f->connected && (le16(b + 4) & 0xfff) == f->handle) {
        flog(f, "flex keyboard PHY update status=0x%02x tx=%u rx=%u", b[3], b[6], b[7]);
    } else if (b[0] == 0x3e && n >= 13 && b[2] == 0x06 && f->connected && (le16(b + 3) & 0xfff) == f->handle) {
        flog(f, "flex keyboard requests link interval %u-%u latency %u timeout %u", le16(b + 5), le16(b + 7),
             le16(b + 9), le16(b + 11));
    } else if (b[0] == 0x05 && n >= 6 && f->connected && (le16(b + 3) & 0xfff) == f->handle && b[2] == 0) {
        unsigned reason = b[5];
        silence_flush(f, now(f));
        held_drop(f, "keyboard disconnected");
        f->connected = 0;
        if (reason == 0x16) {
            ++f->autoConnectReason16;
            if (f->staleCandidateLink && f->staleCandidateLink == f->linkGeneration) {
                f->staleCandidateLink = 0;
                f->record.repairReady = 1;
                if (save_record(f)) {
                    f->record.repairReady = 0;
                    flog(f, "flex stale repair token discarded: persistent write failed");
                } else {
                    flog(f, "flex stale repair token ready after status=0x06 reason=0x16");
                }
            }
        }
        /* Advance after the #791 staleCandidateLink check so a subsequent
         * reconnect on the same handle gets a distinct generation. */
        link_generation_next(f);
        notify(f, BTUSB_FLEX_NOTIFY_LINK_DOWN);
        btusb_flex_gatt_link(f->gatt, 0xffff);
        f->peerRequest = f->peerAccepted = 0;
        f->linkEncrypted = 0;
        f->linkInterval = f->linkLatency = f->linkTimeout = 0;
        f->securityAt = 0;
        f->addressKind = BTUSB_FLEX_ADDRESS_NONE;
        f->charDiscovery = 0;
        for (unsigned i = 0; i < f->reportCount; ++i)
            f->reports[i].held = 0; /* the link and its HID device are gone */
        if (f->reconnectEncrypting && (reason == 0x05 || reason == 0x06 || reason == 0x3d))
            mark_stale(f, "disconnect reason", reason, 0);
        f->reconnectEncrypting = 0;
        flog(f, "flex keyboard disconnected reason=0x%02x input notifications=%u", reason, f->notifications);
        if (f->step > S_ARMED)
            end(f, BTUSB_FLEX_RESULT_DISCONNECTED, reason);
    } else if ((b[0] == 0x08 || b[0] == 0x59) && n >= 6 && f->connected && (le16(b + 3) & 0xfff) == f->handle) {
        unsigned status = b[2], enabled = b[5];
        f->linkEncrypted = !status && enabled;
        if (f->linkEncrypted && f->checkUntil) {
            flog(f, "flex bond check: keyboard link encrypted with the stored bond after %llu ms; bond healthy",
                 (unsigned long long)(now(f) - f->checkStarted));
            f->checkUntil = 0;
        }
        if (f->step == S_ENCRYPTING) {
            if (status || !enabled) {
                end(f, BTUSB_FLEX_RESULT_ENCRYPTION, status);
                return;
            }
            f->step = S_DISTRIBUTE;
            f->stepAt = now(f);
            flog(f, "flex keyboard link encrypted with the OOB STK; key distribution passes through");
            if (!f->needIn && !f->needOut)
                end(f, BTUSB_FLEX_RESULT_BONDED, 0);
        } else if (f->reconnectEncrypting) {
            f->reconnectEncrypting = 0;
            if (status)
                mark_stale(f, "encryption status", status, status == 0x06);
            else {
                flog(f, "flex keyboard reconnected with the stored bond");
                if (f->record.valid && f->record.stale) {
                    f->record.stale = 0;
                    f->record.repairReady = 0;
                    (void)save_record(f);
                }
            }
        }
    }
}

/* ACL start fragment carrying a complete L2CAP SMP frame on CID 6. */
/* A complete ATT PDU in one start fragment on the keyboard's link: the PDU
 * and its length, or NULL. */
static const uint8_t *att_pdu(const struct btusb_flex *f, const uint8_t *b, unsigned n, unsigned *length) {
    if (!f->connected || n < 9 || (le16(b) & 0xfff) != f->handle || ((b[1] >> 4) & 3) == 1 ||
        le16(b + 2) + 4u != n || le16(b + 4) + 4u != le16(b + 2) || le16(b + 6) != 4)
        return NULL;
    *length = le16(b + 4);
    return *length ? b + 8 : NULL;
}
/* GATT HID report characteristics a release may empty: Report (0x2A4D),
 * Boot Keyboard Input Report (0x2A22), Boot Mouse Input Report (0x2A33). */
static int hid_report_uuid(unsigned uuid) { return uuid == 0x2a4d || uuid == 0x2a22 || uuid == 0x2a33; }
/* Read By Type Response to a characteristic discovery: declarations of
 * handle(2) properties(1) value handle(2) UUID(2 or 16). Notifying HID
 * report values are input reports. */
static void characteristics(struct btusb_flex *f, const uint8_t *p, unsigned n) {
    static const uint8_t base[12] = {0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00};
    unsigned each = n >= 2 ? p[1] : 0, added = 0;
    if (each != 7 && each != 21)
        return;
    for (unsigned at = 2; at + each <= n; at += each) {
        const uint8_t *d = p + at;
        unsigned uuid = each == 7 ? le16(d + 5) : (!memcmp(d + 5, base, 12) && !le16(d + 19) ? le16(d + 17) : 0);
        if (!hid_report_uuid(uuid) || !(d[2] & 0x10))
            continue;
        struct report_slot *r = slot_for(f, le16(d + 3), 1);
        if (r && !r->hid) {
            r->hid = 1;
            ++added;
        }
    }
    if (added) {
        flog(f, "flex keyboard HID report handles %u (discovered)", hid_handles(f));
        save_reports(f);
    }
}
void btusb_flex_controller_data(struct btusb_flex *f, const uint8_t *b, unsigned n) {
    btusb_flex_gatt_acl(f->gatt, 0, b, n);
    if (btusb_flex_gatt_take_update(f->gatt)) gatt_map_log(f, "observed-change");
    /* Start fragment (PB 10) on the keyboard's handle, L2CAP CID 4 (ATT),
     * opcode 0x1b Handle Value Notification. */
    le_signal(f, b, n, "keyboard");
    if (!f->connected || n < 9 || (le16(b) & 0xfff) != f->handle || ((b[1] >> 4) & 3) != 2 || le16(b + 6) != 4)
        return;
    uint64_t t = now(f);
    if (b[8] == 0x1b || b[8] == 0x1d)
        input_readout(f, b, n, t);
    if (b[8] == 0x1b) {
        ++f->notifications;
        /* Idle time (2 s or more without a notification) is not a gap. */
        if (f->lastNotificationAt && t - f->lastNotificationAt < BTUSB_FLEX_GAP_ACTIVE_MS) {
            static const uint64_t limits[4] = {50, 100, 250, 1000};
            uint64_t gap = t - f->lastNotificationAt;
            if (gap > f->maxGap)
                f->maxGap = gap;
            for (unsigned i = 0; i < 4; ++i)
                if (gap > limits[i])
                    ++f->gapsOver[i];
        }
        f->lastNotificationAt = t;
    }
    unsigned length;
    const uint8_t *p = att_pdu(f, b, n, &length);
    if (!p)
        return;
    if (p[0] == 0x1b && length >= 3 && length - 3 <= BTUSB_FLEX_REPORT_MAX) {
        struct report_slot *r = slot_for(f, le16(p + 1), 1);
        if (r) {
            static const uint8_t zero[BTUSB_FLEX_REPORT_MAX];
            r->length = length - 3;
            r->held = memcmp(p + 3, zero, r->length) != 0;
        }
    } else if (p[0] == 0x09 && f->charDiscovery) {
        f->charDiscovery = 0;
        characteristics(f, p, length);
    } else if (p[0] == 0x01) {
        f->charDiscovery = 0;
        if (length >= 5)
            flog(f, "flex keyboard ATT error request=0x%02x handle=0x%04x code=0x%02x", p[1], le16(p + 2), p[4]);
    }
}
void btusb_flex_host_data(struct btusb_flex *f, const uint8_t *b, unsigned n) {
    btusb_flex_gatt_acl(f->gatt, 1, b, n);
    if (btusb_flex_gatt_take_update(f->gatt)) gatt_map_log(f, "observed-change");
    le_signal(f, b, n, "host");
    unsigned length;
    const uint8_t *p = att_pdu(f, b, n, &length);
    if (!p)
        return;
    /* Read By Type Request: start(2) end(2) type: Characteristic (0x2803). */
    if (p[0] == 0x08)
        f->charDiscovery = length == 7 && le16(p + 5) == 0x2803;
    /* #403: bluetoothd's writes to the keyboard (CCCDs, output and feature
     * reports, control point), reads (Get Report) and confirmations. */
    if ((p[0] == 0x12 || p[0] == 0x52 || p[0] == 0x16) && length >= 3) {
        char value[2 * BTUSB_FLEX_PAYLOAD_LOG + 2];
        unsigned skip = p[0] == 0x16 ? 5u : 3u, have = length > skip ? length - skip : 0;
        hex_bytes(value, sizeof(value), p + skip, have < BTUSB_FLEX_PAYLOAD_LOG ? have : BTUSB_FLEX_PAYLOAD_LOG);
        char name[BTUSB_FLEX_GATT_NAME_SIZE];
        btusb_flex_gatt_name(f->gatt, (uint16_t)le16(p + 1), name, sizeof(name));
        flog(f, "flex host ATT write op=0x%02x handle=0x%04x len=%u %s name=%s", p[0], le16(p + 1), have, value, name);
    } else if (p[0] == 0x18 && length >= 2)
        flog(f, "flex host ATT execute write flags=0x%02x", p[1]);
    else if (p[0] == 0x0a || p[0] == 0x0c || p[0] == 0x0e)
        ++f->hostReads;
    else if (p[0] == 0x1e)
        ++f->hostConfirms;
}
/* One empty value for each held input report, toward bluetoothd (inbound: no
 * credits). Without discovered or stored HID handles, notifications of at
 * least 2 bytes count as reports: Battery Level (0x2A19) is 1 byte. */
static unsigned release_held(struct btusb_flex *f, unsigned *kept) {
    int known = hid_handles(f) != 0;
    unsigned released = 0;
    *kept = 0;
    for (unsigned i = 0; i < f->reportCount; ++i) {
        struct report_slot *r = &f->reports[i];
        if (!r->held)
            continue;
        if (known ? !r->hid : r->length < 2) {
            ++*kept;
            continue;
        }
        uint8_t b[11 + BTUSB_FLEX_REPORT_MAX] = {(uint8_t)(f->handle & 0xff), (uint8_t)(0x20 | (f->handle >> 8))};
        unsigned att = 3 + r->length;
        b[2] = (uint8_t)((att + 4) & 0xff);
        b[3] = (uint8_t)((att + 4) >> 8);
        b[4] = (uint8_t)(att & 0xff);
        b[5] = (uint8_t)(att >> 8);
        b[6] = 4;
        b[8] = 0x1b;
        b[9] = (uint8_t)(r->handle & 0xff);
        b[10] = (uint8_t)(r->handle >> 8);
        if (f->env.host_acl)
            (void)f->env.host_acl(f->env.ctx, b, 11 + r->length);
        r->held = 0;
        ++released;
        flog(f, "flex release: report 0x%04x length %u emptied toward bluetoothd on handle 0x%03x", r->handle,
             r->length, f->handle);
    }
    return released;
}
void btusb_flex_ownership(struct btusb_flex *f, int wired) {
    f->wired = wired;
    if (!wired) {
        auto_connect_cancel(f, "cover detached");
        flog(f, "flex release: cover detached, the keyboard moves to Bluetooth; the Type Cover driver releases "
                "the wired input");
        return;
    }
    if (!f->connected) {
        flog(f, "flex release: cover attached, the keyboard moves to the wire; no Bluetooth link, nothing held");
        return;
    }
    unsigned kept, released = release_held(f, &kept);
    ++f->releases;
    f->releasedReports += released;
    flog(f, "flex release: cover attached, the keyboard moves to the wire; %u held Bluetooth reports released (%s)%s",
         released, hid_handles(f) ? "HID report handles" : "no HID handles known: reports of 2 bytes or more",
         kept ? "; held values on other handles left alone" : "");
}
int btusb_flex_acl_is_smp(const uint8_t *b, unsigned n) {
    return n >= 9 && ((b[1] >> 4) & 3) != 1 && le16(b + 2) + 4u == n && le16(b + 6) == 6;
}
/* Logged fields: only these codes show parameters; confirm, random and
 * every distributed key (LTK, EDIV/Rand, IRK, CSRK) are length-only. */
static void trace_smp(struct btusb_flex *f, const char *dir, unsigned handle, const uint8_t *s, unsigned n) {
    if (!n)
        return;
    if ((s[0] == 0x01 || s[0] == 0x02) && n == 7)
        flog(f, "flex smp %s handle=0x%03x code=0x%02x io=%u oob=%u auth=0x%02x keysize=%u init=0x%02x resp=0x%02x",
             dir, handle, s[0], s[1], s[2], s[3], s[4], s[5], s[6]);
    else if (s[0] == 0x05 && n == 2)
        flog(f, "flex smp %s handle=0x%03x code=0x05 reason=0x%02x", dir, handle, s[1]);
    else if (s[0] == 0x0b && n == 2)
        flog(f, "flex smp %s handle=0x%03x code=0x0b auth=0x%02x", dir, handle, s[1]);
    else
        flog(f, "flex smp %s handle=0x%03x code=0x%02x length=%u", dir, handle, s[0], n);
}
/* Replaces the SMP PDU of a start fragment, fixing both length fields. */
static unsigned replace(uint8_t *b, unsigned cap, const uint8_t *pdu, unsigned n) {
    if (8 + n > cap)
        return 0;
    memcpy(b + 8, pdu, n);
    b[2] = (uint8_t)((n + 4) & 0xff);
    b[3] = (uint8_t)((n + 4) >> 8);
    b[4] = (uint8_t)(n & 0xff);
    b[5] = (uint8_t)(n >> 8);
    return 8 + n;
}
static unsigned failed(uint8_t *b, unsigned cap, unsigned reason) {
    uint8_t pdu[2] = {BTUSB_SMP_PAIRING_FAILED, (uint8_t)reason};
    return replace(b, cap, pdu, sizeof(pdu));
}
/* Synthesises a Pairing Failed toward bluetoothd (inbound: no credits). */
static void host_failed(struct btusb_flex *f, unsigned reason) {
    uint8_t b[10] = {(uint8_t)(f->handle & 0xff), (uint8_t)(0x20 | (f->handle >> 8)), 6, 0, 2, 0, 6, 0};
    (void)failed(b, sizeof(b), reason);
    trace_smp(f, "bridge->host", f->handle, b + 8, 2);
    if (f->env.host_acl)
        (void)f->env.host_acl(f->env.ctx, b, sizeof(b));
}
/* Synthesises the keyboard's Security Request toward bluetoothd (inbound: no
 * credits), so bluetoothd sends the Pairing Request split SMP rewrites. Bonding
 * only: toward bluetoothd the bridge is a Just Works responder. */
static void host_security_request(struct btusb_flex *f) {
    uint8_t b[10] = {(uint8_t)(f->handle & 0xff), (uint8_t)(0x20 | (f->handle >> 8)), 6, 0, 2, 0, 6, 0,
                     BTUSB_SMP_SECURITY_REQUEST, BTUSB_SMP_AUTH_BONDING};
    trace_smp(f, "bridge->host", f->handle, b + 8, 2);
    if (f->env.host_acl)
        (void)f->env.host_acl(f->env.ctx, b, sizeof(b));
}
static void actual_initiator(const struct btusb_flex *f, uint8_t *type, uint8_t a[6]) {
    if (f->sentOwn == 0 || f->sentOwn == 2 || f->sentOwn == 0xff) {
        *type = 0;
        memcpy(a, f->publicAddress, 6);
    } else {
        *type = 1;
        memcpy(a, f->hostRandomValid ? f->hostRandom : f->injected, 6);
    }
}
static unsigned candidates(const struct btusb_flex *f, struct candidate c[5]) {
    unsigned k = 0;
    c[k++] = f->guess;
    c[k].type = 0;
    memcpy(c[k].address, f->publicAddress, 6);
    c[k++].name = "public";
    if (f->injectedValid) {
        c[k].type = 1;
        memcpy(c[k].address, f->injected, 6);
        c[k++].name = "bridge static random";
    }
    if (f->hostRandomValid) {
        c[k].type = 1;
        memcpy(c[k].address, f->hostRandom, 6);
        c[k++].name = "host random";
    }
    if (f->localRpaValid) {
        c[k].type = 1;
        memcpy(c[k].address, f->localRpa, 6);
        c[k++].name = "local RPA";
    }
    return k;
}
/* bluetoothd's own view of its initiator address, from its own command. */
static void initiator_guess(struct btusb_flex *f) {
    struct candidate *g = &f->guess;
    if (f->localRpaValid && (f->hostOwn == 2 || f->hostOwn == 3)) {
        g->type = 1;
        memcpy(g->address, f->localRpa, 6);
        g->name = "local RPA";
    } else if (f->hostOwn == 1 || f->hostOwn == 3) {
        g->type = 1;
        memcpy(g->address, f->hostRandomValid ? f->hostRandom : f->injected, 6);
        g->name = f->hostRandomValid ? "host random" : "bridge static random";
    } else {
        g->type = 0;
        memcpy(g->address, f->publicAddress, 6);
        g->name = "public";
    }
}
static unsigned dist_codes(unsigned dist) {
    unsigned m = 0;
    if (dist & BTUSB_SMP_DIST_ENC)
        m |= 1u << BTUSB_SMP_ENCRYPTION_INFO | 1u << BTUSB_SMP_CENTRAL_IDENT;
    if (dist & BTUSB_SMP_DIST_ID)
        m |= 1u << BTUSB_SMP_IDENTITY_INFO | 1u << BTUSB_SMP_IDENTITY_ADDR;
    if (dist & BTUSB_SMP_DIST_SIGN)
        m |= 1u << BTUSB_SMP_SIGNING_INFO;
    return m;
}
static void distribution(struct btusb_flex *f, int inbound, const uint8_t *s, unsigned n) {
    if (s[0] < BTUSB_SMP_ENCRYPTION_INFO || s[0] > BTUSB_SMP_SIGNING_INFO)
        return;
    if (inbound) {
        f->seenIn |= 1u << s[0];
        if (s[0] == BTUSB_SMP_IDENTITY_INFO && n == 17) {
            memcpy(f->pairIrk, s + 1, 16);
            f->pairIrkValid = 1;
        }
        if (s[0] == BTUSB_SMP_IDENTITY_ADDR && n == 8 && s[1] <= 1) {
            f->identityType = s[1];
            memcpy(f->identity, s + 2, 6);
            f->identityValid = 1;
            char text[18];
            btusb_address_text(f->identity, text);
            flog(f, "flex keyboard identity address %s (%s)", text, s[1] ? "random" : "public");
        }
    } else
        f->seenOut |= 1u << s[0];
    if ((f->seenIn & f->needIn) == f->needIn && (f->seenOut & f->needOut) == f->needOut)
        end(f, BTUSB_FLEX_RESULT_BONDED, 0);
}
static int session_link(const struct btusb_flex *f, const uint8_t *b) {
    return f->step != S_IDLE && f->connected && (le16(b) & 0xfff) == f->handle &&
           (f->peerType == f->targetType && !memcmp(f->peer, f->target, 6));
}
static void step_to(struct btusb_flex *f, enum step s) {
    f->step = s;
    f->stepAt = now(f);
}

/* #410/#633: bluetoothd pairs the recorded keyboard while the bridge is not
 * armed (it re-pairs after the old key failed, or the owner clicked Connect).
 * Sent on as is, the keyboard answers with Secure Connections passkey entry
 * and macOS shows a PIN dialog. With the cover attached, hold the request and
 * ask the HID watcher for the wired exchange; the arm releases it into split
 * SMP, and BTUSB_FLEX_HOLD_MS without one sends it on unchanged. Since #790
 * the watcher writes no 0x56 while the keyboard's link is up, so with the
 * link that carries this request the hold ends at BTUSB_FLEX_HOLD_MS. */
static int hold_request(struct btusb_flex *f, const uint8_t *b, unsigned n, unsigned handle) {
    if (!f->env.peer_acl || !f->wired || !f->connected || handle != f->handle || f->heldLength ||
        n > sizeof(f->held) || !f->record.valid || !is_keyboard(f, f->peerType, f->peer))
        return 0;
    memcpy(f->held, b, n);
    f->heldLength = n;
    f->heldHandle = handle;
    f->heldAt = now(f);
    flog(f, "flex smp bluetoothd Pairing Request held on handle 0x%03x: the keyboard is attached; asking it "
            "for a pairing key over the wire (up to %u ms)", handle, BTUSB_FLEX_HOLD_MS);
    notify(f, BTUSB_FLEX_NOTIFY_PAIR_REQUEST);
    return 1;
}
/* bluetoothd -> keyboard: Request, Confirm and Random are replaced 1:1. */
unsigned btusb_flex_host_acl(struct btusb_flex *f, uint8_t *b, unsigned n, unsigned cap) {
    if (!btusb_flex_acl_is_smp(b, n))
        return n;
    unsigned handle = le16(b) & 0xfff, sn = n - 8;
    uint8_t *s = b + 8;
    trace_smp(f, "host->peer", handle, s, sn);
    if (f->step == S_IDLE && s[0] == BTUSB_SMP_PAIRING_REQUEST && sn == 7 && hold_request(f, b, n, handle))
        return BTUSB_FLEX_ACL_HELD;
    if (!session_link(f, b))
        return n;
    uint8_t ta, ia[6];
    switch (s[0]) {
    case BTUSB_SMP_PAIRING_REQUEST:
        if (f->step != S_ARMED || sn != 7) {
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, s[0]);
            return n;
        }
        memcpy(f->preqB, s, 7);
        /* Same IO capability, key size and distribution; OOB present,
         * Bonding|MITM, no Secure Connections, keypress or CT2. */
        f->preqK[0] = BTUSB_SMP_PAIRING_REQUEST;
        f->preqK[1] = s[1];
        f->preqK[2] = 1;
        f->preqK[3] = (uint8_t)((s[3] & 0x03) | BTUSB_SMP_AUTH_MITM);
        f->preqK[4] = s[4];
        f->preqK[5] = (uint8_t)(s[5] & BTUSB_SMP_DIST_LEGACY);
        f->preqK[6] = (uint8_t)(s[6] & BTUSB_SMP_DIST_LEGACY);
        memcpy(s, f->preqK, 7);
        trace_smp(f, "bridge->peer", handle, s, 7);
        step_to(f, S_RESPONSE);
        return n;
    case BTUSB_SMP_PAIRING_CONFIRM:
        if (f->step != S_MCONFIRM || sn != 17) {
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, s[0]);
            return n;
        }
        memcpy(f->mconfirmB, s + 1, 16);
        arc4random_buf(f->mrandK, 16);
        actual_initiator(f, &ta, ia);
        if (btusb_smp_c1(f->tk, f->mrandK, f->preqK, f->presK, ta, ia, f->peerType, f->peer, s + 1)) {
            end(f, BTUSB_FLEX_RESULT_CRYPTO, 0);
            return n;
        }
        flog(f, "flex smp confirm replaced toward keyboard (initiator %s)", ta ? "random" : "public");
        step_to(f, S_SCONFIRM);
        return n;
    case BTUSB_SMP_PAIRING_RANDOM: {
        if (f->step != S_MRANDOM || sn != 17) {
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, s[0]);
            return n;
        }
        /* Find the initiator address bluetoothd used in its confirm. */
        struct candidate c[5];
        unsigned k = candidates(f, c), match = k;
        uint8_t check[16];
        for (unsigned i = 0; i < k && match == k; ++i)
            if (!btusb_smp_c1(f->tkHost, s + 1, f->preqB, f->presB, c[i].type, c[i].address, f->peerType, f->peer,
                              check) &&
                btusb_smp_equal(check, f->mconfirmB, 16))
                match = i;
        btusb_smp_wipe(check, sizeof(check));
        if (match == k) {
            flog(f, "flex smp bluetoothd confirm matched no candidate initiator address");
            host_failed(f, BTUSB_SMP_ERR_CONFIRM_FAILED);
            unsigned out = failed(b, cap, BTUSB_SMP_ERR_UNSPECIFIED);
            end(f, BTUSB_FLEX_RESULT_HOST_CONFIRM, BTUSB_SMP_ERR_CONFIRM_FAILED);
            return out ? out : n;
        }
        flog(f, "flex smp bluetoothd initiator address matched %s%s", c[match].name,
             match && memcmp(c[match].address, f->guess.address, 6) ? " (not the predicted one)" : "");
        if (match && (c[match].type != f->guess.type || memcmp(c[match].address, f->guess.address, 6))) {
            /* Sconfirm_b was computed with the wrong ia: choose the random
             * that satisfies it under the right one (k is known). */
            uint8_t confirm[16];
            if (btusb_smp_c1(f->tkHost, f->srandB, f->preqB, f->presB, f->guess.type, f->guess.address,
                             f->peerType, f->peer, confirm) ||
                btusb_smp_c1_inverse(f->tkHost, confirm, f->preqB, f->presB, c[match].type, c[match].address,
                                     f->peerType, f->peer, f->srandB)) {
                btusb_smp_wipe(confirm, sizeof(confirm));
                end(f, BTUSB_FLEX_RESULT_CRYPTO, 0);
                return n;
            }
            btusb_smp_wipe(confirm, sizeof(confirm));
        }
        memcpy(s + 1, f->mrandK, 16);
        step_to(f, S_SRANDOM);
        return n;
    }
    case BTUSB_SMP_PAIRING_FAILED:
        end(f, BTUSB_FLEX_RESULT_HOST_FAILED, sn >= 2 ? s[1] : 0);
        return n;
    default:
        if (f->step == S_DISTRIBUTE)
            distribution(f, 0, s, sn);
        return n;
    }
}

/* keyboard -> bluetoothd: Response, Confirm and Random are rewritten. */
unsigned btusb_flex_controller_acl(struct btusb_flex *f, uint8_t *b, unsigned n, unsigned cap) {
    if (!btusb_flex_acl_is_smp(b, n))
        return n;
    unsigned handle = le16(b) & 0xfff, sn = n - 8;
    uint8_t *s = b + 8;
    trace_smp(f, "peer->host", handle, s, sn);
    if (!session_link(f, b))
        return n;
    switch (s[0]) {
    case BTUSB_SMP_PAIRING_RESPONSE: {
        if (f->step != S_RESPONSE || sn != 7) {
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, s[0]);
            return n;
        }
        memcpy(f->presK, s, 7);
        unsigned keySize = s[4] < f->preqB[4] ? s[4] : f->preqB[4], reason = 0;
        enum btusb_flex_result result = BTUSB_FLEX_RESULT_NONE;
        if (s[2] != 1) {
            reason = BTUSB_SMP_ERR_OOB_NOT_AVAILABLE;
            result = BTUSB_FLEX_RESULT_NO_OOB;
        } else if (keySize < 7 || keySize > 16) {
            reason = BTUSB_SMP_ERR_ENC_KEY_SIZE;
            result = BTUSB_FLEX_RESULT_BAD_PDU;
        } else if ((s[5] & ~f->preqK[5]) || (s[6] & ~f->preqK[6])) {
            reason = BTUSB_SMP_ERR_INVALID_PARAMS;
            result = BTUSB_FLEX_RESULT_BAD_PDU;
        }
        if (result != BTUSB_FLEX_RESULT_NONE) {
            unsigned out = failed(b, cap, reason);
            trace_smp(f, "bridge->host", handle, b + 8, 2);
            end(f, result, reason);
            return out ? out : n;
        }
        f->keySize = keySize;
        /* Fake responder: Just Works (NoInputNoOutput) or bridge passkey
         * (DisplayOnly with MITM). Distribution copies the keyboard's. */
        f->presB[0] = BTUSB_SMP_PAIRING_RESPONSE;
        f->presB[1] = f->mode == BTUSB_FLEX_PASSKEY ? BTUSB_SMP_IO_DISPLAY_ONLY : BTUSB_SMP_IO_NO_INPUT_OUTPUT;
        f->presB[2] = 0;
        f->presB[3] = (uint8_t)((s[3] & 0x03) | (f->mode == BTUSB_FLEX_PASSKEY ? BTUSB_SMP_AUTH_MITM : 0));
        f->presB[4] = (uint8_t)keySize;
        f->presB[5] = (uint8_t)(s[5] & BTUSB_SMP_DIST_LEGACY);
        f->presB[6] = (uint8_t)(s[6] & BTUSB_SMP_DIST_LEGACY);
        f->needIn = dist_codes(f->presB[6]);
        f->needOut = dist_codes(f->presB[5]);
        f->seenIn = f->seenOut = 0;
        enum btusb_smp_method method = btusb_smp_legacy_method(f->preqB[1], f->presB[1], f->preqB[2], f->presB[2],
                                                               f->preqB[3], f->presB[3]);
        memset(f->tkHost, 0, sizeof(f->tkHost));
        if (method == BTUSB_SMP_PASSKEY) {
            f->tkHost[0] = (uint8_t)(f->passkey & 0xff);
            f->tkHost[1] = (uint8_t)((f->passkey >> 8) & 0xff);
            f->tkHost[2] = (uint8_t)((f->passkey >> 16) & 0xff);
        } else if (method != BTUSB_SMP_JUST_WORKS) {
            unsigned out = failed(b, cap, BTUSB_SMP_ERR_AUTH_REQUIREMENTS);
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, BTUSB_SMP_ERR_AUTH_REQUIREMENTS);
            return out ? out : n;
        }
        memcpy(s, f->presB, 7);
        initiator_guess(f);
        flog(f, "flex smp response replaced toward bluetoothd: %s, key size %u, predicted initiator %s",
             method == BTUSB_SMP_PASSKEY ? "passkey entry" : "just works", keySize, f->guess.name);
        trace_smp(f, "bridge->host", handle, s, 7);
        step_to(f, S_MCONFIRM);
        return n;
    }
    case BTUSB_SMP_PAIRING_CONFIRM:
        if (f->step != S_SCONFIRM || sn != 17) {
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, s[0]);
            return n;
        }
        memcpy(f->sconfirmK, s + 1, 16);
        arc4random_buf(f->srandB, 16);
        if (btusb_smp_c1(f->tkHost, f->srandB, f->preqB, f->presB, f->guess.type, f->guess.address, f->peerType,
                         f->peer, s + 1)) {
            end(f, BTUSB_FLEX_RESULT_CRYPTO, 0);
            return n;
        }
        step_to(f, S_MRANDOM);
        return n;
    case BTUSB_SMP_PAIRING_RANDOM: {
        if (f->step != S_SRANDOM || sn != 17) {
            end(f, BTUSB_FLEX_RESULT_BAD_PDU, s[0]);
            return n;
        }
        memcpy(f->srandK, s + 1, 16);
        uint8_t ta, ia[6], check[16];
        actual_initiator(f, &ta, ia);
        int bad = btusb_smp_c1(f->tk, f->srandK, f->preqK, f->presK, ta, ia, f->peerType, f->peer, check) ||
                  !btusb_smp_equal(check, f->sconfirmK, 16);
        btusb_smp_wipe(check, sizeof(check));
        if (bad) {
            unsigned out = failed(b, cap, BTUSB_SMP_ERR_CONFIRM_FAILED);
            trace_smp(f, "bridge->host", handle, b + 8, 2);
            end(f, BTUSB_FLEX_RESULT_KEYBOARD_CONFIRM, BTUSB_SMP_ERR_CONFIRM_FAILED);
            return out ? out : n;
        }
        if (btusb_smp_s1(f->tk, f->srandK, f->mrandK, f->stk)) {
            end(f, BTUSB_FLEX_RESULT_CRYPTO, 0);
            return n;
        }
        /* Part H 2.3.4: shorten to the negotiated key size (high octets 0). */
        memset(f->stk + f->keySize, 0, 16 - f->keySize);
        memcpy(s + 1, f->srandB, 16);
        /* The TK and both legs' randoms are no longer needed. */
        btusb_smp_wipe(f->tk, sizeof(f->tk));
        btusb_smp_wipe(f->tkHost, sizeof(f->tkHost));
        btusb_smp_wipe(f->mrandK, sizeof(f->mrandK));
        btusb_smp_wipe(f->srandK, sizeof(f->srandK));
        btusb_smp_wipe(f->srandB, sizeof(f->srandB));
        btusb_smp_wipe(f->mconfirmB, sizeof(f->mconfirmB));
        btusb_smp_wipe(f->sconfirmK, sizeof(f->sconfirmK));
        flog(f, "flex smp keyboard confirm verified; STK ready for the encryption rewrite");
        step_to(f, S_ENCRYPT);
        return n;
    }
    case BTUSB_SMP_PAIRING_FAILED:
        end(f, BTUSB_FLEX_RESULT_KEYBOARD_FAILED, sn >= 2 ? s[1] : 0);
        return n;
    default:
        if (f->step == S_DISTRIBUTE)
            distribution(f, 1, s, sn);
        return n;
    }
}

/* LE Advertising Report (or Extended, if bluetoothd scans that way): an
 * ADV_IND with Flags, Appearance (keyboard) and the HID service UUID, and a
 * scan response carrying the name. Only for the armed keyboard address. */
static void advertise(struct btusb_flex *f) {
    static const uint8_t adv[] = {2, 0x01, 0x05, 3, 0x19, 0xc1, 0x03, 3, 0x03, 0x12, 0x18};
    uint8_t name[2 + sizeof(BTUSB_FLEX_NAME) - 1];
    name[0] = (uint8_t)(sizeof(name) - 1);
    name[1] = 0x09;
    memcpy(name + 2, BTUSB_FLEX_NAME, sizeof(name) - 2);
    for (unsigned k = 0; k < 2; ++k) {
        const uint8_t *data = k ? name : adv;
        unsigned dn = k ? (unsigned)sizeof(name) : (unsigned)sizeof(adv), at = 0;
        uint8_t e[80];
        e[at++] = 0x3e;
        e[at++] = 0;
        if (f->scanExtended) {
            e[at++] = 0x0d;
            e[at++] = 1;
            e[at++] = k ? 0x1b : 0x13; /* legacy ADV_IND / SCAN_RSP to ADV_IND */
            e[at++] = 0;
            e[at++] = f->targetType;
            memcpy(e + at, f->target, 6);
            at += 6;
            e[at++] = 1;    /* primary PHY 1M */
            e[at++] = 0;    /* no secondary */
            e[at++] = 0xff; /* no SID */
            e[at++] = 0x7f; /* TX power unavailable */
            e[at++] = 0xce; /* RSSI -50 dBm */
            e[at++] = 0;
            e[at++] = 0; /* no periodic interval */
            e[at++] = 0;
            memset(e + at, 0, 6);
            at += 6;
            e[at++] = (uint8_t)dn;
            memcpy(e + at, data, dn);
            at += dn;
        } else {
            e[at++] = 0x02;
            e[at++] = 1;
            e[at++] = k ? 0x04 : 0x00;
            e[at++] = f->targetType;
            memcpy(e + at, f->target, 6);
            at += 6;
            e[at++] = (uint8_t)dn;
            memcpy(e + at, data, dn);
            at += dn;
            e[at++] = 0xce;
        }
        e[1] = (uint8_t)(at - 2);
        if (f->env.host_event)
            (void)f->env.host_event(f->env.ctx, e, at);
    }
    f->advReports += 2;
}
void btusb_flex_tick(struct btusb_flex *f, int paused) {
    uint64_t t = now(f);
    rr_tick(f, t);
    if (f->heldLength && !paused && t - f->heldAt >= BTUSB_FLEX_HOLD_MS) {
        flog(f, "flex smp held Pairing Request sent on unchanged after %llu ms: no pairing key over the wire",
             (unsigned long long)(t - f->heldAt));
        held_release(f);
    }
    if (f->checkUntil && t >= f->checkUntil) {
        f->checkUntil = 0;
        if (!f->checkAttempts)
            flog(f, "flex bond check: bluetoothd made no connection attempt to the attached keyboard in %llu s; "
                    "bond kept (not a key failure)", (unsigned long long)((t - f->checkStarted) / 1000));
        else if (f->connected)
            flog(f, "flex bond check: keyboard connected but not yet encrypted after %llu s; bond kept",
                 (unsigned long long)((t - f->checkStarted) / 1000));
        else {
            flog(f, "flex bond check: %u connection attempts and %u links in %llu s, no encrypted link while attached",
                 f->checkAttempts, f->checkLinks, (unsigned long long)((t - f->checkStarted) / 1000));
            mark_stale(f, "no encrypted link while attached, attempts", f->checkAttempts, 0);
        }
    }
    if (f->connected && f->notifications != f->notificationsLogged && t - f->notificationsAt >= BTUSB_FLEX_INPUT_LOG_MS) {
        flog(f, "flex keyboard input notifications=%u handle=0x%03x max_gap_ms=%llu gaps_over_50=%u "
                "gaps_over_100=%u gaps_over_250=%u gaps_over_1000=%u",
             f->notifications, f->handle, (unsigned long long)f->maxGap, f->gapsOver[0], f->gapsOver[1],
             f->gapsOver[2], f->gapsOver[3]);
        f->maxGap = 0;
        memset(f->gapsOver, 0, sizeof(f->gapsOver));
        f->notificationsLogged = f->notifications;
        f->notificationsAt = t;
        input_per_handle(f);
    }
    if (f->silencePending && t - f->silenceAt >= BTUSB_FLEX_SILENCE_BURST_MS)
        silence_flush(f, t);
    if (f->autoConnectInFlight && f->autoConnectDeadline && t >= f->autoConnectDeadline) {
        unsigned generation = f->autoConnectRequestGeneration;
        if (f->env.auto_connect_cancel && !f->env.rawAutoConnect)
            f->env.auto_connect_cancel(f->env.ctx, generation);
        auto_connect_failed(f, f->env.rawAutoConnect ? "raw-HCI fallback window expired" : "helper timeout");
    }
    if (f->step == S_ARMED && t >= f->expiresAt) {
        end(f, BTUSB_FLEX_RESULT_EXPIRED, 0);
        return;
    }
    if (f->step > S_ARMED && t - f->stepAt >= BTUSB_FLEX_SMP_TIMEOUT_MS) {
        end(f, BTUSB_FLEX_RESULT_TIMEOUT, (unsigned)f->step);
        return;
    }
    if (f->step == S_ARMED && f->connected && f->securityAt && !paused && t >= f->securityAt) {
        host_security_request(f);
        f->securityAt = ++f->securitySent < BTUSB_FLEX_SECURITY_TRIES ? t + BTUSB_FLEX_SECURITY_RETRY_MS : 0;
    }
    int want = f->step == S_ARMED && f->scanEnabled && !f->connected && !paused;
    if (!want) {
        if (f->advertising && (f->step != S_ARMED || !f->scanEnabled || f->connected))
            advertising_stop(f);
        return;
    }
    if (!f->advertising) {
        f->advertising = 1;
        f->advAt = t;
        char text[18];
        btusb_address_text(f->target, text);
        flog(f, "flex synthetic advertising start %s for %s", f->scanExtended ? "extended" : "legacy", text);
    }
    if (t >= f->advAt) {
        advertise(f);
        f->advAt = t + BTUSB_FLEX_ADV_INTERVAL_MS;
    }
}
