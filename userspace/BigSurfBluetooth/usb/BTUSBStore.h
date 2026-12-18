/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Root-only bridge state under a private directory (production:
 * /Library/Application Support/BigSurf/Bluetooth/state, mode 0700). Every
 * path component is opened with O_NOFOLLOW from "/" and must be owned by
 * root or the effective user and not group/other writable; the state
 * directory and its files must be owned by the effective user, mode
 * 0700/0600, single-link, with no extended ACL allow entry (the checks of
 * userspace/BigSurfSupplicant/SecretStore.c). Files hold no key material:
 * the static random address, the controller's public address and the
 * Flex keyboard's address with its bond state.
 */
#ifndef BIGSURF_BTUSB_STORE_H
#define BIGSURF_BTUSB_STORE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BTUSB_STATE_ROOT "/Library/Application Support/BigSurf/Bluetooth"
#define BTUSB_STATE_SUBDIR "state"
#define BTUSB_STORE_RANDOM "static-random-address"
#define BTUSB_STORE_PUBLIC "controller-address"
#define BTUSB_STORE_KEYBOARD "flex-keyboard"
/* #703: "<address> <handle> ...": the keyboard's HID input report handles. */
#define BTUSB_STORE_KEYBOARD_REPORTS "flex-keyboard-reports"

/* Opens (creating if absent, mode 0700) root/state. Returns an fd or -1. */
int btusb_store_open(const char *root);
/* Reads at most capacity-1 bytes of a private 0600 file into a NUL-terminated
 * string. Returns 0, or -1 if absent/invalid (*absent set when absent). */
int btusb_store_read(int dir, const char *name, char *text, size_t capacity, int *absent);
/* Atomic replace through a 0600 temporary and rename. Returns 0 or -1. */
int btusb_store_write(int dir, const char *name, const char *text);
int btusb_store_remove(int dir, const char *name);

/* "XX:XX:XX:XX:XX:XX" (most significant octet first) <-> wire order. */
void btusb_address_text(const uint8_t a[6], char out[18]);
int btusb_address_parse(const char *s, uint8_t a[6]);
/* Core Vol 6 Part B 1.3.2.1 static random address. */
int btusb_static_random_valid(const uint8_t a[6]);
void btusb_static_random_generate(uint8_t a[6]);

/* Loads the persistent static random address, creating it once if absent.
 * An invalid file is replaced. *how is "reused", "created" or "replaced". */
int btusb_store_random_address(int dir, uint8_t a[6], const char **how);

struct btusb_keyboard_record {
    int valid, stale;
    uint8_t address[6], type; /* type 0 public, 1 random */
    /* A complete status-0x06/disconnect-0x16 event authorizes one automatic
     * connection request. It is persisted across a bridge restart and cleared
     * atomically before that request starts; no key material is stored. */
    int repairReady;
};
int btusb_store_load_keyboard(int dir, struct btusb_keyboard_record *r);
int btusb_store_save_keyboard(int dir, const struct btusb_keyboard_record *r);

#ifdef __cplusplus
}
#endif
#endif
