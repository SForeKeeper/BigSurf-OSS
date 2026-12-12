// #963: see bsv_order.h.
#include "bsv_order.h"

#include <stdio.h>
#include <string.h>

void bsv_order_init(bsv_order *o)
{
    memset(o, 0, sizeof *o);
    o->hold_min = UINT32_MAX;
}

void bsv_order_reset(bsv_order *o) { o->epoch++; }

static bsv_order_pic *find(bsv_order *o, uint32_t surface)
{
    if (!surface) return NULL;
    for (int i = 0; i < BSV_ORDER_SLOTS; i++)
        if (o->pic[i].surface == surface) return &o->pic[i];
    return NULL;
}

// The slot of a picture nobody can ask about any more is counted (never read: the player dropped it) and freed.
static void retire(bsv_order *o, bsv_order_pic *p)
{
    if (!p->reads) o->unread++;
    p->surface = 0;
}

void bsv_order_emit(bsv_order *o, uint32_t surface, uint32_t sample, int64_t pts_us)
{
    const uint32_t emit = o->emitted++;
    if (!surface) return;
    bsv_order_pic *p = find(o, surface);
    if (p) retire(o, p);
    else {
        // A free slot; with none, the oldest picture already read, else the oldest of all (more surfaces in flight
        // than slots: its read would no longer be recognised).
        bsv_order_pic *old = NULL;
        for (int i = 0; i < BSV_ORDER_SLOTS && !p; i++) {
            bsv_order_pic *q = &o->pic[i];
            if (!q->surface) p = q;
            else if (!old || (!!q->reads > !!old->reads) || (!q->reads == !old->reads && q->emit < old->emit)) old = q;
        }
        if (!p) { retire(o, old); p = old; }
    }
    *p = (bsv_order_pic){ .surface = surface, .sample = sample, .emit = emit, .epoch = o->epoch, .pts_us = pts_us };
}

int bsv_order_read(bsv_order *o, uint32_t surface, bsv_order_pic *pic)
{
    bsv_order_pic *p = find(o, surface);
    if (!p) return 0;
    if (pic) *pic = *p;
    const int first = !p->reads++;
    if (first) {
        o->shown++;
        const uint32_t hold = o->emitted - 1 - p->emit;
        if (hold < o->hold_min) o->hold_min = hold;
        if (hold > o->hold_max) o->hold_max = hold;
    } else {
        o->repeats++;
        if (o->have && o->last.surface == p->surface && o->last.emit == p->emit) return 1;   // the picture on show again
    }
    if (o->have && p->epoch < o->last.epoch) { o->late_epoch++; return 1; }
    const int same = o->have && p->epoch == o->last.epoch;
    if (!same) o->top = p->sample;
    else if (p->sample > o->top) o->top = p->sample;
    else if (o->top - p->sample > o->reorder) o->reorder = o->top - p->sample;
    if (p->pts_us == BSV_ORDER_NO_PTS) o->untimed++;
    else if (same && o->last.pts_us != BSV_ORDER_NO_PTS && p->pts_us < o->last.pts_us) {
        const int64_t d = o->last.pts_us - p->pts_us;
        if (o->back < BSV_ORDER_STEPS)
            o->step[o->back] = (bsv_order_step){ o->last.pts_us, p->pts_us, o->last.sample, p->sample, p->surface };
        o->back++;
        if (d > o->back_us) o->back_us = d;
    }
    o->have = 1;
    o->last = *p;
    return 1;
}

int bsv_order_gone(bsv_order *o, uint32_t surface)
{
    bsv_order_pic *p = find(o, surface);
    if (!p) return 0;
    retire(o, p);
    return 1;
}

uint32_t bsv_order_queued(const bsv_order *o)
{
    uint32_t n = 0;
    for (int i = 0; i < BSV_ORDER_SLOTS; i++) n += o->pic[i].surface && !o->pic[i].reads;
    return n;
}

size_t bsv_order_text(const bsv_order *o, char *out, size_t cap)
{
    const int n = snprintf(out, cap, "%u emitted, %u shown, %u steps back (largest %lld us), %u repeats, %u unread, %u queued,"
                           " reorder %u, hold %u-%u, %u epochs, %u late epoch, %u untimed",
                           o->emitted, o->shown, o->back, (long long)o->back_us, o->repeats, o->unread, bsv_order_queued(o),
                           o->reorder, o->shown ? o->hold_min : 0, o->hold_max, o->epoch, o->late_epoch, o->untimed);
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap ? cap - 1 : 0;
}

size_t bsv_order_steps_text(const bsv_order *o, char *out, size_t cap)
{
    size_t at = 0;
    if (cap) out[0] = 0;
    for (uint32_t i = 0; i < o->back && i < BSV_ORDER_STEPS && at + 1 < cap; i++) {
        const bsv_order_step *s = &o->step[i];
        const int n = snprintf(out + at, cap - at, " %lld>%lld us (samples %u>%u, surface %u)", (long long)s->from_us, (long long)s->to_us,
                               s->from_sample, s->to_sample, s->surface);
        if (n < 0 || (size_t)n >= cap - at) { out[at] = 0; break; }
        at += (size_t)n;
    }
    return at;
}
