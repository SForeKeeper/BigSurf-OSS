// SPDX-License-Identifier: BSD-3-Clause
// Audio A6a: the one way a sample reaches the speaker's DMA buffer. Linux's path
// for this machine filters the speaker stream in the SOF DSP with a 100 Hz
// second-order high-pass (sof-sdca-1amp-id2.tplg, control "Post Mixer Speaker
// Playback IIR Eq bytes", blob highpass_100hz_0db_48khz) so DC and sub-bass never
// reach the amplifier; the DSP-less driver has no DSP, so the same biquad runs
// here, in fixed point, on both channels, for the A6 tone and for every range
// the IOAudioEngine clips (Audio A7). There is no bypass: Speaker writes its
// buffer only through OutputStage::write.
//
// Arithmetic: iir_df1 of SOF v2.15 src/math/iir_df1_generic.c for one biquad:
// direct form 1 on Q1.31 samples (the stream's S24 samples, high-aligned in
// 32-bit containers, are Q1.31 values), Q2.30 coefficients with the a
// coefficients stored negated, the section output rounded and fed back, then
// the Q2.14 gain, rounded and saturated to 32 bits. Three deviations:
//   - SOF saturates the section output to 32 bits and feeds the saturated value
//     back (tmp = sat_int32(...); delay[d + 1] = tmp). A filter whose state is
//     clipped is no longer a high-pass: a full-scale 75 Hz square wave then
//     leaves sustained DC of -12.8 dBFS at the output, a full-scale rectangular
//     wave (326.8 Hz, 91 % high) -1.7 dBFS. Here the fed-back value is not saturated
//     (64-bit state, bounded: Hp::kStateBound), so the filter is linear for every
//     input, and only the value that leaves the section, after the gain, is
//     saturated. Whenever SOF's section output does not saturate, the two are
//     bit-identical.
//   - SOF sums the five Q3.61 products in one int64, which the coefficient
//     magnitudes alone do not bound (4.95 x 2^61 against 2^63). Here the feedback
//     and feed-forward sums are halved before they are added, so no input can
//     overflow (Hp::kStateBound); the result differs from SOF's by at most the
//     last bit of Q3.61.
//   - the output is rounded and saturated to the stream's 24 bits.
//
// DC: the blob's quantised coefficients leave a DC gain of 1/182293 before the
// gain (b0 + b1 + b2 = 1, 2^30 - a1 - a2 = 182293), -105.2 dB, and 1/91358 after
// the 1.9954 gain: -99.2 dB, at most 92 LSB of S24 for a full-scale constant, and
// the feedback's rounding holds a settled output within a dead-band of 23 LSB.
// That floor (-97 dBFS) is what the amplifier gets from Linux; a constant input
// is down to it within 4,800 frames. The filter passes no more DC than that for
// any input. What the output saturation adds when it clips an asymmetric
// waveform (one rail more than the other) is the clamp's own mean, bounded by
// the sample-path gain like every sample; it is not in the filter's state and
// ends with the clipping.
//
// Audio A7a: after the filter and its saturation every sample is scaled by the
// sample-path gain of the output ceiling (Level, below): -30 dB when the kext
// starts and after every reset, 0 dB at most. The gain is one of 41 constants,
// never above unity, and the stage has no path around it, so no sample in the
// buffer is above Level::samplePeak(level), whatever the input and the filter's
// transients (a step can leave the filter at twice its height).
//
// State: a stream start (streamStart, from the driver's side) clears it before
// the next write. IOAudioFamily clips a range again when another client mixes
// into it, and can skip ahead, so the state belongs to the next expected frame:
// a range that does not start there restarts the filter as if its first frame's
// value had been the input all along (x history = that value, y history = 0), so
// a constant input gives no output however the ranges arrive.
//
// The erase head (Audio A6a): IOAudioFamily zeroes the frames the hardware has
// played (IOAudioEngine::performErase, four times a buffer). The IOAudioStream's
// sample buffer is a private one, never this DMA buffer, so the family's own
// writes do not reach the hardware; erase() puts the same zeros into the DMA
// buffer. Zeros need no filter and no gain. An erase leaves the filter's state
// alone while the writer stays ahead of it (the stream goes on at the expected
// frame); once it has zeroed the last frame written, the writer was overtaken or
// has stopped, and the next write restarts the filter by the rule above even
// when it begins at the expected frame, so no write continues from the history
// of audio that is no longer in the buffer.
// Portable: no kernel services; the writer (the tone under the driver's gate, or
// the engine's clip thread) owns the state.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace BigSurfAudio {

