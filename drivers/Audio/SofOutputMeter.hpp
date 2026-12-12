// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace BigSurfAudio { namespace Sof {

struct OutputMeterBlock {
    uint32_t nonzero = 0;
    uint32_t peak[2] = {};

    void sample(int32_t left, int32_t right) {
        const uint32_t leftPeak = left < 0 ? 0u - uint32_t(left) : uint32_t(left);
        const uint32_t rightPeak = right < 0 ? 0u - uint32_t(right) : uint32_t(right);
        nonzero += (leftPeak | rightPeak) != 0;
        if (leftPeak > peak[0]) peak[0] = leftPeak;
        if (rightPeak > peak[1]) peak[1] = rightPeak;
    }
};

struct OutputMeterReading {
    uint64_t frames = 0, nonzero = 0, activeNonzero = 0;
    uint32_t peak[2] = {}, activePeak[2] = {};
};

// Aggregate playback copies only. The IOAudio stream I/O lock serializes
// writers. The command gate owns reset and physical activation transitions.
class OutputMeter {
public:
    void reset() {
        setActive(false);
        __atomic_store_n(&frames_, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&nonzero_, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&activeNonzero_, 0, __ATOMIC_RELAXED);
        for (unsigned c = 0; c < 2; ++c) {
            __atomic_store_n(&peak_[c], 0, __ATOMIC_RELAXED);
            __atomic_store_n(&activePeak_[c], 0, __ATOMIC_RELAXED);
        }
        published_ = false;
    }

    void setActive(bool active) {
        const uint32_t state = __atomic_load_n(&state_, __ATOMIC_RELAXED);
        // Each transition changes the sequence as well as the active flag.
        // A buffer write overlapping a mute transition is not counted active.
        if (bool(state & 1u) != active) __atomic_store_n(&state_, state + 1, __ATOMIC_RELEASE);
    }

    uint32_t beginWrite() const { return __atomic_load_n(&state_, __ATOMIC_ACQUIRE); }

    void commit(uint32_t frames, const OutputMeterBlock &block, uint32_t state) {
        __atomic_add_fetch(&frames_, frames, __ATOMIC_RELAXED);
        __atomic_add_fetch(&nonzero_, block.nonzero, __ATOMIC_RELAXED);
        peak(peak_, block);
        if ((state & 1u) && state == beginWrite()) {
            peak(activePeak_, block);
            __atomic_add_fetch(&activeNonzero_, block.nonzero, __ATOMIC_RELEASE);
        }
    }

    OutputMeterReading reading() const {
        OutputMeterReading value;
        value.activeNonzero = __atomic_load_n(&activeNonzero_, __ATOMIC_ACQUIRE);
        value.nonzero = __atomic_load_n(&nonzero_, __ATOMIC_RELAXED);
        value.frames = __atomic_load_n(&frames_, __ATOMIC_RELAXED);
        for (unsigned c = 0; c < 2; ++c) {
            value.peak[c] = __atomic_load_n(&peak_[c], __ATOMIC_RELAXED);
            value.activePeak[c] = __atomic_load_n(&activePeak_[c], __ATOMIC_RELAXED);
        }
        return value;
    }

    bool takeFirstActive() {
        if (published_ || !__atomic_load_n(&activeNonzero_, __ATOMIC_ACQUIRE)) return false;
        published_ = true;
        return true;
    }

private:
    uint32_t state_ = 0;
    uint64_t frames_ = 0, nonzero_ = 0, activeNonzero_ = 0;
    uint32_t peak_[2] = {}, activePeak_[2] = {};
    bool published_ = false;

    static void peak(uint32_t (&values)[2], const OutputMeterBlock &block) {
        for (unsigned c = 0; c < 2; ++c)
            if (block.peak[c] > __atomic_load_n(&values[c], __ATOMIC_RELAXED))
                __atomic_store_n(&values[c], block.peak[c], __ATOMIC_RELAXED);
    }
};

}} // namespace BigSurfAudio::Sof
