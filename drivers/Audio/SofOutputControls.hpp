// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "OutputStage.hpp"

namespace BigSurfAudio { namespace Sof {

constexpr unsigned kLegacyProductionTarget = 4;

constexpr bool validCeilingRaise(unsigned from, unsigned target) {
    return target <= Level::kZeroDb && target > from && target - from <= Level::kMaxRaise;
}

// One OSNumber transports the two small levels through the existing tool.
constexpr unsigned ceilingRaiseRequest(unsigned from, unsigned target) { return (from << 8) | target; }
constexpr unsigned ceilingRaiseFrom(unsigned request) { return request >> 8; }
constexpr unsigned ceilingRaiseTarget(unsigned request) { return request & 0xff; }
constexpr bool validCeilingRequest(uint64_t request) {
    return request <= 0xffff && validCeilingRaise(ceilingRaiseFrom(unsigned(request)),
                                                ceilingRaiseTarget(unsigned(request)));
}

enum class CeilingRaiseMatch { Apply, AlreadyApplied, Stale };
constexpr CeilingRaiseMatch ceilingRaiseMatch(unsigned current, unsigned request) {
    return current == ceilingRaiseTarget(request) ? CeilingRaiseMatch::AlreadyApplied :
           current == ceilingRaiseFrom(request) ? CeilingRaiseMatch::Apply : CeilingRaiseMatch::Stale;
}

// HAL preferences, separate from the physical output interlock. Calls are
// serialized on the driver's gate.
//
// The level (Level, OutputStage.hpp) starts at Level::kZeroDb, and the volume at
// its top step: FU21 at 0x0000 on both channels and no attenuation after the DRC.
// That is where Linux leaves this path: rt1320_mbq_defaults holds FU21's volume
// at 0x0000 (rt1320-sdw.c:832-833), UCM writes no FU21 volume, and the topology
// has no gain after its DRC. The constructor takes no level, so no build flag,
// stage or caller can start the controls lower: a start 60 dB under Linux
// (level 0) leaves the volume slider's top at -60 dB, which is heard as a
// speaker that barely plays. Only setCalibrationLevel lowers the level: the
// driver's reset after a fault or driver stop, and an administrator's command
// (an idle SoundWire detach keeps the level).
class OutputControls {
public:
    OutputControls() : volume_(Sof::fu21Ceiling(Level::kZeroDb)), level_(Level::kZeroDb) {}
    unsigned volume() const { return volume_; }
    unsigned level() const { return level_; }
    unsigned ceiling() const { return Sof::fu21Ceiling(level_); }
    void setCalibrationLevel(unsigned level) {
        level_ = level;
        if (volume_ > ceiling()) volume_ = ceiling();
    }
    bool requestedMute() const { return requestedMute_; }

    template <typename ApplyLevel>
    bool setVolume(unsigned value, bool interlocked, bool live, ApplyLevel applyLevel) {
        if (value > ceiling() || (live && !interlocked && !requestedMute_ && !applyLevel(value))) return false;
        volume_ = value;
        return true;
    }

    template <typename ApplyMute>
    bool setMute(bool muted, bool interlocked, bool live, ApplyMute applyMute) {
        if (muted == requestedMute_) return true;
        // An idle control changes only the next stream's preference.
        if (live && !interlocked && !applyMute(muted, volume_)) return false;
        requestedMute_ = muted;
        return true;
    }

private:
    unsigned volume_;
    unsigned level_;
    bool requestedMute_ = true;
};

// Republishing the output IOAudioLevelControl when the ceiling changes.
// CoreAudio's HALS_IOA1Control::Activate (25G241) builds its CAVolumeCurve once
// at activation and ignores kIOAudioControlRangeChangeNotification when mapping
// slider scalar values to raw steps; HALS_IOA1Device::_UpdateControls rebuilds
// the curve only when the old IOAudioLevelControl is removed and a new one added
// inside an IOAudioEngine configuration change. IOAudioEngine::removeDefaultAudioControl
// (IOAudioFamily 740.1) refuses removal with kIOReturnBusy while the engine runs,
// so a fault stops the engine first and a non-fault live lower defers replacement
// until performAudioEngineStop completes.
enum class VolumeSyncAction : uint8_t {
    None,
    ValueOnly,
    ReplaceControl,
    DeferReplace,
};

struct VolumeControlSync {
    unsigned maxStep = 0;
    int32_t dbOffset = 0;
    bool pendingReplace = false;

    void reset(unsigned initialMax, int32_t initialDbOffset) {
        maxStep = initialMax;
        dbOffset = initialDbOffset;
        pendingReplace = false;
    }

    bool rangeMatches(unsigned targetMax, int32_t targetDbOffset) const {
        return !pendingReplace && maxStep == targetMax && dbOffset == targetDbOffset;
    }

    VolumeSyncAction plan(unsigned targetMax, int32_t targetDbOffset, unsigned controlValue, bool engineStopped) {
        if (rangeMatches(targetMax, targetDbOffset))
            return controlValue > targetMax ? VolumeSyncAction::ValueOnly : VolumeSyncAction::None;
        if (engineStopped) return VolumeSyncAction::ReplaceControl;
        pendingReplace = true;
        return VolumeSyncAction::DeferReplace;
    }

    void committed(unsigned targetMax, int32_t targetDbOffset) {
        maxStep = targetMax;
        dbOffset = targetDbOffset;
        pendingReplace = false;
    }
};

}} // namespace BigSurfAudio::Sof
