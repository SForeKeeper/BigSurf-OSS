// SPDX-License-Identifier: BSD-3-Clause
// AuxKC build: the IOAudioFamily presentation (see AudioEngine.hpp). Each stream
// carries signed samples in 32-bit little-endian containers at 48 kHz. The
// hardware owns the sample clock: the backend supplies frames and wrap events.
#include "AudioEngine.hpp"
#include "BigSurfAudio.hpp"
#include "Capture.hpp"
#include "SofOutputControls.hpp"
#include "Speaker.hpp"
// The SDK's IOAudioFamily headers carry a deprecation #warning and overrides
// without `override`; both are the headers', not this file's.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#warnings"
#pragma clang diagnostic ignored "-Winconsistent-missing-override"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/audio/IOAudioBlitterLibDispatch.h>
#include <IOKit/audio/IOAudioDefines.h>
#include <IOKit/audio/IOAudioDevice.h>
#include <IOKit/audio/IOAudioEngine.h>
#include <IOKit/audio/IOAudioLevelControl.h>
#include <IOKit/audio/IOAudioStream.h>
#include <IOKit/audio/IOAudioToggleControl.h>
#include <IOKit/audio/IOAudioTypes.h>
#pragma clang diagnostic pop

// IOAudioFamily 740.1's sizes (KDK 25G241 IOAudioFamily.kext.dSYM, DW_AT_byte_size):
// the subclasses' members start where the family's instance ends.
static_assert(sizeof(IOAudioEngine) == 0x118, "IOAudioEngine instance size differs from IOAudioFamily 740.1");
static_assert(sizeof(IOAudioDevice) == 0xe0, "IOAudioDevice instance size differs from IOAudioFamily 740.1");

using namespace BigSurfAudio;
using namespace BigSurfAudioEngine;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

