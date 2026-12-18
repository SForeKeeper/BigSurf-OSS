/*
 * stall_core.h (#502): the stall recorder's detection, free of system calls so the host tests run it as is.
 *
 * A gap opens at the first input posted after the newest flip the recorder has seen and closes at the first flip
 * whose entry tick is after that input (the internal panel's flip ring, debug.bigsurfxe_display_flips). A gap of
 * `threshold` or more is reported; while it is still open, `sc_tick` asks once for a capture when the gap has reached
 * `threshold`, holds at least `min_inputs` inputs and those inputs span `span` or more (input kept coming: the user
 * waited, which a single key press that needs no redraw does not show).
 *
 * Ring rules: `recorded` (every flip written since the bridge started) decides how many samples are new, so a full
 * ring (count stays at its capacity) still yields its new flips; more new flips than the dump holds means the ring
 * was overwritten between two reads (`lost`); `recorded` going down means the bridge restarted, which ends an open gap
 * with SC_END_RESET. Ticks are mach_absolute_time of one boot.
 *
 * First frame (run Z7): a ring that is readable but empty (`recorded` 0: the bridge is up, the panel has not flipped
 * yet) arms nothing. At boot the first flip comes when WindowServer draws its first frame, about 5 s after the bridge
 * (WindowServer waits in WSWaitForIOKitReady for the registry to go quiet), so a gap from an input then to that flip
 * is display bring-up, not a stall. Detection starts at the first reading with `recorded` above 0, and again after a
 * restart whose ring is empty.
 *
 * Cheap polls (#704): sc_last takes debug.bigsurfxe_display_flip_last (`recorded` and the newest flip only). The newest
 * flip settles every poll except one where an open gap closes at a flip of `threshold` or more after its input (or a
 * triggered one) and more than one flip is new: the closing flip is then the first new one after the input, which
 * only the full dump shows, so sc_last returns SC_LAST_DUMP and the caller passes the dump to sc_flips. Without that
 * dump, sc_last_only closes the gap from the newest flip, and the flips it did not see count as `lost`.
 *
 * Input readings (#704): HIDIdleTime is computed in the kernel at the read (IOHIDSystem _idleTimeSerializerCallback:
 * clock_get_uptime - lastUndimEvent), so `tick after the read - idle` is the event plus the read's own latency, which
 * varies poll to poll (preemption, the CF unserialize). sc_input_read takes the window [before - idle, after - idle]
 * that holds the event: a reading whose window starts within `dedupe` of the previous window's end is the same event.
 *
 * Forced gaps (#704 acceptance): sc_force opens a gap at `now` with no input; flips do not close it until sc_tick has
 * asked for its capture at `threshold` (no input count or span needed), then the next new flip closes it. Its events
 * carry `forced`, so the reducer lists it apart from everyday stalls.
 *
 * Every display (#705): sc_heads takes debug.bigsurfxe_display_flip_heads (per slot: committed flip count, newest
 * committed flip's entry tick), so a gap closes at a flip on any display, not only on the internal panel. A reading's
 * new flips are the slots whose count went up; `recorded` is the counts' sum (a slot's count going down is a bridge
 * restart, as above), detection starts at the first flip on any slot, and the newest flip seen (inputs before it open
 * nothing) is the newest of those slots' ticks. An open gap closes at the earliest of those slots' ticks after its
 * input: each is its slot's newest flip, so the closing flip lies at or before it, within one poll. Where slot 0 is one
 * of them with more than one new flip and the gap would be reported, sc_heads returns SC_LAST_DUMP; sc_heads_dump
 * then takes slot 0's first flip after the input from the dump (every flip after the input is new, as it is after
 * the newest flip seen), exactly as sc_last does for slot 0 alone. The gap's `slot` names the closing display.
 */
#ifndef BIGSURF_STALL_CORE_H
#define BIGSURF_STALL_CORE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

typedef struct { uint64_t tick; uint32_t total_us; } sc_flip;

#define SC_SLOTS 4   /* BSXE_KMS_SLOTS: 0 the internal panel, 1..3 DP-1..3 */
typedef struct { uint32_t count, failed; uint64_t last_tick; } sc_head;   /* one flip_heads entry */

