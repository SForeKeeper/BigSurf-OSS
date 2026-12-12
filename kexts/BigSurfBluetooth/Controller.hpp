// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLocks.h>
#include "FirmwareCore.hpp"
#include "RuntimeCore.hpp"
#include "Consumer.hpp"
#include "DebugContext.hpp"
#include "PowerTransition.hpp"
#include "InterruptMode.hpp"
#include "TopResetSafety.hpp"
#include <IOKit/IOTimerEventSource.h>
// Persistent PCIe transport. Apple/native binding is a separate consumer.
class BigSurfBTController {
public:
    enum class StopAuthority : uint8_t { Local,ExternalPrepare,ExternalComplete,ExternalFailed };
    bool initialize(IOService *,IOPCIDevice *,IOMemoryMap *);
    bool startHardware();
    bool suspendHardware(be201bt::DxState target);
    be201bt::ResumeResult resumeHardware(bool activate);
    bool hasRetainedPower();
    bool hasQuarantinedDma() const { return __atomic_load_n(&quarantined, __ATOMIC_ACQUIRE); }
    void stopHardware(bigsurfbt::State,IOReturn,bool hardwareAccessible=true,StopAuthority authority=StopAuthority::Local);
    // Called from BigSurfBluetooth::message on the Wi-Fi client-workloop thread
    // after workLock drained the Bluetooth worker and active operations and was
    // released; never arrives before initialize() or after destroy().
    // prepareTopReset and completeTopReset do not sleep; abortTopReset sleeps
    // inside reset() before freeing the mappings retained by prepareTopReset.
    bool prepareTopReset();
    bool completeTopReset();
    bool abortTopReset();
    // Called from BigSurfBluetooth::message(Prepare) without stateLock held so an
    // in-flight 120 s firmware download wakes from commandWait immediately and
    // yields to Wi-Fi's CNVi reset instead of timing out the 6 s admission wait.
    void abortStartForTopReset();
    bool wasStartAbortedForTopReset();
    void destroy(bool hardwareAccessible=true);
    void handle();
    void tick();
    IOReturn bind(const bigsurfbt::Consumer &);
    void unbind(OSObject *);
    IOReturn submit(OSObject *,const bigsurfbt::SubmitHeader &,const uint8_t *);
    bigsurfbt::Status status();
    void setNativeBound(bool);
    IOReturn prepareHCIReset(OSObject *,const bigsurfbt::SubmitHeader &);
    bool performHCIReset();
private:
    void restoreTopResetPciState();
    IOService *owner {nullptr}; IOPCIDevice *pci {nullptr}; IOMemoryMap *bar {nullptr};
    IOBufferMemoryDescriptor *memory {nullptr}; IODMACommand *dma {nullptr};
    struct DebugDMA {
        IOBufferMemoryDescriptor *memory=nullptr;
        IODMACommand *dma=nullptr;
        uint64_t address=0;
    } debug[be201bt::DebugBufferCount+1]; // Final allocation holds the fragment.
    bool allocateDebug();
    void releaseDebug(bool);
    IOWorkLoop *loop {nullptr}; IOInterruptEventSource *interrupt {nullptr};
    IOLock *stateLock {nullptr};
    IOTimerEventSource *timer {nullptr}; bool timerAdded {false};
    bigsurfbt::State state {bigsurfbt::State::Stopped};
    bool nativeBound=false;
    uint64_t generation {0}; IOReturn lastError {kIOReturnSuccess};
    bigsurfbt::Ledger ledger {};
    bigsurfbt::CommandLedger commands {};
    bigsurfbt::Pending resetRequest {};
    bool internalHCIReset=false,hciResetSent=false,quarantined=false,topResetPrepared=false,topResetPrepareFailed=false;
    bool abortForTopReset=false;
    bigsurfbt::BusMasterDisableProof busMasterProof;
    bool powerRetained=false,powerTransitioning=false,resumeDrain=false;
    be201bt::PowerTransition powerTransition {};
    be201bt::DxState retainedTarget=be201bt::DxState::D3Hot;
    int powerWait=0;
    uint64_t firmwareStartAttempts=0,retainedSuspends=0,retainedResumes=0;
    bool transitionPower(be201bt::DxState);
    void handlePowerInterrupt();
    bool restartPowerRings(); // stateLock held, D0 confirmed, no TX outstanding.
    bool runtimeRingsActive() const;
    bigsurfbt::Consumer consumer {};
    bigsurfbt::ConsumerBinding consumerBinding {};
    uint8_t runtimeRX[bigsurfbt::MaxPacket] {};
    bool rxPosted[be201bt::RxCount] {};
    void handleRuntime(bool interruptDelivery=true);
    void publishState();
    void notifyCompletion(const bigsurfbt::Pending &,IOReturn);
    bool deliverPacket(bigsurfbt::PacketType,const uint8_t *,size_t,uint64_t,uint64_t);
    void failRuntime(IOReturn);
    static void timerAction(OSObject *,IOTimerEventSource *);
    uint8_t *bytes {nullptr}; uint64_t address {0};
    bool interruptAdded {false}, published {false}, masterChanged {false};
    bool masterWasEnabled {false}, response {false}, failed {false}, gp0 {false};
    uint32_t interruptCount {0}, txCompletionCount {0}, rxCompletionCount {0}, lastTXCompletion {0};
    uint32_t outOfRangeTXCompletions {0};
    void noteTXCompletion(uint32_t raw);
    int commandWait {0};
    uint32_t lastBoot {0};
    uint64_t firmwareDeadline {0};
    uint16_t outstandingTX {0}; bool txPending {false}, bootRingsReset {false};
    uint16_t expectedOpcode {0}; uint8_t expectedImage {0};
    bool commandDone {false}, txDone {false}, bootEvent {false}, d0Pending {false},
        d0Done {false}, downloadDone {false};
    uint8_t lastEvent[257] {}; size_t lastEventSize {0};
    // Per-start failure evidence. Recorded under stateLock (possibly on the
    // interrupt workloop) and published from thread context by stopHardware.
    struct Evidence {
        const char *reason=nullptr;            // first check that failed
        uint16_t opcode=0;                     // command awaited at that moment
        uint8_t event[32] {}; size_t eventSize=0;   // bytes that failed it
        uint8_t lastRX[32] {}; size_t lastRXSize=0; // most recent HCI event
        uint8_t result[16] {}; size_t resultSize=0; // vendor 0xff/0x06 event
        uint16_t timedOutOpcode=0,failedOpcode=0,unmatchedOpcode=0;
        uint8_t hciStatus=0; bool hciStatusSet=false;
        uint32_t ignoredResults=0,unmatchedCompletes=0;
        const char *image=nullptr, *phase=nullptr;
        uint8_t fragmentType=0; size_t imageOffset=0, chunkLength=0;
        uint32_t secureIndex=0, securePlanned=0; bool secureActive=false;
        uint32_t interruptBase=0,txBase=0,rxBase=0;
    } evidence {};
    bool firstFailureRecorded=false;
    const uint8_t *imageBase=nullptr;
    void fault(const char *reason,const uint8_t *data=nullptr,size_t size=0); // stateLock held
    void note(const char *reason); // stateLock held; records a reason without faulting
    void publishEvidence(bool startFailed);
    be201bt::Version version {};
    uint32_t read(size_t offset) const; void write(size_t offset, uint32_t value);
    // MSI-X allocation is permanent for the nub's lifetime, so the outcome is
    // latched for this load and a refused configuration is never retried.
    bool interruptChecked=false; be201bt::InterruptMode interruptMode {};
    int interruptSource=-1; uint8_t msixCapability=0, msiCapability=0; uint32_t msixTable=0;
    be201bt::InterruptMode selectInterrupt(); bool configureInterruptMode();
    bool allocate(); bool setupInterrupt(); bool reset(); bool startROM();
    void postRX(); bool command();
    bool send(uint16_t opcode,const uint8_t *parameters,size_t length,bool boot=false);
    void event(const uint8_t *data,size_t size);
    bool firmware(); bool secure(uint8_t type,const uint8_t *data,size_t size);
    bool download(const char *image,const uint8_t *data,size_t size,uint32_t &bootAddress);
    bool boot(uint8_t image,uint32_t address);
    static void action(OSObject *, IOInterruptEventSource *, int);
    // Callback ownership is the parent IOService, which forwards to handle().
};