namespace {

constexpr UInt32 kEngineRate = 48000;
static_assert(Cap::kRate == kEngineRate && Spk::kRate == kEngineRate, "legacy engines use 48 kHz");

UInt32 bufferBytes(const Format &format) {
    return format.frames * format.channels * sizeof(SInt32);
}

bool validStream(const StreamBackend &stream) {
    const Format &format = stream.format;
    return stream.start && stream.stop && stream.frame && format.channels && format.frames &&
           format.frames <= UINT32_MAX / sizeof(SInt32) / format.channels &&
           (format.validBits == 24 || format.validBits == 32);
}

IOAudioStreamFormat streamFormat(const Format &geometry) {
    IOAudioStreamFormat f = {};
    f.fNumChannels = geometry.channels;
    f.fSampleFormat = kIOAudioStreamSampleFormatLinearPCM;
    f.fNumericRepresentation = kIOAudioStreamNumericRepresentationSignedInt;
    f.fBitDepth = static_cast<UInt8>(geometry.validBits);
    f.fBitWidth = 32;
    f.fAlignment = kIOAudioStreamAlignmentHighByte;
    f.fByteOrder = kIOAudioStreamByteOrderLittleEndian;
    f.fIsMixable = true;
    return f;
}

bool addStream(IOAudioEngine *engine, IOAudioStreamDirection dir, const Format &geometry, void *buffer,
               UInt32 terminal) {
    IOAudioStream *stream = new IOAudioStream;
    if (!stream || !stream->initWithAudioEngine(engine, dir, 1)) {
        OSSafeReleaseNULL(stream);
        return false;
    }
    const IOAudioSampleRate rate = {kEngineRate, 0};
    IOAudioStreamFormat format = streamFormat(geometry);
    stream->setSampleBuffer(buffer, bufferBytes(geometry));
    stream->setTerminalType(terminal);
    stream->addAvailableFormat(&format, &rate, &rate);
    stream->setFormat(&format, false);
    const IOReturn r = engine->addAudioStream(stream);
    stream->release();
    return r == kIOReturnSuccess;
}

Backend directBackend(BigSurfAudioDriver *driver) {
    return {
        {
            {driver, {Cap::kChannels, Cap::kBufferFrames, 24},
             [](void *context, WrapHook *hook) { return static_cast<BigSurfAudioDriver *>(context)->captureEngineStart(hook); },
             [](void *context) { return static_cast<BigSurfAudioDriver *>(context)->captureEngineStop(); },
             [](void *context) { return static_cast<BigSurfAudioDriver *>(context)->captureFrame(); }},
            [](void *context) { return static_cast<BigSurfAudioDriver *>(context)->captureBuffer(); },
        },
        {
            {driver, {Spk::kChannels, Spk::kBufferFrames, 24},
             [](void *context, WrapHook *hook) { return static_cast<BigSurfAudioDriver *>(context)->speakerEngineStart(hook); },
             [](void *context) { return static_cast<BigSurfAudioDriver *>(context)->speakerEngineStop(); },
             [](void *context) { return static_cast<BigSurfAudioDriver *>(context)->speakerFrame(); }},
            [](void *context, const SInt32 *samples, UInt32 first, UInt32 frames) {
                static_cast<BigSurfAudioDriver *>(context)->speakerWrite(samples, first, frames);
            },
            [](void *context, UInt32 first, UInt32 frames) {
                static_cast<BigSurfAudioDriver *>(context)->speakerErase(first, frames);
            },
        },
    };
}

// The value handler of every control: the driver applies it under its gate.
IOReturn controlChanged(OSObject *target, IOAudioControl *control, SInt32, SInt32 newValue) {
    auto driver = OSDynamicCast(BigSurfAudioDriver, target);
    if (!driver || !control) return kIOReturnBadArgument;
    return driver->control(control->getControlID(), newValue);
}

bool addControls(IOAudioEngine *engine, BigSurfAudioDriver *driver, bool output, unsigned initial, unsigned max,
                 IOAudioLevelControl **kept = nullptr, bool initiallyMuted = false,
                 IOFixed outputDbOffset = 0) {
    const UInt32 usage = output ? kIOAudioControlUsageOutput : kIOAudioControlUsageInput;
    const IOFixed minDb = output ? Rt1320::fu21DbFixed(0) + outputDbOffset : Rt1320::fu113DbFixed(0);
    const IOFixed maxDb = output ? Rt1320::fu21DbFixed(max) + outputDbOffset : Rt1320::fu113DbFixed(max);
    const UInt32 volumeId = output ? BigSurfAudioDriver::kOutputVolume : BigSurfAudioDriver::kInputVolume;
    const UInt32 muteId = output ? BigSurfAudioDriver::kOutputMute : BigSurfAudioDriver::kInputMute;
    IOAudioLevelControl *volume = IOAudioLevelControl::createVolumeControl(
        SInt32(initial), 0, SInt32(max), minDb, maxDb, kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll,
        volumeId, usage);
    if (!volume) return false;
    volume->setValueChangeHandler(&controlChanged, driver);
    IOReturn r = engine->addDefaultAudioControl(volume);
    if (kept && r == kIOReturnSuccess) *kept = volume;   // the caller keeps the reference
    else volume->release();
    if (r != kIOReturnSuccess) return false;
    IOAudioToggleControl *mute =
        IOAudioToggleControl::createMuteControl(initiallyMuted, kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll,
                                                muteId, usage);
    if (!mute) return false;
    mute->setValueChangeHandler(&controlChanged, driver);
    r = engine->addDefaultAudioControl(mute);
    mute->release();
    return r == kIOReturnSuccess;
}

}  // namespace

class BigSurfAudioInputEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(BigSurfAudioInputEngine)
    BigSurfAudioDriver *driver_ = nullptr;
    BigSurfAudioEngine::Options options_;
    InputBackend backend_ = {};
    struct Hook final : WrapHook {
        BigSurfAudioInputEngine *engine = nullptr;
        void wrapped() override { engine->takeTimeStamp(); }
    } hook_;

