// SPDX-License-Identifier: BSD-3-Clause
// Audio A6a and A7a host tests: the production output stage (OutputStage.cpp), the
// 100 Hz second-order high-pass every speaker sample passes and the sample-path
// gain of the output ceiling after it. What the stream can carry
// is what is injected: a constant (DC) at any level, sines at the frequencies
// Linux's blob is specified at, full-scale steps and noise, the full-scale square
// and rectangular waves that hold the output at its rails, the
// input that drives the filter's state highest, a stream restart, and the ranges
// IOAudioFamily can hand the clip routine (contiguous, wrapping at the buffer's
// end, repeated or skipped ahead).
#include "Check.hpp"
#include "../OutputStage.hpp"
#include <cmath>
#include <cstring>
#include <vector>

using namespace BigSurfAudio;

namespace {

constexpr uint32_t kFrames = 4096;   // Spk::kBufferFrames
constexpr int32_t kFs = Hp::kS24Max;
// What a constant LEVEL may leave at the output once the filter has settled: the
// blob's own DC gain (Hp::kDcDivisor) and the rounding dead-band of its feedback.
int32_t dcBound(int32_t level) { return std::abs(level) / Hp::kDcDivisor + Hp::kDeadBand; }

// The filter tests run with the sample path at 0 dB (LEVEL 40); the stage itself
// starts at level 0, -30 dB.
struct Rig {
    OutputStage stage{kFrames};
    explicit Rig(unsigned level = Level::kSampleTop) { stage.setSampleLevel(level); }
    std::vector<uint8_t> buffer = std::vector<uint8_t>(kFrames * 8, 0);
    uint32_t at = 0;
    bool lowBytesZero = true;
    // N frames of (L, R) S24 samples from GEN, written where the last write ended
    // (split at the buffer's end as IOAudioFamily does); returns what was stored.
    template <typename Gen> std::vector<int32_t> feed(size_t n, Gen gen, size_t block = 64) {
        return feed32(n, [&](size_t i, int32_t &l, int32_t &r) {
            gen(i, l, r);
            l *= 256;
            r *= 256;
        }, block);
    }
    // The same with GEN's samples as the 32-bit containers themselves (any int32).
    template <typename Gen> std::vector<int32_t> feed32(size_t n, Gen gen, size_t block = 64) {
        std::vector<int32_t> stored;
        std::vector<int32_t> in;
        for (size_t done = 0; done < n;) {
            size_t count = n - done < block ? n - done : block;
            if (count > kFrames - at) count = kFrames - at;
            in.resize(count * 2);
            for (size_t i = 0; i < count; ++i) {
                int32_t l = 0, r = 0;
                gen(done + i, l, r);
                in[2 * i] = l;
                in[2 * i + 1] = r;
            }
            stage.write(in.data(), buffer.data() + size_t(at) * 8, at, uint32_t(count));
            for (size_t i = 0; i < count * 2; ++i) {
                const uint8_t *b = buffer.data() + size_t(at) * 8 + i * 4;
                lowBytesZero = lowBytesZero && b[0] == 0;
                stored.push_back(int32_t(uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24) >> 8);
            }
            at = (at + uint32_t(count)) % kFrames;
            done += count;
        }
        return stored;
    }
};

// The gain in dB at HZ: a sine at half scale for two seconds, the second one measured.
double gainDb(double hz, unsigned level = Level::kSampleTop) {
    Rig t(level);
    const double w = 2 * M_PI * hz / 48000.0, amp = 4194304.0;
    const std::vector<int32_t> out = t.feed(96000, [&](size_t n, int32_t &l, int32_t &r) {
        l = r = int32_t(std::lround(amp * std::sin(w * double(n))));
    });
    double si = 0, sq = 0, xi = 0, xq = 0;
    for (size_t n = 48000; n < 96000; ++n) {
        const double s = std::sin(w * double(n)), c = std::cos(w * double(n));
        si += out[2 * n] * s;
        sq += out[2 * n] * c;
        xi += std::lround(amp * s) * s;
        xq += std::lround(amp * s) * c;
    }
    return 20 * std::log10(std::hypot(si, sq) / std::hypot(xi, xq));
}

// An independent model of the same biquad: the blob's coefficients in double
// precision, nothing rounded and nothing saturated inside. step() returns the
// section's output after the Q2.14 gain in Q1.31 units, unclamped; y1 is the
// section's state.
struct Reference {
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    double step(double x) {
        const double y = (double(Hp::kA1) * y1 + double(Hp::kA2) * y2 + double(Hp::kB0) * x + double(Hp::kB1) * x1 +
                          double(Hp::kB2) * x2) / 1073741824.0;
        y2 = y1;
        y1 = y;
        x2 = x1;
        x1 = x;
        return y * Hp::kGain / 16384.0;
    }
    // What the stage stores for that value at 0 dB: held at 32-bit full scale, then
    // the stream's 24 bits.
    static int32_t stored(double v) {
        const long s = std::lround(std::fmin(std::fmax(v, -2147483648.0), 2147483647.0) / 256.0);
        return s > kFs ? kFs : int32_t(s);
    }
};
// How far a stored sample may be from the reference's: the fixed-point section
// rounds each output by at most half an LSB of Q1.31, and that error passes the
// recursion, whose impulse response sums to 6,422.33 in magnitude: 3,212 LSB of
// Q1.31, 25.03 LSB of S24 after the gain, and the two roundings to 24 bits (the
// stage's and the reference's) add at most one.
constexpr int32_t kReferenceTolerance = 26;

constexpr int32_t kFs32 = kFs * 256;   // S24 full scale in its container
// A square wave of PERIOD frames between HI and the negative rail, high half first.
int32_t square(unsigned period, size_t n, int32_t hi) { return (n / (period / 2)) % 2 == 0 ? hi : INT32_MIN; }
// The audit's rectangular wave: +full scale for DUTY of each period of HZ, else -full scale.
int32_t rectangle(double hz, double duty, size_t n) {
    const double period = 48000.0 / hz;
    return std::fmod(double(n), period) < duty * period ? kFs32 : -kFs32;
}
// The first N values of the section's impulse response (B/A), from the reference.
std::vector<double> impulseResponse(size_t n) {
    std::vector<double> h(n);
    Reference r;
    for (size_t i = 0; i < n; ++i) {
        r.step(i ? 0.0 : 1.0);
        h[i] = r.y1;
    }
    return h;
}
// The input that drives the section's output highest at its last frame: full
// scale with the signs of the time-reversed impulse response.
std::vector<int32_t> maximiser(size_t n) {
    const std::vector<double> h = impulseResponse(n);
    std::vector<int32_t> x(n);
    for (size_t i = 0; i < n; ++i) x[i] = h[n - 1 - i] < 0 ? INT32_MIN : INT32_MAX;
    return x;
}

}  // namespace