namespace Hp {
// highpass_100hz_0db_48khz.conf, SOF order: a2, a1, b2, b1, b0 (Q2.30), the
// output shift, the gain (Q2.14).
constexpr uint32_t kWords[7] = {0xc12c82bd, 0x7ed0b52e, 0x1fc7cc0c, 0xc07067e9, 0x1fc7cc0c, 0, 0x7fb4};
constexpr int32_t kA2 = -0x3ed37d43, kA1 = 0x7ed0b52e, kB2 = 0x1fc7cc0c, kB1 = -0x3f8f9817, kB0 = 0x1fc7cc0c;
constexpr int32_t kGain = 0x7fb4;
static_assert(uint32_t(kA2) == kWords[0] && uint32_t(kA1) == kWords[1] && uint32_t(kB2) == kWords[2] &&
                  uint32_t(kB1) == kWords[3] && uint32_t(kB0) == kWords[4] && kWords[5] == 0 &&
                  uint32_t(kGain) == kWords[6],
              "the biquad is the blob's");
// The bound of the section's unsaturated state y, for any input |x| <= 2^31.
// With a = kA / 2^30 and b = kB / 2^30, write() computes
//   y[n] = a1 y[n-1] + a2 y[n-2] + b0 x[n] + b1 x[n-1] + b2 x[n-2] + e[n],
// where e is its rounding: the two halvings drop at most 2^-29 together and the
// round to Q1.31 at most 1/2, so |e| <= 1/2 + 2^-29. A stream start or a restart
// leaves x[-1] = x[-2] = X and y[-1] = y[-2] = 0 (X = 0 at a start). Take
// y = u + z, u the exact filter's output for that input preceded by X for ever:
//   - |u| <= 2^31 x H, H = sum |h[k]| = 1.2109260 (h: the impulse response of
//     B/A), and u = X / 182293 before the range;
//   - z follows the recursion alone from z[-1] = z[-2] = -X / 182293, driven by
//     e: |z| <= 2^31 / 182293 x P + (1/2 + 2^-29) x G, with P = max |p[n]| =
//     a1 + a2 = 0.99983 (p: the zero-input response from y[-1] = y[-2] = 1) and
//     G = sum |g[k]| = 6422.33 (g: the impulse response of 1/A).
// So |y| <= 2,600,443,615 + 11,779 + 3,212 = 2,600,458,606 = 1.21094 x 2^31,
// below kStateBound = 1.25 x 2^31. (The sums: 6,000 terms from exact integers;
// the poles are 0.990787 e^(+-j 0.0092563), |g[n]| <= 0.990787^n / sin 0.0092563,
// which leaves under 1e-19 beyond them. The input sign(h[N-1-n]) x full scale
// reaches 2,600,443,644.) With that bound the feedback sum is at most
// (a1 - a2) x 2^30 x kStateBound = 3.704 x 2^61, the feed-forward sum
// (b0 - b1 + b2) x 2^61 = 1.987 x 2^61, their halves together 2.85 x 2^61, and
// the gain's product below 2^47: nothing in write() can overflow int64.
constexpr int64_t kStateBound = int64_t(5) << 29;
static_assert(kStateBound >= 2600458606 && kStateBound <= INT64_MAX / (int64_t(kA1) - kA2) &&
                  int64_t(kB0) - kB1 + kB2 <= INT64_MAX >> 31 && kStateBound <= INT64_MAX / kGain,
              "the unsaturated state keeps every product and sum of the section inside int64");
constexpr const char *kName = "100Hz-2";
// The DC floor (see above): a settled constant input X leaves at most
// |X| / kDcDivisor + kDeadBand at the output, in S24 units.
constexpr int32_t kDcDivisor = 91000, kDeadBand = 24;
constexpr unsigned kChannels = 2;
constexpr int32_t kS24Max = 0x7fffff, kS24Min = -0x800000;
}  // namespace Hp

