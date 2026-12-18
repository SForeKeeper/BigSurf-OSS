/* stall_core.h on synthetic flip dumps and inputs (#502). Ticks are ns; MS = 1 ms. Run by tools/tests/test_stall_recorder.py. */
#include "stall_core.h"

#include <stdio.h>
#include <stdlib.h>

#define MS 1000000ull
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static sc_state st;
static sc_event ev;

/* a ring of capacity `cap`: the newest `cap` of `total` flips, flip i at base + i * step */
static uint32_t ring(sc_flip *f, uint32_t cap, uint64_t total, uint64_t base, uint64_t step)
{
    const uint64_t first = total > cap ? total - cap : 0;
    uint32_t n = 0;
    for (uint64_t i = first; i < total; i++, n++) { f[n].tick = base + i * step; f[n].total_us = 200; }
    return n;
}

static void fresh(void) { sc_init(&st, 500 * MS, 1 * MS, 2, 100 * MS); }

static void threshold(void)
{
    sc_flip f[16];
    fresh();
    /* inputs before flips are readable open nothing */
    sc_input(&st, 5 * MS);
    CHECK(!st.pending);
    f[0] = (sc_flip){10 * MS, 100};
    CHECK(!sc_flips(&st, f, 1, 1, &ev));
    /* the same HIDIdleTime event read again (within the dedupe) is one input */
    sc_input(&st, 20 * MS); sc_input(&st, 20 * MS + 300000);
    CHECK(st.pending && st.inputs == 1);
    /* 499 ms: no trigger, no gap */
    sc_input(&st, 200 * MS);
    CHECK(!sc_tick(&st, 519 * MS, &ev));
    f[1] = (sc_flip){519 * MS, 300};
    CHECK(!sc_flips(&st, f, 2, 2, &ev));
    CHECK(!st.pending);
    /* exactly 500 ms with two inputs 150 ms apart: trigger, then the gap with the closing flip's total */
    sc_input(&st, 600 * MS); sc_input(&st, 750 * MS);
    CHECK(sc_tick(&st, 1100 * MS, &ev) && ev.kind == SC_EV_TRIGGER && ev.inputs == 2 && ev.first_input == 600 * MS);
    CHECK(!sc_tick(&st, 1150 * MS, &ev));    /* once per gap */
    f[2] = (sc_flip){1100 * MS, 4321};
    CHECK(sc_flips(&st, f, 3, 3, &ev) && ev.kind == SC_EV_GAP && ev.end == SC_END_FLIP);
    CHECK(ev.end_tick - ev.first_input == 500 * MS && ev.end_total_us == 4321 && ev.triggered && ev.id == 2);
    /* a single input (a key that needs no redraw) waits 2 s: reported as a gap, no capture */
    sc_input(&st, 2000 * MS);
    CHECK(!sc_tick(&st, 3000 * MS, &ev));
    f[3] = (sc_flip){4000 * MS, 100};
    CHECK(sc_flips(&st, f, 4, 4, &ev) && ev.inputs == 1 && !ev.triggered && ev.end_tick - ev.first_input == 2000 * MS);
    /* two inputs within the span: no capture */
    sc_input(&st, 5000 * MS); sc_input(&st, 5050 * MS);
    CHECK(!sc_tick(&st, 6000 * MS, &ev));
}

static void late_flip_before_input(void)
{
    sc_flip f[4];
    fresh();
    f[0] = (sc_flip){10 * MS, 1};
    sc_flips(&st, f, 1, 1, &ev);
    /* a flip at 100 ms the recorder reads only after the input at 120 ms: it does not close the gap */
    sc_input(&st, 120 * MS);
    f[1] = (sc_flip){100 * MS, 1};
    CHECK(!sc_flips(&st, f, 2, 2, &ev) && st.pending);
    f[2] = (sc_flip){700 * MS, 1};
    CHECK(sc_flips(&st, f, 3, 3, &ev) && ev.end_tick - ev.first_input == 580 * MS);
    /* an input after the closing flip, seen in the same poll, opens the next gap */
    fresh();
    f[0] = (sc_flip){10 * MS, 1};
    sc_flips(&st, f, 1, 1, &ev);
    sc_input(&st, 50 * MS); sc_input(&st, 900 * MS);
    f[1] = (sc_flip){800 * MS, 1};
    CHECK(sc_flips(&st, f, 2, 2, &ev) && ev.end_tick == 800 * MS);
    CHECK(st.pending && st.first_input == 900 * MS && st.inputs == 1);
}

