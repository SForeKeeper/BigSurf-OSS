/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "BTUSBFlexChannel.h"
#include "BTUSBStore.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

void btusb_flex_channel_init(struct btusb_flex_channel *c) {
    memset(c, 0, sizeof(*c));
    c->slowMs = BTUSB_FLEX_CHANNEL_SLOW_MS;
    c->deadlineMs = BTUSB_FLEX_CHANNEL_DEADLINE_MS;
    c->retryMs = BTUSB_FLEX_CHANNEL_RETRY_MS;
}
enum btusb_flex_channel_gate btusb_flex_channel_gate(const struct btusb_flex_channel *c, uint64_t now,
                                                     uint64_t *waitMs) {
    if (waitMs)
        *waitMs = 0;
    if (c->inflightSince)
        return BTUSB_FLEX_CHANNEL_BUSY;
    if (c->abandoned)
        return BTUSB_FLEX_CHANNEL_ABANDONED;
    if (now < c->notBefore) {
        if (waitMs)
            *waitMs = c->notBefore - now;
        return BTUSB_FLEX_CHANNEL_LATER;
    }
    return BTUSB_FLEX_CHANNEL_GO;
}
static void strike(struct btusb_flex_channel *c, uint64_t now) {
    if (++c->strikes >= BTUSB_FLEX_CHANNEL_STRIKES)
        c->abandoned = 1;
    else
        c->notBefore = now + c->retryMs;
}
void btusb_flex_channel_begin(struct btusb_flex_channel *c, uint64_t now) {
    c->inflightSince = now ? now : 1;
    c->inflightStruck = 0;
    ++c->token;
}
int btusb_flex_channel_end(struct btusb_flex_channel *c, uint64_t now, int result) {
    if (!c->inflightSince)
        return 0;
    uint64_t ms = now - c->inflightSince;
    int already = c->inflightStruck;
    c->inflightSince = 0;
    c->inflightStruck = 0;
    if (already)
        return 0;
    if (ms >= c->slowMs || (unsigned)result == BTUSB_FLEX_CHANNEL_TIMEOUT ||
        (unsigned)result == BTUSB_FLEX_CHANNEL_NOT_RESPONDING) {
        strike(c, now);
        return 1;
    }
    if (!result) { /* a fast answer: the channel is healthy again */
        c->strikes = 0;
        c->notBefore = 0;
    }
    return 0;
}
int btusb_flex_channel_overdue(struct btusb_flex_channel *c, uint64_t now) {
    if (!c->inflightSince || c->inflightStruck || now - c->inflightSince < c->deadlineMs)
        return 0;
    c->inflightStruck = 1;
    strike(c, now);
    return 1;
}
void btusb_flex_channel_reattached(struct btusb_flex_channel *c) {
    c->strikes = 0;
    c->abandoned = 0;
    c->notBefore = 0;
}
int btusb_flex_channel_load(struct btusb_flex_channel *c, int dir, uint64_t boot, uint64_t now) {
    char text[160];
    int absent = 0;
    if (dir < 0 || btusb_store_read(dir, BTUSB_STORE_FLEX_CHANNEL, text, sizeof(text), &absent))
        return 0;
    unsigned version = 0, strikes = 0;
    int abandoned = 0, struck = 0;
    uint64_t b = 0, notBefore = 0, since = 0;
    if (sscanf(text, "%u %" SCNu64 " %u %d %" SCNu64 " %" SCNu64 " %d", &version, &b, &strikes, &abandoned,
               &notBefore, &since, &struck) != 7 ||
        version != 1 || b != boot || strikes > BTUSB_FLEX_CHANNEL_STRIKES)
        return 0;
    c->strikes = strikes;
    c->abandoned = abandoned != 0;
    c->notBefore = notBefore;
    c->inflightSince = 0;
    c->inflightStruck = 0;
    if (!since)
        return 0;
    /* The previous bridge stopped with this request out: the #790 loop. */
    if (!struck)
        strike(c, now);
    return 1;
}
int btusb_flex_channel_save(const struct btusb_flex_channel *c, int dir, uint64_t boot) {
    if (dir < 0)
        return -1;
    char text[160];
    (void)snprintf(text, sizeof(text), "1 %" PRIu64 " %u %d %" PRIu64 " %" PRIu64 " %d\n", boot, c->strikes,
                   c->abandoned, c->notBefore, c->inflightSince, c->inflightStruck);
    return btusb_store_write(dir, BTUSB_STORE_FLEX_CHANNEL, text);
}
int btusb_flex_channel_busy(const struct btusb_flex_channel *c) { return c->inflightSince != 0; }
int btusb_flex_channel_issue(struct btusb_flex_channel *c, dispatch_queue_t queue, dispatch_queue_t requestQueue,
                             uint64_t (^now)(void), int (^call)(void), void (^overdue)(unsigned strikes),
                             void (^done)(int result, uint64_t ms, int struck, int late)) {
    uint64_t t0 = now();
    if (btusb_flex_channel_gate(c, t0, NULL) != BTUSB_FLEX_CHANNEL_GO)
        return -1;
    btusb_flex_channel_begin(c, t0);
    unsigned token = c->token;
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    c->deadline = timer;
    if (timer) {
        dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)c->deadlineMs * NSEC_PER_MSEC),
                                  DISPATCH_TIME_FOREVER, 10 * NSEC_PER_MSEC);
        dispatch_source_set_event_handler(timer, ^{
            if (c->token == token && btusb_flex_channel_overdue(c, now()))
                overdue(c->strikes);
        });
        dispatch_resume(timer);
    }
    dispatch_async(requestQueue, ^{
        int result = call();
        dispatch_async(queue, ^{
            uint64_t t1 = now();
            dispatch_source_t own = c->deadline;
            c->deadline = NULL;
            if (own) {
                dispatch_source_cancel(own);
                dispatch_release(own);
            }
            int late = c->inflightStruck;
            int struck = btusb_flex_channel_end(c, t1, result);
            done(result, t1 - t0, struck, late);
        });
    });
    return 0;
}
