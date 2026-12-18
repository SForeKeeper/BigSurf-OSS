/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Flex keyboard support without the USB core: SMP crypto vectors, the
 * persistent store, the attach decision, and scripted three-party pairings
 * (bluetoothd oracle <-> bridge <-> keyboard oracle). */
#include "BTUSBFlex.h"
#include "BTUSBFlexGATT.h"
#include "BTUSBFlexAttempt.h"
#include "BTUSBFlexChannel.h"
#include "BTUSBFlexWatch.h"
#include "BTUSBSmp.h"
#include "BTUSBStore.h"
#include "FlexOracle.h"
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(x)                                                                                                       \
    do {                                                                                                               \
        ++checks;                                                                                                      \
        if (!(x)) {                                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                                    \
            exit(1);                                                                                                   \
        }                                                                                                              \
    } while (0)

/* refs/linux net/bluetooth/smp.c test_c1 (:3478) and test_s1 (:3508). */
static void crypto_vectors(void) {
    const uint8_t k[16] = {0};
    const uint8_t r[16] = {0xe0, 0x2e, 0x70, 0xc6, 0x4e, 0x27, 0x88, 0x63,
                           0x0e, 0x6f, 0xad, 0x56, 0x21, 0xd5, 0x83, 0x57};
    const uint8_t preq[7] = {0x01, 0x01, 0x00, 0x00, 0x10, 0x07, 0x07};
    const uint8_t pres[7] = {0x02, 0x03, 0x00, 0x00, 0x08, 0x00, 0x05};
    const uint8_t ra[6] = {0xb6, 0xb5, 0xb4, 0xb3, 0xb2, 0xb1};
    const uint8_t ia[6] = {0xa6, 0xa5, 0xa4, 0xa3, 0xa2, 0xa1};
    const uint8_t c1exp[16] = {0x86, 0x3b, 0xf1, 0xbe, 0xc5, 0x4d, 0xa7, 0xd2,
                               0xea, 0x88, 0x89, 0x87, 0xef, 0x3f, 0x1e, 0x1e};
    uint8_t out[16], back[16];
    CHECK(!btusb_smp_c1(k, r, preq, pres, 1, ia, 0, ra, out));
    CHECK(!memcmp(out, c1exp, 16));
    o_c1(k, r, preq, pres, 1, ia, 0, ra, back);
    CHECK(!memcmp(back, c1exp, 16));
    CHECK(!btusb_smp_c1_inverse(k, c1exp, preq, pres, 1, ia, 0, ra, back));
    CHECK(!memcmp(back, r, 16));
    const uint8_t r1[16] = {0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11};
    const uint8_t r2[16] = {0x00, 0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99};
    const uint8_t s1exp[16] = {0x62, 0xa0, 0x6d, 0x79, 0xae, 0x16, 0x42, 0x5b,
                               0x9b, 0xf4, 0xb0, 0xe8, 0xf0, 0xe1, 0x1f, 0x9a};
    CHECK(!btusb_smp_s1(k, r1, r2, out));
    CHECK(!memcmp(out, s1exp, 16));
    /* Inverse with a non-zero key and random inputs. */
    for (unsigned i = 0; i < 16; ++i) {
        uint8_t key[16], rr[16], conf[16];
        arc4random_buf(key, 16);
        arc4random_buf(rr, 16);
        CHECK(!btusb_smp_c1(key, rr, preq, pres, 0, ia, 1, ra, conf));
        CHECK(!btusb_smp_c1_inverse(key, conf, preq, pres, 0, ia, 1, ra, back));
        CHECK(!memcmp(back, rr, 16));
    }
    /* Association models (Part H Table 2.8, legacy). */
    CHECK(btusb_smp_legacy_method(4, 3, 0, 0, 0x05, 0x01) == BTUSB_SMP_JUST_WORKS);
    CHECK(btusb_smp_legacy_method(4, 0, 0, 0, 0x05, 0x05) == BTUSB_SMP_PASSKEY);
    CHECK(btusb_smp_legacy_method(1, 0, 0, 0, 0x05, 0x05) == BTUSB_SMP_JUST_WORKS);
    CHECK(btusb_smp_legacy_method(2, 2, 0, 0, 0x04, 0) == BTUSB_SMP_PASSKEY);
    CHECK(btusb_smp_legacy_method(4, 0, 0, 0, 0x01, 0x01) == BTUSB_SMP_JUST_WORKS);
    CHECK(btusb_smp_legacy_method(4, 0, 1, 1, 0x05, 0x05) == BTUSB_SMP_OOB);
    CHECK(btusb_smp_legacy_method(5, 0, 0, 0, 0x05, 0x05) == BTUSB_SMP_INVALID);
}

static char tmpRoot[1024];
/* The store rejects a root with a group/world-writable ancestor, as it must
 * for /Library/Application Support. A TMPDIR under /tmp (/private/tmp, mode
 * 1777: tools/build-be201-bluetooth-client.py sets TMPDIR to its --output)
 * has one, so the test root goes to the first base whose whole chain the
 * store accepts: TMPDIR, then HOME. */
static void make_root(void) {
    const char *bases[] = {getenv("TMPDIR"), getenv("HOME")};
    for (unsigned i = 0; i < sizeof(bases) / sizeof(bases[0]); ++i) {
        char real[1024], probe[1200];
        if (!bases[i] || !*bases[i] || !realpath(bases[i], real))
            continue;
        (void)snprintf(tmpRoot, sizeof(tmpRoot), "%s/flexstore.XXXXXX", real);
        if (!mkdtemp(tmpRoot))
            continue;
        CHECK(!chmod(tmpRoot, 0755));
        int dir = btusb_store_open(tmpRoot);
        (void)snprintf(probe, sizeof(probe), "%s/%s", tmpRoot, BTUSB_STATE_SUBDIR);
        if (dir >= 0) {
            close(dir);
            CHECK(!rmdir(probe));
            return;
        }
        (void)rmdir(probe);
        CHECK(!rmdir(tmpRoot));
        fprintf(stderr, "store root: %s has an ancestor the store rejects; trying the next base\n", real);
    }
    fprintf(stderr, "no TMPDIR or HOME whose ancestors the store accepts\n");
    CHECK(0);
}
static void remove_root(void) {
    char cmd[1200];
    (void)snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmpRoot);
    CHECK(system(cmd) == 0);
}
static void file_path(char *out, size_t n, const char *name) {
    (void)snprintf(out, n, "%s/%s/%s", tmpRoot, BTUSB_STATE_SUBDIR, name);
}
static void store(void) {
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    char path[1200];
    (void)snprintf(path, sizeof(path), "%s/%s", tmpRoot, BTUSB_STATE_SUBDIR);
    struct stat st;
    CHECK(!lstat(path, &st) && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700);
    uint8_t a[6], b[6];
    const char *how = NULL;
    CHECK(!btusb_store_random_address(dir, a, &how) && !strcmp(how, "created"));
    CHECK(btusb_static_random_valid(a));
    file_path(path, sizeof(path), BTUSB_STORE_RANDOM);
    CHECK(!lstat(path, &st) && S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0600);
    CHECK(!btusb_store_random_address(dir, b, &how) && !strcmp(how, "reused") && !memcmp(a, b, 6));
    /* Reopened (as on the next start): same address. */
    close(dir);
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    CHECK(!btusb_store_random_address(dir, b, &how) && !strcmp(how, "reused") && !memcmp(a, b, 6));
    /* Invalid content (top bits 00) is replaced. */
    CHECK(!btusb_store_write(dir, BTUSB_STORE_RANDOM, "01:02:03:04:05:06\n"));
    CHECK(!btusb_store_random_address(dir, b, &how) && !strcmp(how, "replaced") && btusb_static_random_valid(b));
    /* A group-readable file is refused and never replaced. */
    CHECK(!chmod(path, 0644));
    char text[64];
    CHECK(btusb_store_read(dir, BTUSB_STORE_RANDOM, text, sizeof(text), NULL) == -1);
    CHECK(btusb_store_write(dir, BTUSB_STORE_RANDOM, "C1:02:03:04:05:06\n") == -1);
    CHECK(!unlink(path));
    /* A symbolic link is refused (O_NOFOLLOW). */
    CHECK(!symlink("/etc/hosts", path));
    CHECK(btusb_store_read(dir, BTUSB_STORE_RANDOM, text, sizeof(text), NULL) == -1);
    CHECK(btusb_store_random_address(dir, b, &how) == -1);
    CHECK(!unlink(path));
    /* Hard links are refused. */
    CHECK(!btusb_store_write(dir, BTUSB_STORE_RANDOM, "C1:02:03:04:05:06\n"));
    char link2[1300];
    (void)snprintf(link2, sizeof(link2), "%s.hard", path);
    CHECK(!link(path, link2));
    CHECK(btusb_store_read(dir, BTUSB_STORE_RANDOM, text, sizeof(text), NULL) == -1);
    CHECK(!unlink(link2));
    /* Keyboard record round trip; only address and state. */
    struct btusb_keyboard_record r = {
        .valid = 1, .address = {1, 2, 3, 4, 5, 0xc6}, .type = 1,
    }, back;
    CHECK(!btusb_store_save_keyboard(dir, &r));
    CHECK(!btusb_store_load_keyboard(dir, &back) && back.valid && !back.stale && back.type == 1 &&
          !memcmp(back.address, r.address, 6));
    CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL));
    CHECK(!strcmp(text, "C6:05:04:03:02:01 random bonded\n"));
    r.stale = 1;
    CHECK(!btusb_store_save_keyboard(dir, &r));
    CHECK(!btusb_store_load_keyboard(dir, &back) && back.stale && !back.repairReady);
    r.repairReady = 1;
    CHECK(!btusb_store_save_keyboard(dir, &r));
    CHECK(!btusb_store_load_keyboard(dir, &back) && back.stale && back.repairReady);
    CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL));
    CHECK(!strcmp(text, "C6:05:04:03:02:01 random stale-repair-ready\n"));
    CHECK(!btusb_store_write(dir, BTUSB_STORE_KEYBOARD, "garbage\n"));
    CHECK(btusb_store_load_keyboard(dir, &back) == -1 && !back.valid);
    close(dir);
    /* A permissive state directory is refused. */
    (void)snprintf(path, sizeof(path), "%s/%s", tmpRoot, BTUSB_STATE_SUBDIR);
    CHECK(!chmod(path, 0755));
    CHECK(btusb_store_open(tmpRoot) == -1);
    CHECK(!chmod(path, 0700));
    /* A group-writable root is refused. */
    CHECK(!chmod(tmpRoot, 0775));
    CHECK(btusb_store_open(tmpRoot) == -1);
    CHECK(!chmod(tmpRoot, 0755));
    /* A symlinked root is refused. */
    char alias[1100];
    (void)snprintf(alias, sizeof(alias), "%s-alias", tmpRoot);
    CHECK(!symlink(tmpRoot, alias));
    CHECK(btusb_store_open(alias) == -1);
    CHECK(!unlink(alias));
    /* Address text. */
    uint8_t parsed[6];
    CHECK(!btusb_address_parse("9C:65:EB:F5:A7:C5", parsed));
    CHECK(parsed[0] == 0xc5 && parsed[5] == 0x9c);
    CHECK(btusb_address_parse("9C:65:EB:F5:A7", parsed) == -1);
    CHECK(btusb_address_parse("9C-65:EB:F5:A7:C5", parsed) == -1);
    remove_root();
}

static void reports(void) {
    uint8_t host[6] = {0xc5, 0xa7, 0xf5, 0xeb, 0x65, 0x9c}, out[BTUSB_FLEX_HOST_REPORT];
    btusb_flex_host_report(out, host);
    const uint8_t want[8] = {0x56, 0xc5, 0xa7, 0xf5, 0xeb, 0x65, 0x9c, 0};
    CHECK(!memcmp(out, want, 8));
    struct btusb_flex_report r;
    const uint8_t with[8] = {0x6e, 1, 2, 3, 4, 5, 0xc6, 0x03};
    CHECK(!btusb_flex_parse_device_report(with, 8, 0x6e, &r) && r.random == 1 && r.pairingExists == 1 &&
          r.address[0] == 1 && r.address[5] == 0xc6);
    CHECK(!btusb_flex_parse_device_report(with + 1, 7, 0x6e, &r) && r.random == 1 && r.pairingExists == 1);
    CHECK(btusb_flex_parse_device_report(with, 8, 0x6f, &r) == -1);
    CHECK(btusb_flex_parse_device_report(with, 6, 0x6e, &r) == -1);
    const uint8_t flags[8] = {0x6e, 1, 2, 3, 4, 5, 0xc6, 0x01};
    CHECK(!btusb_flex_parse_device_report(flags, 8, 0x6e, &r) && r.random == 1 && !r.pairingExists);
    uint8_t tk[16], key[BTUSB_FLEX_KEY_REPORT];
    for (unsigned i = 0; i < 16; ++i)
        tk[i] = (uint8_t)(0xa0 + i);
    btusb_flex_key_report(key, &r, tk);
    CHECK(key[0] == 0x6f && !memcmp(key + 1, r.address, 6) && key[7] == 1 && !memcmp(key + 8, tk, 16));
    const uint8_t cap[2] = {0x70, 0x01}, nocap[2] = {0x70, 0x00};
    CHECK(btusb_flex_capability(cap, 2) == 1 && btusb_flex_capability(nocap, 2) == 0);
    CHECK(btusb_flex_capability(cap + 1, 1) == 1 && btusb_flex_capability(NULL, 0) == -1);
}

static void decisions(void) {
    struct btusb_flex_watch w;
    memset(&w, 0, sizeof(w));
    struct btusb_flex_report k = {{1, 2, 3, 4, 5, 0xc6}, 1, 1};
    struct btusb_flex_status s;
    memset(&s, 0, sizeof(s));
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_NO_ADDRESS);
    s.publicValid = 1;
    /* No record, keyboard says it holds a pairing for this address. */
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_OTHER_OS);
    k.pairingExists = 0;
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_NO_HOST_PAIRING);
    k.pairingExists = 1;
    s.recordValid = 1;
    s.recordType = 1;
    memcpy(s.recordAddress, k.address, 6);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_BONDED);
    CHECK(!btusb_flex_decision_pairs(BTUSB_FLEX_SKIP_BONDED));
    s.recordAddress[0] = 9;
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_OTHER_KEYBOARD);
    s.recordAddress[0] = 1;
    s.recordType = 0;
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_OTHER_KEYBOARD);
    s.recordType = 1;
    s.recordStale = 1; /* Windows re-paired it: reconnect was rejected. */
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_STALE);
    CHECK(strstr(btusb_flex_decision_text(BTUSB_FLEX_PAIR_STALE), "Windows") != NULL);
    s.state = BTUSB_FLEX_PAIRING;
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_BUSY);
    s.state = BTUSB_FLEX_IDLE;
    /* One pairing per attach; the TK is zeroed on release. */
    btusb_flex_watch_begin(&w);
    static const uint8_t zero[16];
    CHECK(w.tkHeld && memcmp(w.tk, zero, 16));
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_ALREADY);
    btusb_flex_watch_release(&w);
    CHECK(!w.tkHeld && !memcmp(w.tk, zero, 16));
    /* Removal before the key is sent wipes the TK. */
    btusb_flex_watch_attached(&w);
    btusb_flex_watch_begin(&w);
    btusb_flex_watch_removed(&w);
    CHECK(!w.tkHeld && !w.present && !memcmp(w.tk, zero, 16));
    /* A new attach allows a new attempt. */
    btusb_flex_watch_attached(&w);
    CHECK(w.attach == 3 && btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_STALE);
    /* #633: a reattach or SIGUSR1 re-arms and cancels the previous arm
     * (2026-11-18: three in 21 s started the 10 min backoff); no attempt. */
    for (unsigned i = 0; i < 2 * BTUSB_FLEX_FAILURE_LIMIT; ++i)
        CHECK(!btusb_flex_watch_result(&w, BTUSB_FLEX_RESULT_CANCELLED, 1000));
    CHECK(w.failures == 0 && w.backoffUntil == 0);
    /* Backoff: three failures, then wait for an attach 10 min later. */
    uint64_t t = 1000;
    for (unsigned i = 0; i < 3; ++i) {
        btusb_flex_watch_attached(&w);
        CHECK(btusb_flex_decision_pairs(btusb_flex_watch_decide(&w, &k, &s, t)));
        btusb_flex_watch_begin(&w);
        btusb_flex_watch_release(&w);
        btusb_flex_watch_result(&w, BTUSB_FLEX_RESULT_EXPIRED, t);
        t += 1000;
    }
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, t) == BTUSB_FLEX_SKIP_BACKOFF);
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, t - 1000 + BTUSB_FLEX_BACKOFF_MS - 1) == BTUSB_FLEX_SKIP_BACKOFF);
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, t - 1000 + BTUSB_FLEX_BACKOFF_MS) == BTUSB_FLEX_PAIR_STALE);
    CHECK(w.failures == 0);
    btusb_flex_watch_result(&w, BTUSB_FLEX_RESULT_EXPIRED, t);
    btusb_flex_watch_result(&w, BTUSB_FLEX_RESULT_BONDED, t);
    CHECK(w.failures == 0);
    /* #410: a held bluetoothd Pairing Request pairs even when bonded, paired
     * this attach or backing off; not while pairing or with automatic off. */
    s.recordStale = 0;
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, t) == BTUSB_FLEX_SKIP_BONDED);
    for (unsigned i = 0; i < BTUSB_FLEX_FAILURE_LIMIT; ++i)
        btusb_flex_watch_result(&w, BTUSB_FLEX_RESULT_EXPIRED, t);
    w.pairedThisAttach = 1;
    btusb_flex_watch_host_request(&w);
    s.state = BTUSB_FLEX_PAIRING;
    CHECK(!btusb_flex_decision_pairs(btusb_flex_watch_decide(&w, &k, &s, t)));
    s.state = BTUSB_FLEX_IDLE;
    (void)btusb_flex_watch_set_automatic(&w, 0);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, t) == BTUSB_FLEX_SKIP_DISABLED);
    (void)btusb_flex_watch_set_automatic(&w, 1);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, t) == BTUSB_FLEX_PAIR_HOST_REQUEST);
    btusb_flex_watch_begin(&w);
    btusb_flex_watch_release(&w);
    CHECK(!w.hostAsked && btusb_flex_watch_decide(&w, &k, &s, t) == BTUSB_FLEX_SKIP_ALREADY);
    btusb_flex_watch_host_request(&w);
    btusb_flex_watch_removed(&w);
    CHECK(!w.hostAsked);
}

