// SPDX-License-Identifier: BSD-3-Clause
#include "MldTransport.hpp"
#include "DmaStop.hpp"
#include "PlatformFirmware.hpp"
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/OSByteOrder.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
using namespace bigsurf;
OSDefineMetaClassAndStructors(MldTransport,IOService)

namespace {
// IOPCIFamilyDefinitions.h getInterruptType bits. IOPCIFamily keeps the MSI bit
// set in MSI-X mode, so only kInterruptTypePCIMessagedX identifies MSI-X.
constexpr uint32_t kInterruptTypePCIMessaged=0x00010000U,kInterruptTypePCIMessagedX=0x00020000U;

// IOPCIDevice::configureInterrupts is public KPI in the macOS SDK and in
// IOPCIFamily-726.100.6 IOPCIDevice.h (reserved slot 3), while the pinned
// MacKernelSDK header still declares that slot as _RESERVEDIOPCIDevice3. Both
// headers place extendedFindPCICapability at x86_64 vtable byte offset 2392 and
// configureInterrupts in the next slot (2400). Dispatch through that slot only
// while the header preserves the verified layout (matching BigSurfBluetooth).
IOReturn configurePCIInterrupts(IOPCIDevice *device,uint32_t type,uint32_t required,uint32_t requested) {
    using Find=UInt32 (IOPCIDevice::*)(UInt32,IOByteCount *);
    using Configure=IOReturn (*)(IOPCIDevice *,UInt32,UInt32,UInt32,IOOptionBits);
    const Find find=&IOPCIDevice::extendedFindPCICapability;
    uintptr_t member[2]={};
    static_assert(sizeof(find)==sizeof(member),"Itanium member function pointer");
    memcpy(member,&find,sizeof(member));
    if(member[0]!=2392+1 || member[1])return kIOReturnUnsupported;
    void *const *vtable=*reinterpret_cast<void *const *const *>(device);
    const auto configure=reinterpret_cast<Configure>(vtable[2392/sizeof(void *)+1]);
    return configure(device,type,required,requested,0);
}
}

uint32_t MldTransport::read(uint32_t offset) {return bar?OSReadLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()),offset):UINT32_MAX;}
void MldTransport::write(uint32_t offset,uint32_t value) {
    if(bar){OSWriteLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()),offset,value);OSSynchronizeIO();}
}
void MldTransport::write8(uint32_t offset,uint8_t value) {
    if(bar){*reinterpret_cast<volatile uint8_t *>(bar->getVirtualAddress()+offset)=value;OSSynchronizeIO();}
}

// Selects single-vector MSI-X, single-vector MSI, or masked-poll fallback before
// any getInterruptType or IOInterruptSpecifiers read freezes IOPCIBridge's lazy
// specifier allocation (IOPCIFamily-726.100.6 IOPCIBridge.cpp:resolveInterrupts).
// On 8086:a840 (PCI class 0x0280 with INTx + MSI + MSI-X), index 0 is legacy INTx
// and IOPCIBridge defaults to plain MSI unless configureInterrupts(MessagedX,1,1)
// runs first (#1041). Never fails openDevice(): any refusal or bounds mismatch
// degrades cleanly to MSI or PollFallback.
void MldTransport::selectInterruptMode() {
    irqMode=IrqMode::PollFallback;activeIrqMode=IrqMode::PollFallback;
    interruptIndex=-1;msixCap=0;msiCap=0;msixTable=0;
    pci->findPCICapability(0x11,&msixCap);
    pci->findPCICapability(0x05,&msiCap);
    const IOReturn msixResult=msixCap?configurePCIInterrupts(pci,kInterruptTypePCIMessagedX,1,1):kIOReturnNotFound;
    setProperty("MSIXConfigureResult",static_cast<uint32_t>(msixResult),32);
    if(msixResult!=kIOReturnSuccess && msiCap)
        (void)configurePCIInterrupts(pci,kInterruptTypePCIMessaged,1,1);
    int msixIndex=-1,msiIndex=-1;
    for(int i=0;i<32;++i) {
        int type=0;
        if(pci->getInterruptType(i,&type)!=kIOReturnSuccess)break;
        const uint32_t flags=static_cast<uint32_t>(type);
        if(msixIndex<0 && (flags&kInterruptTypePCIMessagedX))msixIndex=i;
        else if(msiIndex<0 && (flags&kInterruptTypePCIMessaged) && !(flags&kInterruptTypePCIMessagedX))msiIndex=i;
    }
    if(msixIndex>=0 && msixCap) {
        const uint16_t control=pci->configRead16(msixCap+2);
        const uint32_t tableSize=(control&0x7ffU)+1U;
        msixTable=pci->configRead32(msixCap+4);
        setProperty("MSIXTableSize",tableSize,32);
        setProperty("MSIXTableOffsetBIR",msixTable,32);
        auto *specifiers=OSDynamicCast(OSArray,pci->getProperty("IOInterruptSpecifiers"));
        auto *specifier=specifiers?OSDynamicCast(OSData,specifiers->getObject(static_cast<unsigned>(msixIndex))):nullptr;
        if(!specifier || specifier->getLength()<sizeof(uint32_t)) {
            setProperty("MSIXFallbackReason","msix-source-missing");
        } else {
            // IOPCIMessagedInterruptController::enableVector / disableVectorHard
            // (IOPCIFamily-726.100.6:899-929) index msiTable with the controller-wide
            // vector number when numVectors == msiPhysVectors == 1. Accept MSI-X only
            // when that stray mask write lands inside the BAR0 MSI-X table.
            const uint32_t vector=OSReadLittleInt32(specifier->getBytesNoCopy(),0);
            setProperty("MSIXControllerVector",vector,32);
            const uint64_t tableOffset=msixTable&~7ULL,tableBytes=uint64_t(tableSize)*16ULL;
            const uint64_t barLength=bar?bar->getLength():0;
            if(vector>=tableSize) {
                setProperty("MSIXFallbackReason","msix-controller-vector-outside-table");
            } else if((msixTable&7U)!=0 || tableOffset>barLength || barLength-tableOffset<tableBytes) {
                setProperty("MSIXFallbackReason","msix-table-outside-mapped-bar");
            } else {
                irqMode=IrqMode::Msix;interruptIndex=msixIndex;return;
            }
        }
        interruptIndex=0;return;
    }
    if(msiIndex>=0) {
        irqMode=IrqMode::Msi;interruptIndex=msiIndex;return;
    }
    interruptIndex=0;
}

// Runs after loop->addEventSource(irq) and irq->disable() in openDevice().
// Registration invokes IOPCIMessagedInterruptController::enableDeviceMSI, which
// sets MSI-X Enable (bit 15) and kIOPCICommandBusLead (bit 2 of PCI Command).
// Verify MSI-X Enable and clear Bus Master Enable until bootFirmware() enables
// bus mastering right before context publication (FirmwareBoot.cpp:48,170).
bool MldTransport::verifyRegisteredInterrupt() {
    if(irqMode==IrqMode::Msix) {
        const uint16_t msixControl=pci->configRead16(msixCap+2);
        const bool msixOn=(msixControl&0xc000U)==0x8000U;
        const bool msiOn=msiCap && (pci->configRead16(msiCap+2)&1U)!=0;
        if(!msixOn || msiOn) {
            irqMode=IrqMode::PollFallback;
            setProperty("MSIXFallbackReason","msix-not-enabled-by-iopcifamily");
        }
    }
    if(pci->configRead16(kIOPCIConfigCommand)&4) {
        pci->setBusMasterEnable(false);
        if(pci->configRead16(kIOPCIConfigCommand)&4) {
            setProperty("Stage","post-irq-bus-master-disable-failed");
            return false;
        }
    }
    return true;
}