enum { SC_END_FLIP = 1, SC_END_RESET = 2, SC_END_EXIT = 3, SC_END_LOST = 4 };
enum { SC_EV_TRIGGER = 1, SC_EV_GAP = 2 };

typedef struct {
    int kind;                 /* SC_EV_TRIGGER or SC_EV_GAP */
    uint32_t id;
    uint64_t first_input, newest_input, end_tick;   /* end_tick: the closing flip's entry (SC_END_LOST: oldest kept) */
    uint32_t end_total_us;    /* the closing flip's entry -> commit return */
    unsigned inputs;
    uint64_t lost;            /* flips overwritten in the ring while the gap was open */
    int end;                  /* SC_END_*, gap events only */
    bool triggered;
    bool forced;
    uint32_t slot;            /* the display whose flip closed it (0: the internal panel; always 0 without heads) */
} sc_event;

typedef struct {
    uint64_t threshold, dedupe, span;
    unsigned min_inputs;
    bool have_flips;
    uint64_t recorded, last_flip, last_input;
    bool pending, triggered, forced;
    uint32_t id, next_id;
    uint64_t first_input, newest_input, lost;
    unsigned inputs;
    uint64_t total_lost, resets;
    /* sc_input_read: the previous event's window end, events counted, readings whose window was wider than `dedupe`,
     * the previous event's window start, and the counted events by the time since the previous one: < 1 s, 1-10 s,
     * 10-60 s, >= 60 s (`second`: ticks in one second) */
    bool seen_input;
    uint64_t input_hi, input_lo, input_count, input_wide, second;
    uint64_t input_iv[4];
    /* sc_heads: each slot's count at the previous reading */
    uint32_t head_count[SC_SLOTS];
} sc_state;

static inline void sc_init(sc_state *s, uint64_t threshold, uint64_t dedupe, unsigned min_inputs, uint64_t span)
{
    memset(s, 0, sizeof *s);
    s->threshold = threshold; s->dedupe = dedupe; s->min_inputs = min_inputs ? min_inputs : 1; s->span = span;
}

static inline void sc_open(sc_state *s, uint64_t input)
{
    s->pending = true; s->triggered = false; s->forced = false; s->id = ++s->next_id;
    s->first_input = s->newest_input = input; s->inputs = 1; s->lost = 0;
}

static inline void sc_fill(const sc_state *s, sc_event *ev, int kind, int end, uint64_t end_tick, uint32_t total_us)
{
    memset(ev, 0, sizeof *ev);
    ev->kind = kind; ev->id = s->id; ev->first_input = s->first_input; ev->newest_input = s->newest_input;
    ev->end_tick = end_tick; ev->end_total_us = total_us; ev->inputs = s->inputs; ev->lost = s->lost; ev->end = end;
    ev->triggered = s->triggered; ev->forced = s->forced;
}

/* The newest input tick (now - HIDIdleTime). The same event read again lands within `dedupe` of the last one.
 * Inputs before flips are readable, or older than the newest flip seen, open nothing. */
static inline void sc_input(sc_state *s, uint64_t input)
{
    if (s->last_input && input <= s->last_input + s->dedupe) return;
    s->last_input = input;
    if (!s->have_flips || input <= s->last_flip) return;
    if (!s->pending) { sc_open(s, input); return; }
    s->newest_input = input; s->inputs++;
}

/* One HIDIdleTime reading: the event lies in [lo, hi] (the ticks before and after the read, minus the idle time).
 * Returns 1 when it is a new event (passed to sc_input at `lo`), 0 when it is the previous one read again. */
static inline int sc_input_read(sc_state *s, uint64_t lo, uint64_t hi)
{
    if (hi - lo > s->dedupe) s->input_wide++;
    if (s->seen_input && lo <= s->input_hi + s->dedupe) {
        if (hi < s->input_hi) s->input_hi = hi;   /* the event is before both window ends */
        return 0;
    }
    if (s->seen_input && s->second) {
        const uint64_t d = lo - s->input_lo;
        s->input_iv[d < s->second ? 0 : d < 10 * s->second ? 1 : d < 60 * s->second ? 2 : 3]++;
    }
    s->seen_input = true; s->input_lo = lo; s->input_hi = hi; s->input_count++;
    sc_input(s, lo);
    return 1;
}

