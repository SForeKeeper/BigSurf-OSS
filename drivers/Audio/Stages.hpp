// SPDX-License-Identifier: BSD-3-Clause
// The bigsurfaudio=N stage table. A stage is a set of steps. Audio A4
// (bigsurfaudio=4, microphone capture) includes A5's amplifier initialisation:
// the SmartAmp (AF04) table is written first and the SmartMic (AF02) table after
// it, so capture runs on a part whose amplifier function is initialised, as it
// is under Linux, whose one preset covers both. Like A5, an A4 boot leaves PDE23
// in PS3 and FU21 muted and has no speaker step: nothing in it can request PS0,
// unmute or play.
#pragma once
#include "AudioBuild.hpp"
#include <stdint.h>

namespace BigSurfAudio {

enum Step : uint32_t {
    kStepDiscovery = 1u << 0,     // A2: controller reset, capability walk, SoundWire link discovery
    kStepEnumeration = 1u << 1,   // A3: link 0 power-up, enumeration, RT1320 identity (reads only)
    kStepAmplifier = 1u << 2,     // A5: SmartAmp init table, MCU wait, FUNC_STATUS write-back
    kStepCapture = 1u << 3,       // A4: SmartMic init table (after A5's), PDE11, FU113/FU14, DP8/DP10 stream, HDA capture
    kStepSpeaker = 1u << 4,       // A6: the DP1 playback path, armed and muted at start; on the tone command
                                  // (A6b, setProperties): FU21 at the ceiling, PDE23 PS0, the 2 s tone, then off
    kStepDevice = 1u << 5,        // A7: one IOAudioDevice, output (DP1) and input engines, FU21/FU113/FU14
                                  // volume and mute; FU21 up to the kext's ceiling (A7a: -30 dB at start); no tone
    kStepPower = 1u << 6,         // A8: power-down (stop paths, SoundWire bus stop, controller reset) and the
                                  // restore (reset, link power-up, enumeration, amplifier and SmartMic re-init)
    kStepSofBoot = 1u << 7,       // Silent SOF IPC4 cold boot, then power down. No codec or PCM steps.
    kStepSofIpc = 1u << 8,        // Keep SOF running and verify IPC4 while the codec stays untouched.
    kStepSofMic = 1u << 9,        // Bounded PCM4 capture via SOF, with the amp muted throughout.
    kStepSofPlayback = 1u << 10,  // Exercise PCM2 with a zero ring, DSP host gain closed and amp in PS3.
    kStepSofCue = 1u << 11,      // Arm a privileged DSP PCM2 cue with overlapping PCM4 capture.
    kStepSofHal = 1u << 12,      // AuxKC-only normal Core Audio PCM4 input.
    kStepSofHalOutput = 1u << 13, // AuxKC PCM2 output with ordinary controls, initially muted.
};

struct StageEntry {
    uint32_t value;               // bigsurfaudio=value
    const char *name;             // the report's Stage key
    uint32_t steps;
};

constexpr StageEntry kStages[] = {
#if BIGSURF_AUDIO_DIAGNOSTICS
    {1, "A2", kStepDiscovery},
    {2, "A3", kStepDiscovery | kStepEnumeration},
    {3, "A5", kStepDiscovery | kStepEnumeration | kStepAmplifier},
    {4, "A4", kStepDiscovery | kStepEnumeration | kStepAmplifier | kStepCapture},
    {6, "A6", kStepDiscovery | kStepEnumeration | kStepAmplifier | kStepCapture | kStepSpeaker},
    {7, "A7", kStepDiscovery | kStepEnumeration | kStepAmplifier | kStepCapture | kStepSpeaker | kStepDevice},
    {8, "A8", kStepDiscovery | kStepEnumeration | kStepAmplifier | kStepCapture | kStepSpeaker | kStepDevice |
                  kStepPower},
    {9, "SOF-boot", kStepDiscovery | kStepSofBoot},
    {10, "SOF-ipc", kStepDiscovery | kStepSofBoot | kStepSofIpc},
    {11, "SOF-mic", kStepDiscovery | kStepSofBoot | kStepSofIpc | kStepEnumeration | kStepAmplifier |
                     kStepCapture | kStepSofMic},
    {12, "SOF-playback-muted", kStepDiscovery | kStepSofBoot | kStepSofIpc | kStepEnumeration | kStepAmplifier |
                               kStepCapture | kStepSofMic | kStepSofPlayback},
    {13, "SOF-cued-duplex", kStepDiscovery | kStepSofBoot | kStepSofIpc | kStepEnumeration | kStepAmplifier |
                           kStepCapture | kStepSofCue},
    {14, "SOF-CoreAudio-input", kStepDiscovery | kStepSofBoot | kStepSofIpc | kStepEnumeration | kStepAmplifier |
                               kStepCapture | kStepSofCue | kStepDevice | kStepSofHal},
#endif

    {15, "SOF-CoreAudio-duplex", kStepDiscovery | kStepSofBoot | kStepSofIpc | kStepEnumeration | kStepAmplifier |
                                kStepCapture | kStepDevice | kStepSofHal | kStepSofHalOutput
#if BIGSURF_AUDIO_DIAGNOSTICS
                                | kStepSofCue
#endif
    },
};
constexpr unsigned kStageCount = sizeof(kStages) / sizeof(kStages[0]);

// The entry for VALUE, or nullptr: probe declines any other value. The ESP build
// (no IOAudioFamily) also declines the stages with kStepDevice.
inline const StageEntry *stageFor(uint32_t value) {
    for (unsigned i = 0; i < kStageCount; ++i)
        if (kStages[i].value == value) return &kStages[i];
    return nullptr;
}

}  // namespace BigSurfAudio