static void wraparound(void)
{
    enum { CAP = 64 };
    sc_flip f[CAP];
    fresh();
    /* a full ring: count stays at CAP while recorded grows; the new samples are the last (recorded delta) */
    uint32_t n = ring(f, CAP, 1000, 0, 8 * MS);
    sc_flips(&st, f, n, 1000, &ev);
    CHECK(st.last_flip == 999 * 8 * MS);
    sc_input(&st, 999 * 8 * MS + 1 * MS);
    n = ring(f, CAP, 1000, 0, 8 * MS);
    CHECK(!sc_flips(&st, f, n, 1000, &ev) && st.pending);   /* nothing new */
    n = ring(f, CAP, 1001, 0, 8 * MS);
    CHECK(!sc_flips(&st, f, n, 1001, &ev) && !st.pending && st.total_lost == 0);   /* 7 ms later: no stall */
    /* the ring overwritten between two reads while a gap is open: the closing flip is not kept, end is unsure */
    sc_input(&st, 1000 * 8 * MS + 1 * MS);
    const uint64_t base = 1000 * 8 * MS + 600 * MS;   /* the next flips start 599 ms after the input */
    for (uint32_t i = 0; i < CAP; i++) { f[i].tick = base + (100 + i) * MS; f[i].total_us = 7; }
    CHECK(sc_flips(&st, f, CAP, 1001 + 100 + CAP, &ev) && ev.end == SC_END_LOST && ev.lost == 100);
    CHECK(st.total_lost == 100);
    /* the ring overwritten while no gap is open: only counted */
    fresh();
    n = ring(f, CAP, 10, 0, 8 * MS);
    sc_flips(&st, f, n, 10, &ev);
    n = ring(f, CAP, 500, 0, 8 * MS);
    CHECK(!sc_flips(&st, f, n, 500, &ev) && st.total_lost == 500 - 10 - CAP && st.last_flip == 499 * 8 * MS);
}

static void restart(void)
{
    sc_flip f[8];
    fresh();
    for (int i = 0; i < 8; i++) f[i] = (sc_flip){(uint64_t)(i + 1) * 10 * MS, 1};
    sc_flips(&st, f, 8, 5000, &ev);
    sc_input(&st, 100 * MS); sc_input(&st, 300 * MS);
    CHECK(sc_tick(&st, 700 * MS, &ev));
    /* the bridge restarted (recorded went down): the open gap ends as reset, the new ring is the baseline */
    f[0] = (sc_flip){2000 * MS, 1};
    CHECK(sc_flips(&st, f, 1, 1, &ev) && ev.end == SC_END_RESET && ev.triggered && !st.pending && st.resets == 1);
    CHECK(st.last_flip == 2000 * MS && st.recorded == 1);
    f[1] = (sc_flip){2010 * MS, 1};
    CHECK(!sc_flips(&st, f, 2, 2, &ev));
    /* a reset with no gap open reports nothing */
    f[0] = (sc_flip){3000 * MS, 1};
    CHECK(!sc_flips(&st, f, 1, 1, &ev) && st.resets == 2);
    /* a restart whose ring is still empty: detection waits for its first frame again */
    CHECK(!sc_flips(&st, f, 0, 0, &ev) && st.resets == 3 && !st.have_flips);
    sc_input(&st, 3100 * MS);
    CHECK(!st.pending);
    f[0] = (sc_flip){3500 * MS, 1};
    CHECK(!sc_flips(&st, f, 1, 1, &ev) && st.have_flips && st.last_flip == 3500 * MS && !st.pending);
    /* the recorder stopping with a gap open: reported as exit once it reached the threshold */
    sc_input(&st, 4000 * MS);
    CHECK(!sc_finish(&st, 4400 * MS, &ev) && st.pending);
    CHECK(sc_finish(&st, 4600 * MS, &ev) && ev.end == SC_END_EXIT && ev.end_tick == 4600 * MS && !st.pending);
    /* a new recorder (process restart) starts from the dump it first reads, whatever recorded is */
    fresh();
    f[0] = (sc_flip){9000 * MS, 1};
    CHECK(!sc_flips(&st, f, 1, 77777, &ev) && st.recorded == 77777 && st.last_flip == 9000 * MS);
    sc_input(&st, 8000 * MS);   /* older than the newest flip */
    CHECK(!st.pending);
}