/* #642 FlexAutomaticPairing: off holds back every pairing decision, a
 * SIGUSR1 request still pairs once, turning it on decides again in the same
 * attach only when that attach was held back. */
static void automatic_setting(void) {
    struct btusb_flex_watch w;
    memset(&w, 0, sizeof(w));
    struct btusb_flex_report k = {{1, 2, 3, 4, 5, 0xc6}, 1, 1};
    struct btusb_flex_status s;
    memset(&s, 0, sizeof(s));
    s.publicValid = 1;
    btusb_flex_watch_attached(&w);
    /* Zero-initialised: on, as before the setting existed. */
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_OTHER_OS && !w.heldBack);
    CHECK(btusb_flex_watch_set_automatic(&w, 0) == 0);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_DISABLED && w.heldBack);
    CHECK(!btusb_flex_decision_pairs(BTUSB_FLEX_SKIP_DISABLED));
    k.pairingExists = 0;
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_DISABLED);
    k.pairingExists = 1;
    /* Decisions that do not pair are unchanged and clear the hold. */
    s.recordValid = 1;
    s.recordType = 1;
    memcpy(s.recordAddress, k.address, 6);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_BONDED && !w.heldBack);
    CHECK(btusb_flex_watch_set_automatic(&w, 1) == 0); /* nothing held back: no second exchange */
    CHECK(btusb_flex_watch_set_automatic(&w, 0) == 0);
    s.recordStale = 1;
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_DISABLED);
    /* Turned on while attached after a held-back decision: decide again, which pairs. */
    CHECK(btusb_flex_watch_set_automatic(&w, 1) == 1 && !w.heldBack);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_STALE);
    /* Held back, then detached: turning it on waits for the next attach. */
    CHECK(btusb_flex_watch_set_automatic(&w, 0) == 0);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_DISABLED);
    btusb_flex_watch_removed(&w);
    CHECK(btusb_flex_watch_set_automatic(&w, 1) == 0);
    CHECK(btusb_flex_watch_set_automatic(&w, 0) == 0);
    /* SIGUSR1 while detached: the request survives the attach and pairs once. */
    btusb_flex_watch_request(&w);
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_STALE && !w.heldBack);
    btusb_flex_watch_begin(&w);
    btusb_flex_watch_release(&w);
    CHECK(!w.requested);
    btusb_flex_watch_result(&w, BTUSB_FLEX_RESULT_EXPIRED, 0);
    btusb_flex_watch_attached(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_DISABLED);
    /* SIGUSR1 while attached after that pairing: pairs again in this attach. */
    btusb_flex_watch_begin(&w);
    btusb_flex_watch_release(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_SKIP_ALREADY);
    btusb_flex_watch_request(&w);
    CHECK(btusb_flex_watch_decide(&w, &k, &s, 0) == BTUSB_FLEX_PAIR_STALE);
}

/* ---- three-party transcripts ---- */
struct env {
    uint64_t now;
    char log[65536];
    size_t logLength;
    unsigned events, acls, notifies[8], peers;
    uint8_t event[8][80], acl[4][32], peer[4][64];
    unsigned eventLength[8], aclLength[4], peerLength[4];
    unsigned connectStarts, connectCancels, connectGeneration, connectTimeoutMs, connectType;
    uint8_t connectAddress[6];
    int connectStartResult;
};
static struct env E;
static void env_log(void *c, const char *line) {
    (void)c;
    size_t n = strlen(line);
    if (E.logLength + n + 2 < sizeof(E.log)) {
        memcpy(E.log + E.logLength, line, n);
        E.logLength += n;
        E.log[E.logLength++] = '\n';
        E.log[E.logLength] = 0;
    }
}
static int env_event(void *c, const uint8_t *b, unsigned n) {
    (void)c;
    if (E.events < 8) {
        memcpy(E.event[E.events], b, n);
        E.eventLength[E.events] = n;
    }
    ++E.events;
    return 1;
}
static int env_acl(void *c, const uint8_t *b, unsigned n) {
    (void)c;
    if (E.acls < 4) {
        memcpy(E.acl[E.acls], b, n);
        E.aclLength[E.acls] = n;
    }
    ++E.acls;
    return 1;
}
static uint64_t env_now(void *c) {
    (void)c;
    return E.now;
}
static void env_notify(void *c, unsigned what) {
    (void)c;
    if (what < 8)
        ++E.notifies[what];
}
static int env_peer(void *c, const uint8_t *b, unsigned n) {
    (void)c;
    if (E.peers < 4 && n <= sizeof(E.peer[0])) {
        memcpy(E.peer[E.peers], b, n);
        E.peerLength[E.peers] = n;
    }
    ++E.peers;
    return 1;
}
/* Runs the production decision boundary with a scripted signed-helper process;
 * the test controls only process start/exit, not the state predicates. */
static int env_connect_start(void *c, const uint8_t address[6], unsigned type, unsigned generation,
                             unsigned timeoutMs) {
    (void)c;
    ++E.connectStarts;
    memcpy(E.connectAddress, address, 6);
    E.connectType = type;
    E.connectGeneration = generation;
    E.connectTimeoutMs = timeoutMs;
    return E.connectStartResult;
}
static void env_connect_cancel(void *c, unsigned generation) {
    (void)c;
    ++E.connectCancels;
    E.connectGeneration = generation;
}
static const uint8_t PUBLIC[6] = {0xc5, 0xa7, 0xf5, 0xeb, 0x65, 0x9c};
static const uint8_t KEYBOARD[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0xc6};
static const uint8_t INJECTED[6] = {0x01, 0x02, 0x03, 0x04, 0x05, 0xd0};
static const unsigned HANDLE = 0x040;
static struct btusb_flex *flex_new_route(int dir, int rawFallback) {
    memset(&E, 0, sizeof(E));
    E.now = 1000;
    struct btusb_flex_env env = {
        .log = env_log, .host_event = env_event, .host_acl = env_acl, .now_ms = env_now,
        .notify = env_notify, .peer_acl = env_peer, .auto_connect_start = env_connect_start,
        .auto_connect_cancel = env_connect_cancel, .rawAutoConnect = rawFallback,
    };
    struct btusb_flex *f = btusb_flex_create(&env, dir);
    CHECK(f);
    btusb_flex_set_injected_random(f, INJECTED);
    uint8_t bdaddr[12] = {0x0e, 10, 1, 0x09, 0x10, 0};
    memcpy(bdaddr + 6, PUBLIC, 6);
    btusb_flex_controller_event(f, bdaddr, sizeof(bdaddr));
    CHECK(E.notifies[BTUSB_FLEX_NOTIFY_ADDRESS] == 1);
    return f;
}
static struct btusb_flex *flex_new(int dir) { return flex_new_route(dir, 0); }
static void create_connection(struct btusb_flex *f, unsigned ownType, const uint8_t *peer, uint8_t expectOwn) {
    uint8_t cmd[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
    memcpy(cmd + 9, peer, 6);
    cmd[15] = (uint8_t)ownType;
    btusb_flex_host_command(f, cmd, sizeof(cmd));
    CHECK(cmd[15] == expectOwn);
    uint8_t cc[21] = {0x3e, 19, 0x01, 0, (uint8_t)HANDLE, 0, 0, 1};
    memcpy(cc + 8, peer, 6);
    btusb_flex_controller_event(f, cc, sizeof(cc));
}
static void encryption_change(struct btusb_flex *f, unsigned status) {
    uint8_t ec[6] = {0x08, 4, (uint8_t)status, (uint8_t)HANDLE, 0, status ? 0 : 1};
    btusb_flex_controller_event(f, ec, sizeof(ec));
}
/* Hex forms of a secret in either byte order, spaced or not. */
static int log_has(const uint8_t *v, unsigned n) {
    char a[64], b[64], c[64], d[64];
    for (unsigned i = 0; i < n; ++i) {
        (void)snprintf(a + 2 * i, 3, "%02x", v[i]);
        (void)snprintf(b + 2 * i, 3, "%02x", v[n - 1 - i]);
        (void)snprintf(c + 3 * i, 4, " %02x", v[i]);
        (void)snprintf(d + 3 * i, 4, " %02X", v[n - 1 - i]);
    }
    return strstr(E.log, a) || strstr(E.log, b) || strstr(E.log, c) || strstr(E.log, d) ||
           strcasestr(E.log, a) || strcasestr(E.log, b);
}
struct run {
    unsigned hostOwn;     /* own address type in bluetoothd's create connection */
    unsigned hostIaType;  /* what bluetoothd uses in c1 */
    const uint8_t *hostIa;
    int wrongTk, keyboardSkipsCheck, passkey;
    enum btusb_flex_result expect;
    int armAfterConnect; /* #410: a stale record, attached; bluetoothd's request is held, then the arm */
    int staleConnect;    /* #791: the old key fails, bluetoothd drops; the bridge connects the armed keyboard */
};
/* bluetoothd's background connect: 0x200d through the accept list. */
static void accept_list_connect(struct btusb_flex *f, unsigned ownType, uint8_t cmd[28]) {
    static const uint8_t base[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 1, 0};
    memcpy(cmd, base, 28);
    cmd[15] = (uint8_t)ownType;
    btusb_flex_host_command(f, cmd, 28);
}
static void disconnect_event(struct btusb_flex *f, unsigned reason) {
    uint8_t dc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, (uint8_t)reason};
    btusb_flex_controller_event(f, dc, sizeof(dc));
}
/* Runs one pairing. Every host ACL in yields exactly one ACL toward the
 * controller (packet credits), and no secret reaches the log. */
static void transcript(const struct run *run) {
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    if (run->armAfterConnect || run->staleConnect) {
        struct btusb_keyboard_record r = {
            .valid = 1, .stale = !run->staleConnect, .type = 1,
        };
        memcpy(r.address, KEYBOARD, 6);
        CHECK(!btusb_store_save_keyboard(dir, &r));
    }
    struct btusb_flex *f = flex_new(dir);
    struct o_keyboard k;
    memset(&k, 0, sizeof(k));
    arc4random_buf(k.tk, 16);
    memcpy(k.addr, KEYBOARD, 6);
    memcpy(k.ia, PUBLIC, 6); /* the controller initiates with its public address */
    k.iat = 0;
    arc4random_buf(k.ltk, 16);
    arc4random_buf(k.ediv, 2);
    arc4random_buf(k.rnd, 8);
    arc4random_buf(k.irk, 16);
    k.skipConfirmCheck = run->keyboardSkipsCheck;
    uint8_t bridgeTk[16];
    memcpy(bridgeTk, k.tk, 16);
    if (run->wrongTk)
        bridgeTk[0] ^= 0x5a;
    struct btusb_flex_status st;
    if (run->armAfterConnect) {
        btusb_flex_ownership(f, 1);
        create_connection(f, run->hostOwn, KEYBOARD, 0);
        goto pair;
    }
    if (run->staleConnect) {
        /* Windows re-paired the keyboard: bluetoothd's reconnect with the old
         * key fails and it drops the link (0x16), then the wired exchange. */
        btusb_flex_ownership(f, 1);
        create_connection(f, run->hostOwn, KEYBOARD, 0);
        uint8_t old[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0};
        btusb_flex_host_command(f, old, sizeof(old));
        encryption_change(f, 0x06);
        CHECK(E.notifies[BTUSB_FLEX_NOTIFY_STALE] == 1);
        disconnect_event(f, 0x16);
        CHECK(E.notifies[BTUSB_FLEX_NOTIFY_LINK_DOWN] == 1);
        struct btusb_flex_watch w;
        memset(&w, 0, sizeof(w));
        btusb_flex_watch_attached(&w);
        struct btusb_flex_report rep = {{0}, 1, 1};
        memcpy(rep.address, KEYBOARD, 6);
        btusb_flex_status(f, &st);
        enum btusb_flex_decision d = btusb_flex_watch_decide(&w, &rep, &st, E.now);
        CHECK(d == BTUSB_FLEX_PAIR_STALE && btusb_flex_decision_connects(d));
        btusb_flex_watch_removed(&w);
        E.events = E.acls = 0;
    }
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, bridgeTk, 0, run->passkey ? BTUSB_FLEX_PASSKEY : BTUSB_FLEX_JUST_WORKS));
    btusb_flex_status(f, &st);
    CHECK(st.state == BTUSB_FLEX_ARMED);
    if (run->staleConnect) {
        btusb_flex_auto_connect_ready(f);
        btusb_flex_status(f, &st);
        CHECK(st.autoConnectRequested == 1 && st.autoConnectSucceeded == 0 && st.autoConnectFailed == 0 &&
              st.autoConnectSkipped == 0 && st.autoConnectReason16 == 1 && st.autoConnectInFlight &&
              st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_NONE);
        CHECK(E.connectStarts == 1 && E.connectGeneration == 1 && E.connectTimeoutMs == BTUSB_FLEX_CONNECT_HELPER_TIMEOUT_MS &&
              E.connectType == 1 && !memcmp(E.connectAddress, KEYBOARD, 6));
    }
    /* Synthetic advertising while bluetoothd scans and the keyboard is unconnected. */
    uint8_t scan[5] = {0x0c, 0x20, 2, 1, 0};
    btusb_flex_host_command(f, scan, sizeof(scan));
    btusb_flex_tick(f, 0);
    CHECK(E.events == 2);
    CHECK(E.event[0][0] == 0x3e && E.event[0][2] == 0x02 && E.event[0][4] == 0x00 && E.event[0][5] == 1 &&
          !memcmp(E.event[0] + 6, KEYBOARD, 6));
    CHECK(E.event[1][4] == 0x04 && memmem(E.event[1], E.eventLength[1], BTUSB_FLEX_NAME, strlen(BTUSB_FLEX_NAME)));
    CHECK(E.event[0][1] + 2u == E.eventLength[0] && E.event[1][1] + 2u == E.eventLength[1]);
    E.now += 100;
    btusb_flex_tick(f, 0);
    CHECK(E.events == 2);
    E.now += BTUSB_FLEX_ADV_INTERVAL_MS;
    btusb_flex_tick(f, 1); /* paused: no injection */
    CHECK(E.events == 2);
    btusb_flex_tick(f, 0);
    CHECK(E.events == 4);
    /* The transcript's connection is bluetoothd's System Settings path. The
     * blocker test below proves the bridge did not rewrite a background HCI
     * command to manufacture it. */
    create_connection(f, run->hostOwn, KEYBOARD, 0);
    E.now += 1000;
    btusb_flex_tick(f, 0);
    CHECK(E.events == 4);
    /* The bridge prompted bluetoothd to pair; the oracle host answers below. */
    CHECK(E.acls == 1 && E.acl[0][8] == BTUSB_SMP_SECURITY_REQUEST && E.acl[0][9] == BTUSB_SMP_AUTH_BONDING);
    E.acls = 0;
    CHECK(strstr(E.log, "flex synthetic advertising stop reports=4"));
