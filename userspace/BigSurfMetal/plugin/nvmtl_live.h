#ifndef NVMTL_LIVE_H
#define NVMTL_LIVE_H
#include <stdint.h>
#include <string.h>
#include "nvmtl_frame_ledger.h"

// Ace S10: the frame meter's live channel. The meter in the touch agent (userspace/BigSurfTouch/FrameMeter.swift)
// names one process, the frontmost app, in the Darwin notification state of NVLV_TARGET_NAME (its pid; 0 none).
// The plugin in that process keeps a frame ledger (nvmtl_frame_ledger.h) whose "flips" are the process's own frames
// on the glass, and every NVLV_PUBLISH_NS it packs the window into NVLV_WORDS 64-bit words, the states of
// NVLV_WORD_FMT names, which the meter reads.
//
// A frame (#939): a CAMetalDrawable the app presented and QuartzCore reported shown. The plugin sees the present at
// the drawable itself (-present, -presentAtTime:, -presentAfterMinimumDuration:, hooked the first time the meter
// names the process), so a present the app makes itself counts like one made through the command buffer's
// -presentDrawable: (Maps presents its drawables itself). Each followed present adds a presented handler; its
// presentedTime is the frame's flip. A drawable is not shown as a frame of its own when its presentedTime is 0 (it
// never reached the glass) or not later than the previous shown drawable's (two drawables of one refresh are one
// picture). That is the rule of Apple's Metal HUD, which logs a frame only for a presented interval above zero, so
// the two count the same drawables. A window is closed by the first commit NVLV_PUBLISH_NS after it opened, so it
// is longer than that by a commit gap; it carries its length, and the meter turns counts into rates with it.
// w5 holds the frames counted since the meter named the process and the newest one's presentedTime: two readings
// of it give the frames between two presented times exactly. Of several layers the ledger follows one, the layer with
// the largest drawable; another takes over when it is larger or the followed one has not presented for a second.
//
// Cost, from the plugin's entry points (commit, completion, wait, present):
//   off (no meter, or another pid named): a commit loads one word and compares it with the commit's own tick; once
//     per NVLV_CHECK_NS a commit takes a lock and asks notify_check, which reads notifyd's shared memory page (no
//     IPC) and, only when the state changed, gets it (one IPC). Completions and waits load one flag. A process the
//     meter never named has no present hook; one it named once keeps the hook, which loads one flag.
// An app's frame takes a whole number of panel periods (2 at 60 fps on a 120 Hz panel), so its ledger classifies
// lateness against the app's own frame period: the panel period times the most common cadence of the last window
// (the first window after the meter names the process uses the panel period; its seq is 1, and the meter shows it as
// warming up).
//   on: the ledger's own operations under one lock per event (the WindowServer ledger's budget), one presented
//     handler per frame, and every NVLV_PUBLISH_NS one notify_set_state per word (NVLV_WORDS IPCs every half second).
//     The glue also watches the target name while on, so the meter moving to another app turns this process off
//     without waiting for its next commit (an app in the background may not commit again).
// nvlv_state counts its checks and ledger visits, so the host test holds both paths to a budget.
#define NVLV_TARGET_NAME "org.bigsurf.framemeter.target"
#define NVLV_WORD_FMT "org.bigsurf.framemeter.p%d.w%u"
#define NVLV_CHECK_NS 250000000ull
#define NVLV_PUBLISH_NS 500000000ull
enum { NVLV_WORDS = 6 };
#define NVLV_LAYER_IDLE_NS 1000000000ull

typedef struct {
    uint64_t next_check;   // the tick (ns) from which a commit asks for the target again
    int on;                // this process is the target
    nvfl_ledger l;         // the target's frames: intervals between its shown drawables
    uint64_t shown, next_pub, base_period, last_shown, win_start;
    uint32_t base_cadence[NVFL_CADENCE];   // this window's frame intervals in panel periods (1..5+), pauses left out
    uint64_t layer, layer_area, layer_tick;   // the followed layer, its drawable's pixels, its newest present
    uint32_t calls, dropped;               // this window: presents of the followed layer; of those reported, not shown
    uint32_t seq;
    uint64_t checks;       // flag checks made (the off budget)
} nvlv_state;