public:
    bool initWithDriver(BigSurfAudioDriver *driver, const Options &o, const InputBackend &backend);
    bool initHardware(IOService *provider) override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override;
    IOReturn convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                 const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream) override;
    void stopOnFault() {
        if (commandGate)
            commandGate->runAction([](OSObject *owner, void *, void *, void *, void *) -> IOReturn {
                auto self = static_cast<BigSurfAudioInputEngine *>(owner);
                if (self->getState() == kIOAudioEngineRunning) self->stopAudioEngine();
                return kIOReturnSuccess;
            });
    }
};

OSDefineMetaClassAndStructors(BigSurfAudioInputEngine, IOAudioEngine)

bool BigSurfAudioInputEngine::initWithDriver(BigSurfAudioDriver *driver, const Options &o,
                                            const InputBackend &backend) {
    if (!IOAudioEngine::init(nullptr)) return false;
    driver_ = driver;
    options_ = o;
    backend_ = backend;
    hook_.engine = this;
    return true;
}

bool BigSurfAudioInputEngine::initHardware(IOService *provider) {
    if (!IOAudioEngine::initHardware(provider)) return false;
    setDescription(options_.device ? "BigSurf Microphones" : "BigSurf RT1320 microphones");
    const IOAudioSampleRate rate = {kEngineRate, 0};
    setSampleRate(&rate);
    const StreamBackend &stream = backend_.stream;
    setNumSampleFramesPerBuffer(stream.format.frames);
    // DPIB is where the DMA has written to; the HAL stays 64 frames (1.3 ms) behind it.
    setInputSampleOffset(64);
    void *buffer = backend_.buffer(stream.context);
    if (!buffer || !addStream(this, kIOAudioStreamDirectionInput, stream.format, buffer, INPUT_MICROPHONE_ARRAY))
        return false;
    return !options_.device || addControls(this, driver_, false, options_.inputInitial, Rt1320::kFu113MaxStep);
}

IOReturn BigSurfAudioInputEngine::performAudioEngineStart() {
    const IOReturn r = backend_.stream.start(backend_.stream.context, &hook_);
    if (r == kIOReturnSuccess) takeTimeStamp(false);
    return r;
}

IOReturn BigSurfAudioInputEngine::performAudioEngineStop() { return backend_.stream.stop(backend_.stream.context); }

UInt32 BigSurfAudioInputEngine::getCurrentSampleFrame() { return backend_.stream.frame(backend_.stream.context); }

IOReturn BigSurfAudioInputEngine::convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 firstSampleFrame,
                                                      UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                                                      IOAudioStream *) {
    const unsigned channels = streamFormat->fNumChannels;
    const SInt32 *src = static_cast<const SInt32 *>(sampleBuf) + firstSampleFrame * channels;
    IOAF_NativeInt32ToFloat32(src, static_cast<Float32 *>(destBuf), numSampleFrames * channels);
    return kIOReturnSuccess;
}

// Audio A7: the speakers. DP1, 2 channels. Audio A6a: the IOAudioStream's sample
// buffer is SAMPLES_, memory of this engine with the DMA buffer's format and
// size that no hardware reads. IOAudioFamily writes a stream's sample buffer
// itself (the erase head's bzero, IOAudioStream::clearSampleBuffer, whatever
// else it does with it); with the DMA buffer registered there, "no sample
// reaches the amplifier but through the high-pass and the ceiling" would rest
// on the family. Now the DMA buffer has two writers, both the driver's:
// clipOutputSamples -> Speaker::writeOutput -> OutputStage::write, and zeros
// (eraseOutputSamples -> Speaker::eraseOutput, and the zeroing at a start).
// IOAudioFamily 740.1 calls both under the stream's I/O lock
// (IOAudioEngineUserClient::performClientOutput, IOAudioEngine::performErase),
// so they never run at once.
class BigSurfAudioOutputEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(BigSurfAudioOutputEngine)
    BigSurfAudioDriver *driver_ = nullptr;
    BigSurfAudioEngine::Options options_;
    OutputBackend backend_ = {};
    struct Hook final : WrapHook {
        BigSurfAudioOutputEngine *engine = nullptr;
        void wrapped() override { engine->takeTimeStamp(); }
    } hook_;
    IOAudioLevelControl *volume_ = nullptr;   // A7a: its maximum follows the FU21 ceiling
    Sof::VolumeControlSync volumeSync_;
    IOBufferMemoryDescriptor *samples_ = nullptr;   // A6a: the IOAudioStream's sample buffer; never DMA memory
    bool replaceVolumeControl(SInt32 step, SInt32 maxStep, IOFixed dbOffset);
    static IOReturn faultStopAction(OSObject *owner, void *, void *, void *, void *);
    static IOReturn syncVolumeAction(OSObject *owner, void *max, void *value, void *offset, void *faulted);

