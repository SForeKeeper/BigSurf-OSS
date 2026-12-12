// SPDX-License-Identifier: GPL-2.0-or-later
#include "BTUSBStall.h"
#include <stdio.h>

static void enter(struct btusb_stall_slot *slot, const char *site, uint64_t nowMs) {
    uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    if (seq & 1)
        return;
    atomic_store_explicit(&slot->at, nowMs, memory_order_relaxed);
    atomic_store_explicit(&slot->site, site, memory_order_relaxed);
    atomic_store_explicit(&slot->seq, seq + 1, memory_order_release);
}
static void leave(struct btusb_stall_slot *slot) {
    uint64_t seq = atomic_load_explicit(&slot->seq, memory_order_relaxed);
    if (seq & 1)
        atomic_store_explicit(&slot->seq, seq + 1, memory_order_release);
}
/* 1: inside since *at at *site, entry *seq. 0: outside (entry *seq is the
 * last one that left). */
static int read_slot(struct btusb_stall_slot *slot, uint64_t *seq, uint64_t *at, const char **site) {
    for (;;) {
        uint64_t before = atomic_load_explicit(&slot->seq, memory_order_acquire);
        *at = atomic_load_explicit(&slot->at, memory_order_relaxed);
        *site = atomic_load_explicit(&slot->site, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (atomic_load_explicit(&slot->seq, memory_order_relaxed) == before) {
            *seq = before;
            return (int)(before & 1);
        }
    }
}
void btusb_stall_enter_handler(struct btusb_stall *s, const char *site, uint64_t nowMs) { enter(&s->handler, site, nowMs); }
void btusb_stall_leave_handler(struct btusb_stall *s) { leave(&s->handler); }
void btusb_stall_enter_call(struct btusb_stall *s, const char *site, uint64_t nowMs) { enter(&s->call, site, nowMs); }
void btusb_stall_leave_call(struct btusb_stall *s) { leave(&s->call); }

int btusb_stall_check(struct btusb_stall *s, uint64_t nowMs, unsigned thresholdMs, char *line, size_t capacity) {
    uint64_t seq, at;
    const char *site;
    int inside = read_slot(&s->handler, &seq, &at, &site);
    if (s->reportedSeq && (!inside || seq != s->reportedSeq)) {
        snprintf(line, capacity, "core stall ended after about %llu ms in %s",
                 (unsigned long long)(nowMs - s->reportedAt), s->reportedSite ? s->reportedSite : "?");
        s->reportedSeq = 0;
        s->reportedSite = NULL;
        return 1;
    }
    if (!inside || seq == s->reportedSeq || nowMs < at || nowMs - at < thresholdMs)
        return 0;
    uint64_t callSeq, callAt;
    const char *call;
    int inCall = read_slot(&s->call, &callSeq, &callAt, &call);
    if (inCall && callAt >= at)
        snprintf(line, capacity, "core stalled %llu ms in %s: %s for %llu ms", (unsigned long long)(nowMs - at),
                 site ? site : "?", call ? call : "?", (unsigned long long)(nowMs - callAt));
    else
        snprintf(line, capacity, "core stalled %llu ms in %s: no kernel call marked", (unsigned long long)(nowMs - at),
                 site ? site : "?");
    s->reportedSeq = seq;
    s->reportedAt = at;
    s->reportedSite = site;
    return 1;
}
