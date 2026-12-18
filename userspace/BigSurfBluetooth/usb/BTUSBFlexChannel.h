/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * #790: requests on the Flex's wired pairing channel (045E:0C8F feature 0x70
 * and 0x56) run off the HID watcher's queue, each with a deadline, and a slow
 * channel backs off instead of being asked again at once.
 *
 * On 2026-11-18 the channel answered 0x70 in 9-16 s and then with
 * kIOReturnTimeout (0xe00002d6) after a 0x56 written with the keyboard's
 * Bluetooth link up; each bridge restart asked again 1 s after the match and
 * stalled again. A request slower than slowMs, or one that returns a timeout,
 * is a strike; so is one still out at deadlineMs, and one that was in flight
 * when the previous bridge process stopped (read back from the store). One
 * strike holds the next request back for retryMs; the second abandons the
 * channel until the cover is reattached, as Omarchy's autopair retries once
 * and then waits for the next attach (surface-pro-11-flex-autopair:116-127).
 * A fast answer clears the strikes.
 *
 * The state is touched only on the watcher's queue. The call itself runs on
 * a request queue: a request the kernel holds for seconds keeps neither the
 * watcher's queue nor the controller's queue waiting.
 */
#ifndef BIGSURF_BTUSB_FLEX_CHANNEL_H
#define BIGSURF_BTUSB_FLEX_CHANNEL_H
#include <dispatch/dispatch.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BTUSB_FLEX_CHANNEL_SLOW_MS 1000u
#define BTUSB_FLEX_CHANNEL_DEADLINE_MS 3000u
#define BTUSB_FLEX_CHANNEL_RETRY_MS 30000u
#define BTUSB_FLEX_CHANNEL_STRIKES 2u
#define BTUSB_FLEX_CHANNEL_TIMEOUT 0xe00002d6 /* kIOReturnTimeout */
#define BTUSB_FLEX_CHANNEL_NOT_RESPONDING 0xe00002ed /* kIOReturnNotResponding */
/* Store file: "1 <boot> <strikes> <abandoned> <notBefore> <inflightSince> <inflightStruck>". */
#define BTUSB_STORE_FLEX_CHANNEL "flex-pairing-channel"

struct btusb_flex_channel {
    unsigned slowMs, deadlineMs, retryMs; /* the defaults above; tests scale them */
    unsigned strikes;
    int abandoned;           /* no request until the cover is reattached */
    uint64_t notBefore;      /* CLOCK_MONOTONIC ms; no request before it */
    uint64_t inflightSince;  /* 0, or when the request in flight was issued */
    int inflightStruck;      /* the request in flight already counted (deadline) */
    unsigned token;          /* identifies the request in flight */
    void *deadline;          /* dispatch_source_t of the request in flight */
};
enum btusb_flex_channel_gate {
    BTUSB_FLEX_CHANNEL_GO = 0,
    BTUSB_FLEX_CHANNEL_BUSY,      /* a request is still out (the kernel queues a second behind it) */
    BTUSB_FLEX_CHANNEL_LATER,     /* backing off: *waitMs to go */
    BTUSB_FLEX_CHANNEL_ABANDONED, /* until btusb_flex_channel_reattached */
};
void btusb_flex_channel_init(struct btusb_flex_channel *c);
enum btusb_flex_channel_gate btusb_flex_channel_gate(const struct btusb_flex_channel *c, uint64_t now,
                                                     uint64_t *waitMs);
/* Bookkeeping, also used directly by tests with a scripted clock. */
void btusb_flex_channel_begin(struct btusb_flex_channel *c, uint64_t now);
/* The request answered with result (0 or an IOReturn). Returns 1 when this
 * answer struck (slow or a timeout); a request already struck at its
 * deadline does not strike again. */
int btusb_flex_channel_end(struct btusb_flex_channel *c, uint64_t now, int result);
/* Returns 1 when the request in flight passed its deadline now and struck. */
int btusb_flex_channel_overdue(struct btusb_flex_channel *c, uint64_t now);
/* The cover was physically reattached, or the channel device came anew: a
 * fresh channel. A request still in flight stays tracked. */
void btusb_flex_channel_reattached(struct btusb_flex_channel *c);
/* Persistence across bridge restarts within one boot (boot: kern.boottime in
 * microseconds). Load returns 1 when the previous bridge stopped while a
 * request was in flight; that request is a strike. Absent, unreadable or
 * another boot's state loads as a fresh channel. Save returns 0 or -1. */
int btusb_flex_channel_load(struct btusb_flex_channel *c, int dir, uint64_t boot, uint64_t now);
int btusb_flex_channel_save(const struct btusb_flex_channel *c, int dir, uint64_t boot);

/* Issues one request: call() runs on requestQueue and may block for
 * seconds. On queue: overdue(strikes) when it is still out at the deadline,
 * then done(result, ms, struck, late) when it answers (late: after the
 * deadline). The caller keeps c alive until done has run
 * (btusb_flex_channel_busy). Runs on queue; returns 0, or -1 when the gate is
 * not GO (nothing issued). */
int btusb_flex_channel_issue(struct btusb_flex_channel *c, dispatch_queue_t queue, dispatch_queue_t requestQueue,
                             uint64_t (^now)(void), int (^call)(void), void (^overdue)(unsigned strikes),
                             void (^done)(int result, uint64_t ms, int struck, int late));
int btusb_flex_channel_busy(const struct btusb_flex_channel *c);

#ifdef __cplusplus
}
#endif
#endif