pair:;
    struct o_host h;
    memset(&h, 0, sizeof(h));
    h.iat = (uint8_t)run->hostIaType;
    memcpy(h.ia, run->hostIa, 6);
    memcpy(h.ra, KEYBOARD, 6);
    h.rat = 1;
    arc4random_buf(h.irk, 16);
    if (run->passkey) {
        btusb_flex_status(f, &st);
        CHECK(st.passkey < 1000000);
        h.tk[0] = (uint8_t)(st.passkey & 0xff);
        h.tk[1] = (uint8_t)(st.passkey >> 8);
        h.tk[2] = (uint8_t)(st.passkey >> 16);
    }
    uint8_t pdu[32], acl[64], reply[32];
    unsigned hostSent = 0, toController = 0;
    unsigned n = o_host_request(&h, pdu);
    for (unsigned round = 0; round < 3 && n && !h.failed; ++round) {
        unsigned len = o_acl(HANDLE, 0, pdu, n, acl);
        ++hostSent;
        unsigned out = btusb_flex_host_acl(f, acl, len, sizeof(acl));
        if (out == BTUSB_FLEX_ACL_HELD) { /* the watcher's arm releases it */
            CHECK(run->armAfterConnect && round == 0 && E.peers == 0);
            CHECK(!btusb_flex_arm(f, KEYBOARD, 1, bridgeTk, 0, BTUSB_FLEX_JUST_WORKS));
            CHECK(E.peers == 1);
            out = E.peerLength[0];
            memcpy(acl, E.peer[0], out);
        }
        CHECK(out >= 10 && acl[2] + 4u == out && acl[4] + 8u == out && (acl[0] | (acl[1] & 0xf) << 8) == HANDLE);
        ++toController;
        unsigned r = o_keyboard_rx(&k, acl + 8, out - 8, reply);
        if (!r)
            break;
        len = o_acl(HANDLE, 2, reply, r, acl);
        out = btusb_flex_controller_acl(f, acl, len, sizeof(acl));
        CHECK(acl[2] + 4u == out && acl[4] + 8u == out);
        if (round == 0 && !k.failed) {
            CHECK(k.preq[2] == 1 && !(k.preq[3] & 0x08) && (k.preq[3] & 0x04));      /* OOB, MITM, no SC */
            CHECK(acl[8] == 0x02 && acl[10] == 0 && acl[9] == (run->passkey ? 0 : 3)); /* fake response */
        }
        n = o_host_rx(&h, acl + 8, out - 8, pdu);
    }
    CHECK(hostSent == toController); /* one PDU replaced by one PDU: credits balance */
    for (unsigned i = 0; i < E.acls && i < 4; ++i) /* bridge-synthesised PDUs toward bluetoothd */
        (void)o_host_rx(&h, E.acl[i] + 8, E.aclLength[i] - 8, reply);
    if (run->expect == BTUSB_FLEX_RESULT_BONDED) {
        CHECK(h.ready && !h.failed);
        /* bluetoothd starts encryption with its STK; the bridge swaps in the keyboard's. */
        uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0};
        memcpy(enc + 15, h.stk, 16);
        btusb_flex_host_command(f, enc, sizeof(enc));
        CHECK(!memcmp(enc + 15, k.stk, 16));
        CHECK(btusb_flex_secrets_clear(f));
        encryption_change(f, 0);
        /* Keyboard keys reach bluetoothd unchanged, then bluetoothd's own. */
        for (unsigned i = 0; (n = o_keyboard_dist(&k, i, pdu)); ++i) {
            unsigned len = o_acl(HANDLE, 2, pdu, n, acl);
            CHECK(btusb_flex_controller_acl(f, acl, len, sizeof(acl)) == len && !memcmp(acl + 8, pdu, n));
        }
        btusb_flex_status(f, &st);
        CHECK(st.state == BTUSB_FLEX_PAIRING);
        for (unsigned i = 0; (n = o_host_dist(&h, i, pdu)); ++i) {
            unsigned len = o_acl(HANDLE, 0, pdu, n, acl);
            CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == len && !memcmp(acl + 8, pdu, n));
        }
        btusb_flex_status(f, &st);
        CHECK(st.state == BTUSB_FLEX_IDLE && st.lastResult == BTUSB_FLEX_RESULT_BONDED);
        CHECK(st.recordValid && !st.recordStale && st.recordType == 1 && !memcmp(st.recordAddress, KEYBOARD, 6));
        char text[64];
        CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL));
        CHECK(!strcmp(text, "C6:55:44:33:22:11 random bonded\n"));
        /* After the bond: SMP and encryption with the real LTK pass untouched. */
        uint8_t again[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0};
        memcpy(again + 3 + 2, k.rnd, 8);
        memcpy(again + 13, k.ediv, 2);
        memcpy(again + 15, k.ltk, 16);
        uint8_t copy[31];
        memcpy(copy, again, sizeof(copy));
        btusb_flex_host_command(f, again, sizeof(again));
        CHECK(!memcmp(copy, again, sizeof(copy)));
        CHECK(log_has(k.ltk, 16) == 0 && log_has(k.irk, 16) == 0 && log_has(h.irk, 16) == 0);
        /* #703: the keyboard's distributed IRK is held (memory only) and
         * resolves an RPA it generates on a later connection. */
        btusb_flex_status(f, &st);
        CHECK(st.irkHeld && strstr(E.log, "flex keyboard IRK held from the pairing (memory only)"));
        uint8_t rpa[6] = {0, 0, 0, 0x11, 0x22, 0x63};
        CHECK(!btusb_smp_ah(k.irk, rpa + 3, rpa) && btusb_smp_rpa_matches(k.irk, rpa));
        rpa[0] ^= 1;
        CHECK(!btusb_smp_rpa_matches(k.irk, rpa));
        CHECK(log_has(k.stk, 16) == 0 && log_has(h.stk, 16) == 0);
        CHECK(log_has(k.rnd, 8) == 0);
    } else {
        btusb_flex_status(f, &st);
        CHECK(st.state == BTUSB_FLEX_IDLE && st.lastResult == run->expect);
        CHECK(h.failed);
        CHECK(!st.recordValid);
        int absent = 0;
        char text[64];
        CHECK(btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), &absent) == -1 && absent);
    }
    CHECK(btusb_flex_secrets_clear(f));
    CHECK(E.notifies[BTUSB_FLEX_NOTIFY_RESULT] == 1);
    CHECK(!log_has(k.tk, 16) && !log_has(bridgeTk, 16));
    CHECK(!log_has(k.mconf, 16) && !log_has(k.srand, 16) && !log_has(k.mrand, 16));
    CHECK(!log_has(h.mrand, 16) && !log_has(h.mconf, 16) && !log_has(h.sconf, 16) && !log_has(h.srand, 16));
    CHECK(strstr(E.log, "flex smp host->peer handle=0x040 code=0x01 io=4 oob=0 auth=0x2d keysize=16"));
    btusb_flex_destroy(f);
    close(dir);
    remove_root();
}
static void transcripts(void) {
    /* bluetoothd connects with its random address and computes c1 with it. */
    struct run r = {1, 1, INJECTED, 0, 0, 0, BTUSB_FLEX_RESULT_BONDED, 0, 0};
    transcript(&r);
    CHECK(strstr(E.log, "flex compat 0x200d own_address_type 0x01->0x00 (keyboard)"));
    CHECK(strstr(E.log, "initiator address matched bridge static random") ||
          strstr(E.log, "initiator address matched"));
    /* Predicted random, but bluetoothd used its public address in c1: the
     * bridge solves for a matching Srand. */
    struct run p = {1, 0, PUBLIC, 0, 0, 0, BTUSB_FLEX_RESULT_BONDED, 0, 0};
    transcript(&p);
    CHECK(strstr(E.log, "matched public (not the predicted one)"));
    /* Public own address already: no rewrite. */
    struct run q = {0, 0, PUBLIC, 0, 0, 0, BTUSB_FLEX_RESULT_BONDED, 0, 0};
    transcript(&q);
    CHECK(!strstr(E.log, "own_address_type 0x00->"));
    /* #410: re-pair after Windows; bluetoothd's request arrives before the
     * arm, is held and released into the same split SMP, and bonds. */
    struct run late = {1, 1, INJECTED, 0, 0, 0, BTUSB_FLEX_RESULT_BONDED, 1, 0};
    transcript(&late);
    CHECK(strstr(E.log, "released into split SMP") && strstr(E.log, "flex pairing bonded keyboard"));
    /* The Windows stale-key path starts the production helper boundary, then
     * the injected helper-owned link proves PIN-free split SMP. */
    struct run zero = {1, 1, INJECTED, 0, 0, 0, BTUSB_FLEX_RESULT_BONDED, 0, 1};
    transcript(&zero);
    CHECK(strstr(E.log, "flex auto-connect requested generation=1 route=CoreBluetooth helper"));
    CHECK(strstr(E.log, "flex pairing bonded keyboard C6:55:44:33:22:11 (random)"));
    /* Passkey fallback: bluetoothd types the bridge's passkey. */
    struct run pk = {1, 1, INJECTED, 0, 0, 1, BTUSB_FLEX_RESULT_BONDED, 0, 0};
    transcript(&pk);
    CHECK(strstr(E.log, "passkey entry"));
    /* Wrong TK: the keyboard refuses the bridge's confirm. */
    struct run w = {1, 1, INJECTED, 1, 0, 0, BTUSB_FLEX_RESULT_KEYBOARD_FAILED, 0, 0};
    transcript(&w);
    /* Wrong TK, keyboard answers anyway: the bridge rejects its confirm and
     * tells bluetoothd. */
    struct run v = {1, 1, INJECTED, 1, 1, 0, BTUSB_FLEX_RESULT_KEYBOARD_CONFIRM, 0, 0};
    transcript(&v);
    CHECK(strstr(E.log, "flex smp bridge->host handle=0x040 code=0x05 reason=0x04"));
    /* bluetoothd's c1 uses an address the bridge cannot know. */
    static const uint8_t UNKNOWN[6] = {9, 9, 9, 9, 9, 0xc9};
    struct run u = {1, 1, UNKNOWN, 0, 0, 0, BTUSB_FLEX_RESULT_HOST_CONFIRM, 0, 0};
    transcript(&u);
    CHECK(E.acls == 1 && E.acl[0][8] == 0x05 && E.acl[0][9] == 0x04);
}

static void stale_event(struct btusb_flex *f, unsigned disconnectReason) {
    btusb_flex_ownership(f, 1);
    create_connection(f, 1, KEYBOARD, 0);
    uint8_t old[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0};
    btusb_flex_host_command(f, old, sizeof(old));
    encryption_change(f, 0x06);
    disconnect_event(f, disconnectReason);
}
static void stale_arm(struct btusb_flex *f, const uint8_t tk[16], unsigned disconnectReason) {
    stale_event(f, disconnectReason);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
}

/* Runs the production automatic-connect predicates with controller outcomes;
 * only the helper process boundary is doubled. */
static void bridge_connection(void) {
    uint8_t tk[16], cmd[28];
    arc4random_buf(tk, 16);
    struct btusb_flex_status st;
    struct btusb_keyboard_record r = {.valid = 1, .type = 1};
    memcpy(r.address, KEYBOARD, 6);

    /* A healthy stored bond is not an automatic-repair request. */
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    struct btusb_flex *f = flex_new(dir);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    btusb_flex_status(f, &st);
    CHECK(st.autoConnectSkipped == 1 && st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_BOND_NOT_STALE);
    accept_list_connect(f, 1, cmd);
    CHECK(cmd[7] == 1 && cmd[15] == 1);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* A live keyboard link wins even if an arm exists. */
    f = flex_new(-1);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_status(f, &st);
    CHECK(st.autoConnectSkipped == 1 && st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_LINK_UP);
    btusb_flex_destroy(f);

    /* Status 0x06 alone is insufficient: bluetoothd must then drop the exact
     * link with reason 0x16 before the wired arm can request a connection. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x13);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_status(f, &st);
    CHECK(E.connectStarts == 0 && st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_NO_REASON_16);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* Reset between 0x06 and 0x16 breaks causality. A later link's reason 0x16
     * cannot complete the candidate created by the pre-Reset link. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    btusb_flex_ownership(f, 1);
    create_connection(f, 1, KEYBOARD, 0);
    uint8_t old[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0};
    btusb_flex_host_command(f, old, sizeof(old));
    encryption_change(f, 0x06);
    uint8_t resetBeforeReason[3] = {0x03, 0x0c, 0};
    btusb_flex_host_command(f, resetBeforeReason, sizeof(resetBeforeReason));
    create_connection(f, 1, KEYBOARD, 0);
    disconnect_event(f, 0x16);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    btusb_flex_status(f, &st);
    CHECK(E.connectStarts == 0 && st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_NO_KEY_FAILURE);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* A complete causal token is persisted before the expected bridge restart;
     * the recreated bridge can consume it once after the wired arm. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_event(f, 0x16);
    btusb_flex_destroy(f);
    f = flex_new(dir);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* The exact 0x06 + 0x16 state selects the helper by default, once per arm.
     * With the fallback off an unrelated accept-list command is unchanged. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_status(f, &st);
    CHECK(E.connectStarts == 1 && st.autoConnectGeneration == 1 && st.autoConnectRequested == 1 &&
          st.autoConnectSucceeded == 0 && st.autoConnectFailed == 0 && st.autoConnectSkipped == 0 &&
          st.autoConnectReason16 == 1 && st.autoConnectInFlight && !st.autoConnectRawFallback);
    accept_list_connect(f, 1, cmd);
    CHECK(cmd[7] == 1 && cmd[15] == 1 && !memcmp(cmd + 9, (uint8_t[6]){0}, 6));
    btusb_flex_auto_connect_complete(f, 1, 0);
    btusb_flex_status(f, &st);
    CHECK(st.autoConnectSucceeded == 1 && !st.autoConnectInFlight);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* Two complete wireless repair events in one daemon lifetime produce two
     * tokens. Each token starts one request, and only the second full 0x06/0x16
     * sequence permits the second request. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_auto_connect_complete(f, 1, BTUSB_FLEX_CONNECT_RESULT_PAIRED);
    btusb_flex_disarm(f, "first repair cycle complete");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1);
    btusb_flex_disarm(f, "second Windows event follows");
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 2);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* The helper/result boundary reserves an explicit user-intent veto for a
     * later reconnect policy. It is a deliberate skip, not a failed request or
     * a reason to back off another independently armed generation. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_auto_connect_complete(f, 1, BTUSB_FLEX_CONNECT_RESULT_USER_DISCONNECT);
    btusb_flex_status(f, &st);
    CHECK(st.autoConnectRequested == 1 && st.autoConnectSkipped == 1 && st.autoConnectFailed == 0 &&
          st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_USER_DISCONNECT && !st.autoConnectInFlight);
    btusb_flex_disarm(f, "test rearm after user intent");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* Helper exit failure starts one backoff window. Neither an arm inside the
     * window nor one after expiry can reuse the consumed stale-event token. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_auto_connect_complete(f, 1, 7);
    btusb_flex_disarm(f, "test rearm during backoff");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    btusb_flex_status(f, &st);
    CHECK(E.connectStarts == 1 && st.autoConnectFailed == 1 && st.autoConnectSkipped == 1 &&
          st.autoConnectLastSkip == BTUSB_FLEX_CONNECT_SKIP_BACKOFF);
    E.now += BTUSB_FLEX_CONNECT_BACKOFF_MS;
    btusb_flex_disarm(f, "test rearm after backoff");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* A helper that never exits is terminated at the production deadline; its
     * late completion cannot mutate the cancelled generation. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    E.now += BTUSB_FLEX_CONNECT_HELPER_TIMEOUT_MS;
    btusb_flex_tick(f, 0);
    btusb_flex_auto_connect_complete(f, 1, 0);
    btusb_flex_status(f, &st);
    CHECK(E.connectCancels == 1 && st.autoConnectFailed == 1 && st.autoConnectSucceeded == 0 &&
          !st.autoConnectInFlight);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* Both bluetoothd's HCI Reset and a controller transport restart cancel the
     * helper without requesting again in the same arm generation. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    uint8_t reset[3] = {0x03, 0x0c, 0};
    btusb_flex_host_command(f, reset, sizeof(reset));
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1 && E.connectCancels == 1);
    btusb_flex_disarm(f, "restart generation");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1);
    btusb_flex_controller_reset(f);
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1 && E.connectCancels == 1);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* Detach cancels the current generation. The consumed stale token does not
     * authorize another request when a later wired arm creates a generation. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new(dir);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    btusb_flex_ownership(f, 0);
    btusb_flex_disarm(f, "detached");
    btusb_flex_ownership(f, 1);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    btusb_flex_auto_connect_ready(f);
    btusb_flex_auto_connect_ready(f);
    CHECK(E.connectStarts == 1 && E.connectCancels == 1);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();

    /* The explicit fallback retains the original accept-list rewrite and the
     * default helper is never started. */
    make_root();
    dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0 && !btusb_store_save_keyboard(dir, &r));
    f = flex_new_route(dir, 1);
    stale_arm(f, tk, 0x16);
    btusb_flex_auto_connect_ready(f);
    accept_list_connect(f, 1, cmd);
    btusb_flex_status(f, &st);
    CHECK(E.connectStarts == 0 && st.autoConnectRawFallback && cmd[7] == 0 && cmd[8] == 1 &&
          !memcmp(cmd + 9, KEYBOARD, 6) && cmd[15] == 0);
    btusb_flex_destroy(f);
    close(dir);
    remove_root();
}