TEST(the_dc_floor_is_the_blobs) {
    // b0 + b1 + b2 = 1 and 2^30 - a1 - a2 = 182293 in Q2.30: a DC gain of
    // 1/182293 (-105.2 dB) before the Q2.14 gain 0x7fb4 and 1/91358 of the input
    // (-99.2 dB) after it.
    CHECK(int64_t(Hp::kB0) + Hp::kB1 + Hp::kB2 == 1 && (int64_t(1) << 30) - Hp::kA1 - Hp::kA2 == 182293);
    CHECK(Hp::kDcDivisor == 91000 && 182293.0 * 16384 / Hp::kGain > Hp::kDcDivisor);
    CHECK(dcBound(kFs) == 116 && dcBound(0) == Hp::kDeadBand);   // -97 dBFS for full-scale DC
}

TEST(a_constant_input_decays_to_the_dc_floor_within_4800_frames) {
    for (int32_t level : {kFs, Hp::kS24Min, 4194304, -1234567, 1, -1, 300}) {
        Rig t;
        const std::vector<int32_t> out = t.feed(4800 + 96000, [&](size_t, int32_t &l, int32_t &r) {
            l = level;
            r = -(level / 2);
        });
        // A stream that starts on a constant starts with the step itself, as it would on Linux.
        CHECK(std::abs(out[0] - level) <= std::abs(level) / 64 + 1);
        bool quiet = true;
        for (size_t n = 4800; n < 4800 + 96000; ++n)
            quiet = quiet && std::abs(out[2 * n]) <= dcBound(level) && std::abs(out[2 * n + 1]) <= dcBound(level / 2);
        CHECK(quiet && t.lowBytesZero);
        const OutputStageReport &r = t.stage.report();
        CHECK(r.frames == 4800 + 96000 && r.inputMean(0) == level && std::abs(r.outputMean(0)) <= dcBound(level) &&
              std::abs(r.outputMean(1)) <= dcBound(level / 2));
    }
}