// The output ceiling is one integer level in 0.75 dB units, 0..80,
// with two limits, each -30 dB at level 0:
//   - the sample-path gain: -30 dB at level 0, +0.75 dB a level, 0 dB from level 40;
//   - the FU21 ceiling (the highest FU21 volume step any write may carry): step
//     0x2f (-30 dB) up to level 40, then +1 step (0.75 dB) a level.
// So the amplifier's own gain rises last, and N levels add 0.75 x N dB in total:
// (level - 80) x 0.75 dB, 0 dB (FU21 at Linux's maximum 0x57 on full-scale
// samples) at level 80.
// Legacy direct playback caps its range at level 74, -4.5 dB in total, FU21 at
// most step 0x51. Linux's desktop default on this machine plays full-scale content
// 4.14 dB under that 0 dB: FU21 stays at its 0 dB default (rt1320-sdw.c:832-833;
// UCM's rt1320.conf sets no FU21 volume), and the topology sof-sdca-1amp-id2 ends in the DRC
// "speaker_default" (sof topology2 cavs-sdw.conf:120,
// include/components/drc/speaker_default.conf), which UCM's boot sequence
// switches on (sof-soundwire.conf:258, Intel/sof-hda-dsp/dsp.conf:162-190). Its
// static curve gives a 0 dBFS input ratio_base x master_linear_gain = 0.128212 x
// 4.844434 = 0.6211, -4.137 dBFS (drc_generic.c:66-74, :306-308). Level 74 is the
// highest level at or below that; level 75 (-3.75 dB) is above it.
namespace Level {
constexpr unsigned kMax = 74, kSampleTop = 40;                  // kMax: legacy direct playback cap
constexpr unsigned kZeroDb = 80;                                // SOF DSP and amplifier both at unity
constexpr int kLinuxFullScaleCentiDb = -414;                    // Linux's desktop default at 0 dBFS in, in 0.01 dB
static_assert(-75 * int(kZeroDb - kMax) <= kLinuxFullScaleCentiDb && -75 * int(kZeroDb - (kMax + 1)) > kLinuxFullScaleCentiDb,
              "the cap is the highest level at or below Linux's full-scale output");
constexpr unsigned kFu21Floor = 0x2f, kFu21Top = 0x57;          // kFu21Top: 0 dB, the step of kZeroDb
constexpr unsigned kMaxRaise = 4;                               // 3 dB a request
constexpr uint64_t kRaiseIntervalUs = 10 * 1000 * 1000;         // between two raises
class RaiseWindow {
public:
    bool ready(uint64_t now) const { return !raised_ || now - lastRaiseUs_ >= kRaiseIntervalUs; }
    void consume(uint64_t now) { raised_ = true; lastRaiseUs_ = now; }
private:
    bool raised_ = false;
    uint64_t lastRaiseUs_ = 0;
};
constexpr unsigned raisedLevel(unsigned level, unsigned units, unsigned max = kMax) {
    return level + units > max ? max : level + units;
}
constexpr unsigned sampleLevel(unsigned level) { return level < kSampleTop ? level : kSampleTop; }
constexpr unsigned fu21Ceiling(unsigned level, unsigned max = kMax) {
    if (level > max) level = max;
    return kFu21Floor + (level > kSampleTop ? level - kSampleTop : 0);
}
constexpr int sampleCentiDb(unsigned level) { return int(sampleLevel(level)) * 75 - 3000; }
// round(2^30 x 10^((l - 40) x 0.75 / 20)) for sample level l: Q2.30, unity at 40.
constexpr int32_t kSampleGain[kSampleTop + 1] = {
    33954698, 37016885, 40355234, 43994650, 47962285, 52287740, 57003283, 62144095,
    67748529, 73858396, 80519278, 87780868, 95697341, 104327757, 113736503, 123993771,
    135176087, 147366874, 160657080, 175145857, 190941298, 208161242, 226934158, 247400099,
    269711752, 294035569, 320553018, 349461929, 380977976, 415336281, 452793173, 493628095,
    538145694, 586678091, 639587356, 697268218, 760150998, 828704830, 903441154, 984917536,
    1073741824};
static_assert(kSampleGain[kSampleTop] == 1 << 30 && kSampleGain[0] == 33954698, "the gain is -30 dB to 0 dB");
static_assert(fu21Ceiling(0) == 0x2f && fu21Ceiling(40) == 0x2f && fu21Ceiling(41) == 0x30 && fu21Ceiling(kMax) == 0x51 &&
                  fu21Ceiling(0xffffffffu) == 0x51 && fu21Ceiling(kZeroDb, kZeroDb) == kFu21Top &&
                  kFu21Top - fu21Ceiling(kMax) == kZeroDb - kMax,
              "the FU21 range reaches -4.5 dB at the legacy cap and 0 dB at unity");
// The largest magnitude a stored S24 sample can have at LEVEL: 265,271 (-30 dBFS) at level 0.
constexpr int32_t samplePeak(unsigned level) {
    return int32_t(((int64_t(1) << 31) * kSampleGain[sampleLevel(level)] + (int64_t(1) << 37)) >> 38);
}
static_assert(samplePeak(0) == 265271 && samplePeak(kSampleTop) == 0x800000 && samplePeak(kMax) == 0x800000, "peaks");
static_assert(sampleCentiDb(0) == -3000 && sampleCentiDb(kSampleTop) == 0 && sampleCentiDb(kMax) == 0, "sample gain in dB");
}  // namespace Level

