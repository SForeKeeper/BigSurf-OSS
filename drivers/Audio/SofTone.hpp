// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Speaker.hpp"

namespace BigSurfAudio {
namespace Sof {

constexpr unsigned kCueFrameBytes = 2 * sizeof(int32_t);
constexpr unsigned kCueWindowFrames = 4800;
constexpr unsigned kCueReadGuardFrames = 64;

// One 1 kHz cycle at 48 kHz. The same phase table drives both generation
// and coherent detection. Absolute amplitude stays below -20 dBFS upstream
// of the pinned DSP high-pass, DRC and separately verified output ceiling.
constexpr int32_t kCueCos[48] = {
    32767, 32487, 31650, 30273, 28377, 25996, 23170, 19947, 16384, 12539, 8481, 4277,
    0, -4277, -8481, -12539, -16384, -19947, -23170, -25996, -28377, -30273, -31650, -32487,
    -32767, -32487, -31650, -30273, -28377, -25996, -23170, -19947, -16384, -12539, -8481, -4277,
    0, 4277, 8481, 12539, 16384, 19947, 23170, 25996, 28377, 30273, 31650, 32487
};

inline void fillCue(uint8_t *ring, uint32_t ringFrames, uint32_t first, uint32_t frames) {
    for (uint32_t i = 0; i < frames; ++i) {
        const uint32_t f = first + i;
        const uint32_t tail = f < Spk::kToneFrames ? Spk::kToneFrames - 1 - f : 0;
        const uint32_t ramp = f < tail ? f : tail;
        const uint32_t envelope = ramp < Spk::kToneRampFrames ? ramp : Spk::kToneRampFrames;
        const int64_t sample = int64_t(Spk::kToneAmplitude) * 256 * envelope * kCueCos[(f + 36) % 48] /
                               (int64_t(32767) * Spk::kToneRampFrames);
        auto *dst = ring + (f % ringFrames) * kCueFrameBytes;
        for (unsigned b = 0; b < 4; ++b)
            dst[b + 4] = dst[b] = uint8_t(uint32_t(sample) >> (8 * b));
    }
}

struct CueSpectrum {
    uint32_t frames = 0;
    uint32_t amplitude[2] = {}, rms[2] = {};
};

constexpr uint32_t kCueBaselineBinFrames = 2400;
constexpr uint32_t kCueBinHz[] = {980, 1000, 1020};
constexpr unsigned kCueBaselineWindows = 2, kCueToneWindows = 4;

struct CueBins {
    uint32_t frames = 0, head = 0, olderFrames = 0, elapsedUs = 0;
    uint32_t amplitude[2][3] = {}, rms[2] = {};
};

inline uint32_t cueSqrt(uint64_t value) {
    uint64_t root = 0;
    for (uint64_t bit = 1ull << 62; bit; bit >>= 2) {
        if (value >= root + bit) {
            value -= root + bit;
            root = (root >> 1) + bit;
        } else {
            root >>= 1;
        }
    }
    return uint32_t(root);
}

inline int32_t cueBinCos(unsigned phase) {
    // 2400 ticks/cycle at 48 kHz gives exactly 980, 1000 and 1020 Hz
    // with phase steps 49, 50 and 51. Interpolate the common Q15 table.
    const unsigned index = phase / 50, fraction = phase % 50;
    return (kCueCos[index] * int32_t(50 - fraction) + kCueCos[(index + 1) % 48] * int32_t(fraction)) / 50;
}

inline CueBins cueBins(const uint8_t *ring, uint32_t ringFrames, uint32_t head, uint32_t frames,
                       uint32_t olderFrames) {
    CueBins result;
    if (!ring || head >= ringFrames || (frames != kCueBaselineBinFrames && frames != kCueWindowFrames) ||
        uint64_t(frames) + olderFrames + kCueReadGuardFrames >= ringFrames) return result;
    const uint32_t start = (head + ringFrames - kCueReadGuardFrames - olderFrames - frames) % ringFrames;
    int64_t real[2][3] = {}, imaginary[2][3] = {};
    uint64_t power[2] = {};
    unsigned phase[3] = {};
    uint32_t pos = start;
    for (uint32_t i = 0; i < frames; ++i) {
        const auto *frame = ring + pos * kCueFrameBytes;
        int64_t sample[2];
        for (unsigned c = 0; c < 2; ++c) {
            const auto *p = frame + 4 * c;
            const uint32_t word = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
            sample[c] = int32_t(word) >> 8;
            power[c] += uint64_t(sample[c] * sample[c]);
        }
        for (unsigned bin = 0; bin < 3; ++bin) {
            const int32_t co = cueBinCos(phase[bin]), si = cueBinCos((phase[bin] + 1800) % 2400);
            for (unsigned c = 0; c < 2; ++c) {
                real[c][bin] += sample[c] * co;
                imaginary[c][bin] += sample[c] * si;
            }
            phase[bin] = (phase[bin] + kCueBinHz[bin] / 20) % 2400;
        }
        if (++pos == ringFrames) pos = 0;
    }
    result.frames = frames;
    result.head = head;
    result.olderFrames = olderFrames;
    const int64_t divisor = int64_t(frames) * 32767;
    for (unsigned c = 0; c < 2; ++c) {
        result.rms[c] = cueSqrt(power[c] / frames);
        for (unsigned bin = 0; bin < 3; ++bin) {
            const int64_t re = 2 * real[c][bin] / divisor, im = 2 * imaginary[c][bin] / divisor;
            result.amplitude[c][bin] = cueSqrt(uint64_t(re * re + im * im));
        }
    }
    return result;
}

inline CueSpectrum cueSpectrum(const uint8_t *ring, uint32_t ringFrames, uint32_t head) {
    CueSpectrum result;
    if (!ring || head >= ringFrames || ringFrames <= kCueWindowFrames + kCueReadGuardFrames) return result;
    const uint32_t start = (head + ringFrames - kCueReadGuardFrames - kCueWindowFrames) % ringFrames;
    int64_t inPhase[2] = {}, quadrature[2] = {};
    uint64_t power[2] = {};
    for (unsigned f = 0; f < kCueWindowFrames; ++f) {
        const auto *frame = ring + (start + f) % ringFrames * kCueFrameBytes;
        for (unsigned channel = 0; channel < 2; ++channel) {
            const auto *p = frame + 4 * channel;
            const uint32_t word = uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
            const int64_t sample = int32_t(word) >> 8;
            inPhase[channel] += sample * kCueCos[f % 48];
            quadrature[channel] += sample * kCueCos[(f + 36) % 48];
            power[channel] += uint64_t(sample * sample);
        }
    }
    const int64_t divisor = int64_t(kCueWindowFrames) * 32767;
    result.frames = kCueWindowFrames;
    for (unsigned c = 0; c < 2; ++c) {
        const int64_t i = 2 * inPhase[c] / divisor;
        const int64_t q = 2 * quadrature[c] / divisor;
        result.amplitude[c] = cueSqrt(uint64_t(i * i + q * q));
        result.rms[c] = cueSqrt(power[c] / kCueWindowFrames);
    }
    return result;
}

inline bool cueDetected(const CueSpectrum &baseline, const CueSpectrum &tone) {
    if (!baseline.frames || baseline.frames != tone.frames) return false;
    for (unsigned c = 0; c < 2; ++c)
        if (tone.amplitude[c] && tone.amplitude[c] > 2 * baseline.amplitude[c] &&
            2 * tone.amplitude[c] > tone.rms[c]) return true;
    return false;
}

} // namespace Sof
} // namespace BigSurfAudio