/* #704: the last-flip reading (recorded and the newest flip), with the full dump only where sc_last asks for it */
static void last_flip(void)
{
    sc_flip f[16];
    fresh();
    /* bridge up, nothing flipped yet (run Z7's login gaps): no baseline, an input opens nothing; the first flip is the
     * baseline */
    CHECK(!sc_last(&st, 0, (sc_flip){0, 0}, &ev) && !st.have_flips && st.recorded == 0);
    sc_input(&st, 5 * MS);
    CHECK(!st.pending);
    CHECK(!sc_last(&st, 0, (sc_flip){0, 0}, &ev) && !st.pending);
    CHECK(!sc_last(&st, 1, (sc_flip){10 * MS, 1}, &ev) && st.have_flips && st.last_flip == 10 * MS && !st.pending);
    CHECK(!sc_last(&st, 1, (sc_flip){10 * MS, 1}, &ev));   /* nothing new */
    /* 499 ms, then exactly 500 ms, each closed by one new flip: no dump needed */
    sc_input(&st, 20 * MS); sc_input(&st, 200 * MS);
    CHECK(!sc_last(&st, 2, (sc_flip){519 * MS, 300}, &ev) && !st.pending);
    sc_input(&st, 600 * MS); sc_input(&st, 750 * MS);
    CHECK(sc_tick(&st, 1100 * MS, &ev) && ev.kind == SC_EV_TRIGGER);
    CHECK(sc_last(&st, 3, (sc_flip){1100 * MS, 4321}, &ev) == 1 && ev.end == SC_END_FLIP && ev.triggered);
    CHECK(ev.end_tick - ev.first_input == 500 * MS && ev.end_total_us == 4321 && ev.lost == 0);
    /* several new flips while no gap is open: none was needed, none is lost */
    CHECK(!sc_last(&st, 10003, (sc_flip){2000 * MS, 1}, &ev) && st.total_lost == 0 && st.last_flip == 2000 * MS);
    /* several new flips, the newest under the threshold after the input: the gap closed short, no dump */
    sc_input(&st, 2100 * MS);
    CHECK(!sc_last(&st, 10010, (sc_flip){2590 * MS, 1}, &ev) && !st.pending && st.total_lost == 0);
    /* several new flips, all before the input (read late): the gap stays open */
    sc_input(&st, 3000 * MS);
    CHECK(!sc_last(&st, 10015, (sc_flip){2999 * MS, 1}, &ev) && st.pending && st.recorded == 10015);
    /* several new flips, the newest 600 ms after the input: the dump decides, state untouched until it does */
    const sc_state before = st;
    CHECK(sc_last(&st, 10020, (sc_flip){3600 * MS, 9}, &ev) == SC_LAST_DUMP);
    CHECK(!memcmp(&st, &before, sizeof st));
    for (int i = 0; i < 8; i++) f[i] = (sc_flip){2995 * MS + (uint64_t)i * 100 * MS, (uint32_t)(100 + i)};
    /* dump read after the reading: two more flips; the first after the input (3095 ms) closes the gap at 95 ms */
    CHECK(!sc_flips(&st, f, 8, 10022, &ev) && !st.pending && st.recorded == 10022 && st.total_lost == 0);
    /* the same with a real stall: the first new flip after the input is 550 ms later, the newest 1 s later (reading), 970 ms (dump) */
    sc_input(&st, 4000 * MS);
    CHECK(sc_last(&st, 10030, (sc_flip){5000 * MS, 9}, &ev) == SC_LAST_DUMP);
    f[0] = (sc_flip){3950 * MS, 200};
    for (int i = 1; i < 8; i++) f[i] = (sc_flip){4550 * MS + (uint64_t)(i - 1) * 60 * MS, (uint32_t)(200 + i)};
    CHECK(sc_flips(&st, f, 8, 10030, &ev) == 1 && ev.end == SC_END_FLIP && ev.end_tick == 4550 * MS);
    CHECK(ev.end_total_us == 201 && ev.lost == 0);
    /* the dump could not be read: the newest flip ends the gap, the 7 flips not seen are lost */
    sc_input(&st, 6000 * MS);
    CHECK(sc_last(&st, 10038, (sc_flip){6700 * MS, 5}, &ev) == SC_LAST_DUMP);
    CHECK(sc_last_only(&st, 10038, (sc_flip){6700 * MS, 5}, &ev) == 1 && ev.end == SC_END_LOST && ev.lost == 7);
    CHECK(st.total_lost == 7 && !st.pending);
    /* a triggered gap closing with several new flips under the threshold still asks for the dump */
    sc_input(&st, 7000 * MS); sc_input(&st, 7200 * MS);
    CHECK(sc_tick(&st, 7500 * MS, &ev));
    st.threshold = 900 * MS;   /* the newest flip is under the threshold, the capture already taken */
    CHECK(sc_last(&st, 10040, (sc_flip){7800 * MS, 5}, &ev) == SC_LAST_DUMP);
    CHECK(sc_last_only(&st, 10040, (sc_flip){7800 * MS, 5}, &ev) == 1 && ev.triggered && ev.lost == 1);
    st.threshold = 500 * MS;
    /* the bridge restarted: recorded goes down, the open gap ends as reset */
    sc_input(&st, 8000 * MS);
    CHECK(sc_last(&st, 1, (sc_flip){8100 * MS, 1}, &ev) == 1 && ev.end == SC_END_RESET && st.resets == 1);
    CHECK(st.recorded == 1 && st.last_flip == 8100 * MS);
}

