// SPDX-License-Identifier: MIT
// GGTT balloon planner against a batch oracle written directly from glue-plan.md §4.5.
#include "../../glue/core/BalloonPlan.hpp"
#include "Check.hpp"

#include <algorithm>
#include <map>
#include <random>
#include <vector>

using namespace bsxe;

namespace {

constexpr uint64_t P = kGgttPage;
constexpr uint64_t kWopcm = 0x200000;  // 2 MiB, a typical LNL WOPCM size

using Ranges = std::vector<GgttRange>;

// Batch oracle: collect, align, clip, sort, merge gaps < 64 KiB, then merge smallest gaps to 64.
Ranges oracle(uint64_t wopcm, uint64_t top, const std::map<uint64_t, uint64_t> &ptes, const Ranges &extras) {
    Ranges raw;
    uint64_t runStart = 0;
    bool in = false;
    for (uint64_t i = 0; i < top / P; ++i) {
        auto it = ptes.find(i);
        bool nz = it != ptes.end() && it->second != 0;
        if (nz && !in) { in = true; runStart = i * P; }
        if (!nz && in) { in = false; raw.push_back({runStart, i * P}); }
    }
    if (in) raw.push_back({runStart, top});
    for (auto e : extras) if (e.end > e.start) raw.push_back(e);
    Ranges clipped;
    for (auto r : raw) {
        uint64_t s = r.start / P * P, e = (r.end + P - 1) / P * P;
        s = std::max(s, wopcm);
        e = std::min(e, top);
        if (s < e) clipped.push_back({s, e});
    }
    std::sort(clipped.begin(), clipped.end(), [](GgttRange a, GgttRange b) { return a.start < b.start; });
    Ranges merged;
    for (auto r : clipped) {
        if (!merged.empty() && r.start < merged.back().end + kBalloonMergeGap)
            merged.back().end = std::max(merged.back().end, r.end);
        else
            merged.push_back(r);
    }
    while (merged.size() > kBalloonMax) {
        size_t best = 0;
        for (size_t i = 1; i + 1 < merged.size(); ++i)
            if (merged[i + 1].start - merged[i].end < merged[best + 1].start - merged[best].end) best = i;
        merged[best].end = merged[best + 1].end;
        merged.erase(merged.begin() + static_cast<long>(best) + 1);
    }
    return merged;
}

int plan(uint64_t wopcm, uint64_t top, const std::map<uint64_t, uint64_t> &ptes, const Ranges &extras, Ranges &out) {
    GgttRange storage[kBalloonMax + 1];
    BalloonPlan p(storage, kBalloonMax + 1);
    int rc = p.begin(wopcm, top, extras.data(), static_cast<unsigned>(extras.size()));
    if (rc) return rc;
    for (uint64_t i = 0; i < top / P; ++i) {
        auto it = ptes.find(i);
        rc = p.pte(i, it == ptes.end() ? 0 : it->second);
        if (rc) return rc;
    }
    rc = p.finish();
    out.assign(p.ranges(), p.ranges() + (rc > 0 ? rc : 0));
    return rc;
}

bool same(const Ranges &a, const Ranges &b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].start != b[i].start || a[i].end != b[i].end) return false;
    return true;
}

void invariants(const Ranges &r, uint64_t wopcm, uint64_t top, const std::map<uint64_t, uint64_t> &ptes) {
    CHECK(r.size() <= kBalloonMax);
    for (size_t i = 0; i < r.size(); ++i) {
        CHECK(r[i].start % P == 0 && r[i].end % P == 0);
        CHECK(r[i].start >= wopcm && r[i].end <= top && r[i].start < r[i].end);
        if (i) CHECK(r[i].start >= r[i - 1].end + kBalloonMergeGap);
    }
    for (auto &kv : ptes) {
        if (!kv.second) continue;
        uint64_t a = kv.first * P;
        if (a < wopcm || a >= top) continue;
        bool covered = false;
        for (auto &x : r) covered |= a >= x.start && a < x.end;
        CHECK(covered);  // every non-zero PTE above wopcm lies in a balloon
    }
}

