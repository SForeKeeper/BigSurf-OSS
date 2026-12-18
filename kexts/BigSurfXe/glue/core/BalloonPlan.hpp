// SPDX-License-Identifier: MIT
// GGTT balloon planner (glue-plan.md §4.5): from the stage-2a scan of [0, GUC_GGTT_TOP), the ranges xe must
// treat as reserved before xe_ggtt_initial_clear.
//
// Inputs, in this order: begin() with the extra ranges (lit plane surface, bigsurf-ggtt boot-arg window),
// then every PTE of the scan in ascending index order through pte(), then finish(). Output: at most
// kBalloonMax byte ranges [start, end), page aligned, inside [wopcm, top), sorted, disjoint, with gaps of at
// least kBalloonMergeGap between neighbours. Planning rules:
//   1. every maximal run of non-zero PTEs, the extra ranges, each aligned outward to 4 KiB;
//   2. clipped to [wopcm, top) (nothing below wopcm is allocated or cleared by xe);
//   3. neighbours whose gap is under 64 KiB are merged (overlaps too);
//   4. while more than 64 remain, the pair with the smallest gap is merged (lowest address on a tie).
// The plan fails closed (-kEIO) when the scan is incomplete or out of order, or a PTE reads all ones.
// Memory use is the caller's output array only; the scan is streamed.
#ifndef BSXE_BALLOONPLAN_HPP
#define BSXE_BALLOONPLAN_HPP

#include "Core.hpp"

namespace bsxe {

constexpr uint64_t kGgttPage = 4096;
constexpr uint64_t kGucGgttTop = 0xfee00000;  // 6.14 regs/xe_gtt_defs.h:14
constexpr uint64_t kBalloonMergeGap = 64 * 1024;
constexpr unsigned kBalloonMax = 64;
constexpr unsigned kBalloonExtraMax = 4;

struct GgttRange {
    uint64_t start, end;  // [start, end) GGTT byte offsets; same layout as struct bsxe_range
};

class BalloonPlan {
public:
    // out must hold kBalloonMax + 1 entries (one spare slot is used while merging).
    BalloonPlan(GgttRange *out, unsigned capacity);

    // wopcm and top are byte offsets, 4 KiB aligned, wopcm < top. Empty extras (start == end) are ignored.
    // Returns 0 or -kEINVAL.
    int begin(uint64_t wopcm, uint64_t top, const GgttRange *extras, unsigned extraCount);
    // PTE `index` covers [index * 4 KiB, (index + 1) * 4 KiB). Indices must be 0, 1, 2, ... top/4K - 1.
    int pte(uint64_t index, uint64_t value);
    // Returns the balloon count (>= 0) or -kEIO / -kEINVAL.
    int finish();

    unsigned count() const { return count_; }
    const GgttRange *ranges() const { return out_; }
    uint64_t nonZeroPtes() const { return nonZero_; }
    uint64_t forcedMerges() const { return forcedMerges_; }

private:
    void emit(uint64_t start, uint64_t end);
    void flushExtrasBefore(uint64_t start, bool all);
    void flushRun();

    GgttRange *out_;
    unsigned capacity_;
    unsigned count_;
    uint64_t wopcm_, top_;
    GgttRange extras_[kBalloonExtraMax];
    unsigned extraCount_, extraNext_;
    uint64_t nextIndex_;
    bool inRun_;
    uint64_t runStart_;
    uint64_t nonZero_;
    uint64_t forcedMerges_;
    int error_;
    bool begun_;
};

}  // namespace bsxe

#endif