TEST(the_magnitude_matches_linux_at_20_50_100_and_1000_hz) {
    // The response of the shipped blob: within 0.1 dB.
    const double points[][2] = {{10, -40.0}, {20, -27.97}, {50, -12.30}, {100, -3.01}, {200, -0.26}, {1000, 0.00}};
    for (const auto &p : points) {
        const double db = gainDb(p[0]);
        if (std::fabs(db - p[1]) > 0.1) std::printf("  %g Hz: %.3f dB, expected %.2f\n", p[0], db, p[1]);
        CHECK(std::fabs(db - p[1]) <= 0.1);
    }
}

TEST(full_scale_input_saturates_and_never_wraps) {
    Rig t;
    // A full-scale square wave, 100 Hz: each edge asks for twice full scale.
    const std::vector<int32_t> out = t.feed(48000, [](size_t n, int32_t &l, int32_t &r) {
        l = (n / 240) % 2 ? kFs : Hp::kS24Min;
        r = -l - 1;
    });
    bool bounded = true, edges = true;
    for (size_t n = 0; n < 48000; ++n) {
        bounded = bounded && out[2 * n] <= kFs && out[2 * n] >= Hp::kS24Min && out[2 * n + 1] <= kFs &&
                  out[2 * n + 1] >= Hp::kS24Min;
        if (n >= 480 && n % 240 == 0) {   // the sign of the step is kept: held at full scale, not wrapped
            const bool up = (n / 240) % 2;
            edges = edges && out[2 * n] == (up ? kFs : Hp::kS24Min) && out[2 * n + 1] == (up ? Hp::kS24Min : kFs);
        }
    }
    CHECK(bounded && edges && t.stage.report().saturated > 100);
    // Full-scale noise (each sample either rail), with the sanitizers watching the arithmetic.
    Rig n;
    uint32_t lcg = 1;
    const std::vector<int32_t> noise = n.feed(200000, [&](size_t, int32_t &l, int32_t &r) {
        lcg = lcg * 1664525u + 1013904223u;
        l = (lcg & 0x10000) ? kFs : Hp::kS24Min;
        r = (lcg & 0x20000) ? kFs : Hp::kS24Min;
    });
    bool inside = true;
    for (int32_t v : noise) inside = inside && v <= kFs && v >= Hp::kS24Min;
    CHECK(inside && n.lowBytesZero);
    // The alternation at half the sample rate, the fastest full-scale signal there is.
    Rig q;
    const std::vector<int32_t> fast = q.feed(4800, [](size_t i, int32_t &l, int32_t &r) { l = r = i % 2 ? kFs : Hp::kS24Min; });
    bool ok = true;
    for (int32_t v : fast) ok = ok && v <= kFs && v >= Hp::kS24Min;
    CHECK(ok);
}

