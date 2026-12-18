// SPDX-License-Identifier: GPL-2.0-or-later
// Scope the probe's mute and gain to the selected HAL input, across capture
// graph creation and teardown. Channel objects may be replaced at startup.
#import "HFPInput.h"
#include <math.h>
#include <unistd.h>

static OSStatus readControl(AudioDeviceID device, AudioObjectPropertySelector selector, void *value) {
    AudioObjectPropertyAddress address = {selector, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
    UInt32 size = sizeof(UInt32);
    return AudioObjectGetPropertyData(device, &address, 0, NULL, &size, value);
}

static BOOL readLevels(AudioDeviceID device, HFPLevels *levels) {
    return readControl(device, kAudioDevicePropertyMute, &levels->mute) == noErr &&
           readControl(device, kAudioDevicePropertyVolumeScalar, &levels->gain) == noErr;
}

// AudioHardware.h specifies that property changes can complete asynchronously.
// Allow half a second for the device to acknowledge each requested setting.
static BOOL writeControl(AudioDeviceID device, AudioObjectPropertySelector selector,
                         const void *value, BOOL *submitted) {
    AudioObjectPropertyAddress address = {selector, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain};
    if (AudioObjectSetPropertyData(device, &address, 0, NULL, sizeof(UInt32), value) != noErr) return NO;
    *submitted = YES;
    for (unsigned attempt = 0; attempt < 51; ++attempt) {
        UInt32 current;
        if (readControl(device, selector, &current) != noErr) return NO;
        if (!memcmp(&current, value, sizeof(current))) return YES;
        if (attempt < 50) usleep(10000);
    }
    return NO;
}

BOOL HFPWithMutedInput(NSString *uid, BOOL (^capture)(BOOL (^readMuted)(HFPLevels *))) {
    CFStringRef deviceUID = (__bridge CFStringRef)uid;
    AudioObjectPropertyAddress lookup = {kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    HFPLevels original;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &lookup, sizeof(deviceUID), &deviceUID,
                                   &size, &device) != noErr || device == kAudioObjectUnknown ||
        !readLevels(device, &original) || !isfinite(original.gain) || original.gain < 0 || original.gain > 1) {
        fputs("Cannot read the selected microphone's input mute and gain.\n", stderr);
        return NO;
    }
    BOOL (^readMuted)(HFPLevels *) = ^BOOL(HFPLevels *levels) {
        return readLevels(device, levels) && levels->mute != 0 && levels->gain == 0;
    };
    const UInt32 mute = 1;
    const Float32 zero = 0;
    BOOL changedMute = NO, changedGain = NO;
    HFPLevels before;
    BOOL ok = (original.mute || writeControl(device, kAudioDevicePropertyMute, &mute, &changedMute)) &&
              (original.gain == 0 || writeControl(device, kAudioDevicePropertyVolumeScalar, &zero, &changedGain)) &&
              readMuted(&before) && capture(readMuted);

    // Restore gain while muted, including when HAL accepted a write whose
    // acknowledgement timed out. Both cleanup writes get their own readback.
    BOOL submitted;
    if (changedGain && !writeControl(device, kAudioDevicePropertyVolumeScalar, &original.gain, &submitted)) {
        fputs("Could not restore the microphone's input gain.\n", stderr);
        ok = NO;
    }
    if (changedMute && !writeControl(device, kAudioDevicePropertyMute, &original.mute, &submitted)) {
        fputs("Could not restore the microphone's input mute.\n", stderr);
        ok = NO;
    }
    return ok;
}