static void expiry_and_untouched(void) {
    struct btusb_flex *f = flex_new(-1);
    uint8_t tk[16];
    arc4random_buf(tk, 16);
    CHECK(btusb_flex_arm(f, KEYBOARD, 2, tk, 0, BTUSB_FLEX_JUST_WORKS) == -1);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    E.now += BTUSB_FLEX_EXPIRY_DEFAULT_S * 1000 - 1;
    btusb_flex_tick(f, 0);
    struct btusb_flex_status s;
    btusb_flex_status(f, &s);
    CHECK(s.state == BTUSB_FLEX_ARMED);
    E.now += 1;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.state == BTUSB_FLEX_IDLE && s.lastResult == BTUSB_FLEX_RESULT_EXPIRED && btusb_flex_secrets_clear(f));
    CHECK(!log_has(tk, 16));
    /* Armed: a different device is untouched everywhere. */
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    static const uint8_t MOUSE[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xcf};
    create_connection(f, 1, MOUSE, 1);
    uint8_t preq[7] = {0x01, 0x04, 0, 0x2d, 16, 7, 7}, acl[64], copy[64];
    unsigned len = o_acl(HANDLE, 0, preq, 7, acl);
    memcpy(copy, acl, len);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == len && !memcmp(acl, copy, len));
    uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0};
    memset(enc + 15, 0x77, 16);
    memcpy(copy, enc, sizeof(enc));
    btusb_flex_host_command(f, enc, sizeof(enc));
    CHECK(!memcmp(enc, copy, sizeof(enc)));
    /* Accept-list connections are rewritten only when the keyboard is listed. */
    uint8_t ext[29] = {0x43, 0x20, 26, 1, 1, 0, 0, 0, 0, 0, 0, 0, 1};
    btusb_flex_host_command(f, ext, sizeof(ext));
    CHECK(ext[4] == 1);
    uint8_t add[10] = {0x11, 0x20, 7, 1};
    memcpy(add + 4, KEYBOARD, 6);
    btusb_flex_host_command(f, add, sizeof(add));
    btusb_flex_host_command(f, ext, sizeof(ext));
    CHECK(ext[4] == 0);
    CHECK(strstr(E.log, "flex compat 0x2043 own_address_type 0x01->0x00 (keyboard on accept list)"));
    uint8_t clearList[3] = {0x10, 0x20, 0};
    btusb_flex_host_command(f, clearList, sizeof(clearList));
    ext[4] = 1;
    btusb_flex_host_command(f, ext, sizeof(ext));
    CHECK(ext[4] == 1);
    /* Malformed lengths are ignored. */
    uint8_t shortCreate[10] = {0x0d, 0x20, 7, 0, 0, 0, 0, 0, 0, 1};
    btusb_flex_host_command(f, shortCreate, sizeof(shortCreate));
    CHECK(shortCreate[9] == 1);
    btusb_flex_disarm(f, "test");
    CHECK(btusb_flex_secrets_clear(f));
    /* Unarmed: SMP to the keyboard passes through unchanged. */
    create_connection(f, 1, KEYBOARD, 1); /* no record, not armed: no rewrite */
    len = o_acl(HANDLE, 0, preq, 7, acl);
    memcpy(copy, acl, len);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == len && !memcmp(acl, copy, len));
    /* Non-SMP channels are ignored. */
    uint8_t att[12] = {(uint8_t)HANDLE, 0, 8, 0, 4, 0, 4, 0, 0x0a, 1, 0, 0};
    memcpy(copy, att, sizeof(att));
    CHECK(btusb_flex_host_acl(f, att, sizeof(att), sizeof(att)) == sizeof(att) && !memcmp(att, copy, sizeof(att)));
    btusb_flex_destroy(f);
}

/* A recorded keyboard: reconnect rewrites to public; rejected encryption
 * marks the bond stale on disk; disconnect mid-pairing fails cleanly. */
static void reconnect_and_stale(void) {
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    struct btusb_keyboard_record r = {.valid = 1, .type = 1};
    memcpy(r.address, KEYBOARD, 6);
    CHECK(!btusb_store_save_keyboard(dir, &r));
    struct btusb_flex *f = flex_new(dir);
    CHECK(strstr(E.log, "flex keyboard record C6:55:44:33:22:11 (random) bonded"));
    create_connection(f, 1, KEYBOARD, 0);
    uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0x06);
    struct btusb_flex_status s;
    btusb_flex_status(f, &s);
    CHECK(s.recordValid && s.recordStale);
    char text[64];
    CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL));
    CHECK(!strcmp(text, "C6:55:44:33:22:11 random stale\n"));
    CHECK(strstr(E.log, "Windows"));
    /* A later successful encryption with the stored bond clears it. */
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_status(f, &s);
    CHECK(!s.recordStale);
    /* Disconnect with MIC failure after a reconnect encryption. */
    btusb_flex_host_command(f, enc, sizeof(enc));
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x3d};
    btusb_flex_controller_event(f, disc, sizeof(disc));
    btusb_flex_status(f, &s);
    CHECK(s.recordStale);
    /* Disconnect mid-pairing. */
    uint8_t tk[16];
    arc4random_buf(tk, 16);
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 30, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    uint8_t preq[7] = {0x01, 0x04, 0, 0x2d, 16, 2, 3}, acl[64];
    unsigned len = o_acl(HANDLE, 0, preq, 7, acl);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == len && acl[10] == 1);
    disc[5] = 0x13;
    btusb_flex_controller_event(f, disc, sizeof(disc));
    btusb_flex_status(f, &s);
    CHECK(s.state == BTUSB_FLEX_IDLE && s.lastResult == BTUSB_FLEX_RESULT_DISCONNECTED && btusb_flex_secrets_clear(f));
    /* SMP step timeout. */
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 30, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    (void)btusb_flex_host_acl(f, acl, len, sizeof(acl));
    E.now += BTUSB_FLEX_SMP_TIMEOUT_MS;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.lastResult == BTUSB_FLEX_RESULT_TIMEOUT && btusb_flex_secrets_clear(f));
    /* Controller reset mid-pairing. */
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 30, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    (void)btusb_flex_host_acl(f, acl, len, sizeof(acl));
    uint8_t reset[3] = {0x03, 0x0c, 0};
    btusb_flex_host_command(f, reset, sizeof(reset));
    btusb_flex_status(f, &s);
    CHECK(s.lastResult == BTUSB_FLEX_RESULT_RESET && btusb_flex_secrets_clear(f));
    /* Keyboard without OOB data. */
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 30, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    (void)btusb_flex_host_acl(f, acl, len, sizeof(acl));
    uint8_t pres[7] = {0x02, 0x00, 0x00, 0x05, 16, 2, 3};
    len = o_acl(HANDLE, 2, pres, 7, acl);
    CHECK(btusb_flex_controller_acl(f, acl, len, sizeof(acl)) == 10 && acl[8] == 0x05 && acl[9] == 0x02);
    btusb_flex_status(f, &s);
    CHECK(s.lastResult == BTUSB_FLEX_RESULT_NO_OOB);
    /* Forget marks the record stale. */
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_forget(f);
    btusb_flex_status(f, &s);
    CHECK(s.recordStale);
    CHECK(!log_has(tk, 16));
    btusb_flex_destroy(f);
    close(dir);
    remove_root();
}
/* Boot with a stored bond, as bluetoothd 25G241 runs it on the Surface:
 * Reset, accept list, an
 * accept-list Create Connection with a public own address, cancelled after
 * 6 s (status 0x02), the slow retry, then the keyboard's connection. Its
 * notifications are counted on its link only; an idle disconnect (0x13) and a
 * mid-session host Reset keep the bond, and the Reset forgets the accept
 * list until bluetoothd adds the keyboard again. */
static void boot_reconnect_input(void) {
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    struct btusb_keyboard_record r = {.valid = 1, .type = 1};
    memcpy(r.address, KEYBOARD, 6);
    CHECK(!btusb_store_save_keyboard(dir, &r));
    struct btusb_flex *f = flex_new(dir);
    uint8_t reset[3] = {0x03, 0x0c, 0};
    btusb_flex_host_command(f, reset, sizeof(reset));
    uint8_t add[10] = {0x11, 0x20, 7, 1};
    memcpy(add + 4, KEYBOARD, 6);
    btusb_flex_host_command(f, add, sizeof(add));
    /* 0x200d e0 01 30 00 01 00 <000000000000> own ... */
    uint8_t create[28] = {0x0d, 0x20, 25, 0xe0, 0x01, 0x30, 0, 1, 0};
    create[15] = 0;
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[15] == 0);
    uint8_t cancelled[21] = {0x3e, 19, 0x01, 0x02};
    btusb_flex_controller_event(f, cancelled, sizeof(cancelled));
    create[15] = 1;
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[15] == 0);
    struct btusb_flex_status s;
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && !s.recordStale);
    uint8_t cc[21] = {0x3e, 19, 0x01, 0, (uint8_t)HANDLE, 0, 0, 1};
    memcpy(cc + 8, KEYBOARD, 6);
    btusb_flex_controller_event(f, cc, sizeof(cc));
    uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && !s.recordStale && s.keyboardNotifications == 0);
    /* Key reports: ATT 0x1b start fragments on the keyboard's handle. */
    uint8_t note[16] = {(uint8_t)HANDLE, 0x20, 12, 0, 8, 0, 4, 0, 0x1b, 0x2a, 0};
    for (unsigned i = 0; i < 3; ++i)
        btusb_flex_controller_data(f, note, sizeof(note));
    uint8_t cont[16];
    memcpy(cont, note, sizeof(cont));
    cont[1] = 0x10; /* continuation */
    btusb_flex_controller_data(f, cont, sizeof(cont));
    memcpy(cont, note, sizeof(cont));
    cont[0] = (uint8_t)(HANDLE + 1); /* another link (the M720) */
    btusb_flex_controller_data(f, cont, sizeof(cont));
    memcpy(cont, note, sizeof(cont));
    cont[8] = 0x13; /* Write Response */
    btusb_flex_controller_data(f, cont, sizeof(cont));
    memcpy(cont, note, sizeof(cont));
    cont[6] = 5; /* LE signalling */
    btusb_flex_controller_data(f, cont, sizeof(cont));
    btusb_flex_controller_data(f, note, 8);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardNotifications == 3);
    E.now += BTUSB_FLEX_INPUT_LOG_MS;
    btusb_flex_tick(f, 0);
    CHECK(strstr(E.log, "input notifications=3 handle=0x040 max_gap_ms=0 gaps_over_50=0 gaps_over_100=0 "
                        "gaps_over_250=0 gaps_over_1000=0") != NULL);
    /* Gaps inside activity (#603): 120 ms and 1500 ms count, 2000 ms is idle. */
    static const uint64_t steps[4] = {0, 120, 1500, BTUSB_FLEX_GAP_ACTIVE_MS};
    for (unsigned i = 0; i < 4; ++i) {
        E.now += steps[i];
        btusb_flex_controller_data(f, note, sizeof(note));
    }
    E.now += BTUSB_FLEX_INPUT_LOG_MS;
    btusb_flex_tick(f, 0);
    CHECK(strstr(E.log, "input notifications=7 handle=0x040 max_gap_ms=1500 gaps_over_50=2 gaps_over_100=2 "
                        "gaps_over_250=1 gaps_over_1000=1") != NULL);
    /* The next line starts from zero. */
    E.now += 10;
    btusb_flex_controller_data(f, note, sizeof(note));
    E.now += 30;
    btusb_flex_controller_data(f, note, sizeof(note));
    E.now += BTUSB_FLEX_INPUT_LOG_MS;
    btusb_flex_tick(f, 0);
    CHECK(strstr(E.log, "input notifications=9 handle=0x040 max_gap_ms=30 gaps_over_50=0") != NULL);
    /* The keyboard ends the link itself: no stale mark, input stops counting. */
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_controller_event(f, disc, sizeof(disc));
    btusb_flex_controller_data(f, note, sizeof(note));
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && !s.recordStale && s.keyboardNotifications == 9);
    /* It reconnects through the accept list; the count starts again. */
    create[15] = 1;
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[15] == 0);
    btusb_flex_controller_event(f, cc, sizeof(cc));
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_controller_data(f, note, sizeof(note));
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.keyboardNotifications == 1);
    /* Host Reset mid-session: the link and the accept list are gone. */
    btusb_flex_host_command(f, reset, sizeof(reset));
    btusb_flex_controller_data(f, note, sizeof(note));
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && !s.recordStale && s.recordValid);
    create[15] = 1;
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[15] == 1);
    btusb_flex_controller_event(f, cancelled, sizeof(cancelled));
    btusb_flex_host_command(f, add, sizeof(add));
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[15] == 0);
    btusb_flex_controller_event(f, cc, sizeof(cc));
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && !s.recordStale && s.keyboardNotifications == 0);
    char text[64];
    CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL));
    CHECK(!strcmp(text, "C6:55:44:33:22:11 random bonded\n"));
    btusb_flex_destroy(f);
    close(dir);
    remove_root();
}
/* #806: bluetoothd restarts with the bonded keyboard linked (step 52,
 * 2026-11-19). Its shutdown disconnects the keyboard (0x13) and resets; the
 * new bluetoothd resets again, adds the keyboard to its accept list and
 * starts its background connect, cancelling and restarting it (0x02) as
 * devices register. The bridge passes every command unchanged; the keyboard
 * links on its first advertisement, and the readout states when the connect
 * was issued and when that advertisement was seen. Without an advertisement
 * the readout ends after its window with none seen. */
