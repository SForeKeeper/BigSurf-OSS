/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Independent LE legacy SMP endpoints for host tests: a Flex keyboard that
 * pairs only with legacy OOB, and a bluetoothd-like initiator. The crypto is
 * written again from Core Vol 3 Part H 2.2 here (not BTUSBSmp.c) so the
 * bridge is checked against a second implementation. */
#ifndef FLEX_ORACLE_H
#define FLEX_ORACLE_H
#include <CommonCrypto/CommonCryptor.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void o_e(const uint8_t k[16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t key[16], block[16], res[16];
    size_t moved = 0;
    for (int i = 0; i < 16; ++i) {
        key[i] = k[15 - i];
        block[i] = in[15 - i];
    }
    if (CCCrypt(kCCEncrypt, kCCAlgorithmAES128, kCCOptionECBMode, key, 16, NULL, block, 16, res, 16, &moved) !=
        kCCSuccess)
        abort();
    for (int i = 0; i < 16; ++i)
        out[i] = res[15 - i];
}
static void o_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
                 uint8_t iat, const uint8_t ia[6], uint8_t rat, const uint8_t ra[6], uint8_t out[16]) {
    uint8_t p1[16] = {iat, rat}, p2[16] = {0}, t[16];
    memcpy(p1 + 2, preq, 7);
    memcpy(p1 + 9, pres, 7);
    memcpy(p2, ra, 6);
    memcpy(p2 + 6, ia, 6);
    for (int i = 0; i < 16; ++i)
        t[i] = (uint8_t)(r[i] ^ p1[i]);
    o_e(k, t, t);
    for (int i = 0; i < 16; ++i)
        t[i] = (uint8_t)(t[i] ^ p2[i]);
    o_e(k, t, out);
}
static void o_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16]) {
    uint8_t t[16];
    memcpy(t, r2, 8);
    memcpy(t + 8, r1, 8);
    o_e(k, t, out);
}

/* Keyboard: DisplayOnly, MITM, legacy OOB with tk; distributes LTK, EDIV/
 * Rand, IRK and identity address; accepts the host's identity. */
struct o_keyboard {
    uint8_t tk[16], addr[6], ia[6], iat;
    uint8_t preq[7], pres[7], mconf[16], srand[16], mrand[16], stk[16];
    uint8_t ltk[16], ediv[2], rnd[8], irk[16];
    unsigned keySize, received;
    int skipConfirmCheck, failed;
};
static unsigned o_keyboard_rx(struct o_keyboard *k, const uint8_t *p, unsigned n, uint8_t *out) {
    k->received |= 1u << p[0];
    if (p[0] == 0x01 && n == 7) {
        memcpy(k->preq, p, 7);
        if (p[2] != 1 || (p[3] & 0x08)) {
            out[0] = 0x05;
            out[1] = 0x02;
            k->failed = 1;
            return 2;
        }
        uint8_t pres[7] = {0x02, 0x00, 0x01, 0x05, 16, (uint8_t)(p[5] & 0x02), (uint8_t)(p[6] & 0x03)};
        memcpy(k->pres, pres, 7);
        k->keySize = p[4] < 16 ? p[4] : 16;
        memcpy(out, pres, 7);
        return 7;
    }
    if (p[0] == 0x03 && n == 17) {
        memcpy(k->mconf, p + 1, 16);
        arc4random_buf(k->srand, 16);
        out[0] = 0x03;
        o_c1(k->tk, k->srand, k->preq, k->pres, k->iat, k->ia, 1, k->addr, out + 1);
        return 17;
    }
    if (p[0] == 0x04 && n == 17) {
        memcpy(k->mrand, p + 1, 16);
        uint8_t check[16];
        o_c1(k->tk, k->mrand, k->preq, k->pres, k->iat, k->ia, 1, k->addr, check);
        if (!k->skipConfirmCheck && memcmp(check, k->mconf, 16)) {
            out[0] = 0x05;
            out[1] = 0x04;
            k->failed = 1;
            return 2;
        }
        o_s1(k->tk, k->srand, k->mrand, k->stk);
        memset(k->stk + k->keySize, 0, 16 - k->keySize);
        out[0] = 0x04;
        memcpy(out + 1, k->srand, 16);
        return 17;
    }
    return 0;
}
/* The i-th distribution PDU (responder keys); 0 when done. */
static unsigned o_keyboard_dist(struct o_keyboard *k, unsigned i, uint8_t *out) {
    switch (i) {
    case 0:
        out[0] = 0x06;
        memcpy(out + 1, k->ltk, 16);
        return 17;
    case 1:
        out[0] = 0x07;
        memcpy(out + 1, k->ediv, 2);
        memcpy(out + 3, k->rnd, 8);
        return 11;
    case 2:
        out[0] = 0x08;
        memcpy(out + 1, k->irk, 16);
        return 17;
    case 3:
        out[0] = 0x09;
        out[1] = 1;
        memcpy(out + 2, k->addr, 6);
        return 8;
    default:
        return 0;
    }
}

