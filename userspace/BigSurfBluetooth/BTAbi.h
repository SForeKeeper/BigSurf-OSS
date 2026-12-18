/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * C view of the BigSurfBluetooth administrator packet ABI.
 *
 * The wire layouts (bigsurfbt::Status, SubmitHeader, RecordHeader) exist only
 * in kexts/BigSurfBluetooth/RuntimeCore.hpp. BTAbiBridge.cpp includes that
 * header and is the only code that reads or writes those layouts; it also
 * static_asserts every constant below against the kernel definitions, so a
 * kernel ABI change fails the userspace build instead of silently diverging.
 *
 * Selectors, the memory type and the notification type are literals in
 * kexts/BigSurfBluetooth/UserClient.cpp (the kernel header does not name them).
 */
#ifndef BIGSURF_BT_ABI_H
#define BIGSURF_BT_ABI_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BSBT_SERVICE_CLASS "BigSurfBluetooth"
#define BSBT_DIAGNOSTIC_CLASS "BigSurfBE201Bluetooth"
#define BSBT_ABI_VERSION 1u            /* also the IOServiceOpen user-client type */
#define BSBT_MAX_PACKET 4084u
#define BSBT_MAX_IN_FLIGHT 1u
#define BSBT_STATUS_SIZE 32u
#define BSBT_SUBMIT_HEADER_SIZE 32u
#define BSBT_RECORD_HEADER_SIZE 40u
#define BSBT_MAX_RECORD (BSBT_RECORD_HEADER_SIZE + BSBT_MAX_PACKET)
#define BSBT_MAX_SUBMIT (BSBT_SUBMIT_HEADER_SIZE + BSBT_MAX_PACKET)

/* UserClient.cpp externalMethod selectors. */
#define BSBT_SELECTOR_STATUS 0u   /* out: Status (unbound allowed) */
#define BSBT_SELECTOR_BIND 1u     /* exclusive producer; unbind is close */
#define BSBT_SELECTOR_SUBMIT 2u   /* in: SubmitHeader + packet */
#define BSBT_SELECTOR_POWER 3u    /* in: uint32_t 0 or 1 (no binding needed) */
#define BSBT_MEMORY_QUEUE 0u      /* clientMemoryForType: IOSharedDataQueue */
#define BSBT_NOTIFY_QUEUE 0u      /* registerNotificationPort type */

enum { BSBT_PACKET_COMMAND = 1, BSBT_PACKET_ACL = 2, BSBT_PACKET_SCO = 3, BSBT_PACKET_EVENT = 4, BSBT_PACKET_ISO = 5 };
enum { BSBT_RECORD_PACKET = 1, BSBT_RECORD_TX_COMPLETE = 2, BSBT_RECORD_STATE_CHANGED = 3 };
enum {
    BSBT_STATE_STOPPED = 0, BSBT_STATE_STARTING = 1, BSBT_STATE_ONLINE = 2, BSBT_STATE_SUSPENDING = 3,
    BSBT_STATE_SUSPENDED = 4, BSBT_STATE_RECOVERING = 5, BSBT_STATE_FAILED = 6, BSBT_STATE_STOPPING = 7
};

/* Decoded values, not wire layouts. */
struct bsbt_status_view {
    uint32_t abiVersion, state;
    uint64_t generation;
    uint32_t writableSlots, commandCredits, nativeAdapterBound, lastError;
};
struct bsbt_record_view {
    uint32_t kind;
    uint64_t generation, token;
    uint32_t type, length, status;
    const uint8_t *data; /* points into the caller's record buffer */
};

enum {
    BSBT_ABI_OK = 0,
    BSBT_ABI_SHORT = -1,
    BSBT_ABI_VERSION_MISMATCH = -2,
    BSBT_ABI_RESERVED = -3,
    BSBT_ABI_KIND = -4,
    BSBT_ABI_LENGTH = -5,
    BSBT_ABI_TYPE = -6,
    BSBT_ABI_FRAMING = -7,
    BSBT_ABI_FIELD = -8,
    BSBT_ABI_ARGUMENT = -9
};

/* Writes SubmitHeader+packet; validates outbound framing with the kernel's
 * own bigsurfbt::packetLength. */
int bsbt_encode_submit(uint8_t *out, size_t capacity, size_t *written, uint32_t type,
                       uint64_t generation, uint64_t token, const uint8_t *packet, size_t length);
int bsbt_decode_status(const void *bytes, size_t size, struct bsbt_status_view *status);
/* Validates one dequeued IOSharedDataQueue entry exactly. */
int bsbt_decode_record(const uint8_t *bytes, size_t size, struct bsbt_record_view *record);
const char *bsbt_state_name(uint32_t state);
const char *bsbt_abi_error(int code);

#ifdef __cplusplus
}
#endif
#endif