static void host_restart_reconnect(void) {
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    struct btusb_keyboard_record r = {.valid = 1, .type = 1};
    memcpy(r.address, KEYBOARD, 6);
    CHECK(!btusb_store_save_keyboard(dir, &r));
    struct btusb_flex *f = flex_new(dir);
    uint8_t reset[3] = {0x03, 0x0c, 0};
    uint8_t add[10] = {0x11, 0x20, 7, 1};
    memcpy(add + 4, KEYBOARD, 6);
    uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    static const uint8_t create0[28] = {0x0d, 0x20, 25, 0xe0, 0x01, 0x30, 0, 1, 0};
    uint8_t create[28];
    uint8_t cancelled[21] = {0x3e, 19, 0x01, 0x02};
    uint8_t cc[21] = {0x3e, 19, 0x01, 0, (uint8_t)HANDLE, 0, 0, 1};
    memcpy(cc + 8, KEYBOARD, 6);
    /* ADV_IND from the keyboard, then one from another device. */
    uint8_t adv[17] = {0x3e, 15, 0x02, 1, 0x00, 1};
    memcpy(adv + 6, KEYBOARD, 6);
    adv[12] = 3; adv[13] = 2; adv[14] = 0x01; adv[15] = 0x06; adv[16] = (uint8_t)-60;
    uint8_t other[17];
    memcpy(other, adv, sizeof(other));
    other[11] = 0x5a;
    /* Boot: Reset with the link down, then the keyboard links. */
    btusb_flex_host_command(f, reset, sizeof(reset));
    CHECK(strstr(E.log, "flex reconnect readout: host Reset; keyboard link down"));
    btusb_flex_host_command(f, add, sizeof(add));
    E.now += 400;
    memcpy(create, create0, 28);
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(strstr(E.log, "connect that can reach the keyboard issued 400 ms after the host Reset (0x200d accept-list)"));
    E.now += 20;
    btusb_flex_controller_event(f, cc, sizeof(cc));
    CHECK(strstr(E.log, "flex reconnect readout: keyboard linked 420 ms after the host Reset; connect issued at 400 ms, "
                        "first advertisement report at none, 0 keyboard reports"));
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    struct btusb_flex_status s;
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected);
    /* bluetoothd shutdown: Disconnect 0x13, Reset 25 ms later. */
    E.logLength = 0; E.log[0] = 0;
    uint8_t disc[6] = {0x06, 0x04, 3, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_host_command(f, disc, sizeof(disc));
    CHECK(disc[5] == 0x13);
    CHECK(strstr(E.log, "flex keyboard disconnect requested by the host reason=0x13"));
    E.now += 25;
    btusb_flex_host_command(f, reset, sizeof(reset));
    CHECK(strstr(E.log, "flex reconnect readout: host Reset; keyboard link up, bluetoothd disconnected it (reason 0x13) "
                        "25 ms before the Reset"));
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && s.recordValid && !s.recordStale);
    /* The new bluetoothd: its own Reset 4 s later keeps the timing. */
    E.now += 4000;
    btusb_flex_host_command(f, reset, sizeof(reset));
    CHECK(strstr(E.log, "host Reset again 4000 ms after the first; times stay from the first"));
    E.now += 1800;
    btusb_flex_host_command(f, add, sizeof(add));
    memcpy(create, create0, 28);
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[7] == 1 && create[15] == 0); /* still bluetoothd's accept-list connect, own public */
    CHECK(strstr(E.log, "issued 5800 ms after the host Reset (0x200d accept-list)"));
    E.now += 100;
    btusb_flex_controller_event(f, cancelled, sizeof(cancelled));
    CHECK(strstr(E.log, "flex keyboard connection failed status=0x02"));
    memcpy(create, create0, 28);
    btusb_flex_host_command(f, create, sizeof(create));
    CHECK(create[7] == 1 && create[15] == 0);
    /* Another device advertises; then the keyboard. */
    E.now += 3000;
    btusb_flex_controller_event(f, other, sizeof(other));
    CHECK(!strstr(E.log, "first advertisement"));
    btusb_flex_controller_event(f, adv, sizeof(adv));
    CHECK(strstr(E.log, "flex reconnect readout: first advertisement from the keyboard 8900 ms after the host Reset "
                        "(legacy, rssi -60; connect issued 3100 ms before)"));
    E.now += 5;
    btusb_flex_controller_event(f, cc, sizeof(cc));
    CHECK(strstr(E.log, "flex reconnect readout: keyboard linked 8905 ms after the host Reset; connect issued at 5800 ms, "
                        "first advertisement report at 8900 ms, 1 keyboard reports"));
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && !s.recordStale);
    CHECK(strstr(E.log, "flex keyboard reconnected with the stored bond"));
    /* Held-and-dropped Disconnect state, generation invalidation, and #791
     * stale-repair correlation across the same linkGeneration. */
    uint64_t gen = 0;
    CHECK(btusb_flex_defer_disconnect(f, disc, sizeof(disc), &gen) && gen != 0);
    CHECK(btusb_flex_disconnect_current(f, gen));
    btusb_flex_host_command(f, disc, sizeof(disc));
    btusb_flex_disconnect_outcome(f, BTUSB_FLEX_DISCONNECT_RESET_DROP, 25, 0);
    E.logLength = 0; E.log[0] = 0;
    btusb_flex_host_command(f, reset, sizeof(reset));
    CHECK(strstr(E.log, "reason-0x13 Disconnect was held and dropped (the link ends at the Reset)"));
    CHECK(!btusb_flex_disconnect_current(f, gen));
    /* Forwarded once prevents re-deferring on the same link generation. */
    btusb_flex_controller_event(f, cc, sizeof(cc));
    CHECK(btusb_flex_defer_disconnect(f, disc, sizeof(disc), &gen));
    btusb_flex_disconnect_forwarded(f, gen);
    CHECK(!btusb_flex_defer_disconnect(f, disc, sizeof(disc), &gen));
    /* #791: 0x06 + 0x16 still authorizes repairReady when linkGeneration advances
     * at the end of Disconnection Complete. */
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0x06);
    uint8_t disc16[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x16};
    E.logLength = 0; E.log[0] = 0;
    btusb_flex_controller_event(f, disc16, sizeof(disc16));
    CHECK(strstr(E.log, "flex stale repair token ready after status=0x06 reason=0x16"));
    CHECK(!btusb_flex_disconnect_current(f, gen));
    struct btusb_keyboard_record saved;
    CHECK(!btusb_store_load_keyboard(dir, &saved) && saved.stale && saved.repairReady);
    saved.stale = saved.repairReady = 0;
    CHECK(!btusb_store_save_keyboard(dir, &saved));
    /* Reload record and verify silent-window readout after reconnect. */
    btusb_flex_controller_event(f, cc, sizeof(cc));
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    /* A restart after which the keyboard stays silent: the window ends once. */
    E.logLength = 0; E.log[0] = 0;
    btusb_flex_host_command(f, reset, sizeof(reset));
    CHECK(strstr(E.log, "keyboard link up, no host disconnect before it"));
    E.now += 5000;
    btusb_flex_host_command(f, add, sizeof(add));
    memcpy(create, create0, 28);
    btusb_flex_host_command(f, create, sizeof(create));
    btusb_flex_controller_event(f, other, sizeof(other));
    E.now += BTUSB_FLEX_RECONNECT_READOUT_MS - 5000 - 1;
    btusb_flex_tick(f, 0);
    CHECK(!strstr(E.log, "no keyboard link"));
    E.now += 1;
    btusb_flex_tick(f, 0);
    CHECK(strstr(E.log, "flex reconnect readout: no keyboard link 120 s after the host Reset; connect issued at 5000 ms, "
                        "first advertisement report at none, 0 keyboard reports, host scan off"));
    E.now += 1000;
    btusb_flex_tick(f, 0);
    const char *first = strstr(E.log, "no keyboard link");
    CHECK(first && !strstr(first + 1, "no keyboard link"));
    btusb_flex_destroy(f);
    close(dir);
    remove_root();
}
/* Extended scanning gets extended advertising reports. */
static void extended_reports(void) {
    struct btusb_flex *f = flex_new(-1);
    uint8_t tk[16] = {1};
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    uint8_t scan[9] = {0x42, 0x20, 6, 1, 0, 0, 0, 0, 0};
    btusb_flex_host_command(f, scan, sizeof(scan));
    btusb_flex_tick(f, 0);
    CHECK(E.events == 2 && E.event[0][2] == 0x0d && E.event[0][4] == 0x13 && E.event[0][5] == 0 &&
          E.event[0][6] == 1 && !memcmp(E.event[0] + 7, KEYBOARD, 6));
    CHECK(E.event[1][4] == 0x1b && E.event[0][1] + 2u == E.eventLength[0]);
    scan[3] = 0;
    btusb_flex_host_command(f, scan, sizeof(scan));
    E.now += 1000;
    btusb_flex_tick(f, 0);
    CHECK(E.events == 2);
    btusb_flex_destroy(f);
}

/* The armed keyboard's link prompts bluetoothd to pair (Linux pairs from the
 * host side at once; bluetoothd does not, and the keyboard powers off). */
static void security_prompt(void) {
    struct btusb_flex *f = flex_new(-1);
    uint8_t tk[16];
    arc4random_buf(tk, 16);
    /* Not armed: a keyboard link gets no prompt. */
    create_connection(f, 1, KEYBOARD, 1);
    E.now += 5000;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == 0);
    uint8_t dc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_controller_event(f, dc, sizeof(dc));
    /* Armed: one prompt after the delay, one retry, then nothing. */
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    E.now += BTUSB_FLEX_SECURITY_DELAY_MS - 1;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == 0);
    E.now += 1;
    btusb_flex_tick(f, 1); /* paused: no injection */
    CHECK(E.acls == 0);
    btusb_flex_tick(f, 0);
    static const uint8_t want[10] = {(uint8_t)HANDLE, 0x20, 6, 0, 2, 0, 6, 0, 0x0b, 0x01};
    CHECK(E.acls == 1 && E.aclLength[0] == 10 && !memcmp(E.acl[0], want, 10));
    E.now += BTUSB_FLEX_SECURITY_RETRY_MS - 1;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == 1);
    E.now += 1;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == 2 && !memcmp(E.acl[1], want, 10));
    E.now += 10 * BTUSB_FLEX_SECURITY_RETRY_MS;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == 2);
    CHECK(strstr(E.log, "flex smp bridge->host handle=0x040 code=0x0b auth=0x01") != NULL);
    /* bluetoothd's Pairing Request before the delay cancels the prompt. */
    btusb_flex_controller_event(f, dc, sizeof(dc));
    btusb_flex_disarm(f, "test");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    uint8_t preq[7] = {0x01, 0x04, 0, 0x2d, 16, 7, 7}, acl[64];
    unsigned len = o_acl(HANDLE, 0, preq, 7, acl);
    (void)btusb_flex_host_acl(f, acl, len, sizeof(acl));
    unsigned before = E.acls;
    E.now += 5000;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == before);
    /* A disconnect before the delay sends nothing. */
    btusb_flex_disarm(f, "test");
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    create_connection(f, 1, KEYBOARD, 0);
    btusb_flex_controller_event(f, dc, sizeof(dc));
    before = E.acls;
    E.now += 5000;
    btusb_flex_tick(f, 0);
    CHECK(E.acls == before);
    btusb_flex_destroy(f);
}
static unsigned rd16(const uint8_t *b) { return b[0] | ((unsigned)b[1] << 8); }
static void put16(uint8_t *b, unsigned v) {
    b[0] = (uint8_t)v;
    b[1] = (uint8_t)(v >> 8);
}
/* min, max, latency, timeout at link: bluetoothd's 10-30 ms, 720 ms. */
static void host_link(uint8_t *link) {
    put16(link, 8);
    put16(link + 2, 24);
    put16(link + 4, 0);
    put16(link + 6, 72);
}
static int flex_link(const uint8_t *link) {
    return rd16(link) == 6 && rd16(link + 2) == 9 && rd16(link + 4) == 4 && rd16(link + 6) == 200;
}
static void accept_list(struct btusb_flex *f, unsigned opcode, const uint8_t *peer) {
    uint8_t cmd[10] = {(uint8_t)opcode, 0x20, 7, 1};
    memcpy(cmd + 4, peer, 6);
    btusb_flex_host_command(f, cmd, sizeof(cmd));
}
static struct btusb_flex *bonded_flex(int *dir) {
    make_root();
    *dir = btusb_store_open(tmpRoot);
    CHECK(*dir >= 0);
    struct btusb_keyboard_record r = {.valid = 1, .type = 1};
    memcpy(r.address, KEYBOARD, 6);
    CHECK(!btusb_store_save_keyboard(*dir, &r));
    return flex_new(*dir);
}
static void bonded_done(struct btusb_flex *f, int dir) {
    btusb_flex_destroy(f);
    close(dir);
    remove_root();
}
/* ---- #703 address privacy and held-input release ---- */
static const uint8_t TEST_IRK[16] = {0x9b, 0x7d, 0x39, 0x0a, 0xa6, 0x10, 0x10, 0x34,
                                     0x05, 0xad, 0xc8, 0x57, 0xa3, 0x34, 0x02, 0xec};
/* ah(TEST_IRK, 708194) = 0dfbaa (refs/linux net/bluetooth/smp.c test_ah). */
static const uint8_t TEST_RPA[6] = {0xaa, 0xfb, 0x0d, 0x94, 0x81, 0x70};
static void resolving_list(struct btusb_flex *f, const uint8_t *identity, const uint8_t *irk) {
    uint8_t cmd[42] = {0x27, 0x20, 39, 1};
    memcpy(cmd + 4, identity, 6);
    memcpy(cmd + 10, irk, 16);
    btusb_flex_host_command(f, cmd, sizeof(cmd));
}
static void legacy_complete(struct btusb_flex *f, unsigned type, const uint8_t *peer) {
    uint8_t cc[21] = {0x3e, 19, 0x01, 0, (uint8_t)HANDLE, 0, 0, (uint8_t)type};
    memcpy(cc + 8, peer, 6);
    btusb_flex_controller_event(f, cc, sizeof(cc));
}
static void enhanced_complete(struct btusb_flex *f, unsigned type, const uint8_t *peer, const uint8_t *peerRpa) {
    uint8_t cc[33] = {0x3e, 31, 0x0a, 0, (uint8_t)HANDLE, 0, 0, (uint8_t)type};
    memcpy(cc + 8, peer, 6);
    memcpy(cc + 20, peerRpa, 6);
    put16(cc + 26, 6);
    put16(cc + 30, 200);
    btusb_flex_controller_event(f, cc, sizeof(cc));
}
static void disconnect(struct btusb_flex *f) {
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_controller_event(f, disc, sizeof(disc));
}
/* #410/#633: bluetoothd re-pairs the attached keyboard after its old key
 * failed (2026-11-18 11:18:36: io=4 auth=0x2d reached the keyboard as sent,
 * it chose passkey entry and macOS asked for a PIN). The bridge holds the
 * request, asks the watcher for an arm and releases it into split SMP;
 * detached, or with no arm within BTUSB_FLEX_HOLD_MS, it goes on unchanged. */
static void held_pairing_request(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    uint8_t preq[7] = {0x01, 0x04, 0x00, 0x2d, 16, 0x0b, 0x0b}, acl[64], copy[64], tk[16];
    arc4random_buf(tk, 16);
    struct btusb_flex_status s;
    /* Detached: on unchanged, nothing held. */
    btusb_flex_ownership(f, 0);
    create_connection(f, 1, KEYBOARD, 0);
    unsigned len = o_acl(HANDLE, 0, preq, 7, acl);
    memcpy(copy, acl, len);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == len && !memcmp(acl, copy, len));
    CHECK(E.notifies[BTUSB_FLEX_NOTIFY_PAIR_REQUEST] == 0 && E.notifies[BTUSB_FLEX_NOTIFY_LINK_DOWN] == 0);
    disconnect(f);
    /* The watcher's deferred exchange (0x6E is not sent while linked) runs on this. */
    CHECK(E.notifies[BTUSB_FLEX_NOTIFY_LINK_DOWN] == 1);
    /* Attached: held and the watcher asked; the arm releases it as the
     * split SMP request (OOB, MITM, no Secure Connections). */
    btusb_flex_ownership(f, 1);
    create_connection(f, 1, KEYBOARD, 0);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == BTUSB_FLEX_ACL_HELD);
    CHECK(E.notifies[BTUSB_FLEX_NOTIFY_PAIR_REQUEST] == 1 && E.peers == 0);
    E.now += 20;
    CHECK(!btusb_flex_arm(f, KEYBOARD, 1, tk, 0, BTUSB_FLEX_JUST_WORKS));
    CHECK(E.peers == 1 && E.peerLength[0] == len && E.peer[0][8] == BTUSB_SMP_PAIRING_REQUEST &&
          E.peer[0][10] == 1 && (E.peer[0][11] & BTUSB_SMP_AUTH_MITM) && !(E.peer[0][11] & 0x08));
    btusb_flex_status(f, &s);
    CHECK(s.state == BTUSB_FLEX_PAIRING && strstr(E.log, "released into split SMP after 20 ms"));
    E.now += BTUSB_FLEX_HOLD_MS;
    btusb_flex_tick(f, 0);
    CHECK(E.peers == 1);
    btusb_flex_disarm(f, "test");
    disconnect(f);
    /* Attached, no arm: on unchanged at the deadline, not before, not paused. */
    create_connection(f, 1, KEYBOARD, 0);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    memcpy(copy, acl, len);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == BTUSB_FLEX_ACL_HELD);
    E.now += BTUSB_FLEX_HOLD_MS - 1;
    btusb_flex_tick(f, 0);
    CHECK(E.peers == 1);
    E.now += 1;
    btusb_flex_tick(f, 1);
    CHECK(E.peers == 1);
    btusb_flex_tick(f, 0);
    CHECK(E.peers == 2 && E.peerLength[1] == len && !memcmp(E.peer[1], copy, len));
    disconnect(f);
    /* A disconnect drops it; nothing goes out later. */
    create_connection(f, 1, KEYBOARD, 0);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == BTUSB_FLEX_ACL_HELD);
    disconnect(f);
    E.now += BTUSB_FLEX_HOLD_MS;
    btusb_flex_tick(f, 0);
    CHECK(E.peers == 2 && strstr(E.log, "held Pairing Request dropped: keyboard disconnected"));
    /* Another peer is not held. */
    static const uint8_t OTHER[6] = {0x99, 0x88, 0x77, 0x66, 0x55, 0xc4};
    create_connection(f, 1, OTHER, 1);
    len = o_acl(HANDLE, 0, preq, 7, acl);
    CHECK(btusb_flex_host_acl(f, acl, len, sizeof(acl)) == len);
    CHECK(btusb_flex_secrets_clear(f));
    bonded_done(f, dir);
}
static void privacy(void) {
    uint8_t hash[3];
    CHECK(!btusb_smp_ah(TEST_IRK, TEST_RPA + 3, hash) && !memcmp(hash, TEST_RPA, 3));
    CHECK(btusb_smp_rpa_matches(TEST_IRK, TEST_RPA));
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    struct btusb_flex_status s;
    /* An RPA before any IRK is known: not the keyboard, nothing logged
     * for a link no keyboard connect created. */
    legacy_complete(f, 1, TEST_RPA);
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && !s.irkHeld && !strstr(E.log, "flex keyboard address"));
    /* bluetoothd hands the keyboard's IRK to the controller's resolving list. */
    resolving_list(f, KEYBOARD, TEST_IRK);
    btusb_flex_status(f, &s);
    CHECK(s.irkHeld && strstr(E.log, "flex keyboard IRK held from LE Add Device To Resolving List (memory only)"));
    CHECK(!log_has(TEST_IRK, 16));
    /* Reconnect with an RPA in a legacy LE Connection Complete: the bridge
     * resolves it; the bond is kept. */
    legacy_complete(f, 1, TEST_RPA);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.addressKind == BTUSB_FLEX_ADDRESS_RPA_BRIDGE && !s.recordStale);
    CHECK(strstr(E.log, "flex keyboard address 70:81:94:0D:FB:AA kind=resolvable private, resolved by the bridge with "
                        "the IRK identity C6:55:44:33:22:11 (random); bond kept"));
    disconnect(f);
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && s.addressKind == BTUSB_FLEX_ADDRESS_NONE);
    /* The controller resolved it (Enhanced Connection Complete, type 3). */
    enhanced_complete(f, 3, KEYBOARD, TEST_RPA);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.addressKind == BTUSB_FLEX_ADDRESS_RPA_CONTROLLER && s.linkInterval == 6);
    CHECK(strstr(E.log, "flex keyboard address 70:81:94:0D:FB:AA kind=resolvable private, resolved by the controller "
                        "identity C6:55:44:33:22:11 (random); bond kept"));
    disconnect(f);
    /* Its static identity on air. */
    create_connection(f, 0, KEYBOARD, 0);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.addressKind == BTUSB_FLEX_ADDRESS_STATIC);
    CHECK(strstr(E.log, "flex keyboard address C6:55:44:33:22:11 kind=static random (identity); bond kept"));
    disconnect(f);
    /* Changed address: bluetoothd connects to the keyboard during the attach
     * bond check and the link comes up with an RPA the IRK does not resolve.
     * Not taken as the keyboard, bond kept; the check marks it stale. */
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    uint8_t cmd[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
    memcpy(cmd + 9, KEYBOARD, 6);
    btusb_flex_host_command(f, cmd, sizeof(cmd));
    uint8_t other[6];
    memcpy(other, TEST_RPA, 6);
    other[0] ^= 0x5a;
    legacy_complete(f, 1, other);
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && !s.recordStale);
    CHECK(strstr(E.log, "flex keyboard address changed: 70:81:94:0D:FB:F0 (resolvable private, not resolved by the "
                        "IRK), identity C6:55:44:33:22:11; bond kept, link not the keyboard's; the bond check marks "
                        "the bond stale unless an encrypted link follows\n"));
    E.now += BTUSB_FLEX_BOND_CHECK_MS;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.recordStale && E.notifies[BTUSB_FLEX_NOTIFY_STALE] == 1);
    /* A non-resolvable private address on an accept list holding only the
     * keyboard, outside a check: logged, bond state unchanged. */
    uint8_t clear[3] = {0x10, 0x20, 0};
    btusb_flex_host_command(f, clear, sizeof(clear));
    accept_list(f, 0x2011, KEYBOARD);
    uint8_t ext[3 + 10 + 16] = {0x43, 0x20, 26, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0x01};
    btusb_flex_host_command(f, ext, sizeof(ext));
    uint8_t nrpa[6] = {1, 2, 3, 4, 5, 0x06};
    legacy_complete(f, 1, nrpa);
    CHECK(strstr(E.log, "flex keyboard address changed: 06:05:04:03:02:01 (non-resolvable private), identity "
                        "C6:55:44:33:22:11; bond kept, link not the keyboard's\n"));
    /* With another device on the accept list the link may be that device's:
     * not logged. */
    accept_list(f, 0x2011, PUBLIC);
    btusb_flex_host_command(f, ext, sizeof(ext));
    size_t before = E.logLength;
    legacy_complete(f, 1, nrpa);
    CHECK(!strstr(E.log + before, "flex keyboard address"));
    bonded_done(f, dir);
}
static void att_value(struct btusb_flex *f, unsigned attr, const uint8_t *v, unsigned n) {
    uint8_t b[80] = {(uint8_t)HANDLE, 0x20};
    put16(b + 2, 7 + n);
    put16(b + 4, 3 + n);
    put16(b + 6, 4);
    b[8] = 0x1b;
    put16(b + 9, attr);
    memcpy(b + 11, v, n);
    btusb_flex_controller_data(f, b, 11 + n);
}
/* bluetoothd's characteristic discovery and the keyboard's reply: a
 * notifying Report (0x0011), Battery Level (0x0015) and a Report that only
 * reads (0x0018: feature or output). */