/* One HIDIdleTime reading as the recorder takes it: ticks `before` and `after` the read, `ago` the idle time in ticks.
 * An idle time that reaches back past `before` names no event: IOHIDSystem's lastUndimEvent is 0 (no event since the HID
 * system started), so the kernel returned its own uptime. Run Z8 read one at login (input = before - ago = -26114, a
 * u64 that then opened a gap no flip could close, silencing detection for the rest of the boot). Returns as
 * sc_input_read, 0 for such a reading. */
static inline int sc_input_idle(sc_state *s, uint64_t before, uint64_t after, uint64_t ago)
{
    if (after < before || ago >= before) return 0;
    return sc_input_read(s, before - ago, after - ago);
}

/* `every` ticks or more have passed from `since` to `now` (tick clock). Every schedule (the tally, capture spacing)
 * uses it, never the wall clock: each boot of the Surface starts 8 h ahead and NTP steps it back about a minute in, so
 * a wall-clock difference stayed negative for 8 h in run Z8 and no tally came. */
static inline bool sc_elapsed(uint64_t since, uint64_t now, uint64_t every)
{
    return now >= since && now - since >= every;
}

/* `a - b` in ticks as a signed value: a field printed from two ticks never wraps. */
static inline int64_t sc_delta(uint64_t a, uint64_t b)
{
    return a >= b ? (int64_t)(a - b) : -(int64_t)(b - a);
}

/* Opens a forced gap at `now` (operator request). Returns 0 while a gap is open or before flips are readable: ask
 * again at the next poll. */
static inline int sc_force(sc_state *s, uint64_t now)
{
    if (s->pending || !s->have_flips) return 0;
    s->pending = true; s->triggered = false; s->forced = true; s->id = ++s->next_id;
    s->first_input = s->newest_input = now; s->inputs = 0; s->lost = 0;
    if (now > s->last_input) s->last_input = now;
    return 1;
}

/* `count` samples oldest first, `recorded` as their reading gives it; the samples older than the `fresh` newest are not
 * new. `lost`: the new flips the samples do not hold. Returns 1 when `ev` holds a gap that ended. */
static inline int sc_advance(sc_state *s, const sc_flip *f, uint32_t count, uint64_t recorded, uint64_t lost,
                             sc_event *ev)
{
    const uint64_t newest = count ? f[count - 1].tick : 0;
    if (!s->have_flips) {
        if (!recorded) return 0;   /* the bridge is up but the panel has no first frame yet (Z7): nothing to wait for */
        s->have_flips = true; s->recorded = recorded; s->last_flip = newest;
        return 0;
    }
    if (recorded < s->recorded) {           /* the bridge restarted: its ring starts again */
        int out = 0;
        if (s->pending) {   /* the new ring's newest flip may be older than the input (or 0): end no earlier */
            sc_fill(s, ev, SC_EV_GAP, SC_END_RESET, newest > s->first_input ? newest : s->first_input, 0);
            s->pending = false; out = 1;
        }
        s->resets++; s->recorded = recorded;
        if (newest > s->last_flip) s->last_flip = newest;
        if (!recorded) s->have_flips = false;   /* the new ring's first frame is the baseline again */
        return out;
    }
    const uint64_t fresh = recorded - s->recorded;
    if (!fresh) return 0;
    s->recorded = recorded;
    s->total_lost += lost;
    const uint32_t first_new = fresh >= count ? 0 : count - (uint32_t)fresh;
    int out = 0;
    if (s->pending) {
        s->lost += lost;
        uint32_t i = first_new;
        while (i < count && f[i].tick <= s->first_input) i++;
        if (i < count && !(s->forced && !s->triggered)) {   /* a forced gap stays open until its capture */
            const bool unsure = lost && i == 0;   /* the flips before the oldest kept one are gone */
            const uint64_t end = f[i].tick;
            if (end - s->first_input >= s->threshold || s->triggered) {
                sc_fill(s, ev, SC_EV_GAP, unsure ? SC_END_LOST : SC_END_FLIP, end, f[i].total_us);
                out = 1;
            }
            const uint64_t after = s->newest_input;
            s->pending = false;
            if (newest > s->last_flip) s->last_flip = newest;
            if (after > newest) sc_open(s, after);   /* an input after the newest flip starts the next gap */
            return out;
        }
    }
    if (newest > s->last_flip) s->last_flip = newest;
    return out;
}

