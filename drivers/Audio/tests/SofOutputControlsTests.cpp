// SPDX-License-Identifier: BSD-3-Clause
#include "../SofOutputControls.hpp"
#include <cassert>

using namespace BigSurfAudio::Sof;

static_assert(validCeilingRequest(ceilingRaiseRequest(0, 4)));
static_assert(validCeilingRequest(ceilingRaiseRequest(4, 8)));
static_assert(validCeilingRequest(ceilingRaiseRequest(72, 74)));
static_assert(validCeilingRequest(ceilingRaiseRequest(76, 80)));
static_assert(!validCeilingRequest(ceilingRaiseRequest(77, 81)));
static_assert(!validCeilingRequest(ceilingRaiseRequest(4, 9)));
static_assert(!validCeilingRequest(ceilingRaiseRequest(4, 4)));
static_assert(!validCeilingRequest(ceilingRaiseRequest(4, 3)));
static_assert(!validCeilingRequest(0x100000004ULL));
static_assert(ceilingRaiseMatch(4, ceilingRaiseRequest(4, 8)) == CeilingRaiseMatch::Apply);
static_assert(ceilingRaiseMatch(8, ceilingRaiseRequest(4, 8)) == CeilingRaiseMatch::AlreadyApplied);
static_assert(ceilingRaiseMatch(0, ceilingRaiseRequest(4, 8)) == CeilingRaiseMatch::Stale);
static_assert(ceilingRaiseMatch(12, ceilingRaiseRequest(4, 8)) == CeilingRaiseMatch::Stale);

int main() {
    OutputControls controls;
    bool hardwareMuted = true;
    unsigned hardwareVolume = controls.volume();
    unsigned writes = 0;
    bool reject = false;
    const auto level = [&](unsigned value) {
        ++writes;
        if (reject) return false;
        hardwareVolume = value;
        return true;
    };
    const auto mute = [&](bool value, unsigned level) {
        ++writes;
        if (reject) return false;
        hardwareMuted = value;
        if (!value) hardwareVolume = level;
        return true;
    };

    assert(controls.requestedMute());
    assert(controls.level() == 80 && controls.ceiling() == 87 && controls.volume() == 87);
    assert(controls.setMute(false, false, false, mute));
    assert(controls.setVolume(33, false, false, level));
    assert(!controls.setVolume(controls.ceiling() + 1, false, false, level));
    assert(!controls.requestedMute() && controls.volume() == 33);
    assert(!writes && hardwareMuted);
    controls.setCalibrationLevel(kLegacyProductionTarget);
    assert(controls.level() == 4 && controls.ceiling() == 47 && controls.volume() == 33);
    controls.setCalibrationLevel(0);
    assert(controls.level() == 0 && controls.volume() == 33);

    // The stream start uses the current logical state. Repeated HAL
    // preference updates do not reprogram the running hardware.
    hardwareMuted = controls.requestedMute();
    hardwareVolume = controls.volume();
    assert(controls.setMute(false, false, true, mute) && !writes);
    assert(!hardwareMuted && hardwareVolume == 33);
    assert(controls.setVolume(10, false, true, level) && hardwareVolume == 10);
    reject = true;
    assert(!controls.setVolume(15, false, true, level) && controls.volume() == 10);
    assert(!controls.setMute(true, false, true, mute) && !controls.requestedMute());
    reject = false;
    assert(controls.setMute(true, false, true, mute) && hardwareMuted);
    assert(controls.setVolume(20, false, true, level) && hardwareVolume == 10);
    assert(controls.setMute(false, false, true, mute) && !hardwareMuted && hardwareVolume == 20);

    // Logical controls still work when playback is quarantined.
    hardwareMuted = true;
    const unsigned priorWrites = writes;
    assert(!controls.requestedMute());
    assert(controls.setMute(true, true, true, mute) && controls.setMute(false, true, true, mute));
    assert(controls.setVolume(24, true, true, level));
    assert(!controls.requestedMute() && controls.volume() == 24 && hardwareMuted && writes == priorWrites);

    // output IOAudioLevelControl republication when the ceiling changes.
    VolumeControlSync sync;
    sync.reset(87, 0);
    assert(sync.plan(87, 0, 87, true) == VolumeSyncAction::None);
    assert(sync.plan(87, 0, 90, true) == VolumeSyncAction::ValueOnly);

    // Fault reset: stopAudioEngine stops the running engine first, so the control
    // is replaced immediately at ceiling 47 (-30 dB DSP offset).
    constexpr int32_t kResetDbOffset = -30 * 65536;
    assert(sync.plan(47, kResetDbOffset, 87, true) == VolumeSyncAction::ReplaceControl);
    sync.committed(47, kResetDbOffset);
    assert(sync.plan(47, kResetDbOffset, 47, true) == VolumeSyncAction::None);

    // Idle raise: engine is stopped, so the control is replaced immediately.
    assert(sync.plan(51, 0, 47, true) == VolumeSyncAction::ReplaceControl);
    sync.committed(51, 0);
    assert(sync.plan(51, 0, 47, true) == VolumeSyncAction::None);

    // Live non-fault lower: deferred while streaming, then replaced once stopped.
    assert(sync.plan(47, kResetDbOffset, 51, false) == VolumeSyncAction::DeferReplace);
    assert(sync.pendingReplace);
    assert(sync.plan(47, kResetDbOffset, 47, false) == VolumeSyncAction::DeferReplace);
    assert(sync.plan(47, kResetDbOffset, 47, true) == VolumeSyncAction::ReplaceControl);
    sync.committed(47, kResetDbOffset);
    assert(!sync.pendingReplace && sync.plan(47, kResetDbOffset, 47, true) == VolumeSyncAction::None);
}