static void discovery(struct btusb_flex *f) {
    uint8_t req[15] = {(uint8_t)HANDLE, 0x00, 11, 0, 7, 0, 4, 0, 0x08, 0x01, 0x00, 0xff, 0xff, 0x03, 0x28};
    btusb_flex_host_data(f, req, sizeof(req));
    uint8_t rsp[8 + 2 + 21] = {(uint8_t)HANDLE, 0x20, 27, 0, 23, 0, 4, 0, 0x09, 7,
                               0x10, 0x00, 0x12, 0x11, 0x00, 0x4d, 0x2a,
                               0x14, 0x00, 0x12, 0x15, 0x00, 0x19, 0x2a,
                               0x17, 0x00, 0x02, 0x18, 0x00, 0x4d, 0x2a};
    btusb_flex_controller_data(f, rsp, sizeof(rsp));
}
/* #403/#603 silence readout: a notification of n value bytes (byte i = base + i). */
static void notify_value(struct btusb_flex *f, unsigned op, unsigned att, unsigned n, unsigned base) {
    uint8_t b[64] = {(uint8_t)HANDLE, 0x20, (uint8_t)(7 + n), 0, (uint8_t)(3 + n), 0, 4, 0, (uint8_t)op,
                     (uint8_t)att, (uint8_t)(att >> 8)};
    for (unsigned i = 0; i < n; ++i)
        b[11 + i] = (uint8_t)(base + i);
    btusb_flex_controller_data(f, b, 11 + n);
}
static unsigned log_count(const char *needle) {
    unsigned c = 0;
    for (const char *p = E.log; (p = strstr(p, needle)) != NULL; p += strlen(needle))
        ++c;
    return c;
}
static void passive_att(struct btusb_flex *f, int host, const uint8_t *p, unsigned n) {
    uint8_t acl[64] = {(uint8_t)HANDLE,0x20,0,0,0,0,4,0};
    CHECK(n <= sizeof(acl)-8); put16(acl+2,n+4); put16(acl+4,n); memcpy(acl+8,p,n);
    if (host) btusb_flex_host_data(f,acl,n+8); else btusb_flex_controller_data(f,acl,n+8);
}
static void passive_map_evidence(struct btusb_flex *f) {
    const uint8_t requests[][7] = {{0x10,1,0,0xff,0xff,0,0x28},{8,0x10,0,0x1f,0,3,0x28},{8,0x12,0,0x1f,0,3,0x28}};
    const uint8_t service[]={0x11,6,0x10,0,0x1f,0,0x12,0x18};
    const uint8_t characteristic[]={9,7,0x11,0,0x10,0x12,0,0x4d,0x2a};
    const uint8_t done[]={1,8,0x12,0,0x0a};
    passive_att(f,1,requests[0],7); passive_att(f,0,service,sizeof(service));
    passive_att(f,1,requests[1],7); passive_att(f,0,characteristic,sizeof(characteristic));
    passive_att(f,1,requests[2],7); passive_att(f,0,done,sizeof(done));
    const uint8_t find[]={4,0x13,0,0x1f,0}, descriptors[]={5,1,0x13,0,2,0x29,0x14,0,8,0x29};
    const uint8_t read[]={0x0a,0x14,0}, ref[]={0x0b,3,1};
    passive_att(f,1,find,sizeof(find)); passive_att(f,0,descriptors,sizeof(descriptors));
    passive_att(f,1,read,sizeof(read)); passive_att(f,0,ref,sizeof(ref));
}
static void passive_observers(void) {
    int dir; struct btusb_flex *f=bonded_flex(&dir);
    create_connection(f,1,KEYBOARD,0);
    passive_map_evidence(f);
    struct btusb_flex_gatt_entry e;
    CHECK(btusb_flex_gatt_readout(f,0x12,&e) && e.report_known && e.report_id==3 && e.report_type==1 && e.cccd==0x13);
    uint8_t disconnected[]={5,4,0,(uint8_t)HANDLE,0,0x13};
    btusb_flex_controller_event(f,disconnected,sizeof(disconnected));
    create_connection(f,1,KEYBOARD,0);
    CHECK(btusb_flex_gatt_readout(f,0x14,&e) && e.report_known);
    btusb_flex_controller_reset(f); create_connection(f,1,KEYBOARD,0);
    CHECK(btusb_flex_gatt_readout(f,0x12,&e) && e.report_known);
    btusb_flex_forget(f); CHECK(!btusb_flex_gatt_readout(f,0x12,&e));
    passive_map_evidence(f); CHECK(btusb_flex_gatt_readout(f,0x12,&e));
    uint8_t other[6]; memcpy(other,KEYBOARD,6); ++other[0]; uint8_t tk[16]={0};
    CHECK(!btusb_flex_arm(f,other,1,tk,30,BTUSB_FLEX_JUST_WORKS));
    CHECK(!btusb_flex_gatt_readout(f,0x12,&e)); btusb_flex_disarm(f,"test");
    /* Actual acknowledged accept-list evidence, not compatibility's queued
     * counters; duplicate adds do not turn one identity into two devices. */
    const uint8_t clear[]={0x10,0x20,0}, cleared[]={0x0e,4,1,0x10,0x20,0};
    btusb_flex_command_submitted(f,clear,sizeof(clear)); btusb_flex_observe_event(f,cleared,sizeof(cleared));
    uint8_t add[]={0x11,0x20,7,1,0,0,0,0,0,0}, added[]={0x0e,4,1,0x11,0x20,0};
    memcpy(add+4,KEYBOARD,6);
    for(unsigned i=0;i<2;++i) {btusb_flex_command_submitted(f,add,sizeof(add));btusb_flex_observe_event(f,added,sizeof(added));}
    uint8_t create[28]={0x0d,0x20,25}; create[7]=1;
    btusb_flex_command_submitted(f,create,sizeof(create));
    struct btusb_flex_attempt_record r;
    CHECK(btusb_flex_attempt_readout(f,&r) && r.flex_candidate && r.flex_only && r.create_tx==1);
    btusb_flex_command_tx(f,0x200d,1); CHECK(btusb_flex_attempt_readout(f,&r) && r.create_tx==2);
    /* Lost pending-list correlation cannot be repaired by an old reply that
     * happens to share a new opcode; it stays unknown until controller reset. */
    for(unsigned i=0;i<17;++i) btusb_flex_command_submitted(f,add,sizeof(add));
    btusb_flex_command_submitted(f,clear,sizeof(clear)); btusb_flex_observe_event(f,cleared,sizeof(cleared));
    btusb_flex_command_submitted(f,add,sizeof(add)); btusb_flex_observe_event(f,added,sizeof(added));
    btusb_flex_command_submitted(f,create,sizeof(create));
    CHECK(btusb_flex_attempt_readout(f,&r) && !r.flex_candidate && !r.flex_only);
    /* The existing IRK provenance, not the address shape, identifies an RPA. */
    btusb_flex_controller_reset(f); resolving_list(f,KEYBOARD,TEST_IRK);
    memset(create,0,sizeof(create)); create[0]=0x0d;create[1]=0x20;create[2]=25;create[8]=1;memcpy(create+9,TEST_RPA,6);
    btusb_flex_command_submitted(f,create,sizeof(create));
    CHECK(btusb_flex_attempt_readout(f,&r) && r.flex_candidate && r.flex_only);
    btusb_flex_command_tx(f,0x200d,0); CHECK(btusb_flex_attempt_readout(f,&r) && r.terminal && r.create_tx==3);
    bonded_done(f,dir);
}
static void silence_readout(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    uint8_t cc[21] = {0x3e, 19, 0x01, 0, (uint8_t)HANDLE, 0, 0, 1};
    memcpy(cc + 8, KEYBOARD, 6);
    put16(cc + 14, 6);
    put16(cc + 16, 4);
    put16(cc + 18, 200);
    btusb_flex_controller_event(f, cc, sizeof(cc));
    /* Touchpad frames (18 bytes on 0x002a), 800 ms of nothing, then a key
     * (9 bytes on 0x001e) and the touchpad again 2 ms later. */
    E.now = 1000;
    notify_value(f, 0x1b, 0x2a, 18, 0x01);
    E.now = 1008;
    notify_value(f, 0x1b, 0x2a, 18, 0x01);
    E.now = 1808;
    notify_value(f, 0x1b, 0x1e, 9, 0xa0);
    CHECK(!strstr(E.log, "flex keyboard silence")); /* waits for its burst count */
    E.now = 1810;
    notify_value(f, 0x1b, 0x2a, 18, 0x40);
    CHECK(strstr(E.log, "flex keyboard handle 0x002a silent 802 ms; 1 notifications on other handles meanwhile, the "
                        "last on 0x001e 2 ms before it resumed"));
    E.now = 1900;
    notify_value(f, 0x1b, 0x2a, 18, 0x40);
    CHECK(strstr(E.log, "flex keyboard silence 800 ms: before handle=0x002a len=18 0102030405060708090a0b0c0d0e0f1011"
                        "12; after handle=0x001e len=9 a0a1a2a3a4a5a6a7a8; burst_50ms=1 (ended 92 ms before this line)"));
    /* An indication counts as input; 30 s or more is idle, not a silence. */
    E.now = 1910;
    notify_value(f, 0x1d, 0x2c, 1, 0x55);
    E.now += 31000;
    notify_value(f, 0x1b, 0x2a, 18, 0x01);
    CHECK(log_count("flex keyboard silence ") == 1 && log_count("flex keyboard handle 0x") == 1);
    /* Host traffic toward the keyboard: a CCCD write, a read, a confirmation. */
    uint8_t write[13] = {(uint8_t)HANDLE, 0, 9, 0, 5, 0, 4, 0, 0x12, 0x2b, 0, 0x01, 0x00};
    btusb_flex_host_data(f, write, sizeof(write));
    CHECK(strstr(E.log, "flex host ATT write op=0x12 handle=0x002b len=2 0100"));
    uint8_t read[11] = {(uint8_t)HANDLE, 0, 7, 0, 3, 0, 4, 0, 0x0a, 0x2d, 0};
    btusb_flex_host_data(f, read, sizeof(read));
    uint8_t confirm[9] = {(uint8_t)HANDLE, 0, 5, 0, 1, 0, 4, 0, 0x1e};
    btusb_flex_host_data(f, confirm, sizeof(confirm));
    /* A silence whose end is followed by nothing: the tick writes it. The
     * same tick writes the input lines, per handle since the link came up. */
    E.now += 600;
    notify_value(f, 0x1b, 0x2a, 18, 0x01);
    E.now += 49;
    btusb_flex_tick(f, 0);
    CHECK(log_count("flex keyboard silence ") == 1);
    CHECK(strstr(E.log, "flex keyboard input per handle 0x002a=6 0x001e=1 0x002c=1 indications=1 host_reads=1 "
                        "host_confirms=1"));
    E.now += 1;
    btusb_flex_tick(f, 0);
    CHECK(log_count("flex keyboard silence ") == 2 && strstr(E.log, "flex keyboard silence 600 ms: before handle=0x002a") &&
          strstr(E.log, "burst_50ms=0 (ended 50 ms before this line)"));
    /* ATT error, LE events, the keyboard's L2CAP parameter request. */
    uint8_t error[13] = {(uint8_t)HANDLE, 0x20, 9, 0, 5, 0, 4, 0, 0x01, 0x0a, 0x2a, 0, 0x0a};
    btusb_flex_controller_data(f, error, sizeof(error));
    CHECK(strstr(E.log, "flex keyboard ATT error request=0x0a handle=0x002a code=0x0a"));
    uint8_t dle[13] = {0x3e, 11, 0x07, (uint8_t)HANDLE, 0, 251, 0, 0x48, 0x08, 251, 0, 0x48, 0x08};
    btusb_flex_controller_event(f, dle, sizeof(dle));
    CHECK(strstr(E.log, "flex keyboard data length tx=251 octets 2120 us rx=251 octets 2120 us"));
    uint8_t phy[8] = {0x3e, 6, 0x0c, 0, (uint8_t)HANDLE, 0, 2, 2};
    btusb_flex_controller_event(f, phy, sizeof(phy));
    CHECK(strstr(E.log, "flex keyboard PHY update status=0x00 tx=2 rx=2"));
    uint8_t sig[20] = {(uint8_t)HANDLE, 0x20, 16, 0, 12, 0, 5, 0, 0x12, 1, 8, 0, 6, 0, 9, 0, 4, 0, 200, 0};
    btusb_flex_controller_data(f, sig, sizeof(sig));
    CHECK(strstr(E.log, "flex keyboard L2CAP connection parameter update request from keyboard interval 6-9 latency 4 "
                        "timeout 200"));
    /* A pending silence is written when the link ends. */
    E.now += 700;
    notify_value(f, 0x1b, 0x2a, 18, 0x01);
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_controller_event(f, disc, sizeof(disc));
    CHECK(log_count("flex keyboard silence ") == 3);
    bonded_done(f, dir);
}
static void held_release(void) {
    static const uint8_t keyA[8] = {0, 0, 0x04}, none[8] = {0}, battery[1] = {80}, pad[8] = {1, 0, 9, 9};
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    struct btusb_flex_status s;
    /* Not on Bluetooth: nothing to release. */
    btusb_flex_ownership(f, 1);
    CHECK(strstr(E.log, "flex release: cover attached, the keyboard moves to the wire; no Bluetooth link, nothing held"));
    create_connection(f, 0, KEYBOARD, 0);
    discovery(f);
    btusb_flex_status(f, &s);
    CHECK(s.reportHandles == 1 && strstr(E.log, "flex keyboard HID report handles 1 (discovered)"));
    char text[64];
    CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD_REPORTS, text, sizeof(text), NULL));
    CHECK(!strcmp(text, "C6:55:44:33:22:11 0x0011\n"));
    /* A key held over Bluetooth and the battery level. */
    att_value(f, 0x0011, keyA, sizeof(keyA));
    att_value(f, 0x0015, battery, sizeof(battery));
    btusb_flex_status(f, &s);
    CHECK(s.heldReports == 2 && s.keyboardNotifications == 2);
    /* The cover is attached: one empty Report toward bluetoothd. */
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1 && E.aclLength[0] == 19);
    const uint8_t expect[19] = {(uint8_t)HANDLE, 0x20, 15, 0, 11, 0, 4, 0, 0x1b, 0x11, 0x00};
    CHECK(!memcmp(E.acl[0], expect, sizeof(expect)));
    CHECK(strstr(E.log, "flex release: report 0x0011 length 8 emptied toward bluetoothd on handle 0x040"));
    CHECK(strstr(E.log, "1 held Bluetooth reports released (HID report handles); held values on other handles "
                        "left alone"));
    btusb_flex_status(f, &s);
    CHECK(s.releases == 1 && s.releasedReports == 1 && s.heldReports == 1);
    /* Once: a second attach edge sends nothing. */
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1);
    /* The keyboard's own key-up leaves nothing held either. */
    att_value(f, 0x0011, keyA, sizeof(keyA));
    att_value(f, 0x0011, none, sizeof(none));
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1);
    /* Detach: the wired driver releases its own input; nothing injected. */
    btusb_flex_ownership(f, 0);
    CHECK(E.acls == 1 && strstr(E.log, "flex release: cover detached, the keyboard moves to Bluetooth; the Type "
                                       "Cover driver releases the wired input"));
    /* A held report does not outlive its link. */
    att_value(f, 0x0011, keyA, sizeof(keyA));
    disconnect(f);
    create_connection(f, 0, KEYBOARD, 0);
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1);
    btusb_flex_destroy(f);
    /* After a restart bluetoothd uses its cached GATT database: the stored
     * handles still name the Report. */
    f = flex_new(dir);
    CHECK(strstr(E.log, "flex keyboard HID report handles 1 (stored)"));
    create_connection(f, 0, KEYBOARD, 0);
    att_value(f, 0x0011, keyA, sizeof(keyA));
    att_value(f, 0x0015, battery, sizeof(battery));
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1 && E.acl[0][9] == 0x11);
    bonded_done(f, dir);
    /* No discovery seen and nothing stored: reports of 2 bytes or more. */
    f = bonded_flex(&dir);
    create_connection(f, 0, KEYBOARD, 0);
    att_value(f, 0x0020, pad, sizeof(pad));
    att_value(f, 0x0015, battery, sizeof(battery));
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1 && E.acl[0][9] == 0x20);
    CHECK(strstr(E.log, "1 held Bluetooth reports released (no HID handles known: reports of 2 bytes or more); held "
                        "values on other handles left alone"));
    /* Another device's notifications are not the keyboard's. */
    uint8_t foreign[19] = {0x41, 0x20, 15, 0, 11, 0, 4, 0, 0x1b, 0x20, 0x00, 1};
    btusb_flex_controller_data(f, foreign, sizeof(foreign));
    btusb_flex_ownership(f, 1);
    CHECK(E.acls == 1);
    bonded_done(f, dir);
}

