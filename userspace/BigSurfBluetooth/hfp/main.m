// SPDX-License-Identifier: GPL-2.0-or-later
// Foreground client for the HFP input published by macOS. List resolves the
// device UID without opening audio. Open-muted binds that UID and measures
// native sample delivery without recording, playback or global route changes.
#import "HFPInput.h"
#include <signal.h>
#include <stdio.h>
#include <string.h>

// Defer ordinary terminal or supervisor termination until the HAL controls are
// restored. The signal handler cannot call AVFoundation or CoreAudio.
static volatile sig_atomic_t stopSignal;
static void deferExit(int signo) { stopSignal = signo; }

static int openMuted(AVCaptureDevice *device) {
    if (!HFPMicrophoneAccess(AVCaptureDevice.class, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC))) {
        fputs("Microphone authorization is required.\n", stderr);
        return 1;
    }
    HFPMeasurement measurement;
    if (signal(SIGINT, deferExit) == SIG_ERR || signal(SIGHUP, deferExit) == SIG_ERR ||
        signal(SIGTERM, deferExit) == SIG_ERR) return 1;
    BOOL measured = !stopSignal && HFPOpenMuted(device, &measurement);
    if (stopSignal) return 128 + stopSignal;
    if (!measured) {
        fputs("Could not verify muted headset input and one second of silent PCM.\n", stderr);
        return 1;
    }
    printf("input_mute=%u input_gain=%g frames=%llu audio_seconds=%.3f\n",
           (unsigned)measurement.runningLevels.mute, measurement.runningLevels.gain,
           (unsigned long long)measurement.frames, measurement.seconds);
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL list = argc == 2 && !strcmp(argv[1], "list");
        if (!list && (argc != 3 || strcmp(argv[1], "open-muted"))) {
            fputs("Usage: bigsurf-hfp-input list | open-muted DEVICE_UID\n", stderr);
            return 2;
        }
        NSString *uid = list ? nil : [NSString stringWithUTF8String:argv[2]];
        AVCaptureDeviceDiscoverySession *discovery = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeMicrophone, AVCaptureDeviceTypeExternal]
            mediaType:AVMediaTypeAudio position:AVCaptureDevicePositionUnspecified];
        BOOL found = NO;
        for (AVCaptureDevice *device in discovery.devices) {
            if (!HFPIsInput(device)) continue;
            found = YES;
            if (list) printf("%s\t%s\n", device.uniqueID.UTF8String, device.localizedName.UTF8String);
            else if ([device.uniqueID isEqualToString:uid]) return openMuted(device);
        }
        if (list && found) return 0;
        fputs(list ? "No connected Bluetooth microphone is published.\n" :
                     "The requested Bluetooth microphone is unavailable.\n", stderr);
        return 1;
    }
}
