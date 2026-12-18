#include <cassert>
#include <cstring>
#include <vector>
#include "../plugin/nvmtl_early.h"

// A command buffer of `passes` render passes, each its own encoder: the early point is at the creation of every
// encoder after the first (nvmtlEarlyPoint:), with all conditions met. Returns the passes ended at each point taken.
static std::vector<unsigned> points(const nvmtl_early_cfg &c, unsigned passes) {
    std::vector<unsigned> at;
    unsigned since = 0, seals = 0;
    for (unsigned k = 0; k < passes; k++) {
        if (k && nvmtl_early_due(&c, since, seals)) { at.push_back(k); since = 0; seals++; }
        since++;   // the pass's endEncoding
    }
    return at;
}

static int writes_of(void *ctx, unsigned j) { return (*(std::vector<int> *)ctx)[j]; }

int main() {
    {   // the switch: a whole boot-args token, the environment overrides it, only in WindowServer unless set there
        nvmtl_early_cfg c = nvmtl_early_decide("keepsyms=1 bigsurf-metal-early=3 -v", nullptr, nullptr, 1);
        assert(c.mode == 3 && c.first == 16 && c.then == 24);
        assert(nvmtl_early_decide("bigsurf-metal-early=3", nullptr, nullptr, 0).mode == 0);
        assert(nvmtl_early_decide("bigsurf-metal-early=3", "1", nullptr, 0).mode == 1);
        assert(nvmtl_early_decide("bigsurf-metal-early=3", "0", nullptr, 1).mode == 0);
        assert(nvmtl_early_decide("bigsurf-metal-early=31", nullptr, nullptr, 1).mode == 0);
        assert(nvmtl_early_decide("xbigsurf-metal-early=2", nullptr, nullptr, 1).mode == 0);
        assert(nvmtl_early_decide("bigsurf-metal-early=4", nullptr, nullptr, 1).mode == 0);
        assert(nvmtl_early_decide("a bigsurf-metal-early=2\n", nullptr, nullptr, 1).mode == 2);
        assert(nvmtl_early_decide(nullptr, nullptr, nullptr, 1).mode == 0);
        assert(nvmtl_early_decide("bigsurf-metal-early-passes=16,16", nullptr, nullptr, 1).mode == 0);
        c = nvmtl_early_decide("bigsurf-metal-early=1 bigsurf-metal-early-passes=8,12", nullptr, nullptr, 1);
        assert(c.mode == 1 && c.first == 8 && c.then == 12);
        c = nvmtl_early_decide("bigsurf-metal-early=1 bigsurf-metal-early-passes=8,12", nullptr, "24,24", 1);
        assert(c.first == 24 && c.then == 24);
        for (const char *bad : { "bigsurf-metal-early-passes=0,4", "bigsurf-metal-early-passes=8", "bigsurf-metal-early-passes=8,",
                                 "bigsurf-metal-early-passes=8,9x", "bigsurf-metal-early-passes=5000,8", "bigsurf-metal-early-passes=,8" }) {
            c = nvmtl_early_decide(bad, "1", nullptr, 1);
            assert(c.first == 16 && c.then == 24);
        }
    }
    {   // due points: 16 passes for the first part, 24 for each later one; none in small buffers
        const nvmtl_early_cfg c = { NVMTL_EARLY_COUNT, 16, 24 };
        assert(points(c, 8).empty());
        assert(points(c, 16).empty());   // no encoder follows the 16th pass
        assert((points(c, 17) == std::vector<unsigned>{ 16 }));
        assert((points(c, 33) == std::vector<unsigned>{ 16 }));
        assert((points(c, 61) == std::vector<unsigned>{ 16, 40 }));
        assert((points(c, 65) == std::vector<unsigned>{ 16, 40, 64 }));
        const nvmtl_early_cfg off = { NVMTL_EARLY_OFF, 16, 24 };
        assert(points(off, 61).empty());
        const nvmtl_early_cfg eight = { NVMTL_EARLY_SUBMIT, 8, 8 };
        assert((points(eight, 33) == std::vector<unsigned>{ 8, 16, 24, 32 }));
    }
    {   // every refusal bit, and the permanent ones
        nvmtl_early_facts f = {};
        f.cap = 16; f.inflight = 12;
        assert(nvmtl_early_why(&f) == 0);
        f.inflight = 13; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E10_CAP); f.inflight = 0;
        f.cap = 4; assert(nvmtl_early_why(&f) == 0);
        f.cap = 3; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E10_CAP); f.cap = 16;
        f.event = 1; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E5_EVENT); f.event = 0;
        f.queue_pending = 1; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E6_QUEUE); f.queue_pending = 0;
        f.window_other = 1; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E7_WINDOW); f.window_other = 0;
        f.other_encoder = 1; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E8_ENCODER); f.other_encoder = 0;
        f.copied_resource = 1; assert(nvmtl_early_why(&f) == NVMTL_EARLY_E9_RESOURCE);
        f.event = f.queue_pending = f.window_other = f.other_encoder = 1; f.inflight = 16;
        const unsigned all = nvmtl_early_why(&f);
        assert(all == 0x3fu);
        assert((all & NVMTL_EARLY_PERMANENT) == (NVMTL_EARLY_E5_EVENT | NVMTL_EARLY_E8_ENCODER | NVMTL_EARLY_E9_RESOURCE));
        assert(NVMTL_EARLY_PERMANENT & NVMTL_EARLY_FAILED);
    }
    {   // publication from the last writer: parts 0 and 2 write the surface, part 1 does not
        std::vector<int> w = { 1, 0, 1, 0 };
        assert(!nvmtl_early_publishes(0, 4, writes_of, &w));
        assert(!nvmtl_early_publishes(1, 4, writes_of, &w));
        assert(nvmtl_early_publishes(2, 4, writes_of, &w));
        assert(nvmtl_early_publishes(3, 4, writes_of, &w));
        std::vector<int> one = { 1 };
        assert(nvmtl_early_publishes(0, 1, writes_of, &one));
    }
    {   // probes: one entry per address per pass, taken at pass end, stale when the bytes change before commit
        uint8_t mem[64]; for (int i = 0; i < 64; i++) mem[i] = (uint8_t)i;
        nvmtl_early_probe p[4] = {};
        p[0].at = mem; p[0].len = 16;
        p[1].at = mem + 32; p[1].len = 8;
        assert(nvmtl_early_probe_known(p, 2, 0, mem + 32));
        assert(!nvmtl_early_probe_known(p, 2, 2, mem + 32));   // an earlier pass's entry: noted again
        assert(!nvmtl_early_probe_known(p, 2, 0, mem + 16));
        nvmtl_early_probe_take(p, 0, 2);
        p[2].at = mem + 48; p[2].len = 16;                       // noted but its pass never ended: not compared
        assert(nvmtl_early_probe_stale(p, 3) == 0);
        mem[40] ^= 1;                                            // outside p[1]'s 8 bytes
        mem[49] ^= 1;
        assert(nvmtl_early_probe_stale(p, 3) == 0);
        mem[33] ^= 1;
        assert(nvmtl_early_probe_stale(p, 3) == 1);
        assert(nvmtl_early_probe_stale(p, 1) == 0);              // only the marked ones count
        mem[0] ^= 1;
        assert(nvmtl_early_probe_stale(p, 3) == 2);
    }
    assert(nvmtl_early_sat32(5) == 5 && nvmtl_early_sat32(1ull << 40) == UINT32_MAX);
    return 0;
}
