// SPDX-License-Identifier: BSD-3-Clause
// Audio kext: owns the Lunar Lake HDA controller when booted with bigsurfaudio=N
// and runs the steps of stage N (Stages.hpp, BigSurfAudio.cpp), publishing report keys.
#pragma once
#include "AudioBuild.hpp"
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>

namespace BigSurfAudio { struct ControllerReport; struct DmaRegion; struct WrapHook; enum class StopReason : uint8_t; }
class IOACPIPlatformDevice;
class IOWorkLoop;
class IOCommandGate;
class IOFilterInterruptEventSource;
class IOInterruptEventSource;
class IOTimerEventSource;
class IOBufferMemoryDescriptor;
class IODMACommand;

class BigSurfAudioDriver : public IOService {
    OSDeclareDefaultStructors(BigSurfAudioDriver)
    IOPCIDevice *pci_ = nullptr;
    IOMemoryMap *bar0_ = nullptr;
    IOWorkLoop *workLoop_ = nullptr;
    IOCommandGate *gate_ = nullptr;
    IOFilterInterruptEventSource *interrupt_ = nullptr;
    IOTimerEventSource *watchdog_ = nullptr;   // Audio A4: the capture position check while an engine runs
    void *statusCall_ = nullptr;      // thread_call_t: the SoundWire status work
    void *stopCall_ = nullptr;        // thread_call_t: Audio A4's deferred capture stop
    void *engineCall_ = nullptr;      // thread_call_t: Audio A7's output engine stop after a fault
    void *hangCall_ = nullptr;        // thread_call_t: Audio A6's watchdog off the work loop (stages with a speaker)
    volatile SInt32 hangRunning_ = 0;
    volatile UInt32 syncedCeiling_ = 0;   // Audio A7a: the FU21 ceiling the volume control's range was last set to
    volatile SInt32 statusRunning_ = 0, stopRunning_ = 0, engineRunning_ = 0;
    volatile SInt32 commandsRunning_ = 0;       // setProperties commands inside the driver
    volatile bool stopping_ = false;
    IOBufferMemoryDescriptor *dma_ = nullptr;   // Audio A4: BDL and capture buffer
    IODMACommand *dmaCommand_ = nullptr;
    bool powerTree_ = false;                    // Audio A6: joined the power plane for systemWillShutdown
    bool powerDriver_ = false, awake_ = true;   // Audio A8: the power driver and its state
    uint32_t steps_ = 0;
    IOService *audioDevice_ = nullptr;          // Audio A4, AuxKC build: the IOAudioDevice
    struct Runtime;
    Runtime *rt_ = nullptr;
    struct SofRuntime;
    SofRuntime *sof_ = nullptr;
    bool sofPoweredDown_ = false;
    bool sofRetireHal_ = false;

    void startEnumeration(const BigSurfAudio::ControllerReport &r, IOACPIPlatformDevice *sndw, OSDictionary *report,
                          uint32_t steps);
    bool startInterrupts(OSDictionary *report);
    UInt8 pmCap_ = 0;             // the PCI power-management capability's offset
    UInt64 bar0Address_ = 0;      // the address the system assigned to BAR0
    void stopInterrupts();
    bool allocateDmaRegion(uint32_t size, BigSurfAudio::DmaRegion &region);
    bool allocateDma();
    void freeDma();
    void startSof(const BigSurfAudio::ControllerReport &controller, OSDictionary *report, uint32_t steps);
    void stopSof();
    void startSofMic(OSDictionary *report);
    void probeSofMic(const BigSurfAudio::DmaRegion &region, OSDictionary *report);
    bool publishSofDevice(OSDictionary *report);
    IOReturn startSofInput(BigSurfAudio::WrapHook *hook);
    IOReturn stopSofInput(bool faultOnly = false);
    UInt32 sofInputFrame();
    void publishSofInputState(const char *status, bool error = false);
    IOReturn startSofOutput(BigSurfAudio::WrapHook *hook);
    IOReturn stopSofOutput(bool faultOnly = false);
    IOReturn sofControl(UInt32 id, unsigned value);
    IOReturn sofCalibration(bool raise, unsigned value, int expectedLevel = -1);
    void publishSofCalibration();
    void resetSofCalibration(BigSurfAudio::StopReason reason);
    IOReturn sofCalibrationControl(UInt32 *values);
    void publishSofOutputState(const char *status);
    void quarantineSof();
    uint32_t serviceSofHal();
    void finishSofHalOperation();
    void startSofPlayback(OSDictionary *report);
    void probeSofPlayback(const BigSurfAudio::DmaRegion &region, OSDictionary *report);
    static void serviceSof(OSObject *owner, IOTimerEventSource *timer);
    void startCapture(OSDictionary *report, uint32_t steps);
    void publishLive(const char *why);
    void publishDevice(OSDictionary *report);
    IOReturn toneCommand();
    IOReturn probeSofCue();
    IOReturn faultClearCommand();
    IOReturn ps0Command();
    void logPs0Block();
    void powerDownSteps(unsigned why);   // a BigSurfAudio::StopReason
    IOReturn ceilingCommand(bool raise, unsigned value);
    void publishCeiling();
    void syncOutputControl();
    static bool filter(OSObject *owner, IOFilterInterruptEventSource *source);
    static void interruptAction(OSObject *owner, IOInterruptEventSource *source, int count);
    static void statusWorkCall(void *driver, void *unused);
    static void stopWorkCall(void *driver, void *unused);
    static void engineWorkCall(void *driver, void *unused);
    static void hangWorkCall(void *driver, void *unused);
    static void watchdogFired(OSObject *owner, IOTimerEventSource *sender);
    static IOReturn gated(OSObject *owner, void *function, void *, void *, void *);

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    // Audio A6: a shutdown or restart runs the speaker's stop path (and the
    // capture's); Audio A8 the whole power-down.
    void systemWillShutdown(IOOptionBits specifier) override;
    // Audio A8: 0 is the power-down before a sleep or hibernation, 1 the restore.
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    // Commands from an administrator; Audio A6b: {BigSurfAudioTone = true} plays
    // the one tone of stage 6. Nothing else starts it. Audio A7a:
    // {BigSurfAudioCeilingRaise = 1..4} and {BigSurfAudioCeilingLower = level}.
    // Audio A6: {BigSurfAudioPS0 = true} runs the muted PS0 phase alone (stage 6).
    IOReturn setProperties(OSObject *properties) override;

    // Audio A4, for the IOAudioEngine (AudioEngine.cpp): the capture stream's
    // start (taking the engine's wrap hook) and stop under the command gate, its
    // position and its buffer.
    IOReturn captureEngineStart(BigSurfAudio::WrapHook *hook);
    IOReturn captureEngineStop();
    UInt32 captureFrame();
    void *captureBuffer();
    // Audio A7: the same for the output engine, and the controls' value changes.
    IOReturn speakerEngineStart(BigSurfAudio::WrapHook *hook);
    IOReturn speakerEngineStop();
    UInt32 speakerFrame();
    // Audio A6a: the output engine's clipped samples, through the high-pass into
    // the DMA buffer, and its erase head's zeros. The engine never gets the DMA
    // buffer's address: its IOAudioStream has a sample buffer of its own.
    void speakerWrite(const SInt32 *samples, UInt32 firstFrame, UInt32 frames);
    void speakerErase(UInt32 firstFrame, UInt32 frames);
    void scheduleOutputControlSync();
    enum ControlId : UInt32 { kOutputVolume = 1, kOutputMute = 2, kInputVolume = 3, kInputMute = 4 };
    IOReturn control(UInt32 id, SInt32 value);
};