/* the last-flip path (dump only on SC_LAST_DUMP) reports the gaps the dump path reports, on a ring of 64 */
static void last_matches_dump(void)
{
    enum { CAP = 64, N = 6000 };
    static sc_flip all[N];
    sc_state d, l;
    sc_event ed, el;
    sc_init(&d, 500 * MS, 1 * MS, 2, 100 * MS); sc_init(&l, 500 * MS, 1 * MS, 2, 100 * MS);
    uint32_t seed = 12345, n = 0, gaps = 0, dumps = 0, stall = 0;
    uint64_t t = 0;
    for (int poll = 0; poll < 4000 && n < N - 8; poll++) {
        t += 50 * MS;
        seed = seed * 1103515245u + 12345u;
        const uint32_t r = seed >> 16;
        if (r % 3 == 0) { sc_input(&d, t - (r % 40) * MS); sc_input(&l, t - (r % 40) * MS); }
        /* bursts of 0-4 flips, and now and then none for 0.4-1.9 s (a stall, input still coming) */
        if (!stall && r % 53 == 0) stall = 8 + r % 30;
        const uint32_t k = stall ? (stall--, 0) : r % 5;
        for (uint32_t i = 0; i < k; i++, n++) { all[n].tick = t - (50 - 10 * i) * MS + 1; all[n].total_us = n; }
        const uint32_t first = n > CAP ? n - CAP : 0;
        const int a = sc_flips(&d, all + first, n - first, n, &ed);
        int b = sc_last(&l, n, n ? all[n - 1] : (sc_flip){0, 0}, &el);
        if (b == SC_LAST_DUMP) { dumps++; b = sc_flips(&l, all + first, n - first, n, &el); }
        CHECK(a == b);
        if (a) { gaps++; CHECK(ed.end_tick == el.end_tick && ed.end == el.end && ed.first_input == el.first_input); }
        CHECK(d.pending == l.pending && d.first_input == l.first_input && d.recorded == l.recorded);
        CHECK(sc_tick(&d, t, &ed) == sc_tick(&l, t, &el));
    }
    CHECK(gaps > 5 && dumps > 0 && d.total_lost == 0 && l.total_lost == 0);
}

