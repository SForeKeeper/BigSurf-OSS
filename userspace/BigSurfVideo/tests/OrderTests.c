// #963: the presentation-order counts (vt/bsv_order.c) against a model player. The stream is the lock-screen
// wallpaper's as its player feeds it: hierarchical B, groups of 16 at 240 pictures a second for 32 pictures, then the
// 120/s sub-layers for 8, then the 60/s sub-layers (decode order 16n, 16n-8, 16n-12, 16n-4 in 1/240 s). The model
// player takes pictures from a pool of 15 surfaces, holds 14 and shows the earliest; the counts must say what the model
// did: nothing for presentation order, every decode-order reversal when it shows pictures as they arrive, and its
// repeats, drops, seeks and immediate surface reuse.
#include "../vt/bsv_order.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

enum { STREAM = 33 + 8 + 4 * 40, POOL = 15, HOLD = 14, FIRST_ID = 100 };
static int64_t g_pts[STREAM];

static int64_t us(int units) { return ((int64_t)units * 1000000 + 120) / 240; }

static void make_stream(void)
{
    static const int full[16] = { 16, 8, 4, 2, 1, 3, 6, 5, 7, 12, 10, 9, 11, 14, 13, 15 };
    static const int half[8] = { 16, 8, 4, 2, 6, 12, 10, 14 };
    static const int quarter[4] = { 16, 8, 4, 12 };
    int n = 0, base = 0;
    g_pts[n++] = 0;
    for (int g = 0; g < 2; g++, base += 16) for (int i = 0; i < 16; i++) g_pts[n++] = us(base + full[i]);
    for (int i = 0; i < 8; i++) g_pts[n++] = us(base + half[i]);
    for (base += 16; n < STREAM; base += 16) for (int i = 0; i < 4; i++) g_pts[n++] = us(base + quarter[i]);
}

// The model: a pool that hands out the surface freed longest ago, and the pictures the player holds.
typedef struct { uint32_t surface; int64_t pts; } held;
typedef struct {
    bsv_order o;
    uint32_t free_ids[POOL]; int nfree;
    held q[POOL]; int nq;
} model;

static void model_init(model *m)
{
    bsv_order_init(&m->o);
    m->nfree = POOL; m->nq = 0;
    for (int i = 0; i < POOL; i++) m->free_ids[i] = FIRST_ID + (uint32_t)i;
}
static uint32_t pool_take(model *m)
{
    const uint32_t id = m->free_ids[0];
    memmove(m->free_ids, m->free_ids + 1, (size_t)--m->nfree * sizeof m->free_ids[0]);
    return id;
}
static void pool_give(model *m, uint32_t id) { m->free_ids[m->nfree++] = id; }
static void pool_give_first(model *m, uint32_t id)
{
    memmove(m->free_ids + 1, m->free_ids, (size_t)m->nfree++ * sizeof m->free_ids[0]);
    m->free_ids[0] = id;
}
static uint32_t decode(model *m, uint32_t sample, int64_t pts)
{
    const uint32_t id = pool_take(m);
    bsv_order_emit(&m->o, id, sample, pts);
    m->q[m->nq++] = (held){ id, pts };
    return id;
}
static held take_earliest(model *m)
{
    int at = 0;
    for (int i = 1; i < m->nq; i++) if (m->q[i].pts < m->q[at].pts) at = i;
    const held h = m->q[at];
    m->q[at] = m->q[--m->nq];
    return h;
}
// The player shows its earliest picture (the plugin's read), then gives the surface back.
static held show_earliest(model *m)
{
    const held h = take_earliest(m);
    CHECK(bsv_order_read(&m->o, h.surface, NULL) == 1, "surface %u not known", h.surface);
    pool_give(m, h.surface);
    return h;
}

static void presentation_order(void)
{
    model m; model_init(&m);
    bsv_order_reset(&m.o);                                   // the session's first sample carries the reset
    for (uint32_t i = 0; i < STREAM; i++) {
        if (m.nq == HOLD) show_earliest(&m);
        decode(&m, i, g_pts[i]);
    }
    CHECK(bsv_order_queued(&m.o) == HOLD, "queued %u", bsv_order_queued(&m.o));
    while (m.nq) show_earliest(&m);
    const bsv_order *o = &m.o;
    CHECK(o->emitted == STREAM && o->shown == STREAM, "emitted %u shown %u", o->emitted, o->shown);
    CHECK(o->back == 0 && o->back_us == 0, "presentation order: %u steps back, %lld us", o->back, (long long)o->back_us);
    CHECK(o->repeats == 0 && o->unread == 0 && o->late_epoch == 0 && o->untimed == 0 && bsv_order_queued(o) == 0,
          "repeats %u unread %u late %u untimed %u queued %u", o->repeats, o->unread, o->late_epoch, o->untimed, bsv_order_queued(o));
    CHECK(o->reorder == 15, "reorder %u (the group's last-decoded-first picture is 15 samples behind)", o->reorder);
    // A group's first-decoded picture waits for the 15 before it and for the queue to fill again.
    CHECK(o->hold_min == 0 && o->hold_max >= HOLD - 1 && o->hold_max < 2 * 16, "hold %u-%u", o->hold_min, o->hold_max);
    CHECK(o->epoch == 1, "epochs %u", o->epoch);
}