bool MldTransport::openDevice(IOPCIDevice *device,IOWorkLoop *workloop,MldSink *receiver,OSDictionary *properties) {
    // A private property table: init(properties) would retain the controller's
    // live dictionary and mutate it under this entry's lock.
    if(!device || !workloop || !receiver || !properties || !init() ||
       !be201::target(device->configRead16(0),device->configRead16(2)))return false;
    static const char *const blobs[]={"FirmwareImage","PNVMImage"};
    for(const char *key:blobs)
        if(auto *blob=OSDynamicCast(OSData,properties->getObject(key)))setProperty(key,blob);
    // These belong to the controller personality too. bootFirmware() reads the
    // transport's private dictionary, so omitting them silently sends zero STEP
    // equalizer settings even when the personality supplies the Surface values.
    static const char *const stepKeys[]={"StepMailbox0","StepMailbox1"};
    for(const char *key:stepKeys)
        if(auto *number=OSDynamicCast(OSNumber,properties->getObject(key)))setProperty(key,number);
    pci=device;pci->retain();setProperty("CNViPCIProvider",pci);
    sink=receiver;clientLoop=workloop;clientLoop->retain();
    lock=IOLockAlloc();topResetLock=IOLockAlloc();loop=IOWorkLoop::workLoop();
    if(!lock || !topResetLock || !loop || !pci->open(this)){closeDevice();return false;}
    opened=true;
    if(pci->configRead16(4)&4){setProperty("Stage","preexisting-pci-dma-owner");closeDevice();return false;}
    memoryEnabled=!(pci->configRead16(4)&2);pci->setMemoryEnable(true);
    if(!(pci->configRead16(4)&2)){closeDevice();return false;}
    bar=pci->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if(!bar || bar->getLength()<0x3000){closeDevice();return false;}
    dma.mapper=IOMapper::copyMapperForDevice(pci);
    commandBuffers.mapper=commandFirst.mapper=dma.mapper;
    selectInterruptMode();
    const int sourceIndex=interruptIndex>=0?interruptIndex:0;
    setProperty("InterruptSourceIndex",static_cast<uint32_t>(sourceIndex),32);
    irq=IOInterruptEventSource::interruptEventSource(this,interruptAction,pci,sourceIndex);
    pollTimer=IOTimerEventSource::timerEventSource(this,pollAction);
    dispatchTimer=IOTimerEventSource::timerEventSource(this,dispatchAction);
    if(!irq || !pollTimer || !dispatchTimer){closeDevice();return false;}
    irqAdded=loop->addEventSource(irq)==kIOReturnSuccess;
    pollAdded=loop->addEventSource(pollTimer)==kIOReturnSuccess;
    dispatchAdded=clientLoop->addEventSource(dispatchTimer)==kIOReturnSuccess;
    if(!irqAdded || !pollAdded || !dispatchAdded){closeDevice();return false;}
    irq->disable();
    if(!verifyRegisteredInterrupt()){closeDevice();return false;}
    return true;
}