/* One dump (debug.bigsurfxe_display_flips): `count` samples oldest first, `recorded` as the dump's header gives it.
 * Returns 1 when `ev` holds a gap that ended: one of `threshold` or more, or one a capture was asked for. */
static inline int sc_flips(sc_state *s, const sc_flip *f, uint32_t count, uint64_t recorded, sc_event *ev)
{
    const uint64_t fresh = s->have_flips && recorded >= s->recorded ? recorded - s->recorded : 0;
    return sc_advance(s, f, count, recorded, fresh > count ? fresh - count : 0, ev);
}

enum { SC_LAST_DUMP = 2 };

/* One last-flip reading: `recorded` and the newest flip (ignored while recorded is 0). Returns 1 when `ev` holds a gap
 * that ended, SC_LAST_DUMP when the gap's end is among flips the reading does not show (state unchanged: pass the
 * full dump to sc_flips, or this reading to sc_last_only when the dump cannot be read), else 0. */
static inline int sc_last(sc_state *s, uint64_t recorded, sc_flip last, sc_event *ev)
{
    const uint32_t count = recorded ? 1 : 0;
    if (s->have_flips && recorded > s->recorded + 1 && s->pending && !(s->forced && !s->triggered) &&
        last.tick > s->first_input && (last.tick - s->first_input >= s->threshold || s->triggered))
        return SC_LAST_DUMP;
    /* otherwise the newest flip decides as the dump would: a gap that closes before the threshold reports nothing,
     * and one still open stays open; the flips in between are not needed, so none is lost */
    return sc_advance(s, &last, count, recorded, 0, ev);
}

/* The SC_LAST_DUMP reading without its dump: the gap ends at the newest flip, SC_END_LOST when other flips were new. */
static inline int sc_last_only(sc_state *s, uint64_t recorded, sc_flip last, sc_event *ev)
{
    return sc_flips(s, &last, recorded ? 1 : 0, recorded, ev);
}

/* The slot whose newest flip is the earliest after the open gap's input among the slots with new flips (SC_SLOTS
 * when none), and the newest flip of those slots. f0 (count n0): slot 0's flips from the dump, or NULL; with it,
 * slot 0's tick is its first flip after the input. */
static inline uint32_t sc_heads_end(const sc_state *s, const sc_head *h, const sc_flip *f0, uint32_t n0,
                                    uint64_t *end, uint32_t *total_us, uint64_t *newest)
{
    uint32_t slot = SC_SLOTS;
    *newest = 0; *end = 0; *total_us = 0;
    for (uint32_t i = 0; i < SC_SLOTS; i++) {
        if (h[i].count <= s->head_count[i]) continue;
        uint64_t tick = h[i].last_tick;
        uint32_t us = 0;
        if (tick > *newest) *newest = tick;
        if (i == 0 && f0) {
            uint32_t k = 0;
            while (k < n0 && f0[k].tick <= s->first_input) k++;
            if (k < n0) { tick = f0[k].tick; us = f0[k].total_us; if (f0[n0 - 1].tick > *newest) *newest = f0[n0 - 1].tick; }
        }
        if (s->pending && tick > s->first_input && (slot == SC_SLOTS || tick < *end)) {
            slot = i; *end = tick; *total_us = us;
        }
    }
    return slot;
}