/* #704: one HIDIdleTime event read with a latency that varies poll to poll is one input; new events still count */
static void input_reads(void)
{
    fresh();
    st.second = 1000 * MS;
    sc_flip f0 = {1 * MS, 1};
    sc_flips(&st, &f0, 1, 1, &ev);
    /* the event at 10 ms; each reading's window [before - idle, after - idle] holds it. Run Z5's rule (after - idle,
     * 1 ms dedupe) took the 3 ms and 9 ms late readings for new events. */
    const uint64_t lat[] = {50000, 3 * MS, 80000, 9 * MS, 100000, 2500 * 1000};
    for (unsigned i = 0; i < sizeof lat / sizeof lat[0]; i++) {
        const uint64_t lo = 10 * MS - 20000;   /* the kernel's clock read is 20 us after `before` */
        CHECK(sc_input_read(&st, lo, 10 * MS + lat[i]) == (i == 0));
    }
    CHECK(st.input_count == 1 && st.inputs == 1 && st.first_input == 10 * MS - 20000 && st.input_wide == 3);
    /* the window end tightens to the narrowest reading: an event 1.5 ms after it is new */
    CHECK(st.input_hi == 10 * MS + 50000);
    CHECK(sc_input_read(&st, 11 * MS + 600000, 11 * MS + 650000) && st.input_count == 2 && st.inputs == 2);
    /* an event read late the first time (window 5 ms wide) and then on time: one input */
    CHECK(sc_input_read(&st, 3000 * MS, 3005 * MS) && !sc_input_read(&st, 3000 * MS + 10000, 3000 * MS + 60000));
    /* intervals: 1.6 ms, then 2.99 s, then 70 s */
    CHECK(sc_input_read(&st, 73000 * MS, 73000 * MS + 50000));
    CHECK(st.input_count == 4 && st.input_iv[0] == 1 && st.input_iv[1] == 1 && st.input_iv[2] == 0 &&
          st.input_iv[3] == 1);
}

/* #704: an operator-forced gap holds through flips until its capture, then closes at the next flip, marked forced */
static void forced(void)
{
    sc_flip f[4];
    fresh();
    CHECK(!sc_force(&st, 5 * MS));   /* no flips readable yet */
    f[0] = (sc_flip){10 * MS, 1};
    sc_flips(&st, f, 1, 1, &ev);
    /* a real gap is open: the request waits */
    sc_input(&st, 20 * MS);
    CHECK(!sc_force(&st, 30 * MS) && !st.forced);
    f[1] = (sc_flip){40 * MS, 1};
    CHECK(!sc_flips(&st, f, 2, 2, &ev) && !st.pending);
    CHECK(sc_force(&st, 100 * MS) && st.pending && st.forced && st.inputs == 0 && st.id == 2);
    /* flips before the threshold do not close it, by the dump or by the last-flip reading */
    f[2] = (sc_flip){200 * MS, 1};
    CHECK(!sc_flips(&st, f, 3, 3, &ev) && st.pending);
    CHECK(!sc_last(&st, 9, (sc_flip){650 * MS, 1}, &ev) && st.pending && st.recorded == 9);
    CHECK(!sc_tick(&st, 599 * MS, &ev));
    /* at the threshold it asks for its capture with no input at all */
    CHECK(sc_tick(&st, 600 * MS, &ev) && ev.kind == SC_EV_TRIGGER && ev.forced && ev.inputs == 0 && ev.id == 2);
    CHECK(!sc_tick(&st, 650 * MS, &ev));
    /* the next new flip closes it */
    CHECK(sc_last(&st, 10, (sc_flip){700 * MS, 33}, &ev) == 1 && ev.kind == SC_EV_GAP && ev.forced && ev.triggered);
    CHECK(ev.end == SC_END_FLIP && ev.end_tick - ev.first_input == 600 * MS && !st.pending);
    /* the next real gap is not forced */
    sc_input(&st, 800 * MS); sc_input(&st, 1000 * MS);
    CHECK(sc_tick(&st, 1300 * MS, &ev) && !ev.forced);
    /* a forced gap still open when the recorder stops is reported as exit once triggered */
    CHECK(sc_last(&st, 11, (sc_flip){1400 * MS, 1}, &ev) == 1 && !ev.forced);
    CHECK(sc_force(&st, 2000 * MS) && sc_tick(&st, 2500 * MS, &ev));
    CHECK(sc_finish(&st, 2600 * MS, &ev) && ev.forced && ev.end == SC_END_EXIT);
}

