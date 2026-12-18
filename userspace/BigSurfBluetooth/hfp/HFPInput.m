// SPDX-License-Identifier: GPL-2.0-or-later
// Measure a selected macOS HFP input. The Bluetooth audio HAL negotiates SCO
// when the capture graph starts. No sample leaves the delegate queue.
#import "HFPInput.h"
#import <CoreMedia/CoreMedia.h>

BOOL HFPMicrophoneAccess(Class devices, dispatch_time_t deadline) {
    AVAuthorizationStatus status = [devices authorizationStatusForMediaType:AVMediaTypeAudio];
    if (status != AVAuthorizationStatusNotDetermined) return status == AVAuthorizationStatusAuthorized;
    dispatch_semaphore_t answer = dispatch_semaphore_create(0);
    __block BOOL granted = NO;
    [devices requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(BOOL allowed) {
        granted = allowed;
        dispatch_semaphore_signal(answer);
    }];
    if (dispatch_semaphore_wait(answer, deadline)) {
        fputs("Microphone authorization timed out.\n", stderr);
        return NO;
    }
    return granted;
}

BOOL HFPIsInput(AVCaptureDevice *device) {
    return device.connected && device.transportType == kAudioDeviceTransportTypeBluetooth &&
           [device hasMediaType:AVMediaTypeAudio];
}

@interface HFPFrameCounter : NSObject <AVCaptureAudioDataOutputSampleBufferDelegate> {
@public
    dispatch_semaphore_t received;
    uint64_t frames;
    double seconds;
    BOOL invalid;
}
@end

// Muted signed integer PCM is all zero bits. Verify the delivered bytes across
// block boundaries so a mixer or route change cannot yield a passing probe.
static BOOL silentPCM(CMSampleBufferRef buffer, CMItemCount count, const AudioStreamBasicDescription *format) {
    if (format->mFormatID != kAudioFormatLinearPCM || !(format->mFormatFlags & kAudioFormatFlagIsSignedInteger) ||
        format->mBitsPerChannel != 16 || !format->mChannelsPerFrame ||
        format->mBytesPerFrame != 2ull * format->mChannelsPerFrame) return NO;
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(buffer);
    size_t length = data ? CMBlockBufferGetDataLength(data) : 0;
    if (!length || length % format->mBytesPerFrame || length / format->mBytesPerFrame != (uint64_t)count) return NO;
    for (size_t offset = 0; offset < length;) {
        char *bytes;
        size_t span;
        if (CMBlockBufferGetDataPointer(data, offset, &span, NULL, &bytes) != noErr || !span) return NO;
        for (size_t i = 0; i < span; ++i) if (bytes[i]) return NO;
        offset += span;
    }
    return YES;
}

@implementation HFPFrameCounter
// AVFoundation owns the buffer. Only the serial delegate queue updates the
// totals, which the caller reads after stopping and draining the queue.
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)buffer
       fromConnection:(AVCaptureConnection *)connection {
    (void)output;
    (void)connection;
    if (!CMSampleBufferDataIsReady(buffer) || invalid) return;
    CMItemCount count = CMSampleBufferGetNumSamples(buffer);
    if (!count) return;
    const AudioStreamBasicDescription *format =
        CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(buffer));
    if (!format || !(format->mSampleRate > 0) || !silentPCM(buffer, count, format)) {
        invalid = YES;
        dispatch_semaphore_signal(received);
        return;
    }
    double previous = seconds;
    frames += (uint64_t)count;
    seconds += (double)count / format->mSampleRate;
    if (previous < 1.0 && seconds >= 1.0) dispatch_semaphore_signal(received);
}
@end

BOOL HFPMeasureSession(AVCaptureSession *session, AVCaptureAudioDataOutput *output,
                       BOOL (^readMuted)(HFPLevels *), HFPMeasurement *measurement) {
    HFPFrameCounter *counter = [HFPFrameCounter new];
    counter->received = dispatch_semaphore_create(0);
    dispatch_queue_t queue = dispatch_queue_create("org.bigsurf.hfp.frames", DISPATCH_QUEUE_SERIAL);
    [output setSampleBufferDelegate:counter queue:queue];
    HFPLevels levels;
    BOOL ok = readMuted(&levels);
    if (ok) {
        [session startRunning];
        ok = session.running && readMuted(&levels) &&
             dispatch_semaphore_wait(counter->received, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) == 0 &&
             readMuted(&levels) && session.running;
        [session stopRunning];
    }
    [output setSampleBufferDelegate:nil queue:NULL];
    dispatch_sync(queue, ^{});
    if (!ok || counter->invalid || counter->seconds < 1.0) return NO;
    *measurement = (HFPMeasurement){levels, counter->frames, counter->seconds};
    return YES;
}

BOOL HFPOpenMuted(AVCaptureDevice *device, HFPMeasurement *measurement) {
    return HFPWithMutedInput(device.uniqueID, ^BOOL(BOOL (^readMuted)(HFPLevels *)) {
        NSError *error = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
        if (!input) {
            fprintf(stderr, "Cannot open headset input: %s\n", error.localizedDescription.UTF8String ?: "device unavailable");
            return NO;
        }
        AVCaptureSession *session = [AVCaptureSession new];
        AVCaptureAudioDataOutput *output = [AVCaptureAudioDataOutput new];
        if (![session canAddInput:input]) return NO;
        [session addInput:input];
        if (![session canAddOutput:output]) return NO;
        [session addOutput:output];
        output.audioSettings = @{AVFormatIDKey: @(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey: @16,
                                 AVLinearPCMIsFloatKey: @NO, AVLinearPCMIsNonInterleaved: @NO};
        return HFPMeasureSession(session, output, readMuted, measurement);
    });
}
