// #624 stage 3: the queue-loss decision (plugin/nvmtl_recover.h), driven as nvmtl_vk_submit_finish and
// nvmtl_vk_queue_recover drive it. A double of the backend's generation counter and in-flight buffers replays the
// orders the plugin's threads can take: one guilty buffer per loss, every other buffer of that generation a victim
// whatever its fence wait returned, later generations unaffected, and the backend off only without the export.
//
// Build and run:
//   xcrun clang++ -std=c++17 -O1 -Wall -Wextra -Werror tests/RecoverTests.cpp -o RecoverTests && ./RecoverTests
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#include "../plugin/nvmtl_recover.h"

namespace {

// The backend's state: g_state, g_queue_gen and whether the ICD exports bigsurf_anv_replace_queues.
struct Backend {
    bool on = true, have_export = true, export_ok = true;
    uint32_t gen = 0;
    unsigned replaced = 0;
};

// nvmtl_vk_queue_recover's body under nvmtl_submit_mutex.
int recover(Backend &b, uint32_t fgen) {
    if (!b.on) return NVMTL_LOSS_OFF;
    if (nvmtl_recover_claim(fgen, b.gen) == NVMTL_LOSS_VICTIM) return NVMTL_LOSS_VICTIM;
    if (b.have_export) b.gen++;
    const int loss = nvmtl_recover_outcome(b.have_export, b.export_ok);
    if (loss == NVMTL_LOSS_OFF) b.on = false;
    else b.replaced++;
    return loss;
}

// nvmtl_vk_submit_finish's decision for one buffer: wait_ok is its fence wait, witness the verdict the slot would
// give if read (it is read only when nvmtl_recover_needs_witness says so). reads counts witness reads.
int finish(Backend &b, uint32_t fgen, bool wait_ok, int witness, unsigned *reads = nullptr) {
    int verdict = 0;
    if (nvmtl_recover_needs_witness(b.on, wait_ok, fgen, b.gen)) { verdict = witness; if (reads) ++*reads; }
    const int d = nvmtl_recover_decide(b.on, wait_ok, verdict, fgen, b.gen);
    if (d == NVMTL_RECOVER_OK) return NVMTL_LOSS_NONE;
    if (d == NVMTL_RECOVER_VICTIM) return NVMTL_LOSS_VICTIM;
    if (d == NVMTL_RECOVER_OFF) return NVMTL_LOSS_OFF;
    return recover(b, fgen);
}

// nvmtl_vk_submit_begin's: the generation is read under the mutex; a failed submit recovers there.
int submit(Backend &b, bool ok, uint32_t *fgen) {
    *fgen = b.gen;
    if (!b.on) return NVMTL_LOSS_OFF;
    return ok ? NVMTL_LOSS_NONE : recover(b, *fgen);
}

void decision_table() {
    // on, wait_ok, witness, fgen, gen -> answer
    struct Row { int on, wait_ok, witness; uint32_t fgen, gen; int want; } rows[] = {
        {1, 1, 1, 3, 3, NVMTL_RECOVER_OK},
        {1, 1, 0, 3, 3, NVMTL_RECOVER_OK},       // #114: slot overwritten by a later witness, or no witness
        {1, 1, -1, 3, 3, NVMTL_RECOVER_LOSS},    // witness missing after a successful wait
        {1, 0, 0, 3, 3, NVMTL_RECOVER_LOSS},     // DEVICE_LOST or budget timeout
        {1, 1, 1, 2, 3, NVMTL_RECOVER_VICTIM},   // replaced since: a victim even though its wait succeeded
        {1, 0, 0, 2, 3, NVMTL_RECOVER_VICTIM},
        {1, 1, -1, 2, 3, NVMTL_RECOVER_VICTIM},
        {0, 1, 1, 3, 3, NVMTL_RECOVER_OFF},
        {0, 0, 0, 2, 3, NVMTL_RECOVER_OFF},
        {1, 1, 1, 0xffffffffu, 0, NVMTL_RECOVER_VICTIM},   // the counter wraps; only equality counts
    };
    for (const Row &r : rows) assert(nvmtl_recover_decide(r.on, r.wait_ok, r.witness, r.fgen, r.gen) == r.want);
    assert(nvmtl_recover_needs_witness(1, 1, 3, 3));
    assert(!nvmtl_recover_needs_witness(1, 0, 3, 3));
    assert(!nvmtl_recover_needs_witness(1, 1, 2, 3));
    assert(!nvmtl_recover_needs_witness(0, 1, 3, 3));
    assert(nvmtl_recover_claim(4, 4) == NVMTL_LOSS_GUILTY && nvmtl_recover_claim(3, 4) == NVMTL_LOSS_VICTIM);
    assert(nvmtl_recover_outcome(1, 1) == NVMTL_LOSS_GUILTY);
    assert(nvmtl_recover_outcome(1, 0) == NVMTL_LOSS_OFF && nvmtl_recover_outcome(0, 0) == NVMTL_LOSS_OFF);
    assert(nvmtl_loss_mtl_code(NVMTL_LOSS_GUILTY) == 2 && nvmtl_loss_mtl_code(NVMTL_LOSS_VICTIM) == 1);
    assert(nvmtl_loss_mtl_code(NVMTL_LOSS_OFF) == 0 && nvmtl_loss_mtl_code(NVMTL_LOSS_NONE) == 0);
    assert(!strcmp(nvmtl_loss_mtl_text(NVMTL_LOSS_GUILTY), "Caused GPU Timeout Error"));
    assert(!strcmp(nvmtl_loss_mtl_text(NVMTL_LOSS_VICTIM), "Discarded (victim of GPU error/recovery)"));
    assert(!nvmtl_loss_mtl_text(NVMTL_LOSS_OFF));
}

// Five buffers in flight on generation 0; xe bans the queue. Whichever finishes first with a failed wait is guilty;
// the others are victims whether their waits fail (checked before the replacement) or succeed (after it). The
// witness of a victim is never read. A buffer submitted after the replacement completes.
void one_loss_any_order() {
    for (unsigned first = 0; first < 5; first++) {
        Backend b;
        std::vector<uint32_t> gens(5);
        for (auto &g : gens) assert(submit(b, true, &g) == NVMTL_LOSS_NONE);
        unsigned guilty = 0, victims = 0, reads = 0;
        int r = finish(b, gens[first], false, 0, &reads);
        assert(r == NVMTL_LOSS_GUILTY); guilty++;
        for (unsigned i = 0; i < 5; i++) {
            if (i == first) continue;
            const bool wait_ok = i % 2;   // half see DEVICE_LOST, half a signalled fence of a cancelled job
            r = finish(b, gens[i], wait_ok, -1, &reads);
            if (r == NVMTL_LOSS_GUILTY) guilty++;
            if (r == NVMTL_LOSS_VICTIM) victims++;
        }
        assert(guilty == 1 && victims == 4 && reads == 0 && b.replaced == 1 && b.gen == 1 && b.on);
        uint32_t g;
        assert(submit(b, true, &g) == NVMTL_LOSS_NONE && g == 1);
        assert(finish(b, g, true, 1, &reads) == NVMTL_LOSS_NONE && reads == 1);
    }
}

// Two observers of the same loss race for the mutex: the second finds the generation moved and is a victim.
void racing_observers() {
    Backend b;
    uint32_t g0, g1;
    submit(b, true, &g0); submit(b, true, &g1);
    // both waits returned DEVICE_LOST and both decided LOSS before either took the mutex
    assert(nvmtl_recover_decide(b.on, 0, 0, g0, b.gen) == NVMTL_RECOVER_LOSS);
    assert(nvmtl_recover_decide(b.on, 0, 0, g1, b.gen) == NVMTL_RECOVER_LOSS);
    assert(recover(b, g0) == NVMTL_LOSS_GUILTY);
    assert(recover(b, g1) == NVMTL_LOSS_VICTIM);
    assert(b.replaced == 1);
}

// A failed submit is the first observer: guilty, the queue is replaced under the submit mutex, the buffers already in
// flight are victims and the next submit goes to the new queue.
void submit_observer() {
    Backend b;
    uint32_t a, c, d;
    submit(b, true, &a);
    assert(submit(b, false, &c) == NVMTL_LOSS_GUILTY && b.gen == 1);
    assert(finish(b, a, true, 1) == NVMTL_LOSS_VICTIM);
    assert(submit(b, true, &d) == NVMTL_LOSS_NONE && d == 1 && finish(b, d, true, 1) == NVMTL_LOSS_NONE);
}

// The witness: missing after a successful wait replaces the queue at once (before xe's own ban, as on 2026-11-13);
// overwritten by a later witness (#114) is not a loss.
void witness() {
    Backend b;
    uint32_t a, c;
    submit(b, true, &a); submit(b, true, &c);
    assert(finish(b, a, true, 0) == NVMTL_LOSS_NONE);
    assert(finish(b, c, true, -1) == NVMTL_LOSS_GUILTY && b.replaced == 1);
}

// Two separate losses: one guilty buffer and one replacement each.
void two_losses() {
    Backend b;
    for (unsigned loss = 1; loss <= 2; loss++) {
        uint32_t a, c;
        submit(b, true, &a); submit(b, true, &c);
        assert(finish(b, c, false, 0) == NVMTL_LOSS_GUILTY);
        assert(finish(b, a, false, 0) == NVMTL_LOSS_VICTIM);
        assert(b.gen == loss && b.replaced == loss);
    }
}

// Without the export (a userland before 017) or when it fails, the backend goes off as before #624: the observer
// and everything after it get OFF; nothing is ever classified again.
void no_export() {
    for (int have = 0; have < 2; have++) {
        Backend b; b.have_export = have; b.export_ok = false;
        uint32_t a, c, d;
        submit(b, true, &a); submit(b, true, &c);
        assert(finish(b, a, false, 0) == NVMTL_LOSS_OFF && !b.on && b.replaced == 0);
        assert(finish(b, c, true, 1) == NVMTL_LOSS_OFF);
        assert(submit(b, true, &d) == NVMTL_LOSS_OFF);
    }
}

}  // namespace

int main() {
    decision_table();
    one_loss_any_order();
    racing_observers();
    submit_observer();
    witness();
    two_losses();
    no_export();
    std::puts("RecoverTests: ok");
    return 0;
}