/* #705: flip_heads, a gap closes at a flip on any display */
static sc_head hd[SC_SLOTS];
static void hflip(uint32_t slot, uint64_t tick) { hd[slot].count++; hd[slot].last_tick = tick; }

static void heads(void)
{
    fresh();
    memset(hd, 0, sizeof hd);
    /* nothing armed before the first flip on any slot */
    CHECK(!sc_heads(&st, hd, &ev) && !st.have_flips);
    sc_input(&st, 5 * MS);
    CHECK(!st.pending);
    /* the first flip is on slot 1 (the internal panel dark): detection starts */
    hflip(1, 10 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && st.have_flips && st.last_flip == 10 * MS && st.recorded == 1);
    /* an input closed by slot 1 alone: under the threshold, nothing reported */
    sc_input(&st, 20 * MS);
    CHECK(st.pending);
    hflip(1, 36 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && !st.pending && st.last_flip == 36 * MS);
    /* a stall on both: input at 100 ms, then nothing until slot 1 at 700 and slot 0 at 720 */
    sc_input(&st, 100 * MS); sc_input(&st, 300 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && st.pending);
    CHECK(sc_tick(&st, 600 * MS, &ev) && ev.kind == SC_EV_TRIGGER);
    hflip(1, 700 * MS); hflip(0, 720 * MS);
    CHECK(sc_heads(&st, hd, &ev) == 1 && ev.kind == SC_EV_GAP && ev.end == SC_END_FLIP && ev.slot == 1);
    CHECK(ev.end_tick == 700 * MS && ev.first_input == 100 * MS && !st.pending && st.last_flip == 720 * MS);
    /* slot 0 closes it with one new flip: slot 0, exact */
    sc_input(&st, 800 * MS); sc_input(&st, 900 * MS);
    hflip(0, 1400 * MS);
    CHECK(sc_heads(&st, hd, &ev) == 1 && ev.slot == 0 && ev.end_tick == 1400 * MS);
    /* slot 0 with three new flips past the threshold: its dump gives the first after the input */
    sc_input(&st, 1500 * MS); sc_input(&st, 1700 * MS);
    sc_flip f0[3] = {{2050 * MS, 11}, {2066 * MS, 12}, {2083 * MS, 13}};
    hd[0].count += 3; hd[0].last_tick = 2083 * MS;
    const uint64_t rec = st.recorded;
    CHECK(sc_heads(&st, hd, &ev) == SC_LAST_DUMP && st.pending && st.recorded == rec);
    CHECK(sc_heads_dump(&st, hd, f0, 3, &ev) == 1 && ev.slot == 0 && ev.end_tick == 2050 * MS && ev.end_total_us == 11);
    CHECK(!st.pending && st.last_flip == 2083 * MS);
    /* a dump that cannot be read: the reading closes it from slot 0's newest flip */
    sc_input(&st, 2200 * MS); sc_input(&st, 2400 * MS);
    hd[0].count += 2; hd[0].last_tick = 2800 * MS;
    CHECK(sc_heads(&st, hd, &ev) == SC_LAST_DUMP);
    CHECK(sc_heads_dump(&st, hd, NULL, 0, &ev) == 1 && ev.end_tick == 2800 * MS && ev.end == SC_END_FLIP);
    /* a slot with a new flip before the input does not close it; a later one on another slot does */
    sc_input(&st, 3000 * MS);
    hflip(2, 2990 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && st.pending);
    hflip(3, 3010 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && !st.pending);
    /* failed flips are not flips */
    sc_input(&st, 3100 * MS);
    hd[1].failed++;
    CHECK(!sc_heads(&st, hd, &ev) && st.pending);
    /* a forced gap holds through slot 1's flips until its capture */
    hflip(1, 3120 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && !st.pending);
    CHECK(sc_force(&st, 3200 * MS));
    hflip(1, 3300 * MS);
    CHECK(!sc_heads(&st, hd, &ev) && st.pending);
    CHECK(sc_tick(&st, 3700 * MS, &ev) && ev.forced);
    hflip(1, 3716 * MS);
    CHECK(sc_heads(&st, hd, &ev) == 1 && ev.forced && ev.slot == 1);
    /* a restart (counts down) ends an open gap; an empty restart waits for the first flip again */
    sc_input(&st, 4000 * MS);
    CHECK(sc_tick(&st, 4600 * MS, &ev) == 0);   /* one input */
    sc_input(&st, 4300 * MS);
    CHECK(sc_tick(&st, 4600 * MS, &ev) == 1);
    memset(hd, 0, sizeof hd);
    CHECK(sc_heads(&st, hd, &ev) == 1 && ev.end == SC_END_RESET && st.resets == 1 && !st.have_flips);
    sc_input(&st, 5000 * MS);
    CHECK(!st.pending);
}

