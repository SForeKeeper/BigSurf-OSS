// SPDX-License-Identifier: BSD-3-Clause
// AuxKC build (BIGSURF_AUDIO_IOAUDIO): the IOAudioDevice and its IOAudioEngines.
//   Audio A4 (bigsurfaudio=4): "BigSurf Microphones", the capture engine only.
//   Audio A7/A8 (7, 8): "BigSurf Audio" with an output engine (DP1, 2 ch) and the
//   capture engine, each with a volume and a mute control (FU21; FU113/FU14).
// The frontend owns presentation and conversion. The backend owns stream
// sequencing and the hardware position. Controls still run on the driver gate.
#pragma once
#include <IOKit/IOService.h>

class BigSurfAudioDriver;
namespace BigSurfAudio { struct WrapHook; }

namespace BigSurfAudioEngine {
struct Options {
    bool device = false;        // A7: the output and input device with controls (else A4's input-only device)
    bool output = false;        // publish the output engine (the amplifier is initialised)
    bool managePower = false;   // A8: IOAudioFamily stops the engines before a sleep and resumes them after
    bool outputMuted = false;
    SInt32 outputDbOffset = 0;  // IOFixed 16.16, any fixed DSP attenuation
    unsigned outputCeiling = 0, outputInitial = 0, inputInitial = 0;   // control steps
};
struct Format {
    UInt32 channels;
    UInt32 frames;
    UInt32 validBits;
};
// Native signed 32-bit containers at 48 kHz. Format and context stay fixed for
// the engine lifetime. A failed start and a completed stop leave no outstanding
// wrap callbacks. Position is in frames within the published ring.
struct StreamBackend {
    void *context;
    Format format;
    IOReturn (*start)(void *, BigSurfAudio::WrapHook *);
    IOReturn (*stop)(void *);
    UInt32 (*frame)(void *);
};
struct InputBackend {
    StreamBackend stream;
    // Backend-owned input ring. Available at publish and valid until unpublish
    // completes, including while stopped.
    void *(*buffer)(void *);
};
struct OutputBackend {
    StreamBackend stream;
    // Staging data belongs to the engine and is valid only during write.
    // The backend owns ring writes and their publication to the hardware.
    void (*write)(void *, const SInt32 *, UInt32 firstFrame, UInt32 frames);
    void (*erase)(void *, UInt32 firstFrame, UInt32 frames);
};
struct Backend {
    InputBackend input;
    OutputBackend output;   // unused unless Options::output
};
// Creates the device and its engines as a child of DRIVER and starts them.
IOService *publish(BigSurfAudioDriver *driver, const Options &options);
IOService *publish(BigSurfAudioDriver *driver, const Options &options, const Backend &backend);
// Stop the HAL engine on its own gate after the backend stops under it. Call
// outside the driver's gate because the HAL stop calls back into the backend.
void stopInputEngine(IOService *device);
void stopOutputEngine(IOService *device);
// A7a: republishes the output volume control at MAXSTEP (the FU21
// ceiling in force) and VALUESTEP on the engine's gate; FAULTED stops a running
// engine first so coreaudiod rebuilds its CAVolumeCurve immediately.
void syncOutputVolume(IOService *device, unsigned maxStep, unsigned valueStep, SInt32 dbOffset = 0,
                      bool faulted = false);
void unpublish(IOService *device);
}  // namespace BigSurfAudioEngine
