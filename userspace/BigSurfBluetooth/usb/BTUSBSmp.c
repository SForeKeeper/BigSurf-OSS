/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "BTUSBSmp.h"
#include <CommonCrypto/CommonCryptor.h>
#include <string.h>

void btusb_smp_wipe(void *p, size_t n) {
    volatile uint8_t *v = p;
    while (n--)
        *v++ = 0;
}
int btusb_smp_equal(const uint8_t *a, const uint8_t *b, size_t n) {
    unsigned d = 0;
    for (size_t i = 0; i < n; ++i)
        d |= (unsigned)(a[i] ^ b[i]);
    return d == 0;
}
static void reverse16(const uint8_t in[16], uint8_t out[16]) {
    for (unsigned i = 0; i < 16; ++i)
        out[i] = in[15 - i];
}
/* Part H 2.2.1: e is AES-128 with the most significant octet first; SMP
 * carries values least significant octet first, so swap around the cipher. */
static int aes(CCOperation op, const uint8_t k[16], const uint8_t in[16], uint8_t out[16]) {
    uint8_t key[16], block[16], result[16];
    size_t moved = 0;
    reverse16(k, key);
    reverse16(in, block);
    CCCryptorStatus s = CCCrypt(op, kCCAlgorithmAES, kCCOptionECBMode, key, sizeof(key), NULL, block,
                                sizeof(block), result, sizeof(result), &moved);
    int ok = s == kCCSuccess && moved == 16;
    if (ok)
        reverse16(result, out);
    btusb_smp_wipe(key, sizeof(key));
    btusb_smp_wipe(block, sizeof(block));
    btusb_smp_wipe(result, sizeof(result));
    return ok ? 0 : -1;
}
int btusb_smp_e(const uint8_t k[16], const uint8_t in[16], uint8_t out[16]) { return aes(kCCEncrypt, k, in, out); }
/* Part H 2.2.3: p1 = pres || preq || rat' || iat', p2 = padding || ia || ra. */
static void c1_pads(const uint8_t preq[7], const uint8_t pres[7], uint8_t iat, const uint8_t ia[6], uint8_t rat,
                    const uint8_t ra[6], uint8_t p1[16], uint8_t p2[16]) {
    p1[0] = iat;
    p1[1] = rat;
    memcpy(p1 + 2, preq, 7);
    memcpy(p1 + 9, pres, 7);
    memcpy(p2, ra, 6);
    memcpy(p2 + 6, ia, 6);
    memset(p2 + 12, 0, 4);
}
int btusb_smp_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
                 uint8_t iat, const uint8_t ia[6], uint8_t rat, const uint8_t ra[6], uint8_t out[16]) {
    uint8_t p1[16], p2[16], t[16];
    c1_pads(preq, pres, iat, ia, rat, ra, p1, p2);
    for (unsigned i = 0; i < 16; ++i)
        t[i] = (uint8_t)(r[i] ^ p1[i]);
    int rc = aes(kCCEncrypt, k, t, t);
    for (unsigned i = 0; !rc && i < 16; ++i)
        t[i] = (uint8_t)(t[i] ^ p2[i]);
    if (!rc)
        rc = aes(kCCEncrypt, k, t, out);
    btusb_smp_wipe(t, sizeof(t));
    return rc;
}
int btusb_smp_c1_inverse(const uint8_t k[16], const uint8_t confirm[16], const uint8_t preq[7],
                         const uint8_t pres[7], uint8_t iat, const uint8_t ia[6], uint8_t rat,
                         const uint8_t ra[6], uint8_t r[16]) {
    uint8_t p1[16], p2[16], t[16];
    c1_pads(preq, pres, iat, ia, rat, ra, p1, p2);
    int rc = aes(kCCDecrypt, k, confirm, t);
    for (unsigned i = 0; !rc && i < 16; ++i)
        t[i] = (uint8_t)(t[i] ^ p2[i]);
    if (!rc)
        rc = aes(kCCDecrypt, k, t, t);
    for (unsigned i = 0; !rc && i < 16; ++i)
        r[i] = (uint8_t)(t[i] ^ p1[i]);
    btusb_smp_wipe(t, sizeof(t));
    return rc;
}
int btusb_smp_ah(const uint8_t irk[16], const uint8_t r[3], uint8_t out[3]) {
    uint8_t t[16] = {r[0], r[1], r[2]};
    int rc = aes(kCCEncrypt, irk, t, t);
    if (!rc)
        memcpy(out, t, 3);
    btusb_smp_wipe(t, sizeof(t));
    return rc;
}
int btusb_smp_rpa_matches(const uint8_t irk[16], const uint8_t a[6]) {
    uint8_t hash[3];
    return !btusb_smp_ah(irk, a + 3, hash) && btusb_smp_equal(hash, a, 3);
}
/* Part H 2.2.4: r' = r1' || r2', the least significant 64 bits of each, with
 * r2' in the least significant half. */
int btusb_smp_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16]) {
    uint8_t t[16];
    memcpy(t, r2, 8);
    memcpy(t + 8, r1, 8);
    int rc = aes(kCCEncrypt, k, t, out);
    btusb_smp_wipe(t, sizeof(t));
    return rc;
}
enum btusb_smp_method btusb_smp_legacy_method(unsigned initIo, unsigned respIo, unsigned initOob, unsigned respOob,
                                              unsigned initAuth, unsigned respAuth) {
    /* Table 2.8 for LE legacy pairing: rows responder, columns initiator. */
    static const uint8_t table[5][5] = {
        /* DisplayOnly    */ {0, 0, 1, 0, 1},
        /* DisplayYesNo   */ {0, 0, 1, 0, 1},
        /* KeyboardOnly   */ {1, 1, 1, 0, 1},
        /* NoInputNoOutput*/ {0, 0, 0, 0, 0},
        /* KeyboardDisplay*/ {1, 1, 1, 0, 1},
    };
    if (initOob == 1 && respOob == 1)
        return BTUSB_SMP_OOB;
    if (!((initAuth | respAuth) & BTUSB_SMP_AUTH_MITM))
        return BTUSB_SMP_JUST_WORKS;
    if (initIo > 4 || respIo > 4)
        return BTUSB_SMP_INVALID;
    return table[respIo][initIo] ? BTUSB_SMP_PASSKEY : BTUSB_SMP_JUST_WORKS;
}