bool MldTransport::prepareFirmwareImage() {
    startFailure=Error::NotReady;
    if(!pci || running || dma.exposed)return false;
    if(!devicePresent()){startFailure=Error::DeviceGone;return false;}
    startFailure=Error::Invalid;
    auto *image=OSDynamicCast(OSData,getProperty("FirmwareImage"));
    if(!image)return false;
    const auto *p=static_cast<const uint8_t *>(image->getBytesNoCopy());
    const size_t n=image->getLength();be201::Image parsed;
    if(be201::inspect(p,n,parsed)!=be201::Result::Valid)return false;
    antenna = parsed.antenna;
    limits = parsed.limits;
    for(size_t pos=88;pos<n;) {
        const uint32_t type=u32(p+pos),len=u32(p+pos+4);pos+=8;
        if(type==48) {
            versions={p+pos,len/4};
            setProperty("FirmwareCommandVersions",const_cast<uint8_t *>(p+pos),len);
        }
        pos+=(size_t(len)+3)&~size_t(3);
    }
    setProperty("FirmwareStationLimit",limits.stations,32);
    setProperty("FirmwareLinkLimit",limits.links,32);
    setProperty("FirmwareBeaconLimit",limits.beacons,32);
    setProperty("FirmwareMulticastKeyLimit",limits.multicastKeys,32);
    return true;
}
void MldTransport::beginFirmwareStart() {startAttempt=0;startCaptured=false;}
void MldTransport::finishFirmwareStart() {
    setProperty("FirmwareStartAttempts",startCounters.attempts,32);
    setProperty("FirmwareStartRetries",startCounters.retries,32);
    if(pci) {
        pci->setProperty("BigSurfWiFiFirmwareStartAttempts",startCounters.attempts,32);
        pci->setProperty("BigSurfWiFiFirmwareStartRetries",startCounters.retries,32);
    }
}
void MldTransport::releaseTopResetPeer() {
    IOService *peer=nullptr;
    if(topResetLock)IOLockLock(topResetLock);
    peer=topResetPeer;topResetPeer=nullptr;
    if(topResetLock)IOLockUnlock(topResetLock);
    if(peer)peer->release();
}
bool MldTransport::topResetRequired() const {
    if(!topResetLock)return false;
    IOLockLock(topResetLock);const bool required=topReset.required();IOLockUnlock(topResetLock);return required;
}
bool MldTransport::topResetPrepared() const {
    if(!topResetLock)return false;
    IOLockLock(topResetLock);const bool prepared=topReset.prepared();IOLockUnlock(topResetLock);return prepared;
}
bool MldTransport::topResetPendingCompletion() const {
    if(!topResetLock)return false;
    IOLockLock(topResetLock);const bool hasPendingCompletion=topReset.pendingCompletion();IOLockUnlock(topResetLock);return hasPendingCompletion;
}
void MldTransport::recordTopReset(bigsurf::cnvi::HandshakeResult result) {
    if(!topResetLock)return;
    IOLockLock(topResetLock);topReset.record(result);IOLockUnlock(topResetLock);
}
bool MldTransport::topResetFailed() const {
    if(!topResetLock)return false;
    IOLockLock(topResetLock);const bool terminal=topResetTerminal;IOLockUnlock(topResetLock);return terminal;
}
bool MldTransport::topResetHandshakeFailed() const {
    if(!topResetLock)return false;
    IOLockLock(topResetLock);const bool failed=topResetTerminal || !topReset.allowsFirmwareRetry();IOLockUnlock(topResetLock);return failed;
}
bool MldTransport::uniqueTopResetPeer(IOService *&peer) {
    peer=nullptr;
    OSDictionary *matching=IOService::serviceMatching("BigSurfBluetooth");
    OSIterator *services=matching?IOService::getMatchingServices(matching):nullptr;
    if(matching)matching->release();
    if(!services)return false;
    bool ambiguous=false;
    while(auto *service=OSDynamicCast(IOService,services->getNextObject())) {
        auto *candidate=OSDynamicCast(IOPCIDevice,service->getProvider());
        if(!bigsurf::cnvi::sameCnviPackage(pci,candidate))continue;
        if(service->isInactive() || peer){ambiguous=true;continue;}
        service->retain();peer=service;
    }
    services->release();
    if(ambiguous && peer){peer->release();peer=nullptr;}
    return peer!=nullptr && !ambiguous;
}
bool MldTransport::prepareTopResetPeer() {
    uint64_t generation=0,token=0;
    IOLockLock(topResetLock);
    if(!topReset.required()) {const bool prepared=topReset.prepared();IOLockUnlock(topResetLock);return prepared;}
    generation=topReset.generation();token=topReset.token();
    IOService *stale=topResetPeer;topResetPeer=nullptr;
    IOLockUnlock(topResetLock);
    if(stale)stale->release();

    IOService *service=nullptr;
    if(!uniqueTopResetPeer(service)) {
        setProperty("TopResetBluetoothHandoff","peer-not-unique");
        return false;
    }
    bigsurf::cnvi::Message message;
    message.operation=bigsurf::cnvi::Operation::Prepare;
    message.generation=generation;message.token=token;
    message.wifiPci=reinterpret_cast<uintptr_t>(pci);
    const IOReturn result=service->message(bigsurf::cnvi::MessageType,this,&message);
    setProperty("TopResetBluetoothPrepare",static_cast<uint32_t>(result),32);
    if(result!=kIOReturnSuccess) {service->release();return false;}
    // Re-scan after admission. A service that appeared during the first scan
    // makes the package ambiguous and must abort the prepared generation.
    IOService *verified=nullptr;
    const bool unique=uniqueTopResetPeer(verified) && verified==service;
    if(verified)verified->release();

    IOLockLock(topResetLock);
    const bool current=unique && topReset.required() && topReset.generation()==generation &&
                       topReset.token()==token && !topReset.secondFatal();
    if(current) {topResetPeer=service;service=nullptr;topReset.markPrepared(true);}
    else if(topReset.secondFatal())topResetTerminal=true;
    IOLockUnlock(topResetLock);
    if(!current) {
        message.operation=bigsurf::cnvi::Operation::Abort;
        service->message(bigsurf::cnvi::MessageType,this,&message);
        service->release();setProperty("TopResetBluetoothHandoff",unique?"generation-changed":"peer-changed");return false;
    }
    setProperty("TopResetBluetoothHandoff","prepared");
    return true;
}
bool MldTransport::abortTopResetPeer() {
    uint64_t generation=0,token=0;IOService *peer=nullptr;
    IOLockLock(topResetLock);
    if(!topReset.prepared()){IOLockUnlock(topResetLock);return true;}
    generation=topReset.generation();token=topReset.token();peer=topResetPeer;if(peer)peer->retain();
    IOLockUnlock(topResetLock);

    bool aborted=false;
    if(peer) {
        bigsurf::cnvi::Message message;
        message.operation=bigsurf::cnvi::Operation::Abort;
        message.generation=generation;message.token=token;
        message.wifiPci=reinterpret_cast<uintptr_t>(pci);
        const IOReturn result=peer->message(bigsurf::cnvi::MessageType,this,&message);
        setProperty("TopResetBluetoothAbort",static_cast<uint32_t>(result),32);
        aborted=result==kIOReturnSuccess;
    }
    IOLockLock(topResetLock);
    IOService *owned=nullptr;
    if(topReset.prepared() && topReset.generation()==generation && topReset.token()==token) {
        owned=topResetPeer;topResetPeer=nullptr;topReset.markPrepareFailed();
        if(!aborted || topReset.secondFatal())topResetTerminal=true;
    } else aborted=false;
    IOLockUnlock(topResetLock);
    if(owned)owned->release();if(peer)peer->release();
    return aborted;
}
bool MldTransport::finishTopReset(bool wifiReady) {
    uint64_t generation=0,token=0;IOService *peer=nullptr;
    bigsurf::cnvi::HandshakeResult resetResult=bigsurf::cnvi::HandshakeResult::NotRequested;
    bool peerPrepared=false;
    IOLockLock(topResetLock);
    if(!topReset.pendingCompletion()){IOLockUnlock(topResetLock);return wifiReady;}
    generation=topReset.generation();token=topReset.token();resetResult=topReset.result();
    peerPrepared=topReset.peerPrepared();peer=topResetPeer;if(peer)peer->retain();
    IOLockUnlock(topResetLock);

    const bool productComplete=bigsurf::cnvi::productResetCompleted(resetResult);
    const bool followerYielded=resetResult==bigsurf::cnvi::HandshakeResult::Follower;
    bool bluetoothReady=false,peerReleased=false;
    if(peerPrepared && peer) {
        bigsurf::cnvi::Message message;
        message.operation=productComplete?bigsurf::cnvi::Operation::Complete:bigsurf::cnvi::Operation::Abort;
        message.generation=generation;message.token=token;
        message.wifiPci=reinterpret_cast<uintptr_t>(pci);
        message.productResetComplete=productComplete;message.wifiReady=wifiReady;
        const IOReturn result=peer->message(bigsurf::cnvi::MessageType,this,&message);
        setProperty(productComplete?"TopResetBluetoothComplete":"TopResetBluetoothAbort",static_cast<uint32_t>(result),32);
        peerReleased=result==kIOReturnSuccess;
        bluetoothReady=productComplete && peerReleased && message.bluetoothReady;
    }

    IOLockLock(topResetLock);
    const bool current=topReset.pendingCompletion() && topReset.generation()==generation && topReset.token()==token;
    const bool secondFatal=current && topReset.secondFatal();
    IOService *owned=nullptr;bool usable=false,jointSuccess=false;
    if(current) {
        owned=topResetPeer;topResetPeer=nullptr;
        // iwl_trans_pcie_reset selects a function reset when ME is present.
        // iwl_trans_pcie_call_reset also falls back locally on ACPI failure.
        // Here Bluetooth must acknowledge Abort before that local boot.
        const bool localFallback=peerReleased && (resetResult==bigsurf::cnvi::HandshakeResult::AcpiFailed ||
                                                  resetResult==bigsurf::cnvi::HandshakeResult::Unsupported);
        topResetTerminal=secondFatal || (!productComplete && !localFallback &&
                                         !(followerYielded && (!peerPrepared || peerReleased)));
        usable=topReset.finish(wifiReady);
        jointSuccess=usable && productComplete && wifiReady && bluetoothReady && !secondFatal;
        topReset.setLastJointResult(jointSuccess);
    } else {
        topResetTerminal=true;
        topReset.setLastJointResult(false);
    }
    IOLockUnlock(topResetLock);
    if(owned)owned->release();if(peer)peer->release();

    setProperty("TopResetProductResetComplete",productComplete);
    setProperty("TopResetWifiReady",wifiReady);
    setProperty("TopResetBluetoothReady",bluetoothReady);
    setProperty("TopResetSecondFatal",secondFatal);
    setProperty("TopResetJointResult",jointSuccess);
    return current && usable;
}
bool MldTransport::abandonTopResetAttempt() {
    return !topResetPrepared() || abortTopResetPeer();
}
bool MldTransport::performAcpiProductReset() {
    return bigsurf::performAcpiProductReset(pci,this);
}
bool MldTransport::lastTopResetJointSucceeded() const {
    if(!topResetLock)return false;
    IOLockLock(topResetLock);
    const bool ok=!topResetTerminal && topReset.lastJointResult();
    IOLockUnlock(topResetLock);
    return ok;
}
bool MldTransport::waitTopResetPeer(unsigned timeoutMs) {
    if(!topResetRequired())return true;
    for(unsigned waited=0;;waited+=10) {
        IOService *peer=nullptr;
        const bool ready=uniqueTopResetPeer(peer);
        if(peer)peer->release();
        if(ready)return true;
        if(waited>=timeoutMs || !topResetRequired() || topResetFailed())return false;
        IOSleep(10);
    }
}
Error MldTransport::requestTopReset() {
    if(!topResetLock || dmaQuarantined())return Error::NotReady;
    IOLockLock(topResetLock);
    const bool terminal=topResetTerminal;
    const bool busy=!terminal && topReset.state()!=bigsurf::cnvi::WifiResetTransaction::State::Idle;
    IOLockUnlock(topResetLock);
    if(terminal)return Error::NotReady;
    if(busy)return Error::Busy;

    IOService *peer=nullptr;
    const bool hasPeer=uniqueTopResetPeer(peer);
    if(peer)peer->release();
    if(!hasPeer) {
        setProperty("TopResetBluetoothHandoff","peer-not-unique");
        return Error::NotReady;
    }

    IOLockLock(topResetLock);
    const bool nowTerminal=topResetTerminal;
    const bool requested=!nowTerminal && topReset.request();
    IOLockUnlock(topResetLock);
    if(!requested)return nowTerminal?Error::NotReady:Error::Busy;
    setProperty("TopResetRequested",true);
    setProperty("TopResetSource","driver");
    return Error::None;
}
bool MldTransport::cancelDriverTopReset() {
    if(!abandonTopResetAttempt())return false;
    if(!topResetLock)return false;
    IOLockLock(topResetLock);
    const bool cancelled=!topResetTerminal && topReset.cancelDriverRequest();
    IOLockUnlock(topResetLock);
    if(cancelled)setProperty("TopResetRequested",false);
    return cancelled;
}
bigsurf::cnvi::WifiResetTransaction::FatalObservation MldTransport::observeTopFatal(uint32_t cause,uint32_t hw) {
    IOLockLock(topResetLock);const auto observed=topReset.observe(cause,hw);IOLockUnlock(topResetLock);
    if(observed==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested) {
        setProperty("TopResetRequested",true);
        setProperty("TopResetSource","hardware-top-fatal");
        setProperty("TopResetFatalCause",cause,32);setProperty("TopResetFatalHwCause",hw,32);
    } else if(observed==bigsurf::cnvi::WifiResetTransaction::FatalObservation::DuringActive) {
        setProperty("TopResetSecondFatal",true);
        setProperty("TopResetSecondFatalCause",cause,32);setProperty("TopResetSecondFatalHwCause",hw,32);
    }
    return observed;
}
bool MldTransport::bootOnce(bool &noMemory) {
    ++startAttempt;
    startFailure=Error::Firmware;
    if(topResetFailed()){startFailure=Error::NotReady;return false;}
    bool waitFollower=false;
    if(topResetLock) {
        IOLockLock(topResetLock);
        waitFollower=topReset.consumeFollowerWait();
        IOLockUnlock(topResetLock);
    }
    if(waitFollower) {
        // Linux iwl_trans_restart_wk (iwl-trans.c:198,208-211) waits
        // IWL_TRANS_TOP_FOLLOWER_WAIT (180 ms) after a Bluetooth-led CNVi TOP
        // reset before reprobing Wi-Fi hardware.
        setProperty("Stage","waiting-bluetooth-top-follower");
        IOSleep(bigsurf::cnvi::TopFollowerWaitMs);
    }
    if(topResetRequired() && !prepareTopResetPeer()){startFailure=Error::Busy;return false;}
    // Buffers are copied command payloads with dedicated bidirectional TB0s.
    // Reuse persistent page pools across standby/restart cycles; allocate
    // 4 KiB pages on first boot (256 payload pages + 4 TB0 pages, 64 slots/page).
    if(commandBuffers.allocated())commandBuffers.zero();
    else if(!commandBuffers.allocate(256)){
        noMemory=true;startFailure=Error::NoMemory;if(topResetPrepared())abortTopResetPeer();return false;
    }
    if(commandFirst.allocated())commandFirst.zero();
    else if(!commandFirst.allocate(4)){
        noMemory=true;startFailure=Error::NoMemory;if(topResetPrepared())abortTopResetPeer();return false;
    }
    // A new epoch starts only when a validated firmware image is about to be
    // booted. It is not advanced by rejected starts or stop/no-op calls.
    dmaStopObservability.beginFirmwareEpoch();
    setProperty("FirmwareEpoch",dmaStopObservability.firmwareEpoch,64);
    setProperty("DmaStopReason",static_cast<uint32_t>(dmaStopObservability.reason),32);
    stopping=false;failure=Error::None;faultReported=false;bootDmaNoMemory=false;
    replyMismatch=errorCause=errorHwCause=0;recentCount=0;commands.reset();
    const bool booted=bootFirmware();
    if(!booted && bootDmaNoMemory)noMemory=true;
    if(!booted && topResetPrepared())abortTopResetPeer();
    return booted;
}
// Programs BE201 host interrupt routing after bootFirmware() finishes polled
// ALIVE and PNVM bring-up. In MSI-X mode, matches Linux iwl_pcie_conf_msix_hw
// (drivers/net/wireless/intel/iwlwifi/pcie/gen1_2/trans.c:1049-1182): switches
// UREG_CHICK (0xd05c00) from UREG_CHICK_MSI_ENABLE to UREG_CHICK_MSIX_ENABLE
// under MAC access, routes RX queue 0 (CSR_MSIX_RX_IVAR(0), 0x2880) and
// causes_list_common + causes_list_bz (CSR_MSIX_IVAR, 0x2890..) to vector 0
// with MSIX_NON_AUTO_CLEAR_CAUSE (0x80), clears CSR_MSIX_AUTOMASK_ST_AD bit 0,
// unmasks CSR_MSIX_FH_INT_MASK_AD (0x2804) and CSR_MSIX_HW_INT_MASK_AD (0x280c)
// (0 = unmasked, 1 = masked), enables irq, and verifies BAR0 MSI-X entry 0 is
// unmasked. Any MAC-grab or entry-0 mask failure degrades cleanly to masked
// polling without failing Wi-Fi.
void MldTransport::activateTransport() {
    struct PrphIO {
        MldTransport *self;
        uint32_t read(uint32_t reg) {return self->read(reg);}
        void write(uint32_t reg,uint32_t value) {self->write(reg,value);}
        void delay(unsigned us) {IODelay(us);}
    } prphIo{this};
    IrqMode effective=irqMode;
    if(effective==IrqMode::Msix) {
        write(0xc,0);write(0x2804,UINT32_MAX);write(0x280c,UINT32_MAX);
        if(!be201::macGrab(prphIo)) {
            be201::macRelease(prphIo);
            setProperty("MSIXFallbackReason","mac-grab-failed");
            effective=IrqMode::PollFallback;
        } else {
            be201::prphWrite(prphIo,0xd05c00,(be201::prphRead(prphIo,0xd05c00)&~(1U<<24))|(1U<<25));
            be201::macRelease(prphIo);
            // RX queue 0 -> CSR_MSIX_RX_IVAR(0) (0x2880); FH non-RX causes ->
            // CSR_MSIX_IVAR(bit - 16) (0x2890..); HW causes -> CSR_MSIX_IVAR(bit + 16)
            // (0x28a0..); bit 25 (pre-BZ SW_ERR) remains unmapped and masked.
            static constexpr uint8_t fhBits[]={16,17,19,21};
            static constexpr uint8_t hwBits[]={0,1,2,3,5,6,7,8,26,27,29,30};
            constexpr uint8_t nonAutoClearVec0=0x80;
            write8(0x2880,nonAutoClearVec0);
            uint32_t fhUnmask=1U<<0,hwUnmask=0;
            for(uint8_t bit:fhBits) {
                write8(0x2890U+(bit-16U),nonAutoClearVec0);
                fhUnmask|=1U<<bit;
            }
            for(uint8_t bit:hwBits) {
                write8(0x2890U+16U+bit,nonAutoClearVec0);
                hwUnmask|=1U<<bit;
            }
            write(0x2810,1U);
            write(0x2804,~fhUnmask);
            write(0x280c,~hwUnmask);
            irq->enable();
            const uint32_t vectorControl=read((msixTable&~7U)+12U);
            setProperty("MSIXEntry0VectorControl",vectorControl,32);
            if(vectorControl==UINT32_MAX || (vectorControl&1U)) {
                irq->disable();
                write(0x2804,UINT32_MAX);write(0x280c,UINT32_MAX);
                if(be201::macGrab(prphIo))
                    be201::prphWrite(prphIo,0xd05c00,(be201::prphRead(prphIo,0xd05c00)&~(1U<<25))|(1U<<24));
                be201::macRelease(prphIo);
                setProperty("MSIXFallbackReason","msix-entry0-masked");
                effective=IrqMode::PollFallback;
            }
        }
    } else if(effective==IrqMode::Msi) {
        write(0x2804,UINT32_MAX);write(0x280c,UINT32_MAX);
        write(0xc,(1U<<31)|(1U<<29)|(1U<<25)|(1U<<5)|1U);
        irq->enable();
    } else {
        write(0xc,0);write(0x2804,UINT32_MAX);write(0x280c,UINT32_MAX);
    }
    const char *modeName=effective==IrqMode::Msix?"msix-with-poll-watchdog":
                         effective==IrqMode::Msi?"msi-with-poll-watchdog":"masked-poll-fallback";
    setProperty("InterruptMode",modeName);
    IOLockLock(lock);
    activeIrqMode=effective;
    msiEnabled=(effective==IrqMode::Msix || effective==IrqMode::Msi);
    interruptVerified=false;
    interruptCount=0;
    IOLockUnlock(lock);
    setProperty("InterruptDeliveryVerified",false);
    setProperty("InterruptCount",0ULL,64);
    publishDmaAudit(true);
    startFailure=Error::None;pollTimer->setTimeoutMS(kFastPollMS);
}
bool MldTransport::startFirmwareOnce() {
    if(!prepareFirmwareImage())return false;
    bool noMemory=false;
    if(bootOnce(noMemory)){activateTransport();return true;}
    startFailure=noMemory?Error::NoMemory:!devicePresent()?Error::DeviceGone:
                 (dmaQuarantined() || topResetHandshakeFailed())?Error::NotReady:startFailure;
    return false;
}
bool MldTransport::startFirmware() {
    if(!prepareFirmwareImage())return false;
    // Linux iwl_op_mode_mld_start (mld/mld.c:433-437) retries the whole load
    // (start_hw -> start_fw -> ALIVE) after iwl_mld_stop_fw; a device left
    // running by a kernel that panicked can fail the first start. Each attempt
    // starts from reset.
    struct Attempt {
        MldTransport *self;bool noMemory=false,stopped=true;
        explicit Attempt(MldTransport *owner):self(owner){}
        bool boot() {return self->bootOnce(noMemory);}
        bool stop() {
            stopped=self->stopAndQuiesce();
            // As in attachFirmware, each failed load releases its own peer
            // transaction before the follower delay or the next local boot.
            self->finishTopReset(false);
            return stopped && !noMemory && !self->topResetHandshakeFailed();
        }
        bool present() {return self->devicePresent();}
    } attempt{this};
    beginFirmwareStart();
    const bool started=be201::startWithRetry(attempt,startCounters);
    finishFirmwareStart();
    if(!started) {
        startFailure=attempt.noMemory?Error::NoMemory:!devicePresent()?Error::DeviceGone:
                     (!attempt.stopped || topResetHandshakeFailed())?Error::NotReady:startFailure;
        return false;
    }
    activateTransport();return true;
}
void MldTransport::publishDmaAudit(bool ranges) {
    setProperty("DmaAuditReleasedWhileMaster",dmaAudit.releasedWhileMaster,32);
    setProperty("DmaAuditTxQueueReleasedLive",dmaAudit.txQueueReleasedLive,32);
    setProperty("DmaAuditRxCompletionNotPosted",dmaAudit.rxCompletionNotPosted,32);
    setProperty("DmaAuditRxLengthOverBuffer",dmaAudit.rxLengthOverBuffer,32);
    if(!ranges)return;
    // This epoch's regions; the values stay after a stop for a later panic.
    DmaSpan span;
    dma.each([&](uint64_t bus,uint64_t size){span.add(bus,size);});
    commandBuffers.each([&](uint64_t bus,uint64_t size){span.add(bus,size);});
    commandFirst.each([&](uint64_t bus,uint64_t size){span.add(bus,size);});
    setProperty("DmaLowestAddress",span.lowest,64);setProperty("DmaEndAddress",span.end,64);
    setProperty("DmaRegions",span.regions,32);setProperty("DmaRegionsCrossing4G",span.crossing4G,32);
    setProperty("DmaRxBuffersAddress",dma.rxBuffers.pageBus(0),64);
}

