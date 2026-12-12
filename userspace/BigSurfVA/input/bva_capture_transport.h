/* SPDX-License-Identifier: MIT
 * #781 private GUI -> isolated encoder transport. Local little-endian hosts,
 * fixed 32-byte v1 records; no pixel bytes, paths, commands or variable lengths.
 * Child stdin receives FRAME; its original stdout sends READY/ACK. Diagnostic
 * stdout is redirected to stderr by the receiver before encoder startup.
 */
#ifndef BVA_CAPTURE_TRANSPORT_H
#define BVA_CAPTURE_TRANSPORT_H
#include <stdint.h>
#include "bva_capture_mach.h"
#define BVA_CAPTURE_MAGIC UINT32_C(0x31435642)
#define BVA_CAPTURE_VERSION 1
#define BVA_CAPTURE_FRAMES 300
#define BVA_CAPTURE_FRAME 1
#define BVA_CAPTURE_ACK 2
#define BVA_CAPTURE_READY 3
typedef struct {
    uint32_t magic;
    uint16_t version, kind;
    uint32_t sequence, surface_id;
    int64_t pts_value;
    int32_t pts_scale;
    uint32_t reserved;
} bva_capture_record;
typedef void (*bva_capture_release)(void *);
/* One outstanding sample. Cancellation/protocol errors do NOT release it;
 * only a valid corresponding ACK or observed consumer exit may release it. */
typedef struct {
    bva_capture_record frame, previous;
    void *owner;
    bva_capture_release release;
    uint32_t acknowledged;
    int pending, cancelled, exited;
} bva_capture_state;
void bva_capture_init(bva_capture_state *);
int bva_capture_offer(bva_capture_state *, bva_capture_record, void *, bva_capture_release);
int bva_capture_acknowledge(bva_capture_state *, bva_capture_record);
void bva_capture_cancel(bva_capture_state *);
void bva_capture_consumer_exit(bva_capture_state *);
bva_capture_record bva_capture_make(uint16_t kind, uint32_t sequence, uint32_t surface_id,
                                    int64_t pts_value, int32_t pts_scale);
int bva_capture_is_ready(bva_capture_record);
/* CLOCK_MONOTONIC seconds, same absolute deadline for every partial I/O. */
double bva_capture_now(void);
int bva_capture_nonblocking(int fd);
int bva_capture_read(int fd, bva_capture_record *, double deadline);
int bva_capture_write(int fd, const bva_capture_record *, double deadline);
/* Production receiver loop, used with a real encoder or a synthetic consumer.
 * It validates lookup/layout/order, retains lookup ownership through synchronous
 * consume(), and emits ACK only after consume returns successfully. */
typedef int (*bva_capture_consume)(IOSurfaceRef, int64_t, int32_t, void *);
int bva_capture_receive(int input, int acknowledgments, bva_capture_channel *, double deadline,
                        bva_capture_consume consume, void *context);
#endif