// Audit B-D1. Each edge of a full-scale square wave near 75 Hz asks the filter for
// about twice full scale, so the output is held at its rails for part of every
// half period. The filter's state is not: it stays linear, the settled waveform
// is as far above zero as below, and its mean over whole periods is inside the
// floor a zero-mean input has. (With the state saturated to 32 bits, as SOF has
// it, these means were 1.9 to 2.3 million LSB, -12.8 to -11.1 dBFS, for as long
// as the wave lasted.)
TEST(a_full_scale_square_wave_near_75_hz_leaves_no_dc) {
    for (unsigned period : {640u, 600u, 686u, 534u}) {   // 75, 80, 70 and 90 Hz in whole frames
        for (int32_t hi : {INT32_MAX, kFs32}) {          // the int32 extremes; S24 full scale
            Rig t;
            const size_t settle = (48000 / period + 1) * period, count = (48000 / period) * period;
            // L starts on its high half, R on its low half.
            const std::vector<int32_t> out = t.feed32(settle + count, [&](size_t n, int32_t &l, int32_t &r) {
                l = square(period, n, hi);
                r = square(period, n + period / 2, hi);
            });
            int64_t sum[2] = {0, 0};
            for (size_t n = settle; n < settle + count; ++n) {
                sum[0] += out[2 * n];
                sum[1] += out[2 * n + 1];
            }
            const int64_t bound = int64_t(dcBound(0)) * int64_t(count);
            const bool ok = std::llabs(sum[0]) <= bound && std::llabs(sum[1]) <= bound;
            if (!ok) std::printf("  period %u, high 0x%x: output mean %+.1f and %+.1f LSB over %zu frames, bound %d\n", period,
                                 unsigned(hi), double(sum[0]) / double(count), double(sum[1]) / double(count), count, dcBound(0));
            CHECK(ok && t.stage.report().saturated > 1000 && t.lowBytesZero);
        }
    }
}

// Audit B-D1, its worst rectangular waves (+full scale for most of the period,
// -full scale for the rest; R is L negated). Every stored sample is the linear
// filter's, held at full scale: the double-precision reference, clamped, within
// kReferenceTolerance (3 LSB as measured), from the first frame on.
// These outputs still have a mean: +582,072 LSB (-23.2 dBFS) over the last second
// for the first wave, +572,216 LSB for the second. It is the clamp's, not the
// filter's: the short low part of each period asks for -1.98 (-2.06) x full
// scale and loses what is beyond the rail, while the long high part stays below
// +0.47 (+0.91) x full scale and loses nothing. (With the state saturated the
// means were -6,922,307 and -5,490,764 LSB, -1.7 and -3.7 dBFS.)
TEST(a_clipped_rectangular_wave_is_the_linear_filter_held_at_full_scale) {
    const double waves[][2] = {{326.8, 0.91}, {191.3, 0.88}};
    for (const auto &w : waves) {
        Rig t;
        const std::vector<int32_t> out = t.feed32(96000, [&](size_t n, int32_t &l, int32_t &r) {
            l = rectangle(w[0], w[1], n);
            r = -l;
        });
        Reference ref[2];
        int32_t worst = 0;
        for (size_t n = 0; n < 96000; ++n) {
            const int32_t x = rectangle(w[0], w[1], n);
            const int32_t dl = std::abs(out[2 * n] - Reference::stored(ref[0].step(x)));
            const int32_t dr = std::abs(out[2 * n + 1] - Reference::stored(ref[1].step(-x)));
            worst = dl > worst ? dl : worst;
            worst = dr > worst ? dr : worst;
        }
        if (worst > kReferenceTolerance) std::printf("  %.1f Hz, duty %.2f: %d LSB from the clamped linear filter\n", w[0], w[1], worst);
        CHECK(worst <= kReferenceTolerance && t.stage.report().saturated > 1000);
    }
}