Error MldTransport::send(CommandId id,Bytes payload,uint8_t *response,size_t &capacity,unsigned timeoutMs,uint8_t fallback) {
    if(!lock || !running || stopping || (!payload.data && payload.size))return Error::NotReady;
    if(!clientLoop->inGate())return Error::Invalid;
    if(payload.size>4084 || !timeoutMs || timeoutMs>10000)return Error::Invalid;
    id=wireCommand(id);
    if(!versions.supportsRuntimeCommand(id,fallback))return Error::Unsupported;
    IOLockLock(lock);
    if(failure!=Error::None){const auto error=failure;IOLockUnlock(lock);return error;}
    uint16_t sequence=0;Error result=commands.reserve(id,sequence);
    if(result!=Error::None){IOLockUnlock(lock);return result;}
    const unsigned slot=sequence&255;
    auto *buffer=commandBuffers.pageData(slot);
    auto *first=commandFirst.pageData(slot>>6)+(slot&63)*64;
    auto *tfd=static_cast<uint8_t *>(dma.commandRing.data())+slot*256;
    bzero(buffer,4096);bzero(first,64);responseLengths[slot]=0;
    // TLV command versions select/validate payload layouts. Linux WIDE_ID
    // carries no header-version bits; tx-gen2 takes those bits from cmd->id,
    // not from the firmware capability table. All runtime IDs here use zero.
    if(!encodeRuntimeCommand(buffer,4096,id,sequence,payload))result=Error::Invalid;
    const uint16_t total=static_cast<uint16_t>(payload.size+8),head=total<20?total:20;
    memcpy(first,buffer,head);
    if(result==Error::None && !encodeTfd(tfd,commandFirst.pageBus(slot>>6)+(slot&63)*64,head,
                                       commandBuffers.pageBus(slot)+head,total-head))result=Error::Invalid;
    if(result==Error::None){OSSynchronizeIO();write(0x460,commands.producer);}
    uint64_t deadline=0;
    clock_interval_to_deadline(timeoutMs,kMillisecondScale,&deadline);
    while(result==Error::None && !commands.slots[slot].done) {
        processRxLocked();
        if(failure!=Error::None){result=failure;break;}
        if(commands.slots[slot].done)break;
        // Drain RX after the last sleep, too. An ACK may already be in DMA
        // when the client regains the lock at the deadline.
        uint64_t now=0;
        clock_get_uptime(&now);
        if(now>=deadline)break;
        IOLockUnlock(lock);IOSleep(1);IOLockLock(lock);
        if(stopping || !running){result=Error::Cancelled;break;}
    }
    if(result==Error::None && !commands.slots[slot].done)result=Error::Timeout;
    if(result==Error::None)result=commands.slots[slot].error;
    if(result==Error::None) {
        const size_t size=responseLengths[slot];
        if(size>capacity || (size && !response))result=Error::Invalid;
        else {if(size)memcpy(response,commandResponses[slot],size);capacity=size;}
    }
    if(commands.slots[slot].done) {
        // A completed SEC_KEY command no longer needs plaintext key material
        // in host DMA memory. Never erase a still device-owned timed-out slot.
        if(id.group==SecurityKey.group && id.opcode==SecurityKey.opcode) {
            bzero(buffer,4096);bzero(first,64);
        }
        commands.release(sequence);
    }
    else {failure=result;dispatchTimer->setTimeoutMS(0);} // Quarantine until reset.
    IOLockUnlock(lock);return result;
}

