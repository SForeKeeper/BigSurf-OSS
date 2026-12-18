// #920 (SM0) the frame ledger (plugin/nvmtl_frame_ledger.h): flip intervals at 120 Hz by cadence, pauses left out,
// late intervals by cause, a completion that lands after its flip, flips not seen one by one, and the ring slots the
// per-frame entry points touch.
// Build and run: xcrun clang++ -std=c++17 -O1 -g -fsanitize=address,undefined tests/FrameLedgerTests.cpp -o /tmp/flt && /tmp/flt
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../plugin/nvmtl_frame_ledger.h"

static const uint64_t P = 8333333;   // 120 Hz
static const uint64_t MS = 1000000;

// A frame as WindowServer makes one: `commits` buffers committed during the interval, each with enc and gpu time,
// completing before the flip unless `late_done`, then the flip at `t + d`.
struct Sim {
    nvfl_ledger l; uint64_t t = 1000 * MS, recorded = 100;
    Sim() { nvfl_init(&l, P); nvfl_flip(&l, recorded, t); }
    void frame(uint64_t d, unsigned commits = 2, uint64_t enc = MS, uint64_t gpu = MS, uint64_t wait = 0, bool late_done = false,
               unsigned flips = 1) {
        uint64_t commit_ticks[8];
        for (unsigned c = 0; c < commits; c++) {
            commit_ticks[c] = t + (c + 1) * d / (commits + 2);
            nvfl_commit(&l, commit_ticks[c], enc, 39, 120);
            if (!late_done) nvfl_done(&l, commit_ticks[c], gpu);
        }
        if (wait) nvfl_wait(&l, t + d / 2, wait);
        t += d; recorded += flips;
        nvfl_flip(&l, recorded, t);
        if (late_done) for (unsigned c = 0; c < commits; c++) nvfl_done(&l, commit_ticks[c], gpu);   // after its flip
    }
    void settle() { frame(P, 0); frame(P, 0); }   // two newer flips classify everything before
};

