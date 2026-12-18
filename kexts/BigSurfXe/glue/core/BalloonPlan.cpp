// SPDX-License-Identifier: MIT
#include "BalloonPlan.hpp"

namespace bsxe {

BalloonPlan::BalloonPlan(GgttRange *out, unsigned capacity)
    : out_(out), capacity_(capacity), count_(0), wopcm_(0), top_(0), extraCount_(0), extraNext_(0),
      nextIndex_(0), inRun_(false), runStart_(0), nonZero_(0), forcedMerges_(0), error_(-kEINVAL),
      begun_(false) {}

int BalloonPlan::begin(uint64_t wopcm, uint64_t top, const GgttRange *extras, unsigned extraCount) {
    count_ = 0;
    extraCount_ = extraNext_ = 0;
    nextIndex_ = 0;
    inRun_ = false;
    nonZero_ = forcedMerges_ = 0;
    begun_ = false;
    error_ = -kEINVAL;
    if (!out_ || capacity_ < kBalloonMax + 1 || (wopcm % kGgttPage) || (top % kGgttPage) || wopcm >= top ||
        extraCount > kBalloonExtraMax || (extraCount && !extras))
        return -kEINVAL;
    for (unsigned i = 0; i < extraCount; ++i) {
        if (extras[i].end < extras[i].start) return -kEINVAL;
        if (extras[i].end == extras[i].start) continue;
        // insertion sort by start
        unsigned j = extraCount_++;
        while (j > 0 && extras_[j - 1].start > extras[i].start) { extras_[j] = extras_[j - 1]; --j; }
        extras_[j] = extras[i];
    }
    wopcm_ = wopcm;
    top_ = top;
    error_ = 0;
    begun_ = true;
    return 0;
}

// Ranges arrive sorted by start: each one either joins the last balloon or opens a new one; with one balloon
// too many, the pair with the smallest gap is merged. Gaps between existing balloons never change later, so
// the streamed result equals merging the globally smallest gaps after the fact.
void BalloonPlan::emit(uint64_t start, uint64_t end) {
    start &= ~(kGgttPage - 1);
    if (end > UINT64_MAX - (kGgttPage - 1)) end = UINT64_MAX & ~(kGgttPage - 1);
    else end = (end + kGgttPage - 1) & ~(kGgttPage - 1);
    if (start < wopcm_) start = wopcm_;
    if (end > top_) end = top_;
    if (start >= end) return;
    if (count_) {
        GgttRange &last = out_[count_ - 1];
        if (start < last.end + kBalloonMergeGap) {
            if (end > last.end) last.end = end;
            return;
        }
    }
    out_[count_++] = {start, end};
    if (count_ <= kBalloonMax) return;
    unsigned best = 0;
    uint64_t bestGap = UINT64_MAX;
    for (unsigned i = 0; i + 1 < count_; ++i) {
        uint64_t gap = out_[i + 1].start - out_[i].end;
        if (gap < bestGap) { bestGap = gap; best = i; }
    }
    out_[best].end = out_[best + 1].end;
    for (unsigned i = best + 1; i + 1 < count_; ++i) out_[i] = out_[i + 1];
    --count_;
    ++forcedMerges_;
}

void BalloonPlan::flushExtrasBefore(uint64_t start, bool all) {
    while (extraNext_ < extraCount_ && (all || extras_[extraNext_].start <= start)) {
        emit(extras_[extraNext_].start, extras_[extraNext_].end);
        ++extraNext_;
    }
}

void BalloonPlan::flushRun() {
    if (!inRun_) return;
    inRun_ = false;
    flushExtrasBefore(runStart_, false);
    emit(runStart_, nextIndex_ * kGgttPage);
}

int BalloonPlan::pte(uint64_t index, uint64_t value) {
    if (error_) return error_;
    if (index != nextIndex_ || index >= top_ / kGgttPage) return error_ = -kEIO;
    if (value == UINT64_MAX) return error_ = -kEIO;
    if (value) {
        ++nonZero_;
        if (!inRun_) { inRun_ = true; runStart_ = index * kGgttPage; }
    } else {
        flushRun();
    }
    ++nextIndex_;
    return 0;
}

int BalloonPlan::finish() {
    if (!begun_) return -kEINVAL;
    if (error_) { count_ = 0; return error_; }
    if (nextIndex_ != top_ / kGgttPage) { count_ = 0; return error_ = -kEIO; }
    flushRun();
    flushExtrasBefore(0, true);
    return static_cast<int>(count_);
}

}  // namespace bsxe