void MldTransport::queueNotification(CommandId id,Bytes packet) {
    if(criticalTemperature.observe(id,packet)) {
        failure=Error::Thermal;dispatchTimer->setTimeoutMS(0);return;
    }
    // A key transition deliberately drops data until its RX marker is consumed.
    // Do this before queuing as well, so a busy AP cannot fill the callback queue
    // and prevent the critical key-fence notification from being enqueued.
    const bool peerLoss=disconnectMpdu(id,packet);
    if(suppressData && id.group==0 && id.opcode==0xc1 && !peerLoss){++droppedFrames;return;}
    if(wait.active && wait.generation==commands.generation && wait.id.group==id.group && wait.id.opcode==id.opcode) {
        if(wait.done || packet.size>sizeof(wait.data)){failure=Error::Firmware;return;}
        memcpy(wait.data,packet.data,packet.size);wait.length=static_cast<uint16_t>(packet.size);wait.done=true;return;
    }
    const unsigned next=(notifyWrite+1)&63;
    // RX data and reorder releases are droppable (the peer retransmits; the
    // host reorder safety net flushes a lost release). Keep 8 entries free
    // for TX completions, BA reclaims and control notifications, which would
    // otherwise fault the epoch when aggregated RX fills the queue.
    const bool droppable=id.group==0 && ((id.opcode==0xc1 && !peerLoss) || id.opcode==0xc2 || id.opcode==0xc3);
    if(droppable && ((notifyWrite-notifyRead)&63)>=56){++droppedFrames;return;}
    if(next==notifyRead || packet.size>4096){failure=Error::Firmware;dispatchTimer->setTimeoutMS(0);return;}
    auto &entry=notifications[notifyWrite];entry.id=id;entry.length=static_cast<uint16_t>(packet.size);
    memcpy(entry.bytes,packet.data,packet.size);notifyWrite=next;dispatchTimer->setTimeoutMS(0);
}
bool MldTransport::armNotification(CommandId id) {
    if(!clientLoop || !clientLoop->inGate() || !running)return false;
    IOLockLock(lock);const bool available=!wait.active;
    if(available){wait.id=id;wait.generation=commands.generation;wait.active=true;wait.done=false;wait.length=0;}
    IOLockUnlock(lock);return available;
}
Error MldTransport::waitNotification(uint8_t *out,size_t &capacity,unsigned timeoutMs) {
    if(!clientLoop || !clientLoop->inGate() || !timeoutMs || timeoutMs>10000)return Error::Invalid;
    IOLockLock(lock);Error result=Error::Timeout;
    if(!wait.active){IOLockUnlock(lock);return Error::Invalid;}
    for(unsigned i=0;i<timeoutMs;++i) {
        processRxLocked();
        if(!running || stopping || wait.generation!=commands.generation){result=Error::Cancelled;break;}
        if(failure!=Error::None){result=failure;break;}
        if(wait.done) {
            if(wait.length>capacity || (wait.length && !out))result=Error::Invalid;
            else {memcpy(out,wait.data,wait.length);capacity=wait.length;result=Error::None;}break;
        }
        IOLockUnlock(lock);IOSleep(1);IOLockLock(lock);
    }
    wait.active=false;IOLockUnlock(lock);return result;
}
bool MldTransport::hardwareAddress(uint8_t (&address)[6]) {
    for(unsigned source=0;source<2;++source) {
        const unsigned base=source?0x30:0x38;const uint32_t a=read(base),b=read(base+4);
        address[0]=a>>24;address[1]=a>>16;address[2]=a>>8;address[3]=a;
        address[4]=b>>8;address[5]=b;
        bool nonzero=false,notBroadcast=false;
        for(auto byte:address){nonzero|=byte!=0;notBroadcast|=byte!=255;}
        if(nonzero && notBroadcast && !(address[0]&1))return true;
    }return false;
}