// Shown as they arrive: every time the stream's decode order goes back in time, a step back.
static void decode_order(void)
{
    model m; model_init(&m);
    bsv_order_reset(&m.o);
    uint32_t want = 0, pairs = 0; int64_t largest = 0;
    for (uint32_t i = 0; i < STREAM; i++) {
        decode(&m, i, g_pts[i]);
        show_earliest(&m);                                   // the only one held
        if (i && g_pts[i] < g_pts[i - 1]) {
            want++;
            if (g_pts[i - 1] - g_pts[i] > largest) largest = g_pts[i - 1] - g_pts[i];
            if (i > 1 && g_pts[i - 1] < g_pts[i - 2]) pairs++;
        }
    }
    const bsv_order *o = &m.o;
    CHECK(want >= 2 * 40 && pairs >= 40, "the stream has %u reversals, %u in a row", want, pairs);
    CHECK(o->back == want, "decode order: %u steps back, the stream has %u", o->back, want);
    CHECK(o->back_us == largest && largest >= us(8), "largest step %lld us, the stream's %lld", (long long)o->back_us, (long long)largest);
    CHECK(o->step[0].from_us == us(16) && o->step[0].to_us == us(8) && o->step[0].from_sample == 1 && o->step[0].to_sample == 2
          && o->step[0].surface == FIRST_ID + 2, "first step %lld>%lld samples %u>%u surface %u", (long long)o->step[0].from_us,
          (long long)o->step[0].to_us, o->step[0].from_sample, o->step[0].to_sample, o->step[0].surface);
    CHECK(o->step[1].from_sample == 2 && o->step[1].to_sample == 3, "second step samples %u>%u", o->step[1].from_sample, o->step[1].to_sample);
    CHECK(o->reorder == 0 && o->shown == STREAM && o->unread == 0 && o->hold_max == 0, "reorder %u shown %u unread %u hold max %u",
          o->reorder, o->shown, o->unread, o->hold_max);
    char text[512];
    CHECK(bsv_order_steps_text(o, text, sizeof text) > 0 && bsv_order_steps_text(o, text, 40) < 40, "steps text");
}

// A picture converted again for a later frame is a repeat; an older picture shown again after a newer one is also a
// step back.
static void repeats(void)
{
    model m; model_init(&m);
    uint32_t again = 0, last_surface = 0, older = 0;
    for (uint32_t i = 0; i < STREAM; i++) {
        if (m.nq == HOLD - 2) {                              // the player keeps the picture on show, and one more below
            const held h = take_earliest(&m);
            CHECK(bsv_order_read(&m.o, h.surface, NULL) == 1, "read");
            if (m.o.shown % 5 == 0) { CHECK(bsv_order_read(&m.o, h.surface, NULL) == 1, "read again"); again++; }
            if (m.o.shown == 20) older = last_surface;       // kept by the player: not back in the pool yet
            else if (last_surface) pool_give(&m, last_surface);
            last_surface = h.surface;
        }
        decode(&m, i, g_pts[i]);
    }
    CHECK(again > 10 && m.o.repeats == again && m.o.back == 0, "repeats %u of %u, %u steps back", m.o.repeats, again, m.o.back);
    CHECK(bsv_order_read(&m.o, older, NULL) == 1, "the kept picture");
    CHECK(m.o.repeats == again + 1 && m.o.back == 1 && m.o.back_us > 0, "an older picture again: repeats %u, steps back %u", m.o.repeats, m.o.back);
}

// The player drops a late picture unread (its surface is written again), and the pool lets an unread surface go.
static void drops(void)
{
    model m; model_init(&m);
    uint32_t dropped = 0;
    for (uint32_t i = 0; i < STREAM; i++) {
        if (m.nq == HOLD) {
            if (i % 9 == 0) { const held h = take_earliest(&m); pool_give(&m, h.surface); dropped++; }
            else show_earliest(&m);
        }
        decode(&m, i, g_pts[i]);
    }
    while (m.nq > 1) show_earliest(&m);
    CHECK(dropped > 10 && m.o.unread == dropped && m.o.back == 0, "unread %u of %u dropped, %u steps back", m.o.unread, dropped, m.o.back);
    CHECK(m.o.shown == STREAM - dropped - 1 && bsv_order_queued(&m.o) == 1, "shown %u queued %u", m.o.shown, bsv_order_queued(&m.o));
    CHECK(bsv_order_gone(&m.o, m.q[0].surface) == 1 && m.o.unread == dropped + 1 && bsv_order_queued(&m.o) == 0, "let go: unread %u", m.o.unread);
    CHECK(bsv_order_gone(&m.o, m.q[0].surface) == 0 && bsv_order_read(&m.o, m.q[0].surface, NULL) == 0, "gone twice");
    CHECK(bsv_order_read(&m.o, 7, NULL) == 0 && bsv_order_read(&m.o, 0, NULL) == 0, "a surface of no session");
}