/* #422: bluetoothd's create connection and connection update toward the
 * keyboard carry Omarchy's stored range; the controller's link parameters are
 * read back from LE Connection Complete and LE Connection Update Complete. */
/* Production policy transitions and L2CAP acceptance, not log formatting. */
static void runtime_link_policy(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    uint8_t update[17], original[17];
    CHECK(!btusb_flex_latency_command(f, update));
    CHECK(btusb_flex_select_latency(f, 2) == -1);
    CHECK(btusb_flex_honor_peer(f, 2) == -1);
    CHECK(!btusb_flex_select_latency(f, 0));
    uint8_t cmd[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
    memcpy(cmd + 9, KEYBOARD, 6);
    host_link(cmd + 16);
    btusb_flex_host_command(f, cmd, sizeof(cmd));
    CHECK(rd16(cmd + 16) == 6 && rd16(cmd + 18) == 9 && !rd16(cmd + 20) && rd16(cmd + 22) == 200);
    create_connection(f, 1, KEYBOARD, 0);
    CHECK(btusb_flex_latency_command(f, update));
    CHECK(update[0] == 0x13 && update[1] == 0x20 && update[2] == 14 && rd16(update + 3) == HANDLE);
    CHECK(rd16(update + 5) == 6 && rd16(update + 7) == 9 && !rd16(update + 9) && rd16(update + 11) == 200);
    CHECK(!rd16(update + 13) && !rd16(update + 15));
    CHECK(!btusb_flex_select_latency(f, 4));
    CHECK(btusb_flex_latency_command(f, update) && rd16(update + 9) == 4);
    uint8_t request[20] = {(uint8_t)HANDLE, 0x20, 16, 0, 12, 0, 5, 0, 0x12, 7, 8, 0};
    host_link(request + 12); /* 8-24, latency 0, timeout 72 */
    uint8_t response[14] = {(uint8_t)HANDLE, 0x20, 10, 0, 6, 0, 5, 0, 0x13, 7, 2, 0, 0, 0};
    memcpy(original, update, sizeof(update));
    memcpy(original + 5, request + 12, 8);
    /* Default off: even an accepted peer request follows selected policy. */
    btusb_flex_controller_data(f, request, sizeof(request));
    btusb_flex_host_data(f, response, sizeof(response));
    memcpy(update, original, sizeof(update));
    btusb_flex_host_command(f, update, sizeof(update));
    CHECK(flex_link(update + 5));
    CHECK(!btusb_flex_honor_peer(f, 1));
    /* A request alone, or a rejected response, cannot bypass policy. */
    for (unsigned mode = 0; mode < 10; ++mode) {
        request[9] = response[9] = 7;
        response[12] = 0;
        request[0] = response[0] = (uint8_t)HANDLE;
        btusb_flex_controller_data(f, request, sizeof(request));
        if (mode == 1) response[12] = 1; /* rejected */
        if (mode == 2) response[9] = 8; /* another signalling id */
        if (mode == 3) response[0] = 0x41; /* another link */
        if (mode != 0) btusb_flex_host_data(f, response, sizeof(response));
        if (mode == 4) { /* replaced by an unaccepted newer request */
            request[9] = 8;
            btusb_flex_controller_data(f, request, sizeof(request));
        }
        if (mode == 5) E.now += 30001; /* stale acceptance */
        if (mode == 6) { /* an unrelated host-origin update consumes correlation */
            memcpy(update, original, sizeof(update)); update[5] = 10;
            btusb_flex_host_command(f, update, sizeof(update));
            CHECK(flex_link(update + 5));
        }
        if (mode == 7) { /* same handle reused after a disconnect */
            uint8_t disc[6] = {5, 4, 0, (uint8_t)HANDLE, 0, 0x13};
            btusb_flex_controller_event(f, disc, sizeof(disc));
            CHECK(!btusb_flex_latency_command(f, update));
            create_connection(f, 1, KEYBOARD, 0);
        }
        if (mode == 8) { btusb_flex_controller_reset(f); create_connection(f, 1, KEYBOARD, 0); }
        memcpy(update, original, sizeof(update));
        btusb_flex_host_command(f, update, sizeof(update));
        if (mode == 9) CHECK(!memcmp(update, original, sizeof(update))); /* matching accepted request */
        else CHECK(flex_link(update + 5));
        /* One accepted update only; a second identical host update is unrelated. */
        memcpy(update, original, sizeof(update));
        btusb_flex_host_command(f, update, sizeof(update));
        CHECK(flex_link(update + 5));
    }
    /* Non-Flex updates and creates are byte-for-byte unchanged. */
    CHECK(!btusb_flex_select_latency(f, 0));
    memcpy(update, original, sizeof(update)); update[3] = 0x41;
    uint8_t other[17]; memcpy(other, update, sizeof(other));
    btusb_flex_host_command(f, update, sizeof(update));
    CHECK(!memcmp(update, other, sizeof(update)));
    cmd[9] ^= 0x10; host_link(cmd + 16);
    uint8_t otherCreate[28]; memcpy(otherCreate, cmd, sizeof(cmd));
    btusb_flex_host_command(f, cmd, sizeof(cmd));
    CHECK(!memcmp(cmd, otherCreate, sizeof(cmd)));
    bonded_done(f, dir);
}
static void link_parameters(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    uint8_t cmd[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
    memcpy(cmd + 9, KEYBOARD, 6);
    cmd[15] = 1;
    host_link(cmd + 16);
    btusb_flex_host_command(f, cmd, sizeof(cmd));
    CHECK(flex_link(cmd + 16) && cmd[15] == 0 && rd16(cmd + 3) == 0x60);
    CHECK(strstr(E.log, "flex compat 0x200d link interval 8-24 latency 0 timeout 72 -> 6-9 latency 4 timeout 200"));
    /* Another device: untouched. */
    uint8_t other[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 0, 1, 2, 3, 4, 5, 6, 1};
    host_link(other + 16);
    btusb_flex_host_command(f, other, sizeof(other));
    CHECK(rd16(other + 16) == 8 && rd16(other + 22) == 72 && other[15] == 1);
    /* The keyboard connects with 11.25 ms, latency 4, 2 s. */
    uint8_t cc[21] = {0x3e, 19, 0x01, 0, (uint8_t)HANDLE, 0, 0, 1};
    memcpy(cc + 8, KEYBOARD, 6);
    put16(cc + 14, 9);
    put16(cc + 16, 4);
    put16(cc + 18, 200);
    btusb_flex_controller_event(f, cc, sizeof(cc));
    struct btusb_flex_status s;
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.linkInterval == 9 && s.linkLatency == 4 && s.linkTimeout == 200);
    CHECK(strstr(E.log, "flex keyboard link connected interval=11.25 ms latency=4 timeout=2000 ms"));
    /* bluetoothd's own update on the keyboard's handle; another handle kept. */
    uint8_t up[17] = {0x13, 0x20, 14, (uint8_t)HANDLE, 0};
    host_link(up + 5);
    btusb_flex_host_command(f, up, sizeof(up));
    CHECK(flex_link(up + 5));
    uint8_t up2[17] = {0x13, 0x20, 14, 0x41, 0};
    host_link(up2 + 5);
    btusb_flex_host_command(f, up2, sizeof(up2));
    CHECK(rd16(up2 + 5) == 8);
    uint8_t uc[12] = {0x3e, 10, 0x03, 0, (uint8_t)HANDLE, 0};
    put16(uc + 6, 6);
    put16(uc + 8, 4);
    put16(uc + 10, 200);
    btusb_flex_controller_event(f, uc, sizeof(uc));
    btusb_flex_status(f, &s);
    CHECK(s.linkInterval == 6 && strstr(E.log, "flex keyboard link updated interval=7.50 ms latency=4 timeout=2000 ms"));
    /* A rejected update (the keyboard answers Unsupported Remote Feature 0x1a). */
    uc[3] = 0x1a;
    btusb_flex_controller_event(f, uc, sizeof(uc));
    btusb_flex_status(f, &s);
    CHECK(s.linkInterval == 6 && strstr(E.log, "flex keyboard link update failed status=0x1a"));
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_controller_event(f, disc, sizeof(disc));
    btusb_flex_status(f, &s);
    CHECK(!s.keyboardConnected && !s.linkInterval);
    /* Accept list holding only the keyboard: extended create, 1M and Coded. */
    uint8_t clear[3] = {0x10, 0x20, 0};
    btusb_flex_host_command(f, clear, sizeof(clear));
    accept_list(f, 0x2011, KEYBOARD);
    uint8_t ext[3 + 10 + 32] = {0x43, 0x20, 42, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0x05};
    host_link(ext + 3 + 14);
    host_link(ext + 3 + 30);
    btusb_flex_host_command(f, ext, sizeof(ext));
    CHECK(flex_link(ext + 3 + 14) && flex_link(ext + 3 + 30) && ext[4] == 0);
    /* With a second device on the list the parameters stay bluetoothd's. */
    static const uint8_t MOUSE[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xc1};
    accept_list(f, 0x2011, MOUSE);
    uint8_t ext1[3 + 10 + 16] = {0x43, 0x20, 26, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0x01};
    host_link(ext1 + 3 + 14);
    btusb_flex_host_command(f, ext1, sizeof(ext1));
    CHECK(rd16(ext1 + 3 + 14) == 8 && ext1[4] == 0);
    CHECK(strstr(E.log, "flex 0x2043 link parameters kept: accept list holds 1 devices besides the keyboard"));
    accept_list(f, 0x2012, MOUSE);
    host_link(ext1 + 3 + 14);
    btusb_flex_host_command(f, ext1, sizeof(ext1));
    CHECK(flex_link(ext1 + 3 + 14));
    bonded_done(f, dir);
}
/* #633 (Omarchy surface-pro-11-flex-autopair verify_bond): with the keyboard
 * attached and a recorded bond, connection attempts that bring no encrypted
 * link within the window mark the bond stale and notify; no attempt at all
 * keeps it; an encrypted link, or a detach, ends the check. */
static void bond_check(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    struct btusb_flex_status s;
    /* bluetoothd never tries: kept. */
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    btusb_flex_status(f, &s);
    CHECK(s.bondCheck);
    E.now += BTUSB_FLEX_BOND_CHECK_MS;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(!s.bondCheck && !s.recordStale && !E.notifies[BTUSB_FLEX_NOTIFY_STALE]);
    CHECK(strstr(E.log, "bluetoothd made no connection attempt to the attached keyboard in 60 s; bond kept"));
    /* Detach mid-check: no verdict. */
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    uint8_t cmd[28] = {0x0d, 0x20, 25, 0x60, 0, 0x30, 0, 0, 1};
    memcpy(cmd + 9, KEYBOARD, 6);
    btusb_flex_host_command(f, cmd, sizeof(cmd));
    btusb_flex_bond_check_cancel(f);
    E.now += BTUSB_FLEX_BOND_CHECK_MS;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(!s.recordStale && strstr(E.log, "flex bond check: cover detached after 1 attempts; no verdict"));
    /* Healthy: the keyboard connects and the stored LTK encrypts the link. */
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    create_connection(f, 0, KEYBOARD, 0);
    uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    btusb_flex_host_command(f, enc, sizeof(enc));
    E.now += 500;
    encryption_change(f, 0);
    btusb_flex_status(f, &s);
    CHECK(!s.bondCheck && !s.recordStale && strstr(E.log, "encrypted with the stored bond after 500 ms; bond healthy"));
    /* Already up encrypted at the check: healthy at once. */
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    btusb_flex_status(f, &s);
    CHECK(!s.bondCheck && strstr(E.log, "keyboard link already up encrypted handle=0x040; bond healthy"));
    /* Connected but not encrypted by the end of the window: kept. */
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    btusb_flex_controller_event(f, disc, sizeof(disc));
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    create_connection(f, 0, KEYBOARD, 0);
    E.now += BTUSB_FLEX_BOND_CHECK_MS;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(!s.recordStale && strstr(E.log, "keyboard connected but not yet encrypted after 60 s; bond kept"));
    btusb_flex_controller_event(f, disc, sizeof(disc));
    /* #635's boot: bluetoothd's accept-list connect is already pending, the
     * fast attempt is cancelled after 6 s (LE Connection Complete 0x02), the
     * slow retry never completes, the keyboard never connects: stale. */
    uint8_t clear[3] = {0x10, 0x20, 0};
    btusb_flex_host_command(f, clear, sizeof(clear));
    accept_list(f, 0x2011, KEYBOARD);
    uint8_t ext[3 + 10 + 16] = {0x43, 0x20, 26, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0x01};
    btusb_flex_host_command(f, ext, sizeof(ext));
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    E.now += 6000;
    uint8_t cancelled[21] = {0x3e, 19, 0x01, 0x02, 0, 0, 0};
    btusb_flex_controller_event(f, cancelled, sizeof(cancelled));
    btusb_flex_host_command(f, ext, sizeof(ext));
    E.now += BTUSB_FLEX_BOND_CHECK_MS - 6000 - 1;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(s.bondCheck && !s.recordStale);
    E.now += 1;
    btusb_flex_tick(f, 0);
    btusb_flex_status(f, &s);
    CHECK(!s.bondCheck && s.recordStale && E.notifies[BTUSB_FLEX_NOTIFY_STALE] == 1);
    CHECK(strstr(E.log, "flex bond check: 2 connection attempts and 0 links in 60 s, no encrypted link while attached"));
    char text[64];
    CHECK(!btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL));
    CHECK(!strcmp(text, "C6:55:44:33:22:11 random stale\n"));
    /* A stale bond is not checked again; the next decision re-pairs. */
    btusb_flex_bond_check(f, BTUSB_FLEX_BOND_CHECK_MS);
    btusb_flex_status(f, &s);
    CHECK(!s.bondCheck);
    bonded_done(f, dir);
}

/* #403: the 17:25:38 attach. bluetoothd's accept-list connect
 * brought the bonded keyboard up 0.6 s before the attach and the stored LTK
 * encrypted it: the bond is healthy and no exchange runs (Omarchy's no-op).
 * Any other link up still waits for it to go down (#633). */