void check(uint64_t top, const std::map<uint64_t, uint64_t> &ptes, const Ranges &extras, Ranges *got = nullptr) {
    Ranges r;
    int rc = plan(kWopcm, top, ptes, extras, r);
    CHECK(rc >= 0);
    CHECK(same(r, oracle(kWopcm, top, ptes, extras)));
    invariants(r, kWopcm, top, ptes);
    if (got) *got = r;
}

void surfaceFramebuffer() {
    // GOP FB at GGTT 0x800000: 1,875 pages (1600x1200x4), PAT/valid bits set.
    std::map<uint64_t, uint64_t> ptes;
    for (uint64_t i = 0; i < 1875; ++i) ptes[0x800000 / P + i] = 0x2000800000ull + i * P + 3;
    Ranges r;
    check(kGucGgttTop, ptes, {}, &r);
    CHECK_EQ(r.size(), 1u);
    CHECK_EQ(r[0].start, 0x800000ull);
    CHECK_EQ(r[0].end, 0x800000ull + 1875 * P);
    // Plane range larger than the PTE run (some entries zero) still covered.
    Ranges extra{{0x800000, 0x800000 + 1900 * P}};
    check(kGucGgttTop, ptes, extra, &r);
    CHECK_EQ(r.size(), 1u);
    CHECK_EQ(r[0].end, 0x800000ull + 1900 * P);
}

void gapsAndClips() {
    const uint64_t top = 0x4000000;  // 64 MiB scan keeps the test fast; the planner does not care
    std::map<uint64_t, uint64_t> ptes;
    // runs at 4 MiB and 4 MiB + 60 KiB gap (merged), then +64 KiB gap (kept separate)
    for (uint64_t i = 0; i < 4; ++i) ptes[0x400000 / P + i] = 1;
    uint64_t second = 0x400000 + 4 * P + 15 * P;  // gap 60 KiB
    ptes[second / P] = 1;
    uint64_t third = second + P + 16 * P;  // gap exactly 64 KiB: not merged
    ptes[third / P] = 1;
    // below wopcm (dropped), straddling wopcm (clipped), at the top page
    ptes[0x1000 / P] = 1;
    for (uint64_t i = 0; i < 8; ++i) ptes[(kWopcm - 4 * P) / P + i] = 1;
    ptes[top / P - 1] = 5;
    Ranges r;
    check(top, ptes, {}, &r);
    CHECK_EQ(r.size(), 4u);
    CHECK_EQ(r[0].start, kWopcm);
    CHECK_EQ(r[0].end, kWopcm + 4 * P);
    CHECK_EQ(r[1].start, 0x400000ull);
    CHECK_EQ(r[1].end, second + P);
    CHECK_EQ(r[2].start, third);
    CHECK_EQ(r[3].start, top - P);
    CHECK_EQ(r[3].end, top);
    // Unaligned boot-arg window overlapping a run is aligned outward to [third - 4K, third + 16K); that
    // brings the third run within 60 KiB of the second, so they merge.
    Ranges extra{{third - 100, third + 3 * P + 1}, {0, 0}};
    check(top, ptes, extra, &r);
    CHECK_EQ(r.size(), 3u);
    CHECK_EQ(r[1].start, 0x400000ull);
    CHECK_EQ(r[1].end, third + 4 * P);
    // Extras given out of order, one entirely below wopcm, one beyond top.
    Ranges extra2{{0x3000000, 0x3001000}, {0x100, 0x2000}, {top - 2 * P, top + 0x100000}};
    check(top, ptes, extra2, &r);
}