// A loop to the clip's start: the player flushes what it holds and times begin again. Not a step back.
static void reset_to_earlier(void)
{
    model m; model_init(&m);
    bsv_order_reset(&m.o);
    for (uint32_t i = 0; i < 60; i++) {
        if (m.nq == HOLD) show_earliest(&m);
        decode(&m, i, g_pts[i]);
    }
    const held stale = take_earliest(&m);                   // the player still holds one picture of the old pass
    while (m.nq) { const held h = take_earliest(&m); pool_give(&m, h.surface); }
    bsv_order_reset(&m.o);
    for (uint32_t i = 0; i < 60; i++) {
        if (m.nq == HOLD) show_earliest(&m);
        decode(&m, 60 + i, g_pts[i]);
    }
    CHECK(m.o.back == 0 && m.o.late_epoch == 0 && m.o.epoch == 2, "after the loop: %u steps back, %u late, %u epochs", m.o.back, m.o.late_epoch, m.o.epoch);
    CHECK(m.o.unread == HOLD - 1, "flushed unread %u", m.o.unread);
    CHECK(bsv_order_read(&m.o, stale.surface, NULL) == 1 && m.o.late_epoch == 1 && m.o.back == 0, "old pass picture: late %u, back %u", m.o.late_epoch, m.o.back);
    show_earliest(&m);
    CHECK(m.o.back == 0, "the new pass goes on: %u steps back", m.o.back);
}

// The player gives a surface straight back and the next picture lands in it.
static void reuse_at_distance_one(void)
{
    model m; model_init(&m);
    bsv_order_pic p;
    uint32_t a = decode(&m, 0, g_pts[0]);
    take_earliest(&m); pool_give_first(&m, a);              // dropped unread
    uint32_t b = decode(&m, 1, g_pts[1]);
    CHECK(a == b && m.o.unread == 1, "same surface %u/%u, unread %u", a, b, m.o.unread);
    CHECK(bsv_order_read(&m.o, b, &p) == 1 && p.sample == 1 && p.pts_us == g_pts[1] && p.reads == 0, "read sample %u at %lld", p.sample, (long long)p.pts_us);
    take_earliest(&m); pool_give_first(&m, b);              // shown, then back
    uint32_t c = decode(&m, 2, g_pts[2]);
    CHECK(c == b && bsv_order_read(&m.o, c, &p) == 1 && p.sample == 2, "read sample %u", p.sample);
    CHECK(m.o.shown == 2 && m.o.repeats == 0 && m.o.unread == 1 && m.o.back == 1, "shown %u repeats %u unread %u back %u (66667 > 33333)",
          m.o.shown, m.o.repeats, m.o.unread, m.o.back);
    // A picture without a time is counted and not compared; a picture with no IOSurface is only counted.
    bsv_order_emit(&m.o, 500, 3, BSV_ORDER_NO_PTS);
    bsv_order_emit(&m.o, 0, 4, g_pts[4]);
    CHECK(bsv_order_read(&m.o, 500, NULL) == 1 && m.o.untimed == 1 && m.o.back == 1 && m.o.emitted == 5, "untimed %u back %u emitted %u", m.o.untimed, m.o.back, m.o.emitted);
}

// More surfaces in flight than slots: the oldest unread one gives way and counts as unread.
static void more_surfaces_than_slots(void)
{
    bsv_order o; bsv_order_init(&o);
    for (uint32_t i = 0; i < BSV_ORDER_SLOTS + 6; i++) bsv_order_emit(&o, 1000 + i, i, us((int)i));
    CHECK(o.unread == 6 && bsv_order_queued(&o) == BSV_ORDER_SLOTS, "unread %u queued %u", o.unread, bsv_order_queued(&o));
    CHECK(bsv_order_read(&o, 1000, NULL) == 0 && bsv_order_read(&o, 1006, NULL) == 1 && bsv_order_read(&o, 1007, NULL) == 1, "the oldest gave way");
    bsv_order_emit(&o, 2000, 100, us(100));                 // a read picture gives way before an unread one
    CHECK(o.unread == 6 && bsv_order_read(&o, 1006, NULL) == 0 && bsv_order_read(&o, 1008, NULL) == 1, "read picture gave way: unread %u", o.unread);
}

int main(void)
{
    make_stream();
    CHECK(g_pts[1] == 66667 && g_pts[2] == 33333 && g_pts[5] == 4167 && g_pts[17] == 133333 && g_pts[33] == 200000 && g_pts[36] == 141667
          && g_pts[41] == 266667 && g_pts[42] == 233333 && g_pts[43] == 216667 && g_pts[44] == 250000 && g_pts[45] == 333333,
          "the stream is not the wallpaper's");
    presentation_order();
    decode_order();
    repeats();
    drops();
    reset_to_earlier();
    reuse_at_distance_one();
    more_surfaces_than_slots();
    printf("OrderTests: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