/* bluetoothd-like initiator: KeyboardDisplay, asks for SC|MITM|CT2 and
 * accepts legacy. tk is zero for Just Works or the passkey. */
struct o_host {
    uint8_t ia[6], iat, ra[6], rat, tk[16];
    uint8_t preq[7], pres[7], mrand[16], mconf[16], sconf[16], srand[16], stk[16], irk[16];
    int failed, ready;
    unsigned failure;
};
static unsigned o_host_request(struct o_host *h, uint8_t *out) {
    uint8_t preq[7] = {0x01, 0x04, 0x00, 0x2d, 16, 0x02, 0x03};
    memcpy(h->preq, preq, 7);
    memcpy(out, preq, 7);
    return 7;
}
static unsigned o_host_rx(struct o_host *h, const uint8_t *p, unsigned n, uint8_t *out) {
    if (p[0] == 0x05) {
        h->failed = 1;
        h->failure = n > 1 ? p[1] : 0;
        return 0;
    }
    if (p[0] == 0x02 && n == 7) {
        memcpy(h->pres, p, 7);
        arc4random_buf(h->mrand, 16);
        out[0] = 0x03;
        o_c1(h->tk, h->mrand, h->preq, h->pres, h->iat, h->ia, h->rat, h->ra, out + 1);
        memcpy(h->mconf, out + 1, 16);
        return 17;
    }
    if (p[0] == 0x03 && n == 17) {
        memcpy(h->sconf, p + 1, 16);
        out[0] = 0x04;
        memcpy(out + 1, h->mrand, 16);
        return 17;
    }
    if (p[0] == 0x04 && n == 17) {
        memcpy(h->srand, p + 1, 16);
        uint8_t check[16];
        o_c1(h->tk, h->srand, h->preq, h->pres, h->iat, h->ia, h->rat, h->ra, check);
        if (memcmp(check, h->sconf, 16)) {
            h->failed = 1;
            h->failure = 0x04;
            out[0] = 0x05;
            out[1] = 0x04;
            return 2;
        }
        o_s1(h->tk, h->srand, h->mrand, h->stk);
        memset(h->stk + (h->pres[4] < h->preq[4] ? h->pres[4] : h->preq[4]), 0,
               16 - (unsigned)(h->pres[4] < h->preq[4] ? h->pres[4] : h->preq[4]));
        h->ready = 1;
        return 0;
    }
    return 0;
}
/* Initiator keys: identity information and address (init dist 0x02). */
static unsigned o_host_dist(struct o_host *h, unsigned i, uint8_t *out) {
    if (i == 0) {
        out[0] = 0x08;
        memcpy(out + 1, h->irk, 16);
        return 17;
    }
    if (i == 1) {
        out[0] = 0x09;
        out[1] = 0;
        memcpy(out + 2, h->ia, 6);
        return 8;
    }
    return 0;
}
/* ACL start fragment around an SMP PDU. pb 0 host->controller, 2 inbound. */
static unsigned o_acl(unsigned handle, unsigned pb, const uint8_t *pdu, unsigned n, uint8_t *out) {
    out[0] = (uint8_t)(handle & 0xff);
    out[1] = (uint8_t)((handle >> 8) | (pb << 4));
    out[2] = (uint8_t)(n + 4);
    out[3] = 0;
    out[4] = (uint8_t)n;
    out[5] = 0;
    out[6] = 6;
    out[7] = 0;
    memcpy(out + 8, pdu, n);
    return n + 8;
}
#endif