// 1 when a commit at `now` should check the target (and the next check is armed).
static inline int nvlv_due(nvlv_state *s, uint64_t now)
{
    if (now < s->next_check) return 0;
    s->next_check = now + NVLV_CHECK_NS; s->checks++;
    return 1;
}
// The check's answer: on (the state names this process) or off. Turning on starts a new ledger and window.
static inline void nvlv_set(nvlv_state *s, int on, uint64_t now, uint64_t period_ns)
{
    if (on && !s->on) {
        nvfl_init(&s->l, period_ns); s->shown = 0; s->base_period = s->l.period_ns; s->seq = 0; s->last_shown = 0;
        memset(s->base_cadence, 0, sizeof s->base_cadence);
        s->layer = s->layer_area = s->layer_tick = 0; s->calls = s->dropped = 0;
        s->next_pub = now + NVLV_PUBLISH_NS; s->win_start = now;
    }
    s->on = on != 0;
}
// The target name's state reads `named` in the process `self`: +1 this process was turned on, -1 off, 0 no change.
// Both readers call it: a commit's check, and the watch that runs while on.
static inline int nvlv_target(nvlv_state *s, uint64_t named, uint64_t self, uint64_t now, uint64_t period_ns)
{
    const int was = s->on;
    nvlv_set(s, named && named == self, now, period_ns);
    return s->on - was;
}
static inline void nvlv_commit(nvlv_state *s, uint64_t now, uint64_t enc_ns, uint32_t passes, uint32_t draws)
{
    if (s->on) nvfl_commit(&s->l, now, enc_ns, passes, draws);
}
static inline void nvlv_done(nvlv_state *s, uint64_t commit_tick, uint64_t gpu_ns)
{
    if (s->on) nvfl_done(&s->l, commit_tick, gpu_ns);
}
static inline void nvlv_wait(nvlv_state *s, uint64_t now, uint64_t ns)
{
    if (s->on) nvfl_wait(&s->l, now, ns);
}
// A drawable of `layer` (`area` pixels) is presented at `now`. 1 when it belongs to the followed layer: the caller
// then asks for its presented time and passes it to nvlv_presented.
static inline int nvlv_present(nvlv_state *s, uint64_t layer, uint64_t area, uint64_t now)
{
    if (!s->on) return 0;
    if (layer != s->layer) {
        if (s->layer && area <= s->layer_area && now - s->layer_tick < NVLV_LAYER_IDLE_NS) return 0;
        s->layer = layer;
    }
    s->layer_area = area; s->layer_tick = now;
    s->calls++;
    return 1;
}
// QuartzCore's answer for a followed drawable: `shown_ns` is its presentedTime on the commits' clock, 0 when it never
// reached the glass. A drawable shown later than the previous shown one is one frame of the process; one with the
// same or an earlier time shared its refresh with a drawable already counted.
static inline void nvlv_presented(nvlv_state *s, uint64_t shown_ns)
{
    if (!s->on) return;
    if (!shown_ns || shown_ns <= s->last_shown) { s->dropped++; return; }
    if (s->last_shown && shown_ns - s->last_shown < NVFL_PAUSE_NS) {
        uint64_t n = (shown_ns - s->last_shown + s->base_period / 2) / s->base_period;
        if (n < 1) n = 1;
        if (n > NVFL_CADENCE) n = NVFL_CADENCE;
        s->base_cadence[n - 1]++;
    }
    s->last_shown = shown_ns;
    nvfl_flip(&s->l, ++s->shown, shown_ns);
}

static inline uint64_t nvlv_sat(uint64_t v, unsigned bits) { const uint64_t m = (1ull << bits) - 1; return v > m ? m : v; }
// The window in words. w0: frames 16 | commits 16 | late 16 | seq 16; w1: encode us 32 | GPU us 32;
// w2: max encode us 16 | max GPU us 16 | wait us 32; w3: late by gpu, wait, enc, sum, none 12 each | the frame
// period the window classified against, in panel periods, 4 (`pmul`); w4: presents of the followed layer 16 | of
// those reported, not shown 16 | the window's length in us 32 (a reader of four words sees the window as before);
// w5: frames since the meter named the process 24 | the newest frame's presentedTime in us 40 (both wrap).
// Every other field saturates. seq tells a reader a new window (and, read before and after the others, a torn one).
#define NVLV_TOTAL_BITS 24
#define NVLV_SHOWN_US_BITS 40
static inline void nvlv_pack(const nvfl_ledger *w, uint32_t seq, unsigned pmul, uint32_t calls, uint32_t dropped,
                             uint64_t win_ns, uint64_t total, uint64_t last_shown_ns, uint64_t out[NVLV_WORDS])
{
    out[0] = nvlv_sat(w->flips, 16) << 48 | nvlv_sat(w->commits, 16) << 32 | nvlv_sat(w->late, 16) << 16 | (seq & 0xffffu);
    out[1] = nvlv_sat(w->enc_ns / 1000, 32) << 32 | nvlv_sat(w->gpu_ns / 1000, 32);
    out[2] = nvlv_sat(w->enc_max / 1000, 16) << 48 | nvlv_sat(w->gpu_max / 1000, 16) << 32 | nvlv_sat(w->wait_ns / 1000, 32);
    out[3] = nvlv_sat(w->late_gpu, 12) << 52 | nvlv_sat(w->late_wait, 12) << 40 | nvlv_sat(w->late_enc, 12) << 28 |
             nvlv_sat(w->late_sum, 12) << 16 | nvlv_sat(w->late_none, 12) << 4 | nvlv_sat(pmul, 4);
    out[4] = nvlv_sat(calls, 16) << 48 | nvlv_sat(dropped, 16) << 32 | nvlv_sat(win_ns / 1000, 32);
    out[5] = (total & ((1ull << NVLV_TOTAL_BITS) - 1)) << NVLV_SHOWN_US_BITS | ((last_shown_ns / 1000) & ((1ull << NVLV_SHOWN_US_BITS) - 1));
}
// 1 when the window is due at `now`: its words are in out[] and the next window starts.
static inline int nvlv_publish_due(nvlv_state *s, uint64_t now, uint64_t out[NVLV_WORDS])
{
    if (!s->on || now < s->next_pub) return 0;
    nvfl_ledger w; nvfl_take(&s->l, &w);
    const unsigned pmul = s->base_period ? (unsigned)(w.period_ns / s->base_period) : 1;
    nvlv_pack(&w, ++s->seq, pmul, s->calls, s->dropped, now - s->win_start, s->shown, s->last_shown, out);
    s->calls = s->dropped = 0; s->win_start = now;
    unsigned mode = 0;   // the next window's frame period: this window's most common frame interval
    for (unsigned k = 1; k < NVFL_CADENCE; k++) if (s->base_cadence[k] > s->base_cadence[mode]) mode = k;
    if (s->base_cadence[mode]) s->l.period_ns = s->base_period * (mode + 1);
    memset(s->base_cadence, 0, sizeof s->base_cadence);
    s->next_pub = now + NVLV_PUBLISH_NS;
    return 1;
}
#endif
