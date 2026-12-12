// SPDX-License-Identifier: BSD-3-Clause
// Audio A6a; see OutputStage.hpp.
#include "OutputStage.hpp"

namespace BigSurfAudio {

namespace {
inline int32_t sat32(int64_t v) {
    return v > INT32_MAX ? INT32_MAX : v < INT32_MIN ? INT32_MIN : int32_t(v);
}
}  // namespace

void OutputStage::write(const int32_t *in, uint8_t *out, uint32_t firstFrame, uint32_t frames) {
    using namespace Hp;
    // Audio A7a: one gain for the whole range, read once; never above unity (2^30).
    const uint32_t level = sampleLevel_;
    const int64_t gain = Level::kSampleGain[level < Level::kSampleTop ? level : Level::kSampleTop];
    const uint32_t epoch = epoch_;
    if (!started_ || epoch != seenEpoch_) {   // a stream start: silence before the first frame
        const unsigned starts = report_.starts;
        seenEpoch_ = epoch;
        started_ = true;
        erasedBehind_ = false;
        for (Biquad &b : state_) b = Biquad();
        report_ = OutputStageReport();
        report_.starts = starts + 1;
    } else if ((firstFrame != expected_ || erasedBehind_) && frames) {
        // Not the frame the state belongs to, or the erase head has zeroed the
        // frames the state came from: restart as if this range's first value had
        // been the input all along.
        if (firstFrame == expected_) ++report_.eraseRestarts;
        ++report_.restarts;
        for (unsigned ch = 0; ch < kChannels; ++ch) {
            state_[ch].x1 = state_[ch].x2 = in[ch];
            state_[ch].y1 = state_[ch].y2 = 0;
        }
    }
    report_.sampleLevel = level;
    for (uint32_t f = 0; f < frames; ++f) {
        for (unsigned ch = 0; ch < kChannels; ++ch) {
            Biquad &s = state_[ch];
            const int32_t x = in[f * kChannels + ch];
            // iir_df1: Q2.30 x Q1.31 -> Q3.61. |y1|, |y2| <= kStateBound keeps the
            // feedback sum inside int64, and each half-sum below 2^62.
            const int64_t fb = int64_t(kA2) * s.y2 + int64_t(kA1) * s.y1;
            const int64_t ff = int64_t(kB2) * s.x2 + int64_t(kB1) * s.x1 + int64_t(kB0) * x;
            const int64_t acc = (fb >> 1) + (ff >> 1);                // Q3.60
            // Q_SHIFT_RND to Q1.31. Not saturated: the value fed back is the
            // filter's own, so a clipped output leaves nothing in the state.
            const int64_t y = ((acc >> 28) + 1) >> 1;
            s.y2 = s.y1;
            s.y1 = y;
            s.x2 = s.x1;
            s.x1 = x;
            // The gain, Q2.14 x Q1.31 -> Q3.45, to Q1.31 (the output shift is 0); the
            // one saturation, on the value that leaves the section.
            const int32_t v = sat32((((int64_t(kGain) * y) >> 13) + 1) >> 1);
            if (v >= INT32_MAX - 0x7f || v == INT32_MIN) ++report_.saturated;
            // Audio A7a: the sample-path gain, Q1.31 x Q2.30 rounded back to Q1.31,
            // last, on the saturated value: no sample leaves above full scale x gain.
            const int32_t g = int32_t((v * gain + (int64_t(1) << 29)) >> 30);
            // To the stream's 24 bits, rounded, held at full scale.
            int32_t s24 = int32_t((int64_t(g) + 0x80) >> 8);
            if (s24 > kS24Max) s24 = kS24Max;
            report_.inputSum[ch] += x >> 8;
            report_.outputSum[ch] += s24;
            ++report_.samples;
            uint8_t *o = out + (size_t(f) * kChannels + ch) * 4;
            o[0] = 0;
            o[1] = uint8_t(s24);
            o[2] = uint8_t(s24 >> 8);
            o[3] = uint8_t(s24 >> 16);
        }
    }
    report_.frames += frames;
    if (frames) erasedBehind_ = false;
    expected_ = bufferFrames_ ? (firstFrame + frames) % bufferFrames_ : firstFrame + frames;
}

void OutputStage::erase(uint8_t *out, uint32_t firstFrame, uint32_t frames) {
    for (size_t i = 0, n = size_t(frames) * Hp::kChannels * 4; i < n; ++i) out[i] = 0;
    if (!frames) return;
    ++report_.erases;
    report_.erasedFrames += frames;
    // The last frame written is inside the erased range: the hardware's position
    // has passed the writer.
    if (started_ && bufferFrames_) {
        const uint32_t last = (expected_ + bufferFrames_ - 1) % bufferFrames_;
        if ((last + bufferFrames_ - firstFrame % bufferFrames_) % bufferFrames_ < frames) erasedBehind_ = true;
    }
}

}  // namespace BigSurfAudio