public:
    bool initWithDriver(BigSurfAudioDriver *driver, const Options &o, const OutputBackend &backend);
    bool initHardware(IOService *provider) override;
    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override;
    IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame, UInt32 numSampleFrames,
                               const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream) override;
    IOReturn eraseOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame, UInt32 numSampleFrames,
                                const IOAudioStreamFormat *streamFormat, IOAudioStream *audioStream) override;
    void stopOnFault() { if (commandGate) commandGate->runAction(&faultStopAction); }
    void syncVolume(unsigned maxStep, unsigned valueStep, SInt32 dbOffset, bool faulted) {
        if (commandGate)
            commandGate->runAction(&syncVolumeAction, reinterpret_cast<void *>(uintptr_t(maxStep)),
                                   reinterpret_cast<void *>(uintptr_t(valueStep)),
                                   reinterpret_cast<void *>(intptr_t(dbOffset)),
                                   reinterpret_cast<void *>(uintptr_t(faulted)));
    }
    void free() override {
        IOBufferMemoryDescriptor *samples = samples_;   // the stream that points into it goes first
        OSSafeReleaseNULL(volume_);
        IOAudioEngine::free();
        if (samples) samples->release();
    }
};

OSDefineMetaClassAndStructors(BigSurfAudioOutputEngine, IOAudioEngine)

bool BigSurfAudioOutputEngine::initWithDriver(BigSurfAudioDriver *driver, const Options &o,
                                             const OutputBackend &backend) {
    if (!IOAudioEngine::init(nullptr)) return false;
    driver_ = driver;
    options_ = o;
    backend_ = backend;
    hook_.engine = this;
    return true;
}

bool BigSurfAudioOutputEngine::initHardware(IOService *provider) {
    if (!IOAudioEngine::initHardware(provider)) return false;
    setDescription("BigSurf Speakers");
    const IOAudioSampleRate rate = {kEngineRate, 0};
    setSampleRate(&rate);
    const Format &format = backend_.stream.format;
    setNumSampleFramesPerBuffer(format.frames);
    // The position is DPIB, what the DMA has fetched; the HAL writes at least 64
    // frames (1.3 ms) ahead of it.
    setSampleOffset(64);
    // Audio A6a: whole pages of the engine's own, zeroed; the DMA buffer stays the driver's.
    const UInt32 bytes = bufferBytes(format);
    samples_ = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, page_size);
    if (!samples_) return false;
    bzero(samples_->getBytesNoCopy(), bytes);
    if (!addStream(this, kIOAudioStreamDirectionOutput, format, samples_->getBytesNoCopy(),
                   OUTPUT_SPEAKER))
        return false;
    if (!addControls(this, driver_, true, options_.outputInitial, options_.outputCeiling, &volume_,
                     options_.outputMuted, options_.outputDbOffset))
        return false;
    volumeSync_.reset(options_.outputCeiling, options_.outputDbOffset);
    return true;
}

IOReturn BigSurfAudioOutputEngine::performAudioEngineStart() {
    const IOReturn r = backend_.stream.start(backend_.stream.context, &hook_);
    if (r == kIOReturnSuccess) takeTimeStamp(false);
    return r;
}

