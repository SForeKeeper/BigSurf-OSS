// #963: the order in which a session's pictures are taken for display. The decoder emits in decode order and the
// player reorders by presentation time, so the order that matters is the one in which the pictures leave the player's
// queue: the first read of a picture's IOSurface by a command buffer of the same process (the Metal plugin reports
// it through BSVDecVT_API's shown). One bsv_order per session keeps, per pool surface, the picture last written there
// and counts what the reads say. No locking here: the caller serializes (bsv_dec_vt.c g_order_lock).
#pragma once

#include <stddef.h>
#include <stdint.h>

enum { BSV_ORDER_SLOTS = 64, BSV_ORDER_STEPS = 8 };
#define BSV_ORDER_NO_PTS INT64_MIN

// The picture in a pool surface: surface is its IOSurface ID (0: the slot is free), sample the session's decode-call
// index, emit the session's picture index, epoch the count of ResetDecoderBeforeDecoding samples up to it, reads how
// many command buffers have read it.
typedef struct { uint32_t surface, sample, emit, epoch, reads; int64_t pts_us; } bsv_order_pic;

// A read of a picture older than the one read before it.
typedef struct { int64_t from_us, to_us; uint32_t from_sample, to_sample, surface; } bsv_order_step;

typedef struct bsv_order {
    bsv_order_pic pic[BSV_ORDER_SLOTS];
    uint32_t epoch;         // ResetDecoderBeforeDecoding samples so far (a seek, a loop, a flush: times start over)
    uint32_t emitted;       // pictures written to a surface
    uint32_t shown;         // pictures read at least once
    uint32_t back;          // reads of a picture whose time is before the previously read picture's, same epoch
    int64_t back_us;        // the largest such step
    uint32_t repeats;       // reads of a picture by a later command buffer than its first
    uint32_t unread;        // pictures never read when their surface was written again or let go: the player's drops
    uint32_t late_epoch;    // reads of a picture from before a reset after one from after it
    uint32_t untimed;       // reads of a picture without a presentation time (not compared)
    uint32_t reorder;       // the largest count of decode positions a picture was read behind a later sample's picture
    uint32_t hold_min, hold_max;   // pictures emitted after a picture when it was first read: the player's queue depth
    int have;               // last is set
    bsv_order_pic last;     // the picture read before this one (of the newest epoch read)
    uint32_t top;           // the highest sample read in last's epoch
    bsv_order_step step[BSV_ORDER_STEPS];   // the first steps back
} bsv_order;

void bsv_order_init(bsv_order *o);
// A sample marked ResetDecoderBeforeDecoding: the pictures after it are a new epoch.
void bsv_order_reset(bsv_order *o);
// A picture was written to the surface (before it is handed to the client). pts_us BSV_ORDER_NO_PTS: no time.
void bsv_order_emit(bsv_order *o, uint32_t surface, uint32_t sample, int64_t pts_us);
// A command buffer reads the surface for the first time: 1 when the surface holds a picture of this session (*pic,
// when not NULL, gets it as it was before this read), 0 when it does not.
int bsv_order_read(bsv_order *o, uint32_t surface, bsv_order_pic *pic);
// The pool let the surface go, or another session wrote to a surface with this ID: 1 when a picture was there.
int bsv_order_gone(bsv_order *o, uint32_t surface);
// Pictures not read yet whose surface still holds them: in the player's queue (or dropped with their surface).
uint32_t bsv_order_queued(const bsv_order *o);
// The tallies as text ("547 emitted, 533 shown, 0 steps back (largest 0 us), ..."); returns the length written.
size_t bsv_order_text(const bsv_order *o, char *out, size_t cap);
// The first steps back as text (" 266667>233333 us (samples 41>42, surface 123)" each); 0 when there are none.
size_t bsv_order_steps_text(const bsv_order *o, char *out, size_t cap);