int main() {
    // Cadence at 120 Hz with 1 ms of jitter either way: 40 at 1P, 30 at 2P, 20 at 3P, 10 at 4P, 5 at 5P and 7P.
    {
        Sim s;
        const uint64_t want[5] = { 40, 30, 20, 10, 10 };
        int jitter = 0;
        for (unsigned b = 0; b < 5; b++)
            for (uint64_t k = 0; k < want[b]; k++) {
                const uint64_t mult = b < 4 ? b + 1 : (k & 1 ? 5 : 7);
                const int64_t j = (jitter++ % 3 - 1) * (int64_t)MS;
                s.frame((uint64_t)((int64_t)(mult * P) + j));
            }
        s.settle();
        nvfl_ledger w; nvfl_take(&s.l, &w);
        for (unsigned b = 0; b < 5; b++) assert(w.cadence[b] == want[b] + (b == 0 ? 1 : 0));   // settle's first frame
        assert(w.pauses == 0 && w.unseen == 0);
        assert(w.flips == 112);
        assert(w.late == 70);   // every interval of 2P or more
        assert(w.late_none == 70);   // 2 ms of encode and GPU each: no cause over its threshold
        assert(w.commits == 220 && w.passes == 220 * 39 && w.draws == 220 * 120);
        assert(w.enc_ns == 220 * MS && w.gpu_ns == 220 * MS);
        assert(w.enc_max == 2 * MS && w.gpu_max == 2 * MS);
        // the window starts at zero; the ring goes on
        nvfl_ledger z; nvfl_take(&s.l, &z);
        assert(z.flips == 0 && z.commits == 0 && z.cadence[0] == 0 && z.late == 0 && z.last_recorded == w.last_recorded);
    }
    // Pauses of 100 ms or more are counted and left out of cadence and late counts.
    {
        Sim s;
        s.frame(P); s.frame(150 * MS); s.frame(P); s.frame(2 * P); s.frame(3000 * MS); s.frame(P);
        s.settle();
        nvfl_ledger w; nvfl_take(&s.l, &w);
        assert(w.pauses == 2);
        assert(w.cadence[0] == 4 && w.cadence[1] == 1 && w.cadence[2] == 0 && w.late == 1);
    }
    // Each attribution class, in its order of precedence.
    {
        Sim s;
        s.frame(3 * P, 1, MS, 10 * MS);              // gpu: GPU over a period
        s.frame(3 * P, 1, 10 * MS, 10 * MS);         // gpu still wins over enc
        s.frame(2 * P, 1, MS, MS, 3 * MS);           // wait: over a quarter period
        s.frame(2 * P, 1, 9 * MS, MS);               // enc
        s.frame(2 * P, 2, 3 * MS, 2 * MS);           // sum: 6 + 4 ms, neither alone over P
        s.frame(2 * P, 1, MS, MS);                   // none
        s.frame(14 * MS, 1, MS, 9 * MS);             // 1.68 P is late (2P bucket)
        s.frame(12 * MS, 1, MS, 9 * MS);             // 1.44 P is not late
        s.settle();
        nvfl_ledger w; nvfl_take(&s.l, &w);
        assert(w.late == 7);
        assert(w.late_gpu == 3 && w.late_wait == 1 && w.late_enc == 1 && w.late_sum == 1 && w.late_none == 1);
        assert(w.cadence[0] == 1 + 1 && w.cadence[1] == 5 && w.cadence[2] == 2);
        assert(w.wait_ns == 3 * MS && w.waits == 1 && w.wait_max == 3 * MS);
    }
    // A completion after its flip still counts in its interval, and so its cause; one two flips late does not.
    {
        Sim s;
        s.frame(3 * P, 1, MS, 10 * MS, 0, true);   // completes after its flip, before the next
        s.settle();
        nvfl_ledger w; nvfl_take(&s.l, &w);
        assert(w.late == 1 && w.late_gpu == 1 && w.done_late == 0 && w.gpu_ns == 10 * MS);

        nvfl_commit(&s.l, s.t + MS, MS, 1, 1);
        const uint64_t c = s.t + MS;
        s.frame(3 * P, 0); s.frame(P, 0);   // two flips before it completes: classified without it
        nvfl_done(&s.l, c, 10 * MS);
        s.settle();
        nvfl_take(&s.l, &w);
        assert(w.late == 1 && w.late_gpu == 0 && w.late_none == 1 && w.done_late == 1 && w.gpu_ns == 10 * MS);
    }
    // Flips not seen one by one: counted as flips and unseen, the interval they closed is not classified.
    {
        Sim s;
        s.frame(P); s.frame(3 * P, 2, MS, MS, 0, false, 3); s.frame(P);
        s.settle();
        nvfl_ledger w; nvfl_take(&s.l, &w);
        assert(w.flips == 7 && w.unseen == 2);
        assert(w.cadence[0] == 3 && w.late == 0);
        // the bridge started again (its count went back): a fresh reading, no interval
        nvfl_flip(&s.l, 5, s.t + P);
        nvfl_take(&s.l, &w);
        assert(w.flips == 0 && s.l.last_recorded == 5);
    }
    // Operation budget per frame: a commit and a wait touch one ring slot, a flip two, a completion at most the ring.
    {
        Sim s;
        for (int i = 0; i < 1000; i++) s.frame(i % 3 ? P : 2 * P, 3, MS, MS, i % 5 ? 0 : MS, (i & 7) == 0);
        const uint64_t frames = 1000, commits = 3000, waits = 200;
        assert(s.l.visits <= commits + waits + 2 * frames + 2 + NVFL_RING * commits);
        // completions in the open or the previous interval: two slots at most
        assert(s.l.visits <= commits + waits + 2 * (frames + 1) + 2 * commits);
    }
    std::puts("FrameLedgerTests: ok");
    return 0;
}
