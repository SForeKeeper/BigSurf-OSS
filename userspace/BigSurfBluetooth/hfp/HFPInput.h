// SPDX-License-Identifier: GPL-2.0-or-later
// Foreground HFP discovery, input controls and native PCM delivery.
#import <AVFoundation/AVFoundation.h>
#import <CoreAudio/CoreAudio.h>

typedef struct {
    UInt32 mute;
    Float32 gain;
} HFPLevels;

typedef struct {
    HFPLevels runningLevels;
    uint64_t frames;
    double seconds;
} HFPMeasurement;

// Return permission by the given deadline. A later TCC reply belongs to its own request.
BOOL HFPMicrophoneAccess(Class devices, dispatch_time_t deadline);

// Discovery includes built-in and LE microphones. Only classic Bluetooth uses SCO.
BOOL HFPIsInput(AVCaptureDevice *device);

// Run capture under device-wide input mute and zero gain. The capture block
// checks the selected device again across AVFoundation's start/stop boundary.
BOOL HFPWithMutedInput(NSString *uid, BOOL (^capture)(BOOL (^readMuted)(HFPLevels *)));

// The caller supplies a configured, stopped session with one signed 16-bit PCM
// output. This function owns the delegate until the session stops and drains.
BOOL HFPMeasureSession(AVCaptureSession *session, AVCaptureAudioDataOutput *output,
                       BOOL (^readMuted)(HFPLevels *), HFPMeasurement *measurement);

// The caller has microphone permission and selected this device by UID.
BOOL HFPOpenMuted(AVCaptureDevice *device, HFPMeasurement *measurement);