// Hp::kStateBound: the unsaturated state is bounded by the impulse responses'
// sums, and the input that reaches the bound runs with the sanitizers watching
// every product and sum.
TEST(the_input_that_maximises_the_filter_state_stays_inside_its_bound) {
    // The proof's numbers from the coefficients: sum |h| of B/A, sum |g| of 1/A.
    const size_t taps = 6000;
    const std::vector<double> h = impulseResponse(taps);
    const double a1 = Hp::kA1 / 1073741824.0, a2 = Hp::kA2 / 1073741824.0, fullScale = 2147483648.0;
    std::vector<double> g(taps);
    double sumH = 0, sumG = 0;
    for (size_t n = 0; n < taps; ++n) {
        g[n] = n == 0 ? 1.0 : a1 * g[n - 1] + (n > 1 ? a2 * g[n - 2] : 0.0);
        sumH += std::fabs(h[n]);
        sumG += std::fabs(g[n]);
    }
    CHECK(sumH > 1.21092 && sumH < 1.21093 && sumG > 6422.3 && sumG < 6422.4);
    CHECK(fullScale * sumH + fullScale / 182293 + (0.5 + 1.0 / 536870912) * sumG <= double(Hp::kStateBound));
    CHECK(sumG * 0.5 * Hp::kGain / 16384 / 256 + 1 < kReferenceTolerance + 1);

    const size_t count = 4096, tail = 4800;
    const std::vector<int32_t> x = maximiser(count);
    for (bool restart : {false, true}) {
        Rig t;
        Reference ref[2];
        if (restart) {   // a range out of place first: the state restarts on the range's first value
            t.feed32(64, [](size_t, int32_t &l, int32_t &r) { l = r = 0; });
            t.at = (t.at + 96) % kFrames;
            ref[0].x1 = ref[0].x2 = x[0];
            ref[1].x1 = ref[1].x2 = -1 - x[0];
        }
        // L is driven to the positive peak, R (every sample the other rail) to the negative one; then silence.
        const std::vector<int32_t> out = t.feed32(count + tail, [&](size_t n, int32_t &l, int32_t &r) {
            l = n < count ? x[n] : 0;
            r = n < count ? -1 - x[n] : 0;
        });
        int32_t worst = 0;
        double peak[2] = {0, 0};
        for (size_t n = 0; n < count + tail; ++n) {
            for (unsigned ch = 0; ch < 2; ++ch) {
                const double in = n < count ? (ch ? -1.0 - x[n] : double(x[n])) : 0.0;
                const int32_t d = std::abs(out[2 * n + ch] - Reference::stored(ref[ch].step(in)));
                worst = d > worst ? d : worst;
                peak[ch] = std::fabs(ref[ch].y1) > peak[ch] ? std::fabs(ref[ch].y1) : peak[ch];
            }
        }
        // The state went past 32 bits (1.21 x 2^31) and the samples after it are still the linear filter's.
        CHECK(peak[0] > 1.2109 * fullScale && peak[1] > 1.2109 * fullScale && peak[0] <= double(Hp::kStateBound) &&
              peak[1] <= double(Hp::kStateBound));
        if (worst > kReferenceTolerance) std::printf("  restart %d: %d LSB from the clamped linear filter\n", int(restart), worst);
        CHECK(worst <= kReferenceTolerance && out[2 * (count - 1)] == kFs && out[2 * (count - 1) + 1] == Hp::kS24Min);
        CHECK(std::abs(out[2 * (count + tail - 1)]) <= dcBound(0) && std::abs(out[2 * (count + tail - 1) + 1]) <= dcBound(0));
        CHECK(t.stage.report().restarts == (restart ? 1u : 0u) && t.stage.report().saturated > 100);
    }
}

TEST(a_stream_start_begins_from_silence) {
    Rig t;
    t.feed(1000, [](size_t, int32_t &l, int32_t &r) { l = r = kFs; });
    CHECK(t.stage.report().starts == 1 && t.stage.report().frames == 1000);
    t.stage.streamStart();
    // Without the reset the old input history would come out as (b1 + b2) x full scale.
    const std::vector<int32_t> out = t.feed(100, [](size_t, int32_t &l, int32_t &r) { l = r = 0; });
    bool silent = true;
    for (int32_t v : out) silent = silent && v == 0;
    const OutputStageReport &r = t.stage.report();
    CHECK(silent && r.starts == 2 && r.frames == 100 && r.inputSum[0] == 0 && r.restarts == 0 && r.saturated == 0);
}