bool MldTransport::processRxLocked() {
    if(!running || stopping || failure!=Error::None)return false;
    const unsigned initialRxRead=rxRead;
    // The transaction authority covers the cause sample as well as observe().
    // A finish that linearizes first sees a later fatal as a new generation;
    // a sample that linearizes first terminally marks the active generation.
    IOLockLock(topResetLock);
    const uint32_t fh=read(0x2800),cause=read(8),hw=read(0x2808);
    const bool deviceGone=fh==UINT32_MAX || cause==UINT32_MAX || hw==UINT32_MAX;
    const auto topFatal=deviceGone ?
        bigsurf::cnvi::WifiResetTransaction::FatalObservation::None:topReset.observe(cause,hw);
    IOLockUnlock(topResetLock);
    if(deviceGone){failure=Error::DeviceGone;return false;}
    // Linux iwl_pcie_irq_msix_handler (pcie/gen1_2/rx.c:2371-2380) qualifies
    // TOP_FATAL_ERR only from the MSI-X HW cause. Latch it before generic
    // firmware handling or write-one-to-clear acknowledgement.
    if(topFatal==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested) {
        setProperty("TopResetRequested",true);
        setProperty("TopResetSource","hardware-top-fatal");
        setProperty("TopResetFatalCause",cause,32);setProperty("TopResetFatalHwCause",hw,32);
    } else if(topFatal==bigsurf::cnvi::WifiResetTransaction::FatalObservation::DuringActive) {
        setProperty("TopResetSecondFatal",true);
        setProperty("TopResetSecondFatalCause",cause,32);setProperty("TopResetSecondFatalHwCause",hw,32);
    }
    // BZ SW error is bit 5 (SW_ERR_BZ); bit 25 is not an error on BZ.
    // MSIX_FH_INT_CAUSES_FH_ERR (bit 21 of 0x2800, rx.c:2384) also faults the epoch.
    constexpr uint32_t kMsixFhErr=1U<<21;
    if(bigsurf::cnvi::topFatal(cause,hw) || (fh&kMsixFhErr) || (cause&((1U<<29)|(1U<<5))) || (hw&((1U<<29)|(1U<<5)))) {
        errorCause=cause?cause:fh;errorHwCause=hw;failure=Error::Firmware;return false;
    }
    if(((cause|hw)&bigsurf::cnvi::ResetDoneBit)!=0) {
        // Linux iwl_trans_pcie_handle_reset_interrupt (pcie/gen1_2/rx.c:1878-1891):
        // an unsolicited RESET_DONE with CSR_IPC_STATE_RESET_TOP_FOLLOWER indicates
        // Bluetooth initiated a CNVi TOP reset; fault the running epoch and arm
        // the 180 ms follower wait before restarting Wi-Fi.
        const uint32_t ipc=read(0x110);
        if(ipc==UINT32_MAX){failure=Error::DeviceGone;return false;}
        if(bigsurf::cnvi::resetState(ipc)==bigsurf::cnvi::ResetState::TopFollower) {
            IOLockLock(topResetLock);topReset.noteFollowerReset();IOLockUnlock(topResetLock);
            setProperty("TopResetSource","bluetooth-top-follower");
            if(cause&bigsurf::cnvi::ResetDoneBit)write(8,bigsurf::cnvi::ResetDoneBit);
            if(hw&bigsurf::cnvi::ResetDoneBit)write(0x2808,bigsurf::cnvi::ResetDoneBit);
            errorCause=cause?cause:bigsurf::cnvi::ResetDoneBit;errorHwCause=hw;failure=Error::Firmware;
            return false;
        }
    }
    if(fh)write(0x2800,fh);
    // Linux iwl_pcie_irq_handler (pcie/gen1_2/rx.c:2066-2069) clears CSR_FH_INT_STATUS
    // (0x10) alongside CSR_INT (0x08) so plain MSI RX causes re-arm cleanly.
    if(cause){write(8,cause);if(cause&((1U<<31)|(1U<<3)))write(0x10,UINT32_MAX);}
    if(hw)write(0x2808,hw);
    OSSynchronizeIO();const unsigned closed=OSReadLittleInt16(dma.rxStatus.data(),0)&511;
    for(unsigned budget=0;rxRead!=closed && budget<512;++budget) {
        const auto *completion=static_cast<const uint8_t *>(dma.rxCompletion.data())+rxRead*4;
        unsigned id=u16(completion);
        if(!id || id>512 || !posted[id-1]){++dmaAudit.rxCompletionNotPosted;failure=Error::Firmware;return false;}
        if(completion[2]&1){++dmaAudit.rxLengthOverBuffer;failure=Error::Firmware;return false;}
        posted[id-1]=false;
        const auto *buffer=dma.rxBuffers.pageData(id-1);
        // AX210 and later carry one packet per receive buffer (Linux rx.c
        // breaks after the first); recycled buffers are never cleared.
        const uint32_t flags=u32(buffer);
        if(flags && flags!=0x55550000) {
            const size_t length=flags&0x3fff;
            if(length<4 || length>4092){if(length>4092)++dmaAudit.rxLengthOverBuffer;failure=Error::Firmware;return false;}
            CommandId cmd={buffer[5],buffer[4]};uint16_t seq=u16(buffer+6);
            recentPackets[recentCount++%16]=(uint32_t(cmd.group)<<24)|(uint32_t(cmd.opcode)<<16)|uint32_t(length-4);
            const Bytes data={buffer+8,length-4};
            // Only command-queue replies reclaim a command slot. TX_CMD responses
            // carry their data queue in the sequence (MLD no_reclaim_cmds).
            const bool reply=!(seq&0x8000) && !((seq>>8)&0x1f) && !(cmd.group==0 && cmd.opcode==0x1c);
            if(reply) {
                const unsigned slot=seq&255;
                if(commands.complete(seq,cmd,commands.generation,Error::None)) {
                    memcpy(commandResponses[slot],data.data,data.size);responseLengths[slot]=static_cast<uint16_t>(data.size);
                }else{
                    // Record the unmatched reply; the attach failure log reads it.
                    replyMismatch=(uint32_t(cmd.group)<<24)|(uint32_t(cmd.opcode)<<16)|seq;
                    failure=Error::Firmware;return false;
                }
            } else queueNotification(cmd,data);
        }
        OSWriteLittleInt16(dma.rxTransfer.data(),rxWrite*16,static_cast<uint16_t>(id));
        OSWriteLittleInt64(dma.rxTransfer.data(),rxWrite*16+8,dma.rxBuffers.pageBus(id-1));
        pending[pendingCount++]=id;rxWrite=(rxWrite+1)&511;rxRead=(rxRead+1)&511;
        if(pendingCount==8) {for(unsigned i=0;i<8;++i)posted[pending[i]-1]=true;pendingCount=0;OSSynchronizeIO();write(0x460,(512U<<16)|rxWrite);}
        if(failure!=Error::None)return false;
    }
    return failure==Error::None && (rxRead!=initialRxRead || fh!=0 || cause!=0 || hw!=0);
}
bool MldTransport::kickTx(unsigned queue,uint16_t pointer) {
    if(!lock || !clientLoop->inGate() || !queue || queue>=512)return false;
    IOLockLock(lock);const bool allowed=running && !stopping && failure==Error::None;
    if(allowed){OSSynchronizeIO();write(0x460,(queue<<16)|pointer);}
    IOLockUnlock(lock);return allowed;
}

