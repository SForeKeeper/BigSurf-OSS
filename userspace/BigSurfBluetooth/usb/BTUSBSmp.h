/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * LE legacy pairing primitives (Bluetooth Core v5.4 Vol 3 Part H 2.2):
 * e (AES-128), c1 (confirm value generation), s1 (STK generation), and the
 * legacy association-model table (Part H 2.3.5.1, Table 2.8).
 *
 * All 128-bit values and addresses use SMP wire order (least significant
 * octet first), the same convention as Linux net/bluetooth/smp.c. AES runs
 * through CommonCrypto (CCCrypt, AES-128 ECB, one block).
 */
#ifndef BIGSURF_BTUSB_SMP_H
#define BIGSURF_BTUSB_SMP_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BTUSB_SMP_PAIRING_REQUEST 0x01u
#define BTUSB_SMP_PAIRING_RESPONSE 0x02u
#define BTUSB_SMP_PAIRING_CONFIRM 0x03u
#define BTUSB_SMP_PAIRING_RANDOM 0x04u
#define BTUSB_SMP_PAIRING_FAILED 0x05u
#define BTUSB_SMP_ENCRYPTION_INFO 0x06u
#define BTUSB_SMP_CENTRAL_IDENT 0x07u
#define BTUSB_SMP_IDENTITY_INFO 0x08u
#define BTUSB_SMP_IDENTITY_ADDR 0x09u
#define BTUSB_SMP_SIGNING_INFO 0x0au
#define BTUSB_SMP_SECURITY_REQUEST 0x0bu

#define BTUSB_SMP_AUTH_BONDING 0x01u
#define BTUSB_SMP_AUTH_MITM 0x04u
#define BTUSB_SMP_AUTH_SC 0x08u
#define BTUSB_SMP_AUTH_KEYPRESS 0x10u
#define BTUSB_SMP_AUTH_CT2 0x20u
#define BTUSB_SMP_DIST_ENC 0x01u
#define BTUSB_SMP_DIST_ID 0x02u
#define BTUSB_SMP_DIST_SIGN 0x04u
#define BTUSB_SMP_DIST_LEGACY (BTUSB_SMP_DIST_ENC | BTUSB_SMP_DIST_ID | BTUSB_SMP_DIST_SIGN)

/* Pairing Failed reasons (Part H 3.5.5). */
#define BTUSB_SMP_ERR_OOB_NOT_AVAILABLE 0x02u
#define BTUSB_SMP_ERR_AUTH_REQUIREMENTS 0x03u
#define BTUSB_SMP_ERR_CONFIRM_FAILED 0x04u
#define BTUSB_SMP_ERR_UNSPECIFIED 0x08u
#define BTUSB_SMP_ERR_ENC_KEY_SIZE 0x06u
#define BTUSB_SMP_ERR_INVALID_PARAMS 0x0au

/* IO capabilities (Part H 3.5.1). */
#define BTUSB_SMP_IO_DISPLAY_ONLY 0x00u
#define BTUSB_SMP_IO_DISPLAY_YESNO 0x01u
#define BTUSB_SMP_IO_KEYBOARD_ONLY 0x02u
#define BTUSB_SMP_IO_NO_INPUT_OUTPUT 0x03u
#define BTUSB_SMP_IO_KEYBOARD_DISPLAY 0x04u

enum btusb_smp_method { BTUSB_SMP_JUST_WORKS = 0, BTUSB_SMP_PASSKEY = 1, BTUSB_SMP_OOB = 2, BTUSB_SMP_INVALID = 3 };

/* Each returns 0 on success, -1 if CommonCrypto fails. */
int btusb_smp_e(const uint8_t k[16], const uint8_t in[16], uint8_t out[16]);
int btusb_smp_c1(const uint8_t k[16], const uint8_t r[16], const uint8_t preq[7], const uint8_t pres[7],
                 uint8_t iat, const uint8_t ia[6], uint8_t rat, const uint8_t ra[6], uint8_t out[16]);
/* The r for which c1(k, r, ...) == confirm. Legacy confirm values are
 * invertible whenever k is known (Just Works k = 0, or a known passkey). */
int btusb_smp_c1_inverse(const uint8_t k[16], const uint8_t confirm[16], const uint8_t preq[7],
                         const uint8_t pres[7], uint8_t iat, const uint8_t ia[6], uint8_t rat,
                         const uint8_t ra[6], uint8_t r[16]);
int btusb_smp_s1(const uint8_t k[16], const uint8_t r1[16], const uint8_t r2[16], uint8_t out[16]);
/* Part H 2.2.2 ah(k, r) = e(k, padding || r) mod 2^24 (Linux smp_ah). */
int btusb_smp_ah(const uint8_t irk[16], const uint8_t r[3], uint8_t out[3]);
/* 1 when the resolvable private address a (HCI byte order) was generated
 * from irk: hash a[0..2] == ah(irk, prand a[3..5]) (Linux smp_irk_matches). */
int btusb_smp_rpa_matches(const uint8_t irk[16], const uint8_t a[6]);
/* Legacy model from the initiator's and responder's IO capability, OOB
 * flags and MITM bits. */
enum btusb_smp_method btusb_smp_legacy_method(unsigned initIo, unsigned respIo, unsigned initOob, unsigned respOob,
                                              unsigned initAuth, unsigned respAuth);
/* Compare without early exit. */
int btusb_smp_equal(const uint8_t *a, const uint8_t *b, size_t n);
/* Zeroing the compiler cannot elide. */
void btusb_smp_wipe(void *p, size_t n);

#ifdef __cplusplus
}
#endif
#endif