/* #705 seeded run: slot 0 idle, slot 1 flips at 60 Hz under input (no gap); then both idle under input (a stall) */
static void heads_external(void)
{
    fresh();
    memset(hd, 0, sizeof hd);
    hflip(0, 1 * MS);
    sc_heads(&st, hd, &ev);
    const uint64_t frame = 16666667ull;
    uint64_t next = 2 * MS, t = 0;
    uint32_t seed = 705, gaps = 0, triggers = 0;
    for (int poll = 1; poll <= 1200; poll++) {   /* 60 s at 50 ms */
        t = poll * 50 * MS;
        seed = seed * 1103515245u + 12345u;
        if ((seed >> 16) % 2) sc_input(&st, t - ((seed >> 16) % 40) * MS);
        while (next <= t) { hflip(1, next); next += frame; }
        gaps += sc_heads(&st, hd, &ev) == 1;
        triggers += sc_tick(&st, t, &ev);
    }
    CHECK(gaps == 0 && triggers == 0 && hd[0].count == 1 && hd[1].count > 3500);
    /* both idle for 1.5 s with input every 100 ms: a trigger, then slot 1's flip closes the gap */
    const uint64_t idle = t;
    for (int poll = 1; poll <= 30; poll++) {
        t = idle + poll * 50 * MS;
        if (poll % 2) sc_input(&st, t - 3 * MS);
        triggers += sc_tick(&st, t, &ev);
        CHECK(sc_heads(&st, hd, &ev) == 0);
    }
    CHECK(triggers == 1 && st.pending && st.inputs >= 10);
    hflip(1, t + 10 * MS);
    CHECK(sc_heads(&st, hd, &ev) == 1 && ev.end == SC_END_FLIP && ev.slot == 1 && ev.triggered);
    CHECK(ev.end_tick - ev.first_input >= 1400 * MS && ev.end_tick == t + 10 * MS);
}

/* Run Z8: the wall clock steps back 8 h a minute into the boot and an IOHIDSystem reading at login has no event (its
 * idle time is the kernel's uptime, past the tick before the read). Ticks are what the recorder schedules and computes
 * with; the wall clock is only a label. */