static void attach_link_gate(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    struct btusb_flex_watch w = {0};
    struct btusb_flex_status s;
    char readout[80];
    uint8_t enc[31] = {0x19, 0x20, 28, (uint8_t)HANDLE, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    uint8_t disc[6] = {0x05, 4, 0, (uint8_t)HANDLE, 0, 0x13};
    /* No link: the exchange runs. */
    btusb_flex_watch_attached(&w);
    btusb_flex_status(f, &s);
    CHECK(btusb_flex_watch_link_gate(&w, &s) == BTUSB_FLEX_LINK_EXCHANGE);
    btusb_flex_watch_removed(&w);
    /* Link up, not yet encrypted: waits. */
    create_connection(f, 0, KEYBOARD, 0);
    btusb_flex_watch_attached(&w);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && !s.keyboardBonded && btusb_flex_watch_link_gate(&w, &s) == BTUSB_FLEX_LINK_WAIT);
    btusb_flex_link_readout(f, readout, sizeof(readout));
    CHECK(!strcmp(readout, "keyboardConnected=1 keyboardBonded=0"));
    btusb_flex_watch_removed(&w);
    /* 17:25:38: encrypted with the stored bond, then the cover attaches. */
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0);
    btusb_flex_status(f, &s);
    unsigned releases = s.releases;
    btusb_flex_watch_attached(&w);
    btusb_flex_ownership(f, 1);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.keyboardBonded && !s.recordStale);
    btusb_flex_link_readout(f, readout, sizeof(readout));
    CHECK(!strcmp(readout, "keyboardConnected=1 keyboardBonded=1"));
    CHECK(btusb_flex_watch_link_gate(&w, &s) == BTUSB_FLEX_LINK_BONDED);
    /* The #703 release on attach is unchanged: it ran, nothing was held. */
    CHECK(s.releases == releases + 1 && s.releasedReports == 0);
    btusb_flex_ownership(f, 0);
    btusb_flex_watch_removed(&w);
    /* Stale bond: the reconnect's encryption is rejected (0x06) with the
     * link still up; the attach waits for the link to go down as before. */
    btusb_flex_controller_event(f, disc, sizeof(disc));
    create_connection(f, 0, KEYBOARD, 0);
    btusb_flex_host_command(f, enc, sizeof(enc));
    encryption_change(f, 0x06);
    btusb_flex_watch_attached(&w);
    btusb_flex_ownership(f, 1);
    btusb_flex_status(f, &s);
    CHECK(s.keyboardConnected && s.recordStale && !s.keyboardBonded);
    CHECK(btusb_flex_watch_link_gate(&w, &s) == BTUSB_FLEX_LINK_WAIT);
    /* #790: bluetoothd's held Pairing Request arrives over this link; 0x56
     * still waits for the link to go down (11:18:23 wedged the channel). */
    btusb_flex_watch_host_request(&w);
    CHECK(btusb_flex_watch_link_gate(&w, &s) == BTUSB_FLEX_LINK_WAIT);
    /* The link goes down: the deferred exchange runs. */
    btusb_flex_controller_event(f, disc, sizeof(disc));
    btusb_flex_status(f, &s);
    CHECK(btusb_flex_watch_link_gate(&w, &s) == BTUSB_FLEX_LINK_EXCHANGE);
    btusb_flex_ownership(f, 0);
    bonded_done(f, dir);
}
/* ---- #790 pairing-channel requests ---- */
/* 2026-11-18: after the 11:18:23 0x56 the channel answered 0x70 in 9-16 s
 * and then with kIOReturnTimeout (0xe00002d6, 11:23:37). Scripted clock. */
static void channel_guard(void) {
    struct btusb_flex_channel c;
    btusb_flex_channel_init(&c);
    uint64_t wait = 0, t = 1000;
    CHECK(btusb_flex_channel_gate(&c, t, &wait) == BTUSB_FLEX_CHANNEL_GO);
    /* Healthy: 0x70 in 2 ms. */
    btusb_flex_channel_begin(&c, t);
    CHECK(btusb_flex_channel_gate(&c, t, &wait) == BTUSB_FLEX_CHANNEL_BUSY);
    CHECK(!btusb_flex_channel_end(&c, t + 2, 0) && c.strikes == 0);
    /* 9 s answer: one strike, the next request 30 s later. */
    t += 100;
    btusb_flex_channel_begin(&c, t);
    CHECK(!btusb_flex_channel_overdue(&c, t + 2999));
    CHECK(btusb_flex_channel_overdue(&c, t + 3000) && c.strikes == 1 && !c.abandoned);
    CHECK(!btusb_flex_channel_overdue(&c, t + 5000));            /* once per request */
    CHECK(!btusb_flex_channel_end(&c, t + 9000, 0));             /* late: no second strike */
    CHECK(c.strikes == 1);
    CHECK(btusb_flex_channel_gate(&c, t + 9000, &wait) == BTUSB_FLEX_CHANNEL_LATER &&
          wait == BTUSB_FLEX_CHANNEL_RETRY_MS - 6000);
    t += 3000 + BTUSB_FLEX_CHANNEL_RETRY_MS;
    CHECK(btusb_flex_channel_gate(&c, t, &wait) == BTUSB_FLEX_CHANNEL_GO);
    /* The retry times out (16 s, then 0xe00002d6): abandoned until reattach. */
    btusb_flex_channel_begin(&c, t);
    CHECK(btusb_flex_channel_overdue(&c, t + 3000) && c.strikes == 2 && c.abandoned);
    CHECK(!btusb_flex_channel_end(&c, t + 16000, (int)BTUSB_FLEX_CHANNEL_TIMEOUT));
    CHECK(btusb_flex_channel_gate(&c, t + 600000, &wait) == BTUSB_FLEX_CHANNEL_ABANDONED);
    btusb_flex_channel_reattached(&c);
    CHECK(btusb_flex_channel_gate(&c, t + 16001, &wait) == BTUSB_FLEX_CHANNEL_GO);
    /* A slow answer under the deadline strikes at its end; a timeout result
     * strikes however fast; a fast success clears the strikes. */
    btusb_flex_channel_begin(&c, t);
    CHECK(btusb_flex_channel_end(&c, t + 1500, 0) && c.strikes == 1);
    btusb_flex_channel_reattached(&c);
    btusb_flex_channel_begin(&c, t);
    CHECK(btusb_flex_channel_end(&c, t + 5, (int)BTUSB_FLEX_CHANNEL_TIMEOUT) && c.strikes == 1);
    t += BTUSB_FLEX_CHANNEL_RETRY_MS + 10;
    btusb_flex_channel_begin(&c, t);
    CHECK(!btusb_flex_channel_end(&c, t + 3, 0) && c.strikes == 0 && !c.notBefore);
    /* Another error (cover detached under the request) is no strike. */
    btusb_flex_channel_begin(&c, t);
    CHECK(!btusb_flex_channel_end(&c, t + 3, (int)0xe00002d8) && c.strikes == 0);
}
/* 11:23:21-11:24:07: three bridge restarts, each asking 0x70 again 1 s after
 * the match. The request out when a bridge stops is read back as a strike:
 * the second start waits 30 s, the third finds the channel abandoned. */
static void channel_restart_loop(void) {
    make_root();
    int dir = btusb_store_open(tmpRoot);
    CHECK(dir >= 0);
    const uint64_t boot = 1763464800000000ull;
    struct btusb_flex_channel c;
    btusb_flex_channel_init(&c);
    CHECK(!btusb_flex_channel_load(&c, dir, boot, 100) && c.strikes == 0); /* absent */
    /* Bridge 1 issues 0x70 and is stopped (exception 5) with it out. */
    uint64_t t = 200000;
    btusb_flex_channel_begin(&c, t);
    CHECK(!btusb_flex_channel_save(&c, dir, boot));
    /* Bridge 2: the request out is a strike; no request for 30 s. */
    struct btusb_flex_channel d;
    btusb_flex_channel_init(&d);
    t += 4000;
    CHECK(btusb_flex_channel_load(&d, dir, boot, t) == 1 && d.strikes == 1 && !d.abandoned && !d.inflightSince);
    uint64_t wait = 0;
    CHECK(btusb_flex_channel_gate(&d, t + 1000, &wait) == BTUSB_FLEX_CHANNEL_LATER);
    CHECK(!btusb_flex_channel_save(&d, dir, boot));
    /* Bridge 2 also restarts before the backoff ends: carried, not reissued. */
    struct btusb_flex_channel e;
    btusb_flex_channel_init(&e);
    CHECK(!btusb_flex_channel_load(&e, dir, boot, t + 2000) && e.strikes == 1);
    CHECK(btusb_flex_channel_gate(&e, t + 2000, &wait) == BTUSB_FLEX_CHANNEL_LATER);
    /* After the backoff it asks once more, and stops again with it out. */
    t += BTUSB_FLEX_CHANNEL_RETRY_MS;
    CHECK(btusb_flex_channel_gate(&e, t, &wait) == BTUSB_FLEX_CHANNEL_GO);
    btusb_flex_channel_begin(&e, t);
    CHECK(!btusb_flex_channel_save(&e, dir, boot));
    struct btusb_flex_channel g;
    btusb_flex_channel_init(&g);
    CHECK(btusb_flex_channel_load(&g, dir, boot, t + 3000) == 1 && g.abandoned);
    CHECK(!btusb_flex_channel_save(&g, dir, boot));
    for (unsigned i = 0; i < 3; ++i) { /* any number of further restarts */
        struct btusb_flex_channel x;
        btusb_flex_channel_init(&x);
        CHECK(!btusb_flex_channel_load(&x, dir, boot, t + 10000 + i));
        CHECK(btusb_flex_channel_gate(&x, t + 10000 + i, &wait) == BTUSB_FLEX_CHANNEL_ABANDONED);
    }
    /* Another boot starts fresh; so does a damaged file. */
    struct btusb_flex_channel n;
    btusb_flex_channel_init(&n);
    CHECK(!btusb_flex_channel_load(&n, dir, boot + 1, 5) && !n.strikes && !n.abandoned);
    CHECK(!btusb_store_write(dir, BTUSB_STORE_FLEX_CHANNEL, "1 x\n"));
    CHECK(!btusb_flex_channel_load(&n, dir, boot, 5) && !n.strikes);
    close(dir);
    remove_root();
}
static uint64_t mono_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000u; }
/* The runner on real queues: the call runs on its own queue, so a request
 * held 9 s (scaled 1/100) or never answered keeps neither the watcher's
 * queue nor the controller's queue waiting. The controller queue runs the
 * production core's host-command and tick path every 5 ms throughout. */
static void channel_requests(void) {
    int dir;
    struct btusb_flex *f = bonded_flex(&dir);
    dispatch_queue_t core = dispatch_queue_create("test.core", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t watcher = dispatch_queue_create("test.flex", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t request = dispatch_queue_create("test.flex.request", DISPATCH_QUEUE_SERIAL);
    __block struct btusb_flex_channel c;
    btusb_flex_channel_init(&c);
    c.slowMs = 10;
    c.deadlineMs = 30;
    c.retryMs = 200;
    static _Atomic uint64_t coreLate, coreRuns;
    atomic_store(&coreLate, 0);
    atomic_store(&coreRuns, 0);
    dispatch_source_t tick = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, core);
    __block uint64_t due = mono_ms() + 5;
    dispatch_source_set_timer(tick, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_MSEC), 5 * NSEC_PER_MSEC,
                              NSEC_PER_MSEC);
    dispatch_source_set_event_handler(tick, ^{
        uint64_t t = mono_ms();
        uint64_t late = t > due ? t - due : 0;
        if (late > atomic_load(&coreLate))
            atomic_store(&coreLate, late);
        due = t + 5;
        uint8_t scan[5] = {0x0c, 0x20, 2, 0, 0}; /* bluetoothd's 0x200c at 17:41:38 */
        btusb_flex_host_command(f, scan, sizeof(scan));
        btusb_flex_tick(f, 0);
        atomic_fetch_add(&coreRuns, 1);
    });
    dispatch_resume(tick);
    dispatch_semaphore_t answered = dispatch_semaphore_create(0), release = dispatch_semaphore_create(0);
    __block int lastResult = -1, lastStruck = -1, lastLate = -1, overdueCount = 0;
    __block unsigned overdueStrikes = 0;
    uint64_t (^now)(void) = ^{ return mono_ms(); };
    void (^overdue)(unsigned) = ^(unsigned strikes) {
        ++overdueCount;
        overdueStrikes = strikes;
    };
    void (^done)(int, uint64_t, int, int) = ^(int result, uint64_t ms, int struck, int late) {
        (void)ms;
        lastResult = result;
        lastStruck = struck;
        lastLate = late;
        dispatch_semaphore_signal(answered);
    };
    __block int issued = -2;
    /* 1. Slow: 90 ms (9 s): struck at its deadline, answered late. */
    dispatch_sync(watcher, ^{
        __block struct btusb_flex_status st;
        dispatch_sync(core, ^{ btusb_flex_status(f, &st); }); /* as exchange() reads the core */
        issued = btusb_flex_channel_issue(&c, watcher, request, now, ^int {
            usleep(90000);
            return 0;
        }, overdue, done);
    });
    CHECK(issued == 0);
    /* The watcher queue answers at once while the request is out. */
    uint64_t t0 = mono_ms();
    dispatch_sync(watcher, ^{ CHECK(btusb_flex_channel_busy(&c)); });
    CHECK(mono_ms() - t0 < 20);
    CHECK(!dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    dispatch_sync(watcher, ^{
        CHECK(overdueCount == 1 && overdueStrikes == 1 && lastResult == 0 && lastStruck == 0 && lastLate == 1);
        uint64_t wait = 0;
        CHECK(btusb_flex_channel_gate(&c, mono_ms(), &wait) == BTUSB_FLEX_CHANNEL_LATER);
        /* Nothing goes out during the backoff. */
        CHECK(btusb_flex_channel_issue(&c, watcher, request, now, ^int { return 0; }, overdue, done) == -1);
    });
    usleep(160000);
    /* 2. Never answering until released, then kIOReturnTimeout. */
    dispatch_sync(watcher, ^{
        issued = btusb_flex_channel_issue(&c, watcher, request, now, ^int {
            dispatch_semaphore_wait(release, DISPATCH_TIME_FOREVER);
            return (int)BTUSB_FLEX_CHANNEL_TIMEOUT;
        }, overdue, done);
    });
    CHECK(issued == 0);
    usleep(150000);
    __block int abandoned = 0;
    t0 = mono_ms();
    dispatch_sync(watcher, ^{ abandoned = c.abandoned; });
    CHECK(mono_ms() - t0 < 20);
    CHECK(overdueCount == 2 && overdueStrikes == 2 && abandoned);
    CHECK(dispatch_semaphore_wait(answered, DISPATCH_TIME_NOW)); /* still out */
    /* The controller queue kept its 5 ms cadence throughout. */
    CHECK(atomic_load(&coreRuns) >= 30 && atomic_load(&coreLate) < 50);
    dispatch_semaphore_signal(release);
    CHECK(!dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    dispatch_sync(watcher, ^{
        CHECK(lastResult == (int)BTUSB_FLEX_CHANNEL_TIMEOUT && lastStruck == 0 && lastLate == 1);
        uint64_t wait = 0;
        CHECK(btusb_flex_channel_gate(&c, mono_ms(), &wait) == BTUSB_FLEX_CHANNEL_ABANDONED);
        /* 3. Reattach: a fresh channel answering in 1 ms clears the strikes. */
        btusb_flex_channel_reattached(&c);
        issued = btusb_flex_channel_issue(&c, watcher, request, now, ^int { return 0; }, overdue, done);
    });
    CHECK(issued == 0);
    CHECK(!dispatch_semaphore_wait(answered, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
    dispatch_sync(watcher, ^{ CHECK(lastStruck == 0 && lastLate == 0 && c.strikes == 0 && overdueCount == 2); });
    usleep(50000); /* a cancelled deadline never fires */
    CHECK(overdueCount == 2);
    dispatch_source_cancel(tick);
    dispatch_sync(core, ^{});
    dispatch_release(tick);
    dispatch_release(answered);
    dispatch_release(release);
    dispatch_release(request);
    dispatch_release(watcher);
    dispatch_release(core);
    bonded_done(f, dir);
}
int main(void) {
    crypto_vectors();
    store();
    reports();
    decisions();
    automatic_setting();
    transcripts();
    bridge_connection();
    expiry_and_untouched();
    reconnect_and_stale();
    boot_reconnect_input();
    host_restart_reconnect();
    extended_reports();
    security_prompt();
    link_parameters();
    runtime_link_policy();
    bond_check();
    privacy();
    held_pairing_request();
    held_release();
    attach_link_gate();
    channel_guard();
    channel_restart_loop();
    channel_requests();
    silence_readout();
    passive_observers();
    printf("BTUSBFlexTests: %u checks passed\n", checks);
    return 0;
}
