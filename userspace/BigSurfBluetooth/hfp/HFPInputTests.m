// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the device-control transaction and production capture delegate.
// HAL can lose a headset, refuse a gain write or renegotiate during startup.
#import "HFPInput.h"
#import <CoreMedia/CoreMedia.h>

static unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    fprintf(stderr, "failed at line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

static HFPLevels hardware;
static BOOL rejectGain, disconnected;
static unsigned writes;
static AVAuthorizationStatus authorization;
static void (^reply)(BOOL);
static const AudioDeviceID headset = 17;

OSStatus HFPTestGetPropertyData(AudioObjectID object, const AudioObjectPropertyAddress *address,
                                UInt32 qualifierSize, const void *qualifier, UInt32 *size, void *out) {
    CHECK(*size == 4);
    if (address->mSelector == kAudioHardwarePropertyTranslateUIDToDevice) {
        CHECK(object == kAudioObjectSystemObject && qualifierSize == sizeof(CFStringRef));
        CHECK(CFEqual(*(CFStringRef const *)qualifier, CFSTR("headset")));
        *(AudioDeviceID *)out = disconnected ? kAudioObjectUnknown : headset;
        return noErr;
    }
    CHECK(object == headset && address->mScope == kAudioObjectPropertyScopeInput &&
          address->mElement == kAudioObjectPropertyElementMain);
    if (address->mSelector == kAudioDevicePropertyMute) memcpy(out, &hardware.mute, 4);
    else {
        CHECK(address->mSelector == kAudioDevicePropertyVolumeScalar);
        memcpy(out, &hardware.gain, 4);
    }
    return noErr;
}

OSStatus HFPTestSetPropertyData(AudioObjectID object, const AudioObjectPropertyAddress *address,
                                UInt32 qualifierSize, const void *qualifier, UInt32 size, const void *value) {
    CHECK(object == headset && address->mScope == kAudioObjectPropertyScopeInput &&
          address->mElement == kAudioObjectPropertyElementMain && size == 4);
    CHECK(!qualifier && !qualifierSize);
    ++writes;
    if (address->mSelector == kAudioDevicePropertyMute) memcpy(&hardware.mute, value, size);
    else {
        CHECK(hardware.mute && address->mSelector == kAudioDevicePropertyVolumeScalar);
        if (rejectGain) return kAudioHardwareIllegalOperationError;
        memcpy(&hardware.gain, value, size);
    }
    return noErr;
}

@interface Device : NSObject
@property(nonatomic, getter=isConnected) BOOL connected;
@property(nonatomic) int32_t transportType;
@property(nonatomic) BOOL audio;
@end
@implementation Device
+ (AVAuthorizationStatus)authorizationStatusForMediaType:(AVMediaType)type {
    CHECK([type isEqual:AVMediaTypeAudio]);
    return authorization;
}
+ (void)requestAccessForMediaType:(AVMediaType)type completionHandler:(void (^)(BOOL))handler {
    CHECK([type isEqual:AVMediaTypeAudio]);
    reply = [handler copy];
}
- (NSString *)uniqueID { return @"headset"; }
- (BOOL)hasMediaType:(AVMediaType)type { return self.audio && [type isEqual:AVMediaTypeAudio]; }
@end

static CMSampleBufferRef pcm(BOOL audible) {
    AudioStreamBasicDescription asbd = {.mSampleRate=8000, .mFormatID=kAudioFormatLinearPCM,
        .mFormatFlags=kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, .mBytesPerPacket=2,
        .mFramesPerPacket=1, .mBytesPerFrame=2, .mChannelsPerFrame=1, .mBitsPerChannel=16};
    CMAudioFormatDescriptionRef format;
    CHECK(CMAudioFormatDescriptionCreate(NULL, &asbd, 0, NULL, 0, NULL, NULL, &format) == noErr);
    CMBlockBufferRef block;
    CHECK(CMBlockBufferCreateWithMemoryBlock(NULL, NULL, 8000, NULL, NULL, 0, 8000, 0, &block) == noErr);
    CHECK(CMBlockBufferFillDataBytes(0, block, 0, 8000) == noErr);
    if (audible) CHECK(CMBlockBufferFillDataBytes(1, block, 7999, 1) == noErr);
    CMSampleBufferRef sample;
    CHECK(CMAudioSampleBufferCreateReadyWithPacketDescriptions(NULL, block, format, 4000,
          kCMTimeZero, NULL, &sample) == noErr);
    CFRelease(block);
    CFRelease(format);
    return sample;
}

@interface Session : AVCaptureSession
@property(nonatomic, strong) AVCaptureAudioDataOutput *testOutput;
@property(nonatomic) BOOL resetGain, audible, active, stopped;
@end
@implementation Session
- (BOOL)isRunning { return _active; }
- (void)startRunning {
    CHECK(hardware.mute == 1 && hardware.gain == 0);
    _active = YES;
    if (_resetGain) hardware.gain = 1;
    CMSampleBufferRef buffer = pcm(_audible);
    id<AVCaptureAudioDataOutputSampleBufferDelegate> delegate = _testOutput.sampleBufferDelegate;
    dispatch_sync(_testOutput.sampleBufferCallbackQueue, ^{
        for (int i = 0; i < 2; ++i)
            [delegate captureOutput:self.testOutput didOutputSampleBuffer:buffer fromConnection:(id)self];
    });
    CFRelease(buffer);
}
- (void)stopRunning { _active = NO; _stopped = YES; }
@end

static void measure(BOOL resetGain, BOOL audible, BOOL expectSuccess) {
    AVCaptureAudioDataOutput *output = [AVCaptureAudioDataOutput new];
    Session *session = [Session new];
    session.testOutput = output;
    session.resetGain = resetGain;
    session.audible = audible;
    HFPLevels original = hardware;
    __block HFPMeasurement measurement = {};
    BOOL ok = HFPWithMutedInput(@"headset", ^BOOL(BOOL (^readMuted)(HFPLevels *)) {
        return HFPMeasureSession(session, output, readMuted, &measurement);
    });
    CHECK(ok == expectSuccess);
    CHECK(session.stopped && !session.running && !output.sampleBufferDelegate);
    CHECK(hardware.mute == original.mute && hardware.gain == original.gain);
    if (ok) {
        CHECK(measurement.runningLevels.mute == 1 && measurement.runningLevels.gain == 0);
        CHECK(measurement.frames == 8000 && measurement.seconds == 1);
    }
}

int main(void) {
    @autoreleasepool {
        authorization = AVAuthorizationStatusAuthorized;
        CHECK(HFPMicrophoneAccess(Device.class, DISPATCH_TIME_NOW));
        authorization = AVAuthorizationStatusDenied;
        CHECK(!HFPMicrophoneAccess(Device.class, DISPATCH_TIME_NOW));
        CHECK(!reply);
        authorization = AVAuthorizationStatusNotDetermined;
        CHECK(!HFPMicrophoneAccess(Device.class, DISPATCH_TIME_NOW));
        CHECK(reply);
        reply(YES);
        reply = nil;

        Device *device = [Device new];
        device.connected = YES;
        device.audio = YES;
        device.transportType = kAudioDeviceTransportTypeBuiltIn;
        CHECK(!HFPIsInput((id)device));
        device.transportType = kAudioDeviceTransportTypeBluetoothLE;
        CHECK(!HFPIsInput((id)device));
        device.transportType = kAudioDeviceTransportTypeBluetooth;
        CHECK(HFPIsInput((id)device));
        device.audio = NO;
        CHECK(!HFPIsInput((id)device));
        device.audio = YES;
        device.connected = NO;
        CHECK(!HFPIsInput((id)device));

        hardware = (HFPLevels){0, 0.75f};
        measure(NO, NO, YES);
        measure(YES, NO, NO);
        measure(NO, YES, NO);
        hardware = (HFPLevels){1, 0};
        writes = 0;
        measure(NO, NO, YES);
        CHECK(!writes);
        hardware = (HFPLevels){0, 0.5f};
        rejectGain = YES;
        BOOL (^unexpected)(BOOL (^)(HFPLevels *)) = ^BOOL(BOOL (^readMuted)(HFPLevels *)) {
            (void)readMuted;
            CHECK(0);
            return NO;
        };
        CHECK(!HFPWithMutedInput(@"headset", unexpected));
        CHECK(hardware.mute == 0 && hardware.gain == 0.5f);
        disconnected = YES;
        writes = 0;
        HFPMeasurement measurement = {};
        CHECK(!HFPOpenMuted((id)device, &measurement));
        CHECK(!measurement.frames && !writes);
        printf("HFPInputTests: %u checks, 0 failures\n", checks);
    }
    return 0;
}
