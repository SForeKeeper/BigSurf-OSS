// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include "Protocol.hpp"
#include "Thermal.hpp"
#include "FirmwareImage.hpp"
#include "BootDma.hpp"
#include "DmaStop.hpp"
#include "FirmwareStart.hpp"
#include "../../CNViTopReset.hpp"
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOLocks.h>

class MldSink {
public:
    virtual void notification(bigsurf::CommandId,bigsurf::Bytes)=0;
    virtual void transportFailed(bigsurf::Error)=0;
};

class MldTransport : public IOService {
    OSDeclareDefaultStructors(MldTransport)
    struct Notification {bigsurf::CommandId id={};uint16_t length=0;uint8_t bytes[4096]={};};
    IOPCIDevice *pci=nullptr;IOMemoryMap *bar=nullptr;
public:
    enum class IrqMode:uint8_t {PollFallback=0,Msi=1,Msix=2};
    // Diagnostics for a Firmware failure: an unmatched command reply
    // (group<<24 | opcode<<16 | sequence) or the error cause registers.
    uint32_t replyMismatch=0,errorCause=0,errorHwCause=0;
    // Last RX packet headers: group<<24 | opcode<<16 | payload length.
    uint32_t recentPackets[16]={};unsigned recentCount=0;
    // #676: lifetime counts, published as DmaAudit* at each firmware start and stop.
    bigsurf::DmaAudit dmaAudit;
private:
    void publishDmaAudit(bool ranges);
    IOWorkLoop *loop=nullptr,*clientLoop=nullptr;
    IOInterruptEventSource *irq=nullptr;IOTimerEventSource *pollTimer=nullptr,*dispatchTimer=nullptr;
    IOLock *lock=nullptr,*topResetLock=nullptr;
    bool opened=false,memoryEnabled=false,running=false,stopping=false,hardwareTouched=false,irqAdded=false,pollAdded=false,dispatchAdded=false;
    unsigned rxRead=0,rxWrite=504,pendingCount=0,pending[8]={};bool posted[512]={};
    be201::AntennaCapabilities antenna;
    be201::BootDma dma;be201::Alive alive;
    // #671 trans->step_urm (pcie/gen1_2/trans-gen2.c: CNVI_PMU_STEP_FLOW_BZ B2).
    bool stepUrm=false;
    bigsurf::DmaStopObservability dmaStopObservability;
    // Attempts of the last startFirmware(), retries since load; the first
    // failed attempt of a start captures its registers once.
    be201::StartCounters startCounters;unsigned startAttempt=0;bool startCaptured=false,bootDmaNoMemory=false;
    be201::DmaPagePool commandBuffers,commandFirst;
    be201::ResourceLimits limits;
    bigsurf::CommandVersions versions; bigsurf::CommandLedger commands;
    uint8_t commandResponses[256][4096]={};uint16_t responseLengths[256]={};
    Notification notifications[64];unsigned notifyRead=0,notifyWrite=0;uint64_t droppedFrames=0;
    bigsurf::CriticalTemperatureMailbox criticalTemperature;
    bigsurf::Error failure=bigsurf::Error::None;MldSink *sink=nullptr;
    bigsurf::Error startFailure=bigsurf::Error::NotReady;
    // The Wi-Fi transport is the sole product-reset authority. topResetLock is
    // shared by the private IRQ/poll workloop and the client workloop and guards
    // the transaction, its retained Bluetooth peer, and the terminal latch.
    // Peer messages and hardware waits run from snapshots after dropping it.
    bigsurf::cnvi::WifiResetTransaction topReset;
    IOService *topResetPeer=nullptr;
    bool topResetTerminal=false;
    bool uniqueTopResetPeer(IOService *&);
    bool prepareTopResetPeer();
    bool abortTopResetPeer();
    void releaseTopResetPeer();
    bool topResetRequired() const;
    bool topResetPrepared() const;
    bool topResetPendingCompletion() const;
    void recordTopReset(bigsurf::cnvi::HandshakeResult);
    bigsurf::cnvi::WifiResetTransaction::FatalObservation observeTopFatal(uint32_t,uint32_t);
    bool performAcpiProductReset();
    // Linux iwl_pcie_irq_msix_handler / iwl_pcie_irq_rx_msix_handler
    // (drivers/net/wireless/intel/iwlwifi/pcie/gen1_2/rx.c) services RX and
    // command completions from MSI-X + NAPI without a polling timer. Before the
    // first MSI-X or MSI vector arrives, or when IOPCIFamily falls back to
    // masked polling, pollTimer runs every 1 ms. Once messaged interrupt
    // delivery is verified, pollTimer drops to a 5 s missed-interrupt safety net
    // that checks host DRAM closedRb only and touches no BAR0 MMIO register
    // unless unconsumed RX work is waiting (#1041). Guarded by `lock`.
    static constexpr unsigned kFastPollMS=1,kVerifiedPollWatchdogMS=5000;
    IrqMode irqMode=IrqMode::PollFallback,activeIrqMode=IrqMode::PollFallback;
    int interruptIndex=-1;uint8_t msixCap=0,msiCap=0;uint32_t msixTable=0;
    uint64_t interruptCount=0;
    // A fault handed to the sink clears `failure`; the epoch stays faulted.
    bool dispatching=false,suppressData=false,faultReported=false,msiEnabled=false,interruptVerified=false;
    unsigned pollDelayMS() const {return msiEnabled && interruptVerified?kVerifiedPollWatchdogMS:kFastPollMS;}
    struct Wait {bigsurf::CommandId id={};uint64_t generation=0;bool active=false,done=false;uint16_t length=0;uint8_t data[4096]={};} wait;
    uint32_t read(uint32_t);void write(uint32_t,uint32_t);void write8(uint32_t,uint8_t);
    void selectInterruptMode();bool verifyRegisteredInterrupt();
    bool processRxLocked();void queueNotification(bigsurf::CommandId,bigsurf::Bytes);
    bool prepareFirmwareImage();
    bool bootOnce(bool &noMemory);
    void activateTransport();
    bool bootFirmware();
    static void interruptAction(OSObject *,IOInterruptEventSource *,int);
    static void pollAction(OSObject *,IOTimerEventSource *);
    static void dispatchAction(OSObject *,IOTimerEventSource *);
public:
    bool openDevice(IOPCIDevice *,IOWorkLoop *,MldSink *,OSDictionary *);
    void beginFirmwareStart();
    void finishFirmwareStart();
    be201::StartCounters &firmwareStartCounters() {return startCounters;}
    bool startFirmwareOnce();
    bool devicePresent() const {return pci && pci->configRead16(0)!=UINT16_MAX;}
    bool startFirmware();
    // Called on the client workloop command gate (or from closeDevice teardown)
    // without `lock` or `topResetLock` held; never arrives before openDevice()
    // or after closeDevice(). May sleep synchronously inside BigSurfBluetooth::
    // message while Bluetooth releases mappings or restarts firmware. Releases
    // Bluetooth's matching generation after Wi-Fi initialization or a failed
    // reset. An acknowledged ACPI Abort permits a local firmware retry.
    bool finishTopReset(bool wifiReady);
    // Called on the client workloop command gate or from closeDevice(), without
    // `lock` or `topResetLock` held; may sleep synchronously on peer Abort.
    // Retains an unprepared Required transaction for a later recovery attempt
    // while aborting any Prepared peer ownership before parking or teardown.
    bool abandonTopResetAttempt();
    // Called on the client workloop command gate without `lock` or `topResetLock`
    // held; never arrives before openDevice() or after closeDevice(). Verifies a
    // unique active Bluetooth peer on the same CNVi package before arming a
    // voluntary driver-requested TOP-reset generation (#528).
    bigsurf::Error requestTopReset();
    // Called on the client workloop command gate without `lock` or `topResetLock`
    // held; may sleep synchronously on peer Abort. Releases any Prepared peer and
    // clears an unexecuted voluntary driver request unless a hardware TOP fatal
    // took ownership of the generation.
    bool cancelDriverTopReset();
    // Called on the client workloop command gate during attachFirmware() before
    // spending a finite retry attempt on a boot-time TOP_FATAL_ERR (#870/#528);
    // sleeps in 10 ms increments up to timeoutMs waiting for BigSurfBluetooth to
    // publish on the shared CNVi package.
    bool waitTopResetPeer(unsigned timeoutMs);
    bool lastTopResetJointSucceeded() const;
    bool hasPendingTopResetRequest() const {return topResetRequired();}
    bool topResetFailed() const;
    bool topResetHandshakeFailed() const;
    // After a firmware SW error: read 16 words of the UMAC (TLV 54) or LMAC
    // (TLV 55) error table through HBUS_TARG_MEM, as Linux fw/dump.c does.
    bool readErrorTable(bool umac,uint32_t (&words)[16]);
    bigsurf::Error firmwareStartError() const {return startFailure;}
    bool stopAndQuiesce();
    void closeDevice();
    bigsurf::Error send(bigsurf::CommandId,bigsurf::Bytes,uint8_t *,size_t &,unsigned timeoutMs=1000,uint8_t fallback=99);
    bool armNotification(bigsurf::CommandId);
    bigsurf::Error waitNotification(uint8_t *,size_t &,unsigned timeoutMs=2000);
    bool hardwareAddress(uint8_t (&)[6]);
    IOMapper *deviceMapper() const {return dma.mapper;}
    bool kickTx(unsigned queue,uint16_t pointer);
    // Only on the client workloop gate. Used by a bounded synchronous control
    // TX barrier; callbacks run without the transport lock, as in timer dispatch.
    bool dispatchPending();
    bool consumeThermalFault();
    bool suppressRxData(bool);
    const be201::ResourceLimits &resourceLimits() const {return limits;}
    const bigsurf::CommandVersions &commandVersions() const {return versions;}
    const be201::AntennaCapabilities &antennaCapabilities() const { return antenna; }
    const be201::Alive &aliveInfo() const {return alive;}
    bool forcedUrm() const {return stepUrm;}
    uint64_t generation() const {return commands.generation;}
    bool isRunning() const {return running;}
    // A failed hardware stop retains device-visible mappings until a later
    // stop is confirmed; startFirmware() refuses while this is true.
    bool dmaQuarantined() const {return !running && dma.exposed;}
    void free() override;
};
