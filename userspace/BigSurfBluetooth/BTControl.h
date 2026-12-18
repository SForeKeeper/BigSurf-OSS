/* SPDX-License-Identifier: GPL-2.0-or-later */
/* bigsurf-btctl core: CLI, session and HCI validation over an injected IOKit boundary. */
#ifndef BIGSURF_BT_CONTROL_H
#define BIGSURF_BT_CONTROL_H
#include "BTAbi.h"
#include <stdio.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef int bsbt_ioreturn; /* IOReturn, kept CF/IOKit-header free */

enum bsbt_prop_kind { BSBT_PROP_BOOL, BSBT_PROP_NUMBER, BSBT_PROP_STRING, BSBT_PROP_DATA, BSBT_PROP_OTHER };
#define BSBT_PROP_NAME 96
#define BSBT_PROP_STRING_MAX 160
#define BSBT_PROP_DATA_MAX 272
#define BSBT_PROP_MAX 160
struct bsbt_prop {
    char name[BSBT_PROP_NAME];
    enum bsbt_prop_kind kind;
    uint64_t number;
    char string[BSBT_PROP_STRING_MAX];
    uint8_t data[BSBT_PROP_DATA_MAX];
    size_t dataLength; /* full length; at most BSBT_PROP_DATA_MAX bytes are stored */
};

/*
 * IOKit boundary. The production implementation is BTIOKit.c; tests inject a
 * scripted kernel model. One connection at most is owned by the boundary.
 */
struct bsbt_io {
    void *ctx;
    unsigned (*euid)(void *ctx);
    /* Exactly one BSBT_SERVICE_CLASS service must match. */
    bsbt_ioreturn (*open)(void *ctx, uint32_t type);
    /* Idempotent: unmaps the queue, closes the connection (kernel unbinds), frees the port. */
    void (*close)(void *ctx);
    bsbt_ioreturn (*call)(void *ctx, uint32_t selector, const void *input, size_t inputSize,
                          void *output, size_t *outputSize);
    /* Maps memory type 0 and registers notification type 0. */
    bsbt_ioreturn (*map_queue)(void *ctx);
    /* 1: record copied, 0: queue empty, <0: queue failure. */
    int (*dequeue)(void *ctx, uint8_t *buffer, uint32_t *size);
    /* Block for at most ms or until a queue notification arrives. */
    void (*wait)(void *ctx, unsigned ms);
    uint64_t (*now_ms)(void *ctx);
    int (*interrupted)(void *ctx);
    /* Registry read of the single service, no user client involved. keys==NULL
     * reads every property; otherwise only the named keys (absent ones are
     * skipped), which avoids serializing the embedded firmware personality data. */
    int (*read_properties)(void *ctx, const char *const *keys, size_t keyCount, struct bsbt_prop *props,
                           size_t capacity, size_t *count);
    int (*class_present)(void *ctx, const char *className);
    /* Narrow root daemon control, not an IOKit binding or arbitrary HCI API.
     * Returns a BSBT_EXIT_* result and a bounded operator-readable reply. */
    int (*flex_control)(void *ctx, unsigned operation, unsigned value, char *reply, size_t capacity);
};
#define BSBT_FLEX_SOCKET "/var/run/bigsurf-btusb-control.sock"
#define BSBT_FLEX_CONTROL_LATENCY 1u
#define BSBT_FLEX_CONTROL_HONOR_PEER 2u
#define BSBT_FLEX_CONTROL_STATUS 3u
#define BSBT_FLEX_CONTROL_REPLY 256u
#define BSBT_FLEX_CONTROL_TIMEOUT_MS 4000u

enum {
    BSBT_EXIT_OK = 0,
    BSBT_EXIT_USAGE = 1,
    BSBT_EXIT_NOT_ROOT = 2,
    BSBT_EXIT_TRANSPORT = 3,
    BSBT_EXIT_PROTOCOL = 4,
    BSBT_EXIT_TIMEOUT = 5,
    BSBT_EXIT_HCI = 6
};

#define BSBT_KERNEL_COMMAND_DEADLINE_MS 2000u /* Controller.cpp submit responseDeadline */
#define BSBT_MIN_TIMEOUT_MS 2500u
#define BSBT_MAX_TIMEOUT_MS 30000u
#define BSBT_DEFAULT_TIMEOUT_MS 5000u
#define BSBT_DEFAULT_RESET_TIMEOUT_MS 8000u /* worker send(): 3 s wait, then teardown publishes state */
#define BSBT_MAX_EVENT_SECONDS 600u
#define BSBT_BIND_ATTEMPTS 20u
#define BSBT_SUBMIT_ATTEMPTS 40u
#define BSBT_RETRY_DELAY_MS 50u
#define BSBT_WAIT_SLICE_MS 50u
/* Radio smoke tests: one binding, HCI Reset first, bounded radio window. */
#define BSBT_LE_SCAN_DEFAULT_SECONDS 10u
#define BSBT_LE_SCAN_MAX_SECONDS 30u
#define BSBT_INQUIRY_DEFAULT_SECONDS 10u
#define BSBT_INQUIRY_MAX_SECONDS 30u
#define BSBT_INQUIRY_MARGIN_MS 3000u    /* wait past Inquiry_Length for Inquiry Complete */
#define BSBT_ADVERTISE_DEFAULT_SECONDS 20u
#define BSBT_ADVERTISE_MAX_SECONDS 60u
#define BSBT_ADV_NAME_MAX 26u           /* 31 AD bytes - Flags (3) - name header (2) */
#define BSBT_ADV_DEFAULT_NAME "BigSurf-BT"

int bsbt_main(const struct bsbt_io *io, int argc, char **argv, FILE *out, FILE *err);

/* Pure helpers, exposed for tests. */
int bsbt_parse_hex_bytes(const char *text, uint8_t *out, size_t capacity, size_t *length);
const char *bsbt_hci_version_name(uint8_t version);
const char *bsbt_ioreturn_name(bsbt_ioreturn result);
/* Inquiry_Length in 1.28 s units for a duration, rounded, 1..23 for 1..30 s. */
uint8_t bsbt_inquiry_length(unsigned seconds);

#ifdef __cplusplus
}
#endif
#endif