IOReturn BigSurfAudioOutputEngine::performAudioEngineStop() {
    const IOReturn r = backend_.stream.stop(backend_.stream.context);
    // IOAudioEngine::stopAudioEngine sets kIOAudioEngineStopped after this hook
    // returns: schedule engineCall_ so the deferred control replacement runs once
    // the stopped state is committed.
    if (volumeSync_.pendingReplace && driver_) driver_->scheduleOutputControlSync();
    return r;
}

UInt32 BigSurfAudioOutputEngine::getCurrentSampleFrame() { return backend_.stream.frame(backend_.stream.context); }

IOReturn BigSurfAudioOutputEngine::clipOutputSamples(const void *mixBuf, void *, UInt32 firstSampleFrame,
                                                     UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                                                     IOAudioStream *) {
    // The backend receives the clipped mix. The legacy adapter sends it
    // through the driver's high-pass. SAMPLEBUF is the private HAL buffer.
    const UInt32 channels = backend_.stream.format.channels;
    if (streamFormat->fNumChannels != channels) return kIOReturnBadArgument;
    const Float32 *src = static_cast<const Float32 *>(mixBuf) + firstSampleFrame * channels;
    enum { kBlockFrames = 64 };
    SInt32 block[kBlockFrames * Spk::kChannels];
    for (UInt32 done = 0; done < numSampleFrames;) {
        const UInt32 n = numSampleFrames - done < kBlockFrames ? numSampleFrames - done : UInt32(kBlockFrames);
        IOAF_Float32ToNativeInt32(src + done * channels, block, n * channels);
        backend_.write(backend_.stream.context, block, firstSampleFrame + done, n);
        done += n;
    }
    return kIOReturnSuccess;
}

// Audio A6a: the erase head (IOAudioEngine::performErase, a quarter of a buffer
// at a time, behind the position getCurrentSampleFrame returns). The family's
// own erase zeroes its mix buffer and the private sample buffer; the same
// frames of the DMA buffer become zeros through the driver, so a client that
// stops writing while the engine runs leaves silence, not a looping buffer.
IOReturn BigSurfAudioOutputEngine::eraseOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame,
                                                      UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                                                      IOAudioStream *audioStream) {
    const IOReturn r =
        IOAudioEngine::eraseOutputSamples(mixBuf, sampleBuf, firstSampleFrame, numSampleFrames, streamFormat, audioStream);
    backend_.erase(backend_.stream.context, firstSampleFrame, numSampleFrames);
    return r;
}

// On the engine's gate: a running engine whose stream the driver stopped is
// stopped too (performAudioEngineStop finds nothing to do); the next client start
// runs performAudioEngineStart again.
IOReturn BigSurfAudioOutputEngine::faultStopAction(OSObject *owner, void *, void *, void *, void *) {
    auto self = static_cast<BigSurfAudioOutputEngine *>(owner);
    if (self->getState() == kIOAudioEngineRunning) self->stopAudioEngine();
    return kIOReturnSuccess;
}

// CoreAudio's HALS_IOA1Control::Activate (25G241) builds its CAVolumeCurve
// once on activation and does not rebuild it on kIOAudioControlRangeChangeNotification,
// while IOAudioLevelControl::setMaxDB (IOAudioFamily 740.1) leaves this->maxDB
// stale. Removing volume_ and adding a fresh IOAudioLevelControl inside an
// IOAudioEngine configuration change makes HALS_IOA1Device::_UpdateControls
// activate the new control and rebuild the slider curve to MAXSTEP.
bool BigSurfAudioOutputEngine::replaceVolumeControl(SInt32 step, SInt32 maxStep, IOFixed dbOffset) {
    const IOFixed minDb = Rt1320::fu21DbFixed(0) + dbOffset;
    const IOFixed maxDb = Rt1320::fu21DbFixed(unsigned(maxStep)) + dbOffset;
    IOAudioLevelControl *next = IOAudioLevelControl::createVolumeControl(
        step, 0, maxStep, minDb, maxDb, kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll,
        BigSurfAudioDriver::kOutputVolume, kIOAudioControlUsageOutput);
    if (!next) return false;
    next->setValueChangeHandler(&controlChanged, driver_);
    beginConfigurationChange();
    if (removeDefaultAudioControl(volume_) != kIOReturnSuccess) {
        cancelConfigurationChange();
        next->release();
        return false;
    }
    OSSafeReleaseNULL(volume_);
    const IOReturn added = addDefaultAudioControl(next);
    completeConfigurationChange();
    if (added != kIOReturnSuccess) {
        next->release();
        return false;
    }
    volume_ = next;
    options_.outputCeiling = unsigned(maxStep);
    options_.outputDbOffset = dbOffset;
    volumeSync_.committed(unsigned(maxStep), dbOffset);
    return true;
}

