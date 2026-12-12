// SPDX-License-Identifier: BSD-3-Clause
#include "../SofTone.hpp"
#include <cassert>
#include <cmath>
#include <vector>

using namespace BigSurfAudio::Sof;

namespace {
constexpr unsigned RingFrames = 32768;
constexpr double Pi = 3.14159265358979323846;

void writeSample(std::vector<uint8_t> &ring, unsigned frame, unsigned channel, int32_t sample) {
    auto *bytes = ring.data() + (frame % RingFrames) * kCueFrameBytes + channel * 4;
    const uint32_t word = uint32_t(sample) << 8;
    for (unsigned i = 0; i < 4; ++i) bytes[i] = uint8_t(word >> (8 * i));
}

int32_t independentSine(unsigned frame, double hz, int amplitude) {
    return int32_t(std::lround(amplitude * std::sin(2 * Pi * hz * frame / 48000.0 + 0.47)));
}
}

int main() {
    std::vector<uint8_t> ring(RingFrames * kCueFrameBytes);
    // Deliberately cross the circular seam to check coherent indexing.
    constexpr unsigned first = RingFrames - 1000, head = 4000;
    for (unsigned f = 0; f < 5000; ++f) {
        writeSample(ring, first + f, 0, independentSine(f, 980.0, 100000));
        writeSample(ring, first + f, 1, independentSine(f, 1020.0, 200000));
    }
    const auto a = cueBins(ring.data(), RingFrames, head, 2400, 2400);
    const auto b = cueBins(ring.data(), RingFrames, head, 2400, 0);
    for (const auto &window : {a, b}) {
        assert(window.frames == 2400 && window.head == head);
        assert(window.amplitude[0][0] > 99700 && window.amplitude[0][0] <= 100000);
        assert(window.amplitude[1][2] > 199400 && window.amplitude[1][2] <= 200000);
        assert(window.amplitude[0][1] < 8 && window.amplitude[0][2] < 8);
        assert(window.amplitude[1][0] < 8 && window.amplitude[1][1] < 8);
    }
    assert(a.olderFrames == 2400 && b.olderFrames == 0);
    assert(!cueBins(ring.data(), RingFrames, head, 500, 0).frames);
    assert(!cueBins(ring.data(), RingFrames, RingFrames, 4800, 0).frames);
    assert(!cueBins(ring.data(), RingFrames, head, 4800, RingFrames - 4800).frames);

    for (unsigned f = 0; f < 5000; ++f) {
        writeSample(ring, first + f, 0, independentSine(f, 999.0, 100000));
        writeSample(ring, first + f, 1, independentSine(f, 1001.0, 100000));
    }
    const auto offset = cueBins(ring.data(), RingFrames, head, 4800, 0);
    for (unsigned c = 0; c < 2; ++c) {
        assert(offset.amplitude[c][1] > 98000 && offset.amplitude[c][1] < 98700);
        assert(offset.amplitude[c][0] < 5500 && offset.amplitude[c][2] < 5500);
    }

    uint32_t random = 0x82e6fab1;
    for (unsigned frame = 0; frame < RingFrames; ++frame) {
        for (unsigned c = 0; c < 2; ++c) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            const int32_t noise = int32_t(random % 28001) - 14000;
            const int32_t line = c ? independentSine(frame, 1000.0, 1600) : 0;
            writeSample(ring, frame, c, noise + line);
        }
    }
    for (unsigned end : {5100, 10100, 15100, 20100}) {
        const auto diagnostic = cueBins(ring.data(), RingFrames, end, 4800, 0);
        const auto existing = cueSpectrum(ring.data(), RingFrames, end);
        assert(diagnostic.frames == 4800);
        for (unsigned c = 0; c < 2; ++c) {
            assert(diagnostic.rms[c] > 7800 && diagnostic.rms[c] < 8500);
            assert(diagnostic.amplitude[c][1] == existing.amplitude[c]);
        }
        assert(diagnostic.amplitude[1][1] > 1050);
        assert(diagnostic.amplitude[1][0] < 700 && diagnostic.amplitude[1][2] < 700);
        assert(!cueDetected({}, existing)); // Diagnostics do not waive any acceptance gate.
    }
}
