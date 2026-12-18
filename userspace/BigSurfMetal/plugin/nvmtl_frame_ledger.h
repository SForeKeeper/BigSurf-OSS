#ifndef NVMTL_FRAME_LEDGER_H
#define NVMTL_FRAME_LEDGER_H
#include <stdint.h>
#include <string.h>

// #920 (SM0): WindowServer's frames, one flip of the internal panel each. The flip source is the kernel's flip count
// and newest flip tick (debug.bigsurfxe_display_flip_last, read once per commit). The interval between two flips
// holds the work committed in it: encode (creation to commit), the GPU time of those buffers when they complete,
// and the waits made in it. The ledger keeps the last NVFL_RING intervals and classifies an interval once two newer
// flips exist (its own closing flip and the next), so a buffer that completes after its flip still counts in it.
//
// Classification, P = period_ns:
//   an interval of NVFL_PAUSE_NS or more is a pause (an idle desktop, the first frame of an animation): counted, left
//   out of the cadence and late counts;
//   an interval closed by more than one flip (flips between two reads) is counted as unseen flips, not classified;
//   otherwise cadence bucket round(d / P) clamped to 1..5 (1P 2P 3P 4P 5P+), and late when d >= 1.5 P, attributed in
//   this order: gpu (its GPU time > P), wait (its waits > P/4), enc (its encode > P), sum (encode + GPU > P), none.
// Totals (enc, gpu, wait, commits, passes, draws) are added when the event happens, so a window's sums are whole
// whatever the ring holds; maxima are per classified interval. All times in nanoseconds on one clock.
// `visits` counts the ring slots the entry points touch (the per-frame operation budget, FrameLedgerTests).
enum { NVFL_RING = 4, NVFL_CADENCE = 5 };
#define NVFL_PAUSE_NS 100000000ull
typedef struct { uint64_t tick, enc_ns, gpu_ns, wait_ns; uint32_t commits, passes, draws, waits;
                 uint32_t span;         // 0 open; else the flips that closed it (1 seen one by one)
                 uint32_t classified; } nvfl_interval;
typedef struct {
    uint64_t period_ns, last_recorded, last_tick; nvfl_interval ring[NVFL_RING]; unsigned head, live;
    uint64_t flips, unseen, pauses, cadence[NVFL_CADENCE];
    uint64_t late, late_gpu, late_wait, late_enc, late_sum, late_none;
    uint64_t enc_ns, gpu_ns, wait_ns, commits, passes, draws, waits, enc_max, gpu_max, wait_max;
    uint64_t done_late;   // completions whose interval was already classified or had left the ring
    uint64_t visits;
} nvfl_ledger;

static inline void nvfl_init(nvfl_ledger *l, uint64_t period_ns)
{
    memset(l, 0, sizeof *l);
    l->period_ns = period_ns ? period_ns : 8333333ull;
    l->live = 1;
}
static inline nvfl_interval *nvfl_open(nvfl_ledger *l) { l->visits++; return &l->ring[l->head]; }
static inline void nvfl_classify(nvfl_ledger *l, nvfl_interval *i, uint64_t d)
{
    i->classified = 1;
    if (i->span != 1) return;
    if (d >= NVFL_PAUSE_NS) { l->pauses++; return; }
    if (i->enc_ns > l->enc_max) l->enc_max = i->enc_ns;
    if (i->gpu_ns > l->gpu_max) l->gpu_max = i->gpu_ns;
    if (i->wait_ns > l->wait_max) l->wait_max = i->wait_ns;
    const uint64_t P = l->period_ns;
    uint64_t n = (d + P / 2) / P;
    if (n < 1) n = 1;
    if (n > NVFL_CADENCE) n = NVFL_CADENCE;
    l->cadence[n - 1]++;
    if (2 * d < 3 * P) return;
    l->late++;
    if (i->gpu_ns > P) l->late_gpu++;
    else if (4 * i->wait_ns > P) l->late_wait++;
    else if (i->enc_ns > P) l->late_enc++;
    else if (i->enc_ns + i->gpu_ns > P) l->late_sum++;
    else l->late_none++;
}
// A reading of the flip source: `recorded` flips so far, `tick` the newest one's time. Unchanged readings are ignored.
static inline void nvfl_flip(nvfl_ledger *l, uint64_t recorded, uint64_t tick)
{
    if (recorded == l->last_recorded) return;
    nvfl_interval *o = nvfl_open(l);
    if (!l->last_recorded || recorded < l->last_recorded) {   // the first reading, or the bridge started again
        l->last_recorded = recorded; l->last_tick = tick; o->tick = tick;
        return;
    }
    const uint64_t delta = recorded - l->last_recorded;
    l->flips += delta;
    if (delta > 1) l->unseen += delta - 1;
    o->span = (uint32_t)(delta > 0xffffffffu ? 0xffffffffu : delta);
    // the interval before the one just closed now has two newer flips
    if (l->live > 1) {
        nvfl_interval *p = &l->ring[(l->head + NVFL_RING - 1) % NVFL_RING]; l->visits++;
        if (!p->classified) nvfl_classify(l, p, o->tick > p->tick ? o->tick - p->tick : 0);
    }
    l->head = (l->head + 1) % NVFL_RING;
    if (l->live < NVFL_RING) l->live++;
    nvfl_interval *n = &l->ring[l->head]; l->visits++;
    memset(n, 0, sizeof *n);
    n->tick = tick;
    l->last_recorded = recorded; l->last_tick = tick;
}
static inline void nvfl_commit(nvfl_ledger *l, uint64_t now, uint64_t enc_ns, uint32_t passes, uint32_t draws)
{
    (void)now;   // the reading just before put every flip up to now in the ring: the open interval holds `now`
    nvfl_interval *o = nvfl_open(l);
    o->commits++; o->enc_ns += enc_ns; o->passes += passes; o->draws += draws;
    l->commits++; l->enc_ns += enc_ns; l->passes += passes; l->draws += draws;
}
// A buffer committed at commit_tick completed with gpu_ns of device time: it counts in the interval that holds its
// commit, the newest interval that began at or before commit_tick.
static inline void nvfl_done(nvfl_ledger *l, uint64_t commit_tick, uint64_t gpu_ns)
{
    l->gpu_ns += gpu_ns;
    for (unsigned k = 0; k < l->live; k++) {
        nvfl_interval *i = &l->ring[(l->head + NVFL_RING - k) % NVFL_RING]; l->visits++;
        if (i->tick <= commit_tick) {
            i->gpu_ns += gpu_ns;
            if (i->classified) l->done_late++;
            return;
        }
    }
    l->done_late++;
}
static inline void nvfl_wait(nvfl_ledger *l, uint64_t now, uint64_t ns)
{
    (void)now;
    nvfl_interval *o = nvfl_open(l);
    o->waits++; o->wait_ns += ns;
    l->waits++; l->wait_ns += ns;
}
// The window's counters into *out; the ledger keeps its ring and flip reading, and starts the next window at zero.
static inline void nvfl_take(nvfl_ledger *l, nvfl_ledger *out)
{
    *out = *l;
    l->flips = l->unseen = l->pauses = 0; memset(l->cadence, 0, sizeof l->cadence);
    l->late = l->late_gpu = l->late_wait = l->late_enc = l->late_sum = l->late_none = 0;
    l->enc_ns = l->gpu_ns = l->wait_ns = l->commits = l->passes = l->draws = l->waits = 0;
    l->enc_max = l->gpu_max = l->wait_max = l->done_late = 0;
}
#endif