// A7a, on the engine's gate: the control's range ends at the FU21
// ceiling. A fault stops the running engine first so removeDefaultAudioControl
// (IOAudioFamily 740.1) can replace volume_ immediately; a non-fault live lower
// updates the control's value and registry keys and replaces volume_ on stop.
IOReturn BigSurfAudioOutputEngine::syncVolumeAction(OSObject *owner, void *max, void *value, void *offset,
                                                    void *faulted) {
    auto self = static_cast<BigSurfAudioOutputEngine *>(owner);
    if (faulted && self->getState() == kIOAudioEngineRunning) self->stopAudioEngine();
    if (!self->volume_) return kIOReturnSuccess;
    const SInt32 maxStep = SInt32(reinterpret_cast<uintptr_t>(max));
    const SInt32 step = SInt32(reinterpret_cast<uintptr_t>(value));
    const SInt32 clamped = step < maxStep ? step : maxStep;
    const IOFixed dbOffset = IOFixed(reinterpret_cast<intptr_t>(offset));
    const SInt32 current = self->volume_->getIntValue();
    const bool engineStopped = self->getState() == kIOAudioEngineStopped;
    switch (self->volumeSync_.plan(unsigned(maxStep), dbOffset, current > 0 ? unsigned(current) : 0u, engineStopped)) {
    case Sof::VolumeSyncAction::None:
        return kIOReturnSuccess;
    case Sof::VolumeSyncAction::ValueOnly:
        if (OSNumber *n = OSNumber::withNumber(uint64_t(clamped), 32)) {
            self->volume_->hardwareValueChanged(n);
            n->release();
        }
        return kIOReturnSuccess;
    case Sof::VolumeSyncAction::ReplaceControl:
        if (self->replaceVolumeControl(clamped, maxStep, dbOffset)) return kIOReturnSuccess;
        self->volumeSync_.pendingReplace = true;
        break;
    case Sof::VolumeSyncAction::DeferReplace:
        break;
    }
    if (current > maxStep) {
        if (OSNumber *n = OSNumber::withNumber(uint64_t(clamped), 32)) {
            self->volume_->hardwareValueChanged(n);
            n->release();
        }
    }
    self->options_.outputDbOffset = dbOffset;
    self->volume_->setMaxValue(maxStep);
    self->volume_->setMinDB(Rt1320::fu21DbFixed(0) + dbOffset);
    self->volume_->setMaxDB(Rt1320::fu21DbFixed(unsigned(maxStep)) + dbOffset);
    return kIOReturnSuccess;
}

class BigSurfAudioDevice : public IOAudioDevice {
    OSDeclareDefaultStructors(BigSurfAudioDevice)
    BigSurfAudioDriver *driver_ = nullptr;
    BigSurfAudioEngine::Options options_;
    Backend backend_ = {};
    BigSurfAudioInputEngine *input_ = nullptr;
    BigSurfAudioOutputEngine *output_ = nullptr;

public:
    bool initWithDriver(BigSurfAudioDriver *driver, const Options &o, const Backend &backend) {
        if (!IOAudioDevice::init(nullptr)) return false;
        driver_ = driver;
        options_ = o;
        backend_ = backend;
        return true;
    }
    bool initHardware(IOService *provider) override;
    // A8: IOAudioFamily stops the engines before a sleep (protectedSetPowerState);
    // the hardware's power-down and restore are the driver's setPowerState, which
    // PM runs after this child's on the way down and before it on the way up.
    IOReturn performPowerStateChange(IOAudioDevicePowerState, IOAudioDevicePowerState, UInt32 *) override {
        return kIOReturnSuccess;
    }
    void free() override;
    BigSurfAudioInputEngine *input() const { return input_; }
    BigSurfAudioOutputEngine *output() const { return output_; }
};