namespace Sof {
constexpr unsigned fu21Ceiling(unsigned level) { return Level::fu21Ceiling(level, Level::kZeroDb); }
}  // namespace Sof

struct OutputStageReport {
    uint64_t frames = 0;                 // frames written since the stream start
    uint64_t samples = 0;                // biquad evaluations: one per channel and frame
    int64_t inputSum[Hp::kChannels] = {0, 0}, outputSum[Hp::kChannels] = {0, 0};   // S24 units
    unsigned restarts = 0;               // ranges that did not start at the expected frame
    uint64_t saturated = 0;              // output samples held at full scale
    unsigned starts = 0;                 // stream starts the writer has seen
    unsigned sampleLevel = 0;            // the sample-path gain the last write used (Level::kSampleGain index)
    unsigned erases = 0;                 // erase() calls since the stream start
    uint64_t erasedFrames = 0;           // frames they zeroed
    unsigned eraseRestarts = 0;          // writes that restarted because an erase had passed the last frame written
    int32_t inputMean(unsigned ch) const { return frames ? int32_t(inputSum[ch] / int64_t(frames)) : 0; }
    int32_t outputMean(unsigned ch) const { return frames ? int32_t(outputSum[ch] / int64_t(frames)) : 0; }
};

class OutputStage {
public:
    explicit OutputStage(uint32_t bufferFrames) : bufferFrames_(bufferFrames) {}
    // The driver's side: the stream starts; the next write begins from silence.
    void streamStart() { epoch_ = epoch_ + 1; }
    // Audio A7a, the driver's side: the sample-path gain of the ceiling's level
    // (Level::sampleLevel); a larger value is taken as kSampleTop (0 dB).
    void setSampleLevel(unsigned level) { sampleLevel_ = level < Level::kSampleTop ? level : Level::kSampleTop; }
    unsigned sampleLevel() const { return sampleLevel_; }
    // FRAMES interleaved 2-channel frames from IN (S24 high-aligned in 32 bits)
    // through the high-pass and the sample-path gain into OUT, little-endian
    // 32-bit containers; OUT is the buffer's frame FIRSTFRAME. The low byte of
    // every container is written zero.
    void write(const int32_t *in, uint8_t *out, uint32_t firstFrame, uint32_t frames);
    // Audio A6a, the erase head: FRAMES frames at OUT, the buffer's frame
    // FIRSTFRAME on, become zeros. The caller is the writer's thread or holds the
    // lock that serializes it with the writer (the IOAudioStream's I/O lock).
    void erase(uint8_t *out, uint32_t firstFrame, uint32_t frames);
    const OutputStageReport &report() const { return report_; }

private:
    struct Biquad {
        int32_t x1 = 0, x2 = 0;
        int64_t y1 = 0, y2 = 0;          // unsaturated, |y| <= Hp::kStateBound
    };
    const uint32_t bufferFrames_;
    volatile uint32_t epoch_ = 0;
    volatile uint32_t sampleLevel_ = 0;  // -30 dB until the ceiling is raised
    uint32_t seenEpoch_ = 0;
    bool started_ = false;
    uint32_t expected_ = 0;              // the frame the state continues at
    bool erasedBehind_ = false;          // an erase zeroed the last frame written: the next write restarts
    Biquad state_[Hp::kChannels];
    OutputStageReport report_;
};

}  // namespace BigSurfAudio