static inline int sc_heads_apply(sc_state *s, const sc_head *h, const sc_flip *f0, uint32_t n0, sc_event *ev,
                                 bool may_dump)
{
    uint64_t sum = 0, newest_all = 0;
    bool down = false;
    for (uint32_t i = 0; i < SC_SLOTS; i++) {
        sum += h[i].count;
        if (h[i].count < s->head_count[i]) down = true;
        if (h[i].last_tick > newest_all) newest_all = h[i].last_tick;
    }
    if (!s->have_flips) {
        if (!sum) return 0;   /* no display has its first frame yet (Z7): nothing to wait for */
        s->have_flips = true; s->recorded = sum; s->last_flip = newest_all;
        for (uint32_t i = 0; i < SC_SLOTS; i++) s->head_count[i] = h[i].count;
        return 0;
    }
    if (down) {   /* the bridge restarted: every head counts again from 0 */
        int out = 0;
        if (s->pending) {
            sc_fill(s, ev, SC_EV_GAP, SC_END_RESET, newest_all > s->first_input ? newest_all : s->first_input, 0);
            s->pending = false; out = 1;
        }
        s->resets++; s->recorded = sum;
        for (uint32_t i = 0; i < SC_SLOTS; i++) s->head_count[i] = h[i].count;
        if (newest_all > s->last_flip) s->last_flip = newest_all;
        if (!sum) s->have_flips = false;
        return out;
    }
    uint64_t end, newest;
    uint32_t total_us;
    const uint32_t slot = sc_heads_end(s, h, f0, n0, &end, &total_us, &newest);
    if (!newest) return 0;   /* no slot has a new flip */
    int out = 0;
    if (s->pending && slot < SC_SLOTS && !(s->forced && !s->triggered)) {   /* a forced gap stays open until its capture */
        const bool report = end - s->first_input >= s->threshold || s->triggered;
        if (may_dump && report && h[0].count > s->head_count[0] + 1 && h[0].last_tick > s->first_input)
            return SC_LAST_DUMP;   /* slot 0's first flip after the input is in its dump */
        if (report) {
            sc_fill(s, ev, SC_EV_GAP, SC_END_FLIP, end, total_us);
            ev->slot = slot;
            out = 1;
        }
        const uint64_t after = s->newest_input;
        s->pending = false;
        if (newest > s->last_flip) s->last_flip = newest;
        if (after > newest) sc_open(s, after);   /* an input after the newest flip starts the next gap */
    } else if (newest > s->last_flip) {
        s->last_flip = newest;
    }
    s->recorded = sum;
    for (uint32_t i = 0; i < SC_SLOTS; i++) s->head_count[i] = h[i].count;
    return out;
}

/* One flip_heads reading. Returns 1 when `ev` holds a gap that ended, SC_LAST_DUMP when slot 0's closing flip is
 * among flips the reading does not show (state unchanged: pass slot 0's dump with the same reading to sc_heads_dump,
 * or call sc_heads_dump with no dump to close from the reading), else 0. */
static inline int sc_heads(sc_state *s, const sc_head *h, sc_event *ev)
{
    return sc_heads_apply(s, h, NULL, 0, ev, true);
}

static inline int sc_heads_dump(sc_state *s, const sc_head *h, const sc_flip *f0, uint32_t n0, sc_event *ev)
{
    return sc_heads_apply(s, h, f0, n0, ev, false);
}

/* Called once per poll after sc_input and sc_flips. Returns 1 when `ev` asks for the capture of the open gap. */
static inline int sc_tick(sc_state *s, uint64_t now, sc_event *ev)
{
    if (!s->pending || s->triggered || now < s->first_input || now - s->first_input < s->threshold) return 0;
    if (!s->forced && (s->inputs < s->min_inputs || s->newest_input - s->first_input < s->span)) return 0;
    s->triggered = true;
    sc_fill(s, ev, SC_EV_TRIGGER, 0, 0, 0);
    return 1;
}

/* The recorder is stopping: an open gap of `threshold` or more so far is reported with SC_END_EXIT. */
static inline int sc_finish(sc_state *s, uint64_t now, sc_event *ev)
{
    if (!s->pending || now < s->first_input || (now - s->first_input < s->threshold && !s->triggered)) return 0;
    sc_fill(s, ev, SC_EV_GAP, SC_END_EXIT, now, 0);
    s->pending = false;
    return 1;
}

#endif