void capacity() {
    const uint64_t top = 0x8000000;
    std::map<uint64_t, uint64_t> ptes;
    // 100 single pages with growing gaps, all > 64 KiB.
    uint64_t addr = 0x400000;
    for (int i = 0; i < 100; ++i) {
        ptes[addr / P] = 1;
        addr += P + kBalloonMergeGap + static_cast<uint64_t>(i % 7) * P;
    }
    Ranges r;
    check(top, ptes, {}, &r);
    CHECK_EQ(r.size(), static_cast<size_t>(kBalloonMax));
    // exactly 64 runs: no forced merge
    std::map<uint64_t, uint64_t> exact;
    for (int i = 0; i < 64; ++i) exact[(0x400000 + static_cast<uint64_t>(i) * 0x40000) / P] = 1;
    check(top, exact, {}, &r);
    CHECK_EQ(r.size(), 64u);
    for (auto &x : r) CHECK_EQ(x.end - x.start, P);
    // equal gaps: lowest address merges first
    std::map<uint64_t, uint64_t> ties;
    for (int i = 0; i < 65; ++i) ties[(0x400000 + static_cast<uint64_t>(i) * 0x40000) / P] = 1;
    check(top, ties, {}, &r);
    CHECK_EQ(r.size(), 64u);
    CHECK_EQ(r[0].end, 0x400000ull + 0x40000 + P);
    // randomised against the oracle
    std::mt19937_64 rng(0x5eed);
    for (int round = 0; round < 60; ++round) {
        std::map<uint64_t, uint64_t> rp;
        int runs = 1 + static_cast<int>(rng() % 200);
        for (int i = 0; i < runs; ++i) {
            uint64_t page = rng() % (top / P);
            uint64_t len = 1 + rng() % 40;
            for (uint64_t k = 0; k < len && page + k < top / P; ++k) rp[page + k] = 1 + (rng() & 0xffff);
        }
        Ranges ex;
        for (unsigned e = 0; e < rng() % 5; ++e) {
            uint64_t s = rng() % top;
            ex.push_back({s, s + rng() % 0x200000});
        }
        check(top, rp, ex);
    }
}

void faults() {
    const uint64_t top = 0x1000000;
    GgttRange storage[kBalloonMax + 1];
    BalloonPlan p(storage, kBalloonMax + 1);
    CHECK_EQ(p.finish(), -kEINVAL);  // not begun
    CHECK_EQ(p.pte(0, 0), -kEINVAL);
    CHECK_EQ(p.begin(kWopcm + 1, top, nullptr, 0), -kEINVAL);
    CHECK_EQ(p.begin(top, top, nullptr, 0), -kEINVAL);
    GgttRange bad{10, 5};
    CHECK_EQ(p.begin(kWopcm, top, &bad, 1), -kEINVAL);
    GgttRange five[5] = {};
    CHECK_EQ(p.begin(kWopcm, top, five, 5), -kEINVAL);
    CHECK_EQ(p.begin(kWopcm, top, nullptr, 1), -kEINVAL);
    BalloonPlan small(storage, kBalloonMax);
    CHECK_EQ(small.begin(kWopcm, top, nullptr, 0), -kEINVAL);
    // all-ones entry faults closed
    CHECK_EQ(p.begin(kWopcm, top, nullptr, 0), 0);
    CHECK_EQ(p.pte(0, 1), 0);
    CHECK_EQ(p.pte(1, UINT64_MAX), -kEIO);
    CHECK_EQ(p.pte(2, 0), -kEIO);
    CHECK_EQ(p.finish(), -kEIO);
    CHECK_EQ(p.count(), 0u);
    // incomplete scan
    CHECK_EQ(p.begin(kWopcm, top, nullptr, 0), 0);
    for (uint64_t i = 0; i < top / P - 1; ++i) CHECK_EQ(p.pte(i, 0), 0);
    CHECK_EQ(p.finish(), -kEIO);
    // out of order / repeated index / beyond top
    CHECK_EQ(p.begin(kWopcm, top, nullptr, 0), 0);
    CHECK_EQ(p.pte(1, 0), -kEIO);
    CHECK_EQ(p.begin(kWopcm, top, nullptr, 0), 0);
    for (uint64_t i = 0; i < top / P; ++i) p.pte(i, 0);
    CHECK_EQ(p.pte(top / P, 0), -kEIO);
    // explicitly empty plan is a success with zero balloons
    CHECK_EQ(p.begin(kWopcm, top, nullptr, 0), 0);
    for (uint64_t i = 0; i < top / P; ++i) CHECK_EQ(p.pte(i, 0), 0);
    CHECK_EQ(p.finish(), 0);
    // determinism: same input, same output
    std::map<uint64_t, uint64_t> ptes{{0x900, 1}, {0x901, 2}, {0xa00, 3}};
    Ranges a, b;
    CHECK_EQ(plan(kWopcm, top, ptes, {}, a), 2);
    CHECK_EQ(plan(kWopcm, top, ptes, {}, b), 2);
    CHECK(same(a, b));
}

}  // namespace

int main() {
    surfaceFramebuffer();
    gapsAndClips();
    capacity();
    faults();
    return finishSuite("balloon-plan");
}