static void clock_step(void)
{
    /* the recorder's loop for 1066 s of uptime at 50 ms polls, its tally on sc_elapsed: a tally at 300, 600 and 900 s
     * while the wall label jumps back 8 h at 60 s; the old rule (wall now - wall at the last tally >= 300) gave none */
    const uint64_t start = 34368 * MS, step_at = 60000 * MS, every = 300000 * MS;
    const double wall0 = 1794767720.0;
    uint64_t last_tally = start;
    double wall_last = wall0;
    int tallies = 0, wall_tallies = 0;
    uint64_t due[4] = {0};
    for (uint64_t t = start; t <= 1066000 * MS; t += 50 * MS) {
        const double wall = wall0 + (double)(t - start) / 1e9 - (t >= step_at ? 28800.0 : 0.0);
        if (sc_elapsed(last_tally, t, every)) { if (tallies < 4) due[tallies] = t; tallies++; last_tally = t; }
        if (wall - wall_last >= 300) { wall_tallies++; wall_last = wall; }
    }
    CHECK(tallies == 3 && wall_tallies == 0);
    CHECK(due[0] == start + every && due[1] == start + 2 * every && due[2] == start + 3 * every);
    CHECK(!sc_elapsed(5000 * MS, 4000 * MS, 1));   /* a since after now is not elapsed, not a wrapped huge value */
    CHECK(sc_delta(43323723951ull, 48268126669ull) == -4944402718ll && sc_delta(5, 3) == 2);

    /* the login reading: idle = uptime at the kernel's read, 26114 ticks after `before`: no input, nothing opened */
    sc_flip f[4];
    fresh();
    f[0] = (sc_flip){43273 * MS, 1};
    sc_flips(&st, f, 1, 1, &ev);
    CHECK(sc_input_idle(&st, 43323 * MS, 43323 * MS + 40000, 0) == 1 && st.pending);   /* idle 0: an input now */
    CHECK(sc_input_idle(&st, 43400 * MS, 43400 * MS + 30000, 43400 * MS + 26114) == 0);
    CHECK(sc_input_idle(&st, 43400 * MS, 43400 * MS + 30000, 43400 * MS) == 0);   /* an event at tick 0 */
    CHECK(st.newest_input == 43323 * MS && st.inputs == 1 && st.input_count == 1);
    sc_input_idle(&st, 43700 * MS, 43700 * MS + 30000, 0);
    CHECK(sc_tick(&st, 43900 * MS, &ev) && ev.newest_input == 43700 * MS);
    f[1] = (sc_flip){48268 * MS, 4349};
    CHECK(sc_flips(&st, f, 2, 2, &ev) == 1 && ev.end == SC_END_FLIP && ev.newest_input == 43700 * MS);
    CHECK(ev.newest_input < (1ull << 63) && !st.pending);
    /* detection still works after it: the next input opens a gap the next flip closes */
    sc_input_idle(&st, 50000 * MS, 50000 * MS + 30000, 0);
    sc_input_idle(&st, 50300 * MS, 50300 * MS + 30000, 0);
    CHECK(st.pending && st.first_input == 50000 * MS);
    f[2] = (sc_flip){50700 * MS, 1};
    CHECK(sc_flips(&st, f, 3, 3, &ev) == 1 && ev.end_tick == 50700 * MS && !st.pending);
    /* a reading taken while `after` is before `before` (not a real clock) is no input */
    CHECK(sc_input_idle(&st, 60000 * MS, 59000 * MS, 0) == 0 && !st.pending);

    /* a flip older than the open gap's input does not close it or wrap: heads, a slot whose new flip is older */
    fresh();
    memset(hd, 0, sizeof hd);
    hflip(0, 1000 * MS);
    sc_heads(&st, hd, &ev);
    sc_input(&st, 2000 * MS); sc_input(&st, 2200 * MS);
    hflip(1, 1500 * MS);   /* slot 1's first flip: committed before the input */
    CHECK(sc_heads(&st, hd, &ev) == 0 && st.pending && st.first_input == 2000 * MS);
    /* a bridge restart whose new ring is empty or older ends the gap no earlier than its input */
    memset(hd, 0, sizeof hd);
    CHECK(sc_heads(&st, hd, &ev) == 1 && ev.end == SC_END_RESET && ev.end_tick == 2000 * MS);
    CHECK(sc_delta(ev.end_tick, ev.first_input) == 0);
    fresh();
    f[0] = (sc_flip){1000 * MS, 1};
    sc_flips(&st, f, 1, 10, &ev);
    sc_input(&st, 2000 * MS);
    f[0] = (sc_flip){500 * MS, 1};
    CHECK(sc_flips(&st, f, 1, 1, &ev) == 1 && ev.end == SC_END_RESET && ev.end_tick == 2000 * MS);
    CHECK(sc_flips(&st, f, 0, 0, &ev) == 0);
}

int main(void)
{
    threshold();
    late_flip_before_input();
    wraparound();
    restart();
    last_flip();
    last_matches_dump();
    input_reads();
    forced();
    heads();
    heads_external();
    clock_step();
    puts("StallCoreTests OK");
    return 0;
}