// Runs on the private transport workloop when an MSI-X or MSI vector fires.
// Acquires `lock`, switches `pollTimer` from 1 ms startup polling to the 5 s
// watchdog on the first verified interrupt (publishing InterruptDeliveryVerified
// and InterruptCount once to avoid per-IRQ registry churn), drains RX/command
// completions without sleeping, and clears CSR_MSIX_AUTOMASK_ST_AD bit 0
// (iwl_pcie_clear_irq, internal.h:638) so vector 0 fires again.
void MldTransport::interruptAction(OSObject *owner,IOInterruptEventSource *,int) {
    auto *self=OSDynamicCast(MldTransport,owner);if(!self)return;
    IOLockLock(self->lock);
    ++self->interruptCount;
    if(self->msiEnabled && !self->interruptVerified) {
        self->interruptVerified=true;
        self->setProperty("InterruptDeliveryVerified",true);
        self->setProperty("InterruptCount",self->interruptCount,64);
        if(self->running && !self->stopping && self->pollTimer)
            self->pollTimer->setTimeoutMS(kVerifiedPollWatchdogMS);
    }
    (void)self->processRxLocked();
    if(self->activeIrqMode==IrqMode::Msix && self->running && !self->stopping && self->failure==Error::None)
        self->write(0x2810,1U);
    if(self->failure!=Error::None)self->dispatchTimer->setTimeoutMS(0);
    IOLockUnlock(self->lock);
}
// Runs on the private transport workloop: 1 ms when messaged interrupts are
// absent or not yet verified, 5 s missed-interrupt safety net once verified.
// Hardware sets CSR_MSIX_AUTOMASK_ST_AD (0x2810) only when delivering an MSI-X
// vector (iwl_pcie_clear_irq, pcie/gen1_2/internal.h:628-639), and interruptAction
// clears it after draining. Once verified, an idle tick reads host DRAM rxStatus
// only and makes zero BAR0 MMIO reads or writes so the BE201 PCIe link stays idle;
// if rxStatus shows unconsumed RX descriptors from a missed edge, processRxLocked()
// drains them and 0x2810 = 1U re-arms vector 0 (#1041).
void MldTransport::pollAction(OSObject *owner,IOTimerEventSource *) {
    auto *self=OSDynamicCast(MldTransport,owner);if(!self)return;
    IOLockLock(self->lock);
    bool progressed=false;
    if(self->running && !self->stopping && self->failure==Error::None) {
        if(!self->interruptVerified) {
            progressed=self->processRxLocked();
        } else {
            OSSynchronizeIO();
            const unsigned closed=OSReadLittleInt16(self->dma.rxStatus.data(),0)&511;
            if(self->rxRead!=closed)progressed=self->processRxLocked();
        }
    }
    if(self->activeIrqMode==IrqMode::Msix && self->running && !self->stopping && self->failure==Error::None &&
       (!self->interruptVerified || progressed))
        self->write(0x2810,1U);
    if(self->failure!=Error::None)self->dispatchTimer->setTimeoutMS(0);
    if(self->running && !self->stopping)self->pollTimer->setTimeoutMS(self->pollDelayMS());
    IOLockUnlock(self->lock);
}
void MldTransport::dispatchAction(OSObject *owner,IOTimerEventSource *) {
    if(auto *self=OSDynamicCast(MldTransport,owner))self->dispatchPending();
}
bool MldTransport::dispatchPending() {
    if(!sink || !clientLoop || !clientLoop->inGate() || dispatching)return false;
    auto *self=this;dispatching=true;
    for(unsigned budget=0;budget<64;++budget) {
        IOLockLock(self->lock);
        if(self->stopping || !self->running){IOLockUnlock(self->lock);break;}
        uint8_t critical[4];size_t criticalSize=0;
        if(self->criticalTemperature.take(critical,criticalSize)) {
            IOLockUnlock(self->lock);
            self->sink->notification(CriticalTemperatureNotification,{critical,criticalSize});break;
        }
        if(self->failure!=Error::None){const auto error=self->failure;self->failure=Error::None;self->faultReported=true;IOLockUnlock(self->lock);self->sink->transportFailed(error);break;}
        if(self->notifyRead==self->notifyWrite){IOLockUnlock(self->lock);break;}
        // The consumer advances only after the callback; producer cannot reuse
        // this entry while a callback may sleep to send a firmware command.
        const auto &entry=self->notifications[self->notifyRead];const auto generation=self->commands.generation;IOLockUnlock(self->lock);
        self->sink->notification(entry.id,{entry.bytes,entry.length});
        IOLockLock(self->lock);if(generation==self->commands.generation)self->notifyRead=(self->notifyRead+1)&63;IOLockUnlock(self->lock);
    }
    dispatching=false;return true;
}
bool MldTransport::consumeThermalFault() {
    if(!lock)return false;
    IOLockLock(lock);const bool pending=criticalTemperature.consumeFault();IOLockUnlock(lock);return pending;
}
bool MldTransport::suppressRxData(bool suppress) {
    if(!lock || !clientLoop || !clientLoop->inGate())return false;
    IOLockLock(lock);suppressData=suppress;IOLockUnlock(lock);return true;
}

