// Ace S10 the frame meter's live channel (plugin/nvmtl_live.h): the off path's budget (target checks and ledger
// visits over 10 s of commits at 120 Hz), the on path's windows (a 60 fps app with one slow frame, packed words read
// back), turning off, and saturation. #939: an app that presents its drawables itself with drawables QuartzCore
// never shows (Maps in run 1121h), no presented answers at all, two layers, and the target moving without a commit.
// Run 1121k: drawables that share a refresh, the window's real length, and the running total against the Metal HUD's
// rule over the same presented times.
// The plugin glue (NVMTLDevice.m nvmtl_live_commit, nvmtl_live_drawable, nvmtl_live_watch) calls these per event.
// Build and run: xcrun clang -O1 -g -fsanitize=address,undefined -Wall -Wextra tests/LiveChannelTests.c -o /tmp/lct && /tmp/lct
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../plugin/nvmtl_live.h"

static const uint64_t MS = 1000000, P = 8333333;
static unsigned f(uint64_t w, unsigned shift, unsigned bits) { return (unsigned)((w >> shift) & ((1ull << bits) - 1)); }

int main(void)
{
    // Off: 1200 commits in 10 s, with completions, waits and presents. The target is asked at most once per
    // NVLV_CHECK_NS (41 times at most) and the ledger is never touched.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS, w[NVLV_WORDS]; unsigned asks = 0;
        for (unsigned i = 0; i < 1200; i++, t += P) {
            if (nvlv_due(&s, t)) { asks++; nvlv_set(&s, 0, t, P); }
            nvlv_commit(&s, t, MS, 3, 10); nvlv_done(&s, t, 2 * MS); nvlv_wait(&s, t, MS);
            assert(!nvlv_present(&s, 1, 3000000, t)); nvlv_presented(&s, t);
            assert(!nvlv_publish_due(&s, t, w));
        }
        assert(asks == s.checks && asks <= 41 && asks >= 38);   // at most one per 250 ms of commits
        assert(s.l.visits == 0);
    }
    // On: a 60 fps app (a present every 2P), each frame 2 commits of 1 ms encode and 1.5 ms GPU each; frame 40 takes
    // 4P with 20 ms of GPU. The first window closes 0.5 s after the meter named the process and is classified against
    // the panel period (warm-up); the second against the app's own 2P, so only frame 40 is late, by its GPU time.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS, w[NVLV_WORDS]; int windows = 0; uint32_t last_seq = 0;
        assert(nvlv_due(&s, t)); nvlv_set(&s, 1, t, P);
        for (unsigned frame = 0; frame < 70; frame++) {
            const int slow = frame == 40;
            const uint64_t d = slow ? 4 * P : 2 * P;
            for (unsigned c = 0; c < 2; c++) {
                const uint64_t ct = t + (c + 1) * MS;
                nvlv_commit(&s, ct, MS, 2, 5);
                nvlv_done(&s, ct, slow ? 10 * MS : 3 * MS / 2);
            }
            t += d;
            assert(nvlv_present(&s, 1, 3000000, t)); nvlv_presented(&s, t);   // shown when presented
            if (nvlv_due(&s, t)) nvlv_set(&s, 1, t, P);
            if (nvlv_publish_due(&s, t, w)) {
                windows++;
                const unsigned frames = f(w[0], 48, 16), commits = f(w[0], 32, 16), late = f(w[0], 16, 16), seq = f(w[0], 0, 16);
                assert(seq == last_seq + 1); last_seq = seq;
                assert(frames >= 27 && frames <= 31);   // 0.5 s of 16.7 ms frames
                assert(commits >= 2 * frames && commits <= 2 * frames + 4);
                assert(f(w[1], 32, 32) == commits * 1000);   // encode us
                assert(f(w[4], 48, 16) == frames + (windows == 1) && f(w[4], 32, 16) == 0);   // every present shown (the first opens the ledger)
                if (windows == 1) assert(f(w[3], 0, 4) == 1 && late >= frames - 2);   // warm-up: against the panel period
                if (windows == 2) {
                    assert(f(w[3], 0, 4) == 2);                          // the app's 2P
                    assert(late == 1 && f(w[3], 52, 12) == 1);           // frame 40, by its GPU time (20 ms > 16.7 ms)
                    assert(f(w[2], 32, 16) == 20000);                    // the largest GPU time of a frame, us
                    assert(f(w[1], 0, 32) == (commits - 2) * 1500 + 20000);
                }
            }
        }
        assert(windows == 2);
        nvlv_set(&s, 0, t, P);   // the meter moved to another app
        nvlv_commit(&s, t + MS, MS, 1, 1);
        assert(!nvlv_publish_due(&s, t + NVLV_PUBLISH_NS, w));
    }
    // #939, Maps in run 1121h: the app presents a drawable every refresh itself, 4 commits a frame, and QuartzCore
    // reports every 4th drawable never shown (presentedTime 0); each answer comes one refresh after its present.
    // A window reads 45 frames of 60 presents with 15 dropped, not 0 frames.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS, w[NVLV_WORDS]; int windows = 0;
        assert(nvlv_due(&s, t)); assert(nvlv_target(&s, 77, 77, t, P) == 1);
        for (unsigned frame = 0; frame < 190; frame++, t += P) {
            for (unsigned c = 0; c < 4; c++) { nvlv_commit(&s, t + c * MS, MS / 4, 1, 20); nvlv_done(&s, t + c * MS, MS); }
            if (frame) nvlv_presented(&s, (frame - 1) % 4 == 3 ? 0 : t);   // the previous drawable's answer
            assert(nvlv_present(&s, 0x1000, 2048 * 1536, t + 5 * MS));
            if (!nvlv_publish_due(&s, t + 5 * MS, w)) continue;
            const unsigned frames = f(w[0], 48, 16), commits = f(w[0], 32, 16);
            const unsigned calls = f(w[4], 48, 16), dropped = f(w[4], 32, 16);
            if (++windows == 1) continue;   // the warm-up window
            assert(calls >= 59 && calls <= 61 && commits >= 4 * calls - 4 && commits <= 4 * calls + 4);
            assert(dropped >= 14 && dropped <= 16 && frames >= 44 && frames <= 46);
            assert(frames + dropped >= calls - 1 && frames + dropped <= calls + 1);
            assert(f(w[3], 0, 4) == 1);   // the app's frame period is the panel's
        }
        assert(windows == 3);
    }
    // No presented answers (a layer that is not on a display): the presents are still counted, with no frames.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS, w[NVLV_WORDS]; int windows = 0;
        assert(nvlv_due(&s, t)); assert(nvlv_target(&s, 77, 77, t, P) == 1);
        for (unsigned frame = 0; frame < 70; frame++, t += P) {
            nvlv_commit(&s, t, MS, 1, 1);
            assert(nvlv_present(&s, 0x1000, 640 * 480, t));
            if (nvlv_publish_due(&s, t, w)) { windows++; assert(f(w[0], 48, 16) == 0 && f(w[4], 48, 16) >= 59 && f(w[4], 32, 16) == 0); }
        }
        assert(windows == 1);
    }
    // Two layers: the frames are those of the layer with the largest drawable. A smaller layer is followed once the
    // large one has not presented for NVLV_LAYER_IDLE_NS, and the large one takes over again with its next present.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS; const uint64_t big = 0xb16, small = 0x5a11;
        assert(nvlv_due(&s, t)); assert(nvlv_target(&s, 77, 77, t, P) == 1);
        assert(nvlv_present(&s, small, 200 * 100, t));          // the first layer seen
        assert(nvlv_present(&s, big, 2048 * 1536, t + MS));     // larger: followed from here
        for (unsigned i = 1; i <= 60; i++) {
            assert(!nvlv_present(&s, small, 200 * 100, t + i * P));
            if (i % 2 == 0) assert(nvlv_present(&s, big, 2048 * 1536, t + i * P + MS));
        }
        assert(s.calls == 1 + 1 + 30);
        t += 60 * P + MS;
        assert(!nvlv_present(&s, small, 200 * 100, t + NVLV_LAYER_IDLE_NS - MS));
        assert(nvlv_present(&s, small, 200 * 100, t + NVLV_LAYER_IDLE_NS));
        assert(nvlv_present(&s, small, 200 * 100, t + NVLV_LAYER_IDLE_NS + P));
        assert(nvlv_present(&s, big, 2048 * 1536, t + NVLV_LAYER_IDLE_NS + 2 * P));
        assert(!nvlv_present(&s, small, 200 * 100, t + NVLV_LAYER_IDLE_NS + 3 * P));
    }
    // The meter moves to another app while this one makes no commit (Maps behind TextEdit in run 1121h): the watch's
    // reading turns the process off by itself; named again, it starts a new window.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS, w[NVLV_WORDS];
        assert(nvlv_target(&s, 0, 77, t, P) == 0 && !s.on);          // no target
        assert(nvlv_target(&s, 77, 77, t, P) == 1 && s.on);
        assert(nvlv_target(&s, 77, 77, t + MS, P) == 0 && s.on);     // named again: nothing restarts
        assert(nvlv_present(&s, 1, 100, t + 2 * MS)); nvlv_presented(&s, t + 2 * MS);
        assert(nvlv_target(&s, 78, 77, t + 3 * MS, P) == -1 && !s.on);
        const uint64_t visits = s.l.visits;
        assert(!nvlv_present(&s, 1, 100, t + 4 * MS)); nvlv_presented(&s, t + 4 * MS);   // a late answer changes nothing
        assert(s.l.visits == visits && !nvlv_publish_due(&s, t + 2 * NVLV_PUBLISH_NS, w));
        assert(nvlv_target(&s, 0, 77, t + 5 * MS, P) == 0);
        assert(nvlv_target(&s, 77, 77, t + 6 * MS, P) == 1 && s.seq == 0 && s.calls == 0 && s.shown == 0 && !s.layer);
    }
    // #939, Maps in run 1121k (the meter read 4 fps above the Metal HUD). The app presents every refresh and commits
    // 4 times in the first 3 ms of a frame, so a window closes up to 5 ms late. Of the answers, every 5th is 0, every
    // 7th repeats the previous shown time (two drawables in one refresh) and every 31st is earlier than it. The HUD
    // double logs a frame for a presented interval above zero. Each window's counts over its own length are the
    // rates; the frames of all windows are the running total's growth; and between two readings of w5 the total
    // grows by exactly the frames the HUD logged between those two presented times.
    {
        nvlv_state s; memset(&s, 0, sizeof s);
        uint64_t t = 1000 * MS, w[NVLV_WORDS], closed = t, hud_prev = 0, shown_time = 0;
        static uint64_t hud[400]; unsigned hud_n = 0, windows = 0, frames_sum = 0, same = 0;
        uint64_t n0 = 0, t0 = 0, n1 = 0, t1 = 0;
        assert(nvlv_due(&s, t)); assert(nvlv_target(&s, 77, 77, t, P) == 1);
        for (unsigned frame = 0; frame < 400; frame++, t += P) {
            if (frame) {   // the previous drawable's answer
                uint64_t a = t - 2 * MS;
                if (frame % 5 == 0) a = 0;
                else if (frame % 7 == 0) { a = shown_time; same++; }
                else if (frame % 31 == 0) { a = shown_time - MS; same++; }
                else shown_time = a;
                nvlv_presented(&s, a);
                if (a) { if (a > hud_prev) hud[hud_n++] = a; hud_prev = a > hud_prev ? a : hud_prev; }
            }
            assert(nvlv_present(&s, 0x1000, 2048 * 1536, t));
            for (unsigned c = 0; c < 4; c++) {
                const uint64_t now = t + c * MS;
                nvlv_commit(&s, now, MS / 4, 1, 20);
                if (!nvlv_publish_due(&s, now, w)) continue;
                const uint64_t len_us = f(w[4], 0, 32), total = w[5] >> NVLV_SHOWN_US_BITS, last_us = w[5] & ((1ull << NVLV_SHOWN_US_BITS) - 1);
                assert(len_us == (now - closed) / 1000 && len_us >= 500000 && len_us <= 508400);
                closed = now;
                const unsigned frames = f(w[0], 48, 16), calls = f(w[4], 48, 16), dropped = f(w[4], 32, 16);
                assert(frames + dropped + 2 >= calls && frames + dropped <= calls + 1);   // the first answer opens the ledger
                frames_sum += frames;
                assert(total == frames_sum + 1 && last_us == shown_time / 1000);   // the first frame opens the ledger
                if (++windows == 2) { n0 = total; t0 = shown_time; }
                if (windows == 6) { n1 = total; t1 = shown_time; }
                if (windows < 2) continue;
                // presents at 120/s read 120 +- 1 from the counts over the length, where twice the count reads up to 122
                const unsigned rate = (unsigned)((calls * 1000000ull + len_us / 2) / len_us);
                assert(rate >= 119 && rate <= 121);
            }
        }
        assert(windows == 6 && same > 50 && n1 > n0);
        unsigned logged = 0;
        for (unsigned i = 0; i < hud_n; i++) logged += hud[i] > t0 && hud[i] <= t1;
        assert(logged == n1 - n0);
        // 2 s at 120 presents/s: 80 % answered with a time, of those the repeats left out
        assert(logged >= 150 && logged <= 170);
    }
    // Saturation: counts past a field's width stay at its maximum; the running total and its time wrap.
    {
        nvfl_ledger l; memset(&l, 0, sizeof l); uint64_t w[NVLV_WORDS];
        l.flips = 70000; l.commits = 1; l.enc_max = 100000ull * MS; l.late_gpu = 5000; l.pauses = 99;
        nvlv_pack(&l, 0x12345, 99, 70000, 3, 5000ull * 1000 * MS, (1ull << 24) + 5, ((1ull << 40) + 9) * 1000, w);
        assert(f(w[0], 48, 16) == 0xffff && f(w[0], 32, 16) == 1 && f(w[0], 0, 16) == 0x2345);
        assert(f(w[2], 48, 16) == 0xffff && f(w[3], 52, 12) == 0xfff && f(w[3], 0, 4) == 15);
        assert(f(w[4], 48, 16) == 0xffff && f(w[4], 32, 16) == 3 && f(w[4], 0, 32) == 0xffffffff);
        assert(w[5] >> 40 == 5 && (w[5] & ((1ull << 40) - 1)) == 9);
    }
    puts("LiveChannelTests: ok");
    return 0;
}