TEST(a_non_contiguous_range_restarts_without_a_sustained_offset) {
    Rig t;
    t.feed(5000, [](size_t, int32_t &l, int32_t &r) { l = r = 100000; });
    CHECK(t.stage.report().restarts == 0);
    // The same range again (another client mixed into it), now with another constant.
    t.at = (t.at + kFrames - 512) % kFrames;
    std::vector<int32_t> out = t.feed(512, [](size_t, int32_t &l, int32_t &r) { l = kFs; r = Hp::kS24Min; });
    bool quiet = true;
    for (int32_t v : out) quiet = quiet && std::abs(v) <= dcBound(kFs);
    CHECK(quiet && std::abs(out[0]) <= 1 && std::abs(out[1]) <= 1 && t.stage.report().restarts == 1);
    // Every range out of place, full-scale DC: 200 restarts, and still nothing above
    // the DC floor (a restart from silence would leave a tenth of full scale as the mean).
    int64_t sum = 0;
    int32_t peak = 0;
    for (unsigned i = 0; i < 200; ++i) {
        t.at = (t.at + 96) % kFrames;   // skipped ahead
        out = t.feed(512, [](size_t, int32_t &l, int32_t &r) { l = r = kFs; });
        for (size_t n = 0; n < 512; ++n) {
            sum += out[2 * n];
            if (std::abs(out[2 * n]) > peak) peak = std::abs(out[2 * n]);
        }
    }
    CHECK(t.stage.report().restarts == 201 && peak <= dcBound(kFs) && std::abs(sum) <= 200 * 512 * dcBound(kFs));
    // A range that wraps at the buffer's end is contiguous: the same samples as one long run.
    Rig a, b;
    auto sine = [](size_t n, int32_t &l, int32_t &r) {
        l = int32_t(std::lround(2000000.0 * std::sin(2 * M_PI * 440.0 * double(n) / 48000.0)));
        r = -l;
    };
    const std::vector<int32_t> wrapped = a.feed(3 * kFrames + 100, sine, 500);
    const std::vector<int32_t> whole = b.feed(3 * kFrames + 100, sine, 4096);
    CHECK(wrapped == whole && a.stage.report().restarts == 0 && b.stage.report().restarts == 0);
}

// Audio A7a: a stage nobody raised is at -30 dB, and at every level nothing in
// the buffer is above full scale x the gain, whatever goes in.
TEST(the_sample_path_starts_at_minus_30_db_and_bounds_every_sample) {
    OutputStage fresh{kFrames};
    CHECK(fresh.sampleLevel() == 0 && Level::sampleCentiDb(0) == -3000 && Level::samplePeak(0) == 265271);
    for (unsigned level : {0u, 1u, 4u, 20u, 39u, 40u}) {
        Rig t(level);
        // Full-scale 100 Hz square: every edge leaves the filter at twice full scale, saturated.
        const std::vector<int32_t> out = t.feed(48000, [](size_t n, int32_t &l, int32_t &r) {
            l = (n / 240) % 2 ? kFs : Hp::kS24Min;
            r = -l - 1;
        });
        int32_t peak = 0;
        for (int32_t v : out) peak = std::abs(v) > peak ? std::abs(v) : peak;
        if (level < Level::kSampleTop) CHECK(peak <= Level::samplePeak(level) && peak >= Level::samplePeak(level) - 1);
        else CHECK(peak == 0x800000);   // the negative rail
        CHECK(t.stage.report().saturated > 100 && t.stage.report().sampleLevel == level && t.lowBytesZero);
    }
}

// The same bound while the filter's state is past full scale: the saturation is
// on the value that leaves the section, before the sample-path gain.
TEST(no_stored_sample_is_above_the_level_peak_while_the_filter_state_is_past_full_scale) {
    const std::vector<int32_t> x = maximiser(4096);
    for (unsigned level : {0u, 20u, 40u}) {
        Rig t(level);
        std::vector<int32_t> out = t.feed32(48000, [](size_t n, int32_t &l, int32_t &r) {
            l = square(640, n, INT32_MAX);
            r = rectangle(326.8, 0.91, n);
        });
        const std::vector<int32_t> more = t.feed32(x.size(), [&](size_t n, int32_t &l, int32_t &r) {
            l = x[n];
            r = -1 - x[n];
        });
        out.insert(out.end(), more.begin(), more.end());
        int32_t peak = 0;
        for (int32_t v : out) peak = std::abs(v) > peak ? std::abs(v) : peak;
        CHECK(peak <= Level::samplePeak(level) && peak >= Level::samplePeak(level) - 1);
        CHECK(t.stage.report().saturated > 1000 && t.stage.report().sampleLevel == level && t.lowBytesZero);
    }
}