bool MldTransport::stopAndQuiesce() {
    // Bluetooth is prepared by bootOnce only when the caller is executing the
    // product reset. Ordinary stop, exhausted recovery and teardown never hold
    // a peer generation while waiting for a future firmware start.
    if(lock)IOLockLock(lock);
    // A booted firmware with no detected or already-reported fault is live
    // (Linux IWL_TRANS_FW_STARTED/ALIVE) and gets the reset handshake below.
    const bool live=running && !stopping && failure==Error::None && !faultReported && dma.exposed;
    stopping=true;running=false;activeIrqMode=IrqMode::PollFallback;msiEnabled=false;interruptVerified=false;failure=Error::None;criticalTemperature.reset();
    const uint64_t totalInterrupts=interruptCount;
    setProperty("FirmwareRunning",false);
    setProperty("InterruptCount",totalInterrupts,64);
    if(lock)IOLockUnlock(lock);
    if(irq)irq->disable();if(pollTimer)pollTimer->cancelTimeout();
    if(dispatchTimer)dispatchTimer->cancelTimeout();
    if(lock)IOLockLock(lock);
    if(dma.exposed || hardwareTouched){write(0xc,0);write(0x2804,UINT32_MAX);write(0x280c,UINT32_MAX);}
    struct StopIO {
        MldTransport *self;
        uint32_t read(uint32_t reg){return self->read(reg);}
        void write(uint32_t reg,uint32_t value){self->write(reg,value);}
        bool observeFatal(uint32_t cause,uint32_t hw){return self->observeTopFatal(cause,hw)!=bigsurf::cnvi::WifiResetTransaction::FatalObservation::None;}
        void disablePciMaster(){if(self->pci)self->pci->setBusMasterEnable(false);}
        uint16_t pciCommand(){return self->pci?self->pci->configRead16(kIOPCIConfigCommand):UINT16_MAX;}
        void delay(unsigned us){if(us>=1000)IOSleep((us+999)/1000);else IODelay(us);}
    } io{this};
    // IRQ/poll/dispatch are stopped, so nothing else consumes these causes.
    const auto handshake=live?requestResetHandshake(io):ResetHandshake::Skipped;
    setProperty("LastStopResetHandshake",static_cast<uint32_t>(handshake),32);
    const auto stopped=stopBzDma(io,dma.exposed,hardwareTouched);
    const bool acknowledged=stopped.safe();
    dmaStopObservability.record(stopped);
    setProperty("FirmwareEpoch",dmaStopObservability.firmwareEpoch,64);
    setProperty("DmaStopReason",static_cast<uint32_t>(dmaStopObservability.reason),32);
    // These fields describe this invocation only. On a no-op the hardware
    // acknowledgement/PCI/reset evidence booleans are false, while mappings
    // may still be safe to release by the explicit no-hardware rule.
    setProperty("DmaStopAcknowledged",stopped.acknowledged);
    setProperty("PciBusMasterDisableVerified",stopped.pciDisabled);
    setProperty("DmaMappingsSafeToRelease",acknowledged);
    setProperty("StopResetIssued",stopped.resetIssued);
    // These fields retain evidence from the most recent actual hardware stop,
    // including a failed/quarantined stop, across subsequent no-op calls.
    setProperty("LastHardwareStopEvidenceAvailable",dmaStopObservability.hasHardwareStopEvidence);
    setProperty("LastHardwareStopEpoch",dmaStopObservability.lastHardwareStopEpoch,64);
    setProperty("LastHardwareStopAcknowledged",dmaStopObservability.lastHardwareStopAcknowledged);
    setProperty("LastHardwarePciBusMasterDisableVerified",dmaStopObservability.lastHardwarePciDisabled);
    setProperty("LastHardwareStopResetIssued",dmaStopObservability.lastHardwareResetIssued);
    dma.exposed=!acknowledged;
    if(acknowledged) {
        // Keep transport rings and page pools allocated across standby/restart
        // cycles (released only in closeDevice), matching Linux iwl_pcie_rx_alloc.
        commands.reset();notifyRead=notifyWrite=0;wait.active=false;suppressData=false;
    }
    publishDmaAudit(false);
    hardwareTouched=false;
    if(lock)IOLockUnlock(lock);
    return acknowledged;
}
void MldTransport::closeDevice() {
    stopAndQuiesce();
    if(!dma.exposed) {
        // Verify PCI bus master is off right before releasing DMA mappings (#676).
        if(dma.context.data() && pci && (pci->configRead16(kIOPCIConfigCommand)&4))++dmaAudit.releasedWhileMaster;
        dma.release();commandBuffers.release();commandFirst.release();
    }
    abandonTopResetAttempt();
    if(topResetPendingCompletion())finishTopReset(false);
    releaseTopResetPeer();
    if(irq){if(irqAdded)loop->removeEventSource(irq);irq->release();irq=nullptr;irqAdded=false;}
    if(pollTimer){if(pollAdded)loop->removeEventSource(pollTimer);pollTimer->release();pollTimer=nullptr;pollAdded=false;}
    if(dispatchTimer){if(dispatchAdded)clientLoop->removeEventSource(dispatchTimer);dispatchTimer->release();dispatchTimer=nullptr;dispatchAdded=false;}
    if(loop){loop->release();loop=nullptr;}if(clientLoop){clientLoop->release();clientLoop=nullptr;}
    if(bar){bar->release();bar=nullptr;}
    removeProperty("CNViPCIProvider");
    if(pci){if(memoryEnabled)pci->setMemoryEnable(false);if(opened)pci->close(this);pci->release();pci=nullptr;opened=false;}
    if(dma.mapper && !dma.exposed){dma.mapper->release();dma.mapper=nullptr;}
    if(lock){IOLockFree(lock);lock=nullptr;}
    if(topResetLock){IOLockFree(topResetLock);topResetLock=nullptr;}
    sink=nullptr;
}
void MldTransport::free(){closeDevice();IOService::free();}

bool MldTransport::readErrorTable(bool umac,uint32_t (&words)[16]) {
    auto *image=OSDynamicCast(OSData,getProperty("FirmwareImage"));
    if(!image || !bar)return false;
    const auto *fw=static_cast<const uint8_t *>(image->getBytesNoCopy());const size_t size=image->getLength();
    uint32_t address=0;
    for(size_t pos=88;pos+8<=size;) {
        const uint32_t type=u32(fw+pos),len=u32(fw+pos+4);
        if(len>size-pos-8)break;
        if(type==(umac?54U:55U) && len>=4)address=u32(fw+pos+8)&~0xC0000000U;
        pos+=8+((size_t(len)+3)&~size_t(3));
    }
    if(!address)return false;
    // BZ MAC access: request bit 21, wait for MAC_STATUS bit 20, release after.
    write(0x24,read(0x24)|(1U<<21));
    bool granted=false;
    for(unsigned us=0;us<15000 && !granted;us+=10){granted=(read(0x24)&(1U<<20))!=0;if(!granted)IODelay(10);}
    if(granted){write(0x40c,address);for(auto &w:words)w=read(0x41c);}
    const uint32_t control=read(0x24);if(control!=UINT32_MAX)write(0x24,control&~(1U<<21));
    return granted;
}