OSDefineMetaClassAndStructors(BigSurfAudioDevice, IOAudioDevice)

bool BigSurfAudioDevice::initHardware(IOService *provider) {
    if (!IOAudioDevice::initHardware(provider)) return false;
    // A4 and A7 leave power to the driver (no power management before A8).
    setFamilyManagePower(options_.managePower);
    setDeviceName(options_.device ? "BigSurf Audio" : "BigSurf Microphones");
    setDeviceShortName(options_.device ? "BigSurf" : "Microphones");
    setManufacturerName("Realtek");
    setDeviceTransportType(kIOAudioDeviceTransportTypeBuiltIn);
    if (options_.output) {
        output_ = new BigSurfAudioOutputEngine;
        if (!output_ || !output_->initWithDriver(driver_, options_, backend_.output) ||
            activateAudioEngine(output_) != kIOReturnSuccess) {
            OSSafeReleaseNULL(output_);
            return false;
        }
    }
    input_ = new BigSurfAudioInputEngine;
    if (!input_ || !input_->initWithDriver(driver_, options_, backend_.input) ||
        activateAudioEngine(input_) != kIOReturnSuccess) {
        OSSafeReleaseNULL(input_);
        return false;
    }
    return true;
}

void BigSurfAudioDevice::free() {
    OSSafeReleaseNULL(input_);
    OSSafeReleaseNULL(output_);
    IOAudioDevice::free();
}

#pragma clang diagnostic pop

IOService *BigSurfAudioEngine::publish(BigSurfAudioDriver *driver, const Options &options) {
    return publish(driver, options, directBackend(driver));
}

IOService *BigSurfAudioEngine::publish(BigSurfAudioDriver *driver, const Options &options, const Backend &backend) {
    if (!validStream(backend.input.stream) || !backend.input.buffer) return nullptr;
    // Output conversion uses bounded two-channel blocks on the kernel stack.
    if (options.output && (!validStream(backend.output.stream) || !backend.output.write || !backend.output.erase ||
                           backend.output.stream.format.channels > Spk::kChannels))
        return nullptr;
    BigSurfAudioDevice *device = new BigSurfAudioDevice;
    if (!device || !device->initWithDriver(driver, options, backend)) {
        OSSafeReleaseNULL(device);
        return nullptr;
    }
    if (!device->attach(driver)) {
        device->release();
        return nullptr;
    }
    if (!device->start(driver)) {
        device->detach(driver);
        device->release();
        return nullptr;
    }
    return device;
}

void BigSurfAudioEngine::stopInputEngine(IOService *device) {
    auto d = OSDynamicCast(BigSurfAudioDevice, device);
    if (d && d->input()) d->input()->stopOnFault();
}

void BigSurfAudioEngine::stopOutputEngine(IOService *device) {
    auto d = OSDynamicCast(BigSurfAudioDevice, device);
    if (d && d->output()) d->output()->stopOnFault();
}

void BigSurfAudioEngine::syncOutputVolume(IOService *device, unsigned maxStep, unsigned valueStep, SInt32 dbOffset,
                                          bool faulted) {
    auto d = OSDynamicCast(BigSurfAudioDevice, device);
    if (d && d->output()) d->output()->syncVolume(maxStep, valueStep, dbOffset, faulted);
}

void BigSurfAudioEngine::unpublish(IOService *device) {
    if (!device) return;
    device->terminate(kIOServiceSynchronous);
    device->release();
}