TEST(each_level_is_0_75_db_and_none_is_above_unity) {
    for (unsigned level = 0; level <= Level::kSampleTop; ++level) {
        const double db = gainDb(1000, level), want = -30.0 + 0.75 * level;
        if (std::fabs(db - want) > 0.01) std::printf("  level %u: %.3f dB, expected %.2f\n", level, db, want);
        CHECK(std::fabs(db - want) <= 0.01);
        CHECK(Level::kSampleGain[level] <= 1 << 30 && (!level || Level::kSampleGain[level] > Level::kSampleGain[level - 1]));
    }
    // A level above the sample path's range is its top, 0 dB, never more.
    Rig over(Level::kMax + 7);
    CHECK(over.stage.sampleLevel() == Level::kSampleTop);
    // The FU21 ceiling rises only after the sample path is at 0 dB, a step a level.
    for (unsigned level = 0; level <= Level::kMax; ++level) {
        CHECK(Level::fu21Ceiling(level) == (level <= 40 ? 0x2fu : 0x2fu + level - 40));
        CHECK(Level::sampleCentiDb(level) + 75 * int(Level::fu21Ceiling(level) - 0x2f) == -3000 + 75 * int(level));
    }
}

TEST(a_level_change_applies_to_the_next_range) {
    Rig t(40);
    auto dcStep = [](size_t, int32_t &l, int32_t &r) { l = r = 0; };
    t.feed(64, dcStep);
    // A 1 kHz sine, the level dropped to 0 between two ranges: the next range is 30 dB down.
    auto sine = [](size_t n, int32_t &l, int32_t &r) { l = r = int32_t(std::lround(4194304.0 * std::sin(2 * M_PI * double(n) / 48.0))); };
    std::vector<int32_t> out = t.feed(4800, sine, 48);
    int32_t loud = 0, quiet = 0;
    for (size_t n = 2400; n < 4800; ++n) loud = std::abs(out[2 * n]) > loud ? std::abs(out[2 * n]) : loud;
    t.stage.setSampleLevel(0);
    out = t.feed(4800, [&](size_t n, int32_t &l, int32_t &r) { sine(n + 4800, l, r); }, 48);
    for (size_t n = 0; n < 4800; ++n) quiet = std::abs(out[2 * n]) > quiet ? std::abs(out[2 * n]) : quiet;
    CHECK(loud > 4190000 && loud < 4200000 && quiet <= loud / 31 && quiet >= loud / 33 && t.stage.report().restarts == 0);
}

TEST(budget_two_biquads_per_frame_and_only_the_range_is_written) {
    OutputStage stage{kFrames};
    std::vector<uint8_t> buffer(kFrames * 8, 0xa5);
    std::vector<int32_t> in(100 * 2, 1000 * 256);
    stage.write(in.data(), buffer.data() + 10 * 8, 10, 100);
    bool before = true, after = true;
    for (size_t i = 0; i < 10 * 8; ++i) before = before && buffer[i] == 0xa5;
    for (size_t i = 110 * 8; i < buffer.size(); ++i) after = after && buffer[i] == 0xa5;
    CHECK(before && after);
    const OutputStageReport &r = stage.report();
    CHECK(r.frames == 100 && r.samples == 200 && r.starts == 1);
    stage.write(in.data(), buffer.data() + 110 * 8, 110, 0);   // an empty range changes nothing
    CHECK(r.frames == 100 && r.samples == 200 && r.restarts == 0);
}

int main() { return Check::run(); }
