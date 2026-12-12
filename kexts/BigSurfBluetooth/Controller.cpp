// SPDX-License-Identifier: GPL-2.0-or-later
// PCI wire protocol/sequences adapted from Linux btintel_pcie.c/.h,
// Copyright (C) 2024 Intel Corporation. See README.md for pinned provenance.
#include "Controller.hpp"
#include "BigSurfBluetooth.hpp"
#include "ProbeCore.hpp"
#include "TransportLayout.hpp"
#include <IOKit/IOMapper.h>
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
using namespace be201bt;
namespace {
constexpr size_t FHCauses=0x2800, FHMask=0x2804, HWCauses=0x2808,
    HWMask=0x280c, AutoMask=0x2810, IVAR=0x2880, Doorbell=0x460;
uint16_t load16(const uint8_t *p, size_t offset) { __atomic_thread_fence(__ATOMIC_SEQ_CST); return OSReadLittleInt16(p,offset); }
void store16(uint8_t *p, size_t offset, uint16_t value) { OSWriteLittleInt16(p,offset,value); __atomic_thread_fence(__ATOMIC_SEQ_CST); }
// IOPCIDevice::configureInterrupts is public KPI in the macOS SDK and in
// IOPCIFamily-726.100.6 IOPCIDevice.h (reserved slot 3), but the pinned
// MacKernelSDK header still declares that slot as _RESERVEDIOPCIDevice3. Both
// headers place extendedFindPCICapability at x86_64 vtable byte offset 2392 and
// the macOS SDK places configureInterrupts in the next slot (2400). Dispatch
// through that slot only while the header still has the verified layout.
IOReturn configurePCIInterrupts(IOPCIDevice *device,uint32_t type,uint32_t required,uint32_t requested) {
    using Find=UInt32 (IOPCIDevice::*)(UInt32,IOByteCount *);
    using Configure=IOReturn (*)(IOPCIDevice *,UInt32,UInt32,UInt32,IOOptionBits);
    const Find find=&IOPCIDevice::extendedFindPCICapability;
    uintptr_t member[2]={};
    static_assert(sizeof(find)==sizeof(member),"Itanium member function pointer");
    memcpy(member,&find,sizeof(member));
    // Itanium ABI: a virtual member pointer holds 1 + its vtable byte offset.
    if (member[0]!=2392+1 || member[1]) return kIOReturnUnsupported;
    void *const *vtable=*reinterpret_cast<void *const *const *>(device);
    const auto configure=reinterpret_cast<Configure>(vtable[2392/sizeof(void *)+1]);
    return configure(device,type,required,requested,0);
}
}
uint32_t BigSurfBTController::read(size_t offset) const {
    return OSReadLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()),offset);
}
void BigSurfBTController::write(size_t offset,uint32_t value) {
    OSWriteLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()),offset,value);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    (void)read(offset);
}
bool BigSurfBTController::allocate() {
    memory=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, AllocationSize, 0xfffffffffffff000ULL);
    if (!memory) return false;
    IOMapper *mapper=IOMapper::copyMapperForDevice(pci);
    dma=IODMACommand::withSpecification(kIODMACommandOutputHost64,64,AllocationSize,
        IODMACommand::kMapped,AllocationSize,128,mapper);
    if (mapper) mapper->release();
    if (!dma || dma->setMemoryDescriptor(memory)!=kIOReturnSuccess) return false;
    IODMACommand::Segment64 segment {}; UInt32 count=1; UInt64 offset=0;
    if (dma->gen64IOVMSegments(&offset,&segment,&count)!=kIOReturnSuccess ||
        count!=1 || segment.fLength < AllocationSize || (segment.fIOVMAddr & 127)) return false;
    address=segment.fIOVMAddr;
    bytes=static_cast<uint8_t *>(memory->getBytesNoCopy()); bzero(bytes,AllocationSize);
    for (auto &posted:rxPosted) posted=false;
    auto *ci=reinterpret_cast<Context *>(bytes+ContextOffset);
    ci->version=1; ci->size=sizeof(Context); ci->trHead=address+TRHead;
    ci->trTail=address+TRTail; ci->crHead=address+CRHead; ci->crTail=address+CRTail;
    ci->trCount=2; ci->crCount=2; ci->rbdSize=4;
    ci->txDescriptors=address+TxDescriptors; ci->txCompletions=address+TxCompletions;
    ci->txCount=TxCount; ci->txCompletionCount=TxCount;
    ci->rxDescriptors=address+RxDescriptors; ci->rxCompletions=address+RxCompletions;
    ci->rxCount=RxCount; ci->rxCompletionCount=RxCount;
    ci->rxDoorbell=1; ci->rxCompletionDoorbell=1;
    if(!allocateDebug())return false;
    owner->setProperty("DMAAllocatedBytes", static_cast<unsigned long long>(AllocationSize+DebugBufferCount*DebugBufferSize+sizeof(DebugFragment)),64);
    // #676: without an IOMMU these are physical addresses; a panic's page
    // address is compared with them. The firmware writes the RX buffers, the
    // completion rings and index arrays, and the 16 DBGC buffers.
    uint64_t lowest=address,end=address+AllocationSize;
    for(unsigned i=0;i<=DebugBufferCount;++i) {
        const uint64_t start=debug[i].address,stop=start+(i==DebugBufferCount?sizeof(DebugFragment):DebugBufferSize);
        if(start<lowest)lowest=start;
        if(stop>end)end=stop;
    }
    owner->setProperty("DMALowestAddress",lowest,64);owner->setProperty("DMAEndAddress",end,64);
    owner->setProperty("DMARingAddress",address,64);
    return true;
}
bool BigSurfBTController::allocateDebug() {
    uint64_t buffers[DebugBufferCount]={};
    for(unsigned i=0;i<=DebugBufferCount;++i) {
        auto &region=debug[i];const size_t size=i==DebugBufferCount?sizeof(DebugFragment):DebugBufferSize;
        // Each advertised fragment is independently contiguous in device IOVA;
        // there is no unnecessary requirement for one physical 4 MiB block.
        region.memory=IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
            kIODirectionInOut|kIOMemoryPhysicallyContiguous,size,0xfffffffffffff000ULL);
        if(!region.memory)return false;
        IOMapper *mapper=IOMapper::copyMapperForDevice(pci);
        region.dma=IODMACommand::withSpecification(kIODMACommandOutputHost64,64,size,
            IODMACommand::kMapped,size,128,mapper);
        if(mapper)mapper->release();
        if(!region.dma || region.dma->setMemoryDescriptor(region.memory)!=kIOReturnSuccess)return false;
        IODMACommand::Segment64 segment={};UInt32 count=1;UInt64 offset=0;
        if(region.dma->gen64IOVMSegments(&offset,&segment,&count)!=kIOReturnSuccess || count!=1 ||
           segment.fLength<size || (segment.fIOVMAddr&127) || !debugRange(segment.fIOVMAddr,size))return false;
        region.address=segment.fIOVMAddr;bzero(region.memory->getBytesNoCopy(),size);
        if(i<DebugBufferCount)buffers[i]=region.address;
    }
    auto *context=reinterpret_cast<Context *>(bytes+ContextOffset);
    auto &fragment=*static_cast<DebugFragment *>(debug[DebugBufferCount].memory->getBytesNoCopy());
    if(!prepareDebugContext(*context,fragment,debug[DebugBufferCount].address,buffers,DebugBufferCount))return false;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    owner->setProperty("DBGCBufferCount",DebugBufferCount,32);
    owner->setProperty("DBGCBufferSize",DebugBufferSize,32);
    owner->setProperty("DBGCFragmentSize",sizeof(DebugFragment),32);
    return true;
}
void BigSurfBTController::releaseDebug(bool quiesced) {
    for(auto &region:debug) {
        if(quiesced) {
            if(region.dma){region.dma->clearMemoryDescriptor();region.dma->release();}
            if(region.memory)region.memory->release();
        }
        // Failed quiescence intentionally leaves the prepared mapping retained
        // until reboot, exactly like ring DMA. Never free firmware-visible DBGC.
        region={};
    }
}
void BigSurfBTController::action(OSObject *object,IOInterruptEventSource *,int) {
    auto *service=OSDynamicCast(BigSurfBluetooth,object);
    if (service) service->transportInterrupt();
}
be201bt::InterruptMode BigSurfBTController::selectInterrupt() {
    pci->findPCICapability(0x11,&msixCapability); pci->findPCICapability(0x05,&msiCapability);
    if (!msixCapability) return InterruptMode::CapabilityMissing;
    // IOPCIBridge selects MSI-X at publication only for Ethernet or devices
    // without MSI, so this 0x0d11 function defaults to one MSI vector. That
    // default is resolved lazily by the first getInterruptType or
    // IOInterruptSpecifiers read and cannot be changed afterwards. Request
    // exactly Linux's single MSI-X vector before any such read.
    const IOReturn result=configurePCIInterrupts(pci,InterruptPCIMessagedX,1,1);
    owner->setProperty("MSIXConfigureResult",static_cast<uint32_t>(result),32);
    if (result!=kIOReturnSuccess) return InterruptMode::ConfigureRefused;
    int type=0;
    for (int i=0;i<32 && interruptSource<0;++i) {
        if (pci->getInterruptType(i,&type)!=kIOReturnSuccess) break;
        if (static_cast<uint32_t>(type) & InterruptPCIMessagedX) interruptSource=i;
    }
    auto *specifiers=OSDynamicCast(OSArray,pci->getProperty("IOInterruptSpecifiers"));
    auto *specifier=specifiers&&interruptSource>=0 ? OSDynamicCast(OSData,specifiers->getObject(static_cast<unsigned>(interruptSource))) : nullptr;
    if (!specifier || specifier->getLength()<sizeof(uint32_t)) return InterruptMode::NoMSIXSource;
    const uint32_t vector=OSReadLittleInt32(specifier->getBytesNoCopy(),0);
    const uint16_t control=pci->configRead16(msixCapability+2);
    msixTable=pci->configRead32(msixCapability+4);
    owner->setProperty("MSIXControllerVector",vector,32);
    owner->setProperty("MSIXTableSize",msixTableSize(control),32);
    owner->setProperty("MSIXTableOffsetBIR",msixTable,32);
    if (!controllerVectorInTable(vector,control)) return InterruptMode::VectorOutsideTable;
    if (!tableEntryZeroInBar0(msixTable,control,bar->getLength())) return InterruptMode::TableOutsideBAR;
    return InterruptMode::Ready;
}
bool BigSurfBTController::configureInterruptMode() {
    if (!interruptChecked) {
        interruptChecked=true; interruptMode=selectInterrupt();
        owner->setProperty("InterruptMode",interruptStage(interruptMode));
    }
    if (interruptMode==InterruptMode::Ready) return true;
    owner->setProperty("LastStage",interruptStage(interruptMode)); return false;
}
bool BigSurfBTController::setupInterrupt() {
    loop=IOWorkLoop::workLoop(); if (!loop) return false;
    interrupt=IOInterruptEventSource::interruptEventSource(owner,action,pci,interruptSource);
    if (!interrupt || loop->addEventSource(interrupt)!=kIOReturnSuccess) return false;
    interruptAdded=true;
    // Registration sets MSI-X Enable. The source stays disabled until startROM
    // has published the context. The controller's IVAR addresses an MSI-X
    // vector: never program the table or accept an MSI message instead.
    if (!msixEnabledUnmasked(pci->configRead16(msixCapability+2)) ||
        (msiCapability && msiEnabled(pci->configRead16(msiCapability+2)))) {
        owner->setProperty("LastStage","msix-not-enabled-by-iopcifamily"); return false;
    }
    owner->setProperty("InterruptSourceIndex",static_cast<unsigned>(interruptSource),32);
    return true;
}
bool BigSurfBTController::reset() {
    uint32_t control=read(FunctionControl);
    if (control==UINT32_MAX) return false;
    control &= ~((1u<<0)|(1u<<6)|(1u<<7)); control |= 1u<<29;
    write(FunctionControl,control);
    bool quiesced=false;
    for (unsigned i=0;i<3;++i) {
        if (read(FunctionControl)&(1u<<28)) { quiesced=true; break; }
        IOSleep(10);
    }
    IOSleep(10);
    control=read(FunctionControl); control &= ~((1u<<0)|(1u<<6)|(1u<<7));
    write(FunctionControl,control|(1u<<31)); IOSleep(10);
    // Linux btintel_pcie_reset_bt polls BUS_MASTER_STS but proceeds either way;
    // a clear boot stage is its only success criterion. Record the poll result.
    // DMA release separately requires verified PCI bus-master disable.
    owner->setProperty("ResetBusMasterQuiesced",quiesced);
    return read(BootStage)==0;
}
bool BigSurfBTController::startROM() {
    interrupt->disable();
    if (!reset()) { owner->setProperty("LastStage","controller-reset-failed"); return false; }
    write(FHMask,UINT32_MAX); write(HWMask,UINT32_MAX);
    write(FHCauses,read(FHCauses)); write(HWCauses,read(HWCauses));
    IOLockLock(stateLock); gp0=false; failed=abortForTopReset; lastBoot=0; IOLockUnlock(stateLock);
    if (failed) return false;
    // Route TX/RX completion, GP0 and hardware exception to vector zero.
    const unsigned causes[]={0,1,32,35};
    for (unsigned cause:causes) {
        *reinterpret_cast<volatile uint8_t *>(bar->getVirtualAddress()+IVAR+cause)=0x80;
    }
    write(FHMask,read(FHMask)&~3u); write(HWMask,read(HWMask)&~9u);
    const uint64_t context=address+ContextOffset;
    write(0x118,static_cast<uint32_t>(context)); write(0x11c,context>>32);
    published=true;
    interrupt->enable();
    // Read-only check: IOPCIFamily unmasks entry zero when it programs the
    // table; its later mask writes use the controller vector number.
    const uint32_t vectorControl=read(tableEntryZeroControl(msixTable));
    owner->setProperty("MSIXEntry0VectorControl",vectorControl,32);
    if (vectorControl==UINT32_MAX || vectorMasked(vectorControl)) {
        owner->setProperty("LastStage","msix-entry0-masked"); return false;
    }
    uint32_t control=read(FunctionControl);
    control &= ~((1u<<7)|(1u<<29)|(1u<<31)); control |= (1u<<0)|(1u<<6);
    write(FunctionControl,control); write(FunctionControl,control|(1u<<7));
    for (unsigned i=0;i<300;++i) {
        IOLockLock(stateLock); bool ready=gp0, error=failed; IOLockUnlock(stateLock);
        if (error) return false;
        if (ready) return expectedBoot(read(BootStage),1);
        IOSleep(10);
    }
    owner->setProperty("LastStage","rom-gp0-timeout"); return false;
}
void BigSurfBTController::noteTXCompletion(uint32_t raw) {
    // Linux btintel_pcie.h documents urbd0.tfd_index as "index of TFD + 1",
    // and btintel_pcie_msix_tx_handle never faults on tfd_index >= count (the
    // waiter is already woken). The encoding is unverified on this device, so
    // count out-of-range values as hardware evidence instead of failing.
    if (be201bt::validTxCompletion(raw)) return;
    if (outOfRangeTXCompletions!=UINT32_MAX) ++outOfRangeTXCompletions;
    owner->setProperty("OutOfRangeTXCompletionCount",outOfRangeTXCompletions,32);
    owner->setProperty("LastOutOfRangeTXCompletion",raw,32);
}
void BigSurfBTController::note(const char *reason) {
    if (!evidence.reason) { evidence.reason=reason; evidence.opcode=expectedOpcode; }
}
void BigSurfBTController::fault(const char *reason,const uint8_t *data,size_t size) {
    if (!evidence.reason) {
        evidence.reason=reason; evidence.opcode=expectedOpcode;
        evidence.eventSize=data ? (size<sizeof(evidence.event)?size:sizeof(evidence.event)) : 0;
        if (evidence.eventSize) memcpy(evidence.event,data,evidence.eventSize);
    }
    failed=true;
}
void BigSurfBTController::publishEvidence(bool startFailed) {
    IOLockLock(stateLock); const Evidence e=evidence; IOLockUnlock(stateLock);
    // The flat properties describe the latest attempt. A failed start also
    // records the same set once, prefixed "FirstFail", so a retry or later
    // start cannot overwrite the first attempt's evidence.
    const bool first=startFailed && !firstFailureRecorded;
    if (first) firstFailureRecorded=true;
    for (unsigned pass=0;pass<(first?2u:1u);++pass) {
        const char *prefix=pass?"FirstFail":"";
        char key[96];
        auto name=[&](const char *suffix) { snprintf(key,sizeof(key),"%s%s",prefix,suffix); return key; };
        auto number=[&](const char *suffix,unsigned long long value,unsigned bits) { owner->setProperty(name(suffix),value,bits); };
        auto string=[&](const char *suffix,const char *value) { owner->setProperty(name(suffix),value); };
        auto bytesValue=[&](const char *suffix,const uint8_t *p,size_t n) {
            owner->setProperty(name(suffix),const_cast<uint8_t *>(p),static_cast<unsigned>(n));
        };
        if (pass) {
            if (OSObject *stage=owner->getProperty("LastStage")) owner->setProperty(name("LastStage"),stage);
            number("StartAttempt",firmwareStartAttempts,64);
            number("LastTXCompletion",lastTXCompletion,32);
            number("LastInterruptBootStage",lastBoot,32);
            owner->setProperty(name("TransportFault"),failed);
            if (e.timedOutOpcode) number("TimedOutOpcode",e.timedOutOpcode,16);
            if (e.hciStatusSet) { number("FailedOpcode",e.failedOpcode,16); number("HCIStatus",e.hciStatus,8); }
        }
        number("AttemptInterruptCount",interruptCount-e.interruptBase,32);
        number("AttemptTXCompletionCount",txCompletionCount-e.txBase,32);
        number("AttemptRXCompletionCount",rxCompletionCount-e.rxBase,32);
        if (e.reason) { string("TransportFailReason",e.reason); number("TransportFailOpcode",e.opcode,16); }
        if (e.eventSize) bytesValue("TransportFailEvent",e.event,e.eventSize);
        if (e.lastRXSize) bytesValue("LastRXEvent",e.lastRX,e.lastRXSize);
        if (e.resultSize) bytesValue("SecureSendResultEvent",e.result,e.resultSize);
        if (e.ignoredResults) number("IgnoredSecureSendResults",e.ignoredResults,32);
        if (e.unmatchedCompletes) {
            number("UnmatchedCommandCompleteCount",e.unmatchedCompletes,32);
            number("UnmatchedCommandCompleteOpcode",e.unmatchedOpcode,16);
        }
        if (e.image) {
            string("FirmwareFailImage",e.image);
            if (e.phase) string("FirmwareFailPhase",e.phase);
            number("FirmwareSecureSendsCompleted",e.secureIndex,32);
            number("FirmwareSecureSendsPlanned",e.securePlanned,32);
            number("FirmwareFailFragmentType",e.fragmentType,8);
            number("FirmwareFailImageOffset",e.imageOffset,64);
            number("FirmwareFailChunkLength",e.chunkLength,64);
        }
    }
}
void BigSurfBTController::postRX() {
    const uint16_t index=load16(bytes,TRHead+2);
    if (!validIndex(index,RxCount) || rxPosted[index]) { fault("rx-post-slot-invalid-or-busy"); return; }
    rxPosted[index]=true;
    auto *descriptor=reinterpret_cast<FreeDescriptor *>(bytes+RxDescriptors+index*sizeof(FreeDescriptor));
    descriptor->tag=index; descriptor->reserved=0; descriptor->address=address+RxBuffers+index*BufferSize;
    const uint16_t next=(index+1)%RxCount; store16(bytes,TRHead+2,next);
    write(Doorbell,(513u<<16)|next);
}
bool BigSurfBTController::send(uint16_t opcode,const uint8_t *parameters,size_t length,bool isBoot) {
    uint64_t now=0; clock_get_uptime(&now);
    if (firmwareDeadline && now>=firmwareDeadline) {
        owner->setProperty("LastStage","firmware-global-timeout"); return false;
    }
    IOLockLock(stateLock);
    if (length>255 || (length && !parameters)) { note("command-parameters-invalid"); IOLockUnlock(stateLock); return false; }
    const uint16_t index=load16(bytes,TRHead);
    if (!failed && !validIndex(index,TxCount)) fault("tx-head-invalid");
    if (failed) { IOLockUnlock(stateLock); return false; }
    expectedOpcode=opcode; commandDone=false; txDone=false; outstandingTX=index; txPending=true;
    uint8_t *buffer=bytes+TxBuffers+index*BufferSize;
    OSWriteLittleInt32(buffer,0,1); OSWriteLittleInt16(buffer,4,opcode);
    buffer[6]=static_cast<uint8_t>(length);
    if (length) memcpy(buffer+7,parameters,length);
    auto *descriptor=reinterpret_cast<TransferDescriptor *>(bytes+TxDescriptors+index*sizeof(TransferDescriptor));
    bzero(descriptor,sizeof(*descriptor)); descriptor->size=static_cast<uint16_t>(length+7);
    descriptor->address=address+TxBuffers+index*BufferSize;
    const uint16_t next=(index+1)%TxCount;
    if (internalHCIReset && opcode==0x0c03) hciResetSent=true;
    store16(bytes,TRHead,next); write(Doorbell,next);
    // The interrupt handler wakes this waiter; a firmware download is about
    // 3,700 secure-send commands, so per-command polling sleeps add up.
    uint64_t deadline=0; clock_interval_to_deadline(isBoot?5000:3000,kMillisecondScale,&deadline);
    for (;;) {
        const bool complete=isBoot ? (gp0 && bootEvent && d0Done) :
            (commandDone && txDone && (!internalHCIReset || gp0));
        if (failed) { IOLockUnlock(stateLock); return false; }
        if (complete) { IOLockUnlock(stateLock); return true; }
        if (IOLockSleepDeadline(stateLock,&commandWait,deadline,THREAD_UNINT)==THREAD_TIMED_OUT) {
            const bool late=!failed && (isBoot ? (gp0 && bootEvent && d0Done) :
                (commandDone && txDone && (!internalHCIReset || gp0)));
            if (!late) {
                // Distinguish a missing DMA completion from a missing HCI event.
                note(failed ? "command-fault-after-timeout" : !txDone && !isBoot ? "command-timeout-no-tx-completion" :
                    isBoot ? (!gp0 ? "boot-timeout-no-gp0" : !bootEvent ? "boot-timeout-no-bootup-event" : "boot-timeout-no-d0") :
                    !commandDone ? "command-timeout-no-command-complete" : "command-timeout-no-gp0");
                evidence.timedOutOpcode=opcode;
            }
            IOLockUnlock(stateLock);
            if (late) return true;
            break;
        }
    }
    owner->setProperty("TimedOutOpcode",opcode,16); return false;
}
bool BigSurfBTController::command() {
    IOLockLock(stateLock); for (unsigned i=0;i<RxCount-3;++i) postRX(); IOLockUnlock(stateLock);
    const uint8_t parameter=0xff;
    if (!send(0xfc05,&parameter,1)) {
        owner->setProperty("LastStage","hci-read-version-timeout-or-fault"); return false;
    }
    if (!parseVersion(lastEvent,lastEventSize,version)) {
        owner->setProperty("LastStage","hci-version-tlv-invalid"); return false;
    }
    return true;
}
void BigSurfBTController::event(const uint8_t *data,size_t size) {
    // Trailing buffer bytes are tolerated and trimmed, as in Linux.
    if (size<2 || size_t(data[1])+2>size) { fault("rx-event-truncated",data,size); return; }
    size=size_t(data[1])+2;
    evidence.lastRXSize=size<sizeof(evidence.lastRX)?size:sizeof(evidence.lastRX);
    memcpy(evidence.lastRX,data,evidence.lastRXSize);
    if (data[0]==0x0e) {
        if (size<6) { fault("command-complete-short",data,size); return; }
        const uint16_t opcode=le16(data+3);
        if (opcode!=expectedOpcode) {
            // As in Linux hci_cmd_complete_evt, a stale or foreign completion
            // does not complete the awaited command; the waiter times out.
            if (evidence.unmatchedCompletes!=UINT32_MAX) ++evidence.unmatchedCompletes;
            evidence.unmatchedOpcode=opcode; return;
        }
        if (data[5]) {
            evidence.failedOpcode=opcode; evidence.hciStatus=data[5]; evidence.hciStatusSet=true;
            owner->setProperty("FailedOpcode",opcode,16); owner->setProperty("HCIStatus",data[5],8);
            fault("command-complete-status",data,size); return;
        }
        if (opcode==0xfc05) {
            if (!readVersionComplete(data,size)) { fault("read-version-invalid",data,size); return; }
            response=true; memcpy(lastEvent,data,size); lastEventSize=size;
            owner->setProperty("ReadVersionEvent",const_cast<uint8_t *>(data),static_cast<unsigned>(size));
        }
        memcpy(lastEvent,data,size); lastEventSize=size;
        commandDone=true;
    } else if (data[0]==0xff && size>=3) {
        const auto result=secureSendResult(data,size);
        if (result!=SecureSendResult::NotResult) {
            evidence.resultSize=size<sizeof(evidence.result)?size:sizeof(evidence.result);
            memcpy(evidence.result,data,evidence.resultSize);
        }
        // Linux btintel_secure_send_result: a wrong length is ignored (the
        // download wait then times out); only a nonzero result fails.
        if (result==SecureSendResult::Ignored) { if (evidence.ignoredResults!=UINT32_MAX) ++evidence.ignoredResults; }
        else if (result==SecureSendResult::Failed) fault("secure-send-result-failed",data,size);
        else if (result==SecureSendResult::Success) downloadDone=true;
        else if (data[2]==2 && expectedImage) {
            if (!bootupEvent(data,size)) { fault("bootup-event-length",data,size); return; }
            bootEvent=true;
            if (expectedImage==4) { d0Pending=true; write(0x114,0); }
            else d0Done=true;
        }
    }
}
void BigSurfBTController::handle() {
    IOLockLock(stateLock);
    const bool online=runtimeRingsActive();
    const bool power=powerTransitioning;
    const bool bootstrap=state==bigsurfbt::State::Starting || internalHCIReset;
    IOLockUnlock(stateLock);
    if (power) { handlePowerInterrupt(); return; }
    if (online) { handleRuntime(); return; }
    if (!bootstrap) return;
    IOLockLock(stateLock);
    ++interruptCount;
    const uint32_t fh=read(FHCauses),hw=read(HWCauses);
    if (fh==UINT32_MAX || hw==UINT32_MAX) { fault("mmio-inaccessible"); IOLockUnlock(stateLock); return; }
    write(FHCauses,fh); write(HWCauses,hw);
    if (hw&8) fault("hardware-exception-cause");
    // Ring indices are untrusted device input; cap work at one ring traversal.
    uint16_t head=load16(bytes,CRHead),tail=load16(bytes,CRTail);
    if (!validIndex(head,TxCount)||!validIndex(tail,TxCount)) fault("tx-completion-index-invalid");
    else for (unsigned n=0;tail!=head && n<TxCount;++n) {
        const uint32_t completion=OSReadLittleInt32(bytes,TxCompletions+tail*4);
        lastTXCompletion=completion;
        if (!txPending) {
            owner->setProperty("UnexpectedTXCompletion",completion,32);
            uint8_t raw[4]; OSWriteLittleInt32(raw,0,completion); fault("unexpected-tx-completion",raw,sizeof(raw)); break;
        }
        noteTXCompletion(completion);
        txPending=false; ++txCompletionCount; txDone=true;
        tail=(tail+1)%TxCount; store16(bytes,CRTail,tail);
    }
    if (hw&1) {
        lastBoot=read(BootStage);
        uint8_t stage[4]; OSWriteLittleInt32(stage,0,lastBoot);
        if (internalHCIReset && !hciResetSent) fault("gp0-before-hci-reset",stage,sizeof(stage));
        if (lastBoot & ((1u<<10)|(1u<<11)|(1u<<13)|(1u<<14))) fault("boot-stage-fault",stage,sizeof(stage));
        if (d0Pending) { d0Done=expectedBoot(lastBoot,4) && !(lastBoot&(1u<<24)); d0Pending=false; if (!d0Done) fault("d0-boot-stage-mismatch",stage,sizeof(stage)); }
        else if (internalHCIReset && hciResetSent && !bootRingsReset && expectedBoot(lastBoot,4)) {
            bootRingsReset=true;
            for (auto &posted:rxPosted) posted=false;
            bzero(bytes+TRHead,4); bzero(bytes+TRTail,4);
            bzero(bytes+CRHead,4); bzero(bytes+CRTail,4);
            for (unsigned i=0;i<RxCount-3;++i) postRX();
            gp0=true;
        } else if (expectedImage && !bootRingsReset && expectedBoot(lastBoot,expectedImage)) {
            bootRingsReset=true; txPending=false;
            for (auto &posted:rxPosted) posted=false;
            bzero(bytes+TRHead,4); bzero(bytes+TRTail,4);
            bzero(bytes+CRHead,4); bzero(bytes+CRTail,4);
            for (unsigned i=0;i<RxCount-3;++i) postRX();
            gp0=true;
        } else if (!expectedImage && expectedBoot(lastBoot,1)) gp0=true;
    }
    head=load16(bytes,CRHead+2); tail=load16(bytes,CRTail+2);
    if (!validIndex(head,RxCount)||!validIndex(tail,RxCount)) fault("rx-completion-index-invalid");
    else for (unsigned n=0;!failed && tail!=head && n<RxCount;++n) {
        const uint32_t completion=OSReadLittleInt32(bytes,RxCompletions+tail*4);
        const unsigned tag=completion&0xffff;
        if (tag>=RxCount || !rxPosted[tag]) {
            uint8_t raw[8]; OSWriteLittleInt32(raw,0,completion); OSWriteLittleInt16(raw,4,head); OSWriteLittleInt16(raw,6,tail);
            fault("rx-tag-not-posted",raw,sizeof(raw)); break;
        }
        rxPosted[tag]=false;
        const uint8_t *buffer=bytes+RxBuffers+tag*BufferSize;
        const uint16_t length=load16(buffer,0);
        if (!receiveLength(length)) { fault("rx-length-invalid",buffer,16); break; }
        const uint32_t type=OSReadLittleInt32(buffer,8);
        if (type==4) event(buffer+12,length-4);
        ++rxCompletionCount;
        tail=(tail+1)%RxCount; store16(bytes,CRTail+2,tail); postRX();
    }
    write(AutoMask,1);
    IOLockWakeup(stateLock,&commandWait,false);
    IOLockUnlock(stateLock);
}
bool BigSurfBTController::initialize(IOService *service,IOPCIDevice *device,IOMemoryMap *mapping) {
    owner=service; pci=device; bar=mapping;
    stateLock=IOLockAlloc(); return stateLock!=nullptr;
}
bool BigSurfBTController::startHardware() {
    if (!stateLock || memory || dma || interrupt || quarantined) return false;
    IOLockLock(stateLock);
    if (generation==UINT64_MAX) { state=bigsurfbt::State::Failed; IOLockUnlock(stateLock); return false; }
    ++generation; nativeBound=false; state=bigsurfbt::State::Starting; lastError=kIOReturnSuccess;
    ledger.clear();commands.clear();failed=false;abortForTopReset=false;response=false;gp0=false;expectedImage=0;
    bootRingsReset=false; commandDone=false; txDone=false; bootEvent=false;
    d0Pending=false; d0Done=false; downloadDone=false; firmwareDeadline=0;
    published=false; masterChanged=false; txPending=false;
    powerRetained=false;powerTransitioning=false;resumeDrain=false;
    // Counters are cumulative for the load; evidence is per start attempt.
    evidence={}; evidence.interruptBase=interruptCount; evidence.txBase=txCompletionCount; evidence.rxBase=rxCompletionCount;
    imageBase=nullptr;
    IOLockUnlock(stateLock);
    static const char *const stale[]={"TimedOutOpcode","FailedOpcode","HCIStatus","UnexpectedTXCompletion",
        "TransportFailReason","TransportFailOpcode","TransportFailEvent","LastRXEvent","SecureSendResultEvent",
        "IgnoredSecureSendResults","UnmatchedCommandCompleteCount","UnmatchedCommandCompleteOpcode",
        "FirmwareFailImage","FirmwareFailPhase","FirmwareSecureSendsCompleted","FirmwareSecureSendsPlanned",
        "FirmwareFailFragmentType","FirmwareFailImageOffset","FirmwareFailChunkLength",
        "AttemptInterruptCount","AttemptTXCompletionCount","AttemptRXCompletionCount"};
    for (const char *key:stale) owner->removeProperty(key);
    // A new start clears the previous generation's fault; stopHardware
    // republishes the real value when this attempt ends.
    owner->setProperty("TransportFault",false);
    publishState();
    if (bar->getLength()<IVAR+36) { owner->setProperty("LastStage","active-bar-too-short"); return false; }
    // Before DMA allocation; a refused MSI-X configuration is not retried.
    if (!configureInterruptMode()) return false;
    if(firmwareStartAttempts!=UINT64_MAX)++firmwareStartAttempts;
    owner->setProperty("FirmwareStartAttempts",firmwareStartAttempts,64);
    if (!allocate() || !setupInterrupt()) return false;
    timer=IOTimerEventSource::timerEventSource(owner,timerAction);
    if (!timer || loop->addEventSource(timer)!=kIOReturnSuccess) return false;
    timerAdded=true;
    masterWasEnabled=(pci->configRead16(kIOPCIConfigCommand)&4)!=0;
    // #676: bus mastering goes on before the reset in startROM(), as in Linux
    // (btintel_pcie.c:1871 pci_set_master at probe). On the first start after
    // a reboot a boot stage other than 0 here means the controller's firmware
    // outlived the reboot and still holds the previous boot's DMA addresses.
    if(firmwareStartAttempts==1) {
        owner->setProperty("FirstStartBootStage",read(BootStage),32);
        owner->setProperty("FirstStartFunctionControl",read(FunctionControl),32);
    }
    pci->setBusMasterEnable(true); masterChanged=true;
    if (!(pci->configRead16(kIOPCIConfigCommand)&4) || !startROM() || !command() || !firmware()) return false;
    IOLockLock(stateLock);
    // Firmware's final version command may end at any ring index. Preserve the
    // hardware head and align the runtime slot ledger with it.
    ledger.clear(); ledger.next=load16(bytes,TRHead);
    ledger.observeEvent(lastEvent,lastEventSize);
    if (!be201bt::validIndex(ledger.next,be201bt::TxCount)) { IOLockUnlock(stateLock); return false; }
    firmwareDeadline=0; expectedOpcode=0; expectedImage=0;
    state=bigsurfbt::State::Online;
    IOLockUnlock(stateLock);
    owner->setProperty("FirmwareRunning",true);
    owner->setProperty("FirmwarePowerState","D0");
    owner->setProperty("NativeAdapterBound",false);
    owner->setProperty("LastStage","persistent-hci-online");
    timer->setTimeoutMS(100); publishState(); return true;
}
bool BigSurfBTController::runtimeRingsActive() const {
    return !powerTransitioning && (state==bigsurfbt::State::Online || state==bigsurfbt::State::Suspending);
}
bool BigSurfBTController::hasRetainedPower() {
    IOLockLock(stateLock);const bool retained=powerRetained;IOLockUnlock(stateLock);return retained;
}
bool BigSurfBTController::restartPowerRings() {
    if(!powerTransition.takeRingRestart())return true;
    // Linux's D3->D0 GP0 path resets all four index arrays and reposts RX.
    // No command response or credit is invented by the power handshake.
    if(!bigsurfbt::restartAfterD0(ledger,commands,generation) || !resetPowerIndices(bytes,AllocationSize)) { failed=true;return false; }
    for(auto &posted:rxPosted)posted=false;
    for(unsigned i=0;i<RxCount-3;++i)postRX();
    return !failed;
}
void BigSurfBTController::handlePowerInterrupt() {
    IOLockLock(stateLock);
    if(!powerTransitioning) { IOLockUnlock(stateLock);return; }
    ++interruptCount;
    const uint32_t fh=read(FHCauses),hw=read(HWCauses);
    if(fh==UINT32_MAX || hw==UINT32_MAX)failed=true;
    else {
        write(FHCauses,fh);write(HWCauses,hw);
        if(hw&8)failed=true;
        if(hw&1) {
            lastBoot=read(BootStage);
            const auto result=powerTransition.observe(lastBoot);
            if(result==DxResult::Fault || result==DxResult::ColdBoot)failed=true;
            if(result==DxResult::Reached && !failed)restartPowerRings();
        }
        if(!failed)write(AutoMask,1);
    }
    const bool reportFault=failed && !(powerTransition.target==DxState::D0 &&
        powerTransition.result==DxResult::ColdBoot && state==bigsurfbt::State::Recovering);
    IOLockWakeup(stateLock,&powerWait,false);IOLockUnlock(stateLock);
    if(reportFault)failRuntime(kIOReturnIOError);
}
bool BigSurfBTController::transitionPower(DxState target) {
    IOLockLock(stateLock);
    while(!failed && powerTransition.nextAttempt()) {
        // Clear a stale GP0 before issuing this attempt. Only matching boot-stage
        // evidence can complete it, even if an old interrupt callback was queued.
        write(HWCauses,1);write(SleepControl,static_cast<uint32_t>(target));
        uint64_t deadline=0;clock_interval_to_deadline(DxTimeoutMilliseconds,kMillisecondScale,&deadline);
        while(!failed && powerTransition.result==DxResult::Pending) {
            if(IOLockSleepDeadline(stateLock,&powerWait,deadline,THREAD_UNINT)!=THREAD_TIMED_OUT)continue;
            lastBoot=read(BootStage);
            const auto result=powerTransition.timeout(lastBoot);
            if(lastBoot!=UINT32_MAX)write(HWCauses,1);
            if(result==DxResult::Reached)restartPowerRings();
            if(!failed && result!=DxResult::Fault && result!=DxResult::ColdBoot)write(AutoMask,1);
            break;
        }
        if(powerTransition.result!=DxResult::Pending)break;
    }
    const bool success=!failed && powerTransition.result==DxResult::Reached;
    const unsigned attempts=powerTransition.attempts;
    const uint32_t bootStage=lastBoot;
    IOLockUnlock(stateLock);
    owner->setProperty("PowerTransitionAttempts",attempts,32);
    owner->setProperty("PowerTransitionTarget",static_cast<uint32_t>(target),32);
    owner->setProperty("PowerTransitionBootStage",bootStage,32);
    return success;
}
bool BigSurfBTController::suspendHardware(DxState target) {
    IOLockLock(stateLock);
    if(state!=bigsurfbt::State::Online || !memory || !interrupt || failed || generation==UINT64_MAX) {
        IOLockUnlock(stateLock);return false;
    }
    state=bigsurfbt::State::Suspending;nativeBound=false;
    IOLockWakeup(stateLock,&powerWait,false);
    IOLockUnlock(stateLock);publishState();
    if(timer)timer->cancelTimeout();
    // Stop new submissions, but keep handling real TX completions and HCI events.
    // DMA consumption alone does not restore a controller's command credit.
    uint64_t deadline=0;clock_interval_to_deadline(1000,kMillisecondScale,&deadline);
    IOLockLock(stateLock);
    while(!failed && state==bigsurfbt::State::Suspending && (ledger.count || commands.count)) {
        if(IOLockSleepDeadline(stateLock,&powerWait,deadline,THREAD_UNINT)==THREAD_TIMED_OUT)break;
    }
    const bool drained=!failed && state==bigsurfbt::State::Suspending && !ledger.count && !commands.count && !resetRequest.active;
    if(drained) { powerTransition.begin(target);powerTransitioning=true; }
    IOLockUnlock(stateLock);
    if(!drained) { owner->setProperty("LastStage","suspend-tx-drain-failed");return false; }
    if(!transitionPower(target)) { owner->setProperty("LastStage","d3-handshake-failed");return false; }
    interrupt->disable();
    IOLockLock(stateLock);
    // Preserve allocations, BAR, firmware, and the exclusive consumer over sleep.
    powerRetained=true;powerTransitioning=false;retainedTarget=target;
    state=failed?bigsurfbt::State::Failed:bigsurfbt::State::Suspended;
    IOLockUnlock(stateLock);
    owner->setProperty("FirmwarePowerState",target==DxState::D3Cold?"D3cold":"D3hot");
    if(retainedSuspends!=UINT64_MAX)++retainedSuspends;
    owner->setProperty("RetainedSuspendCount",retainedSuspends,64);
    owner->setProperty("LastStage","firmware-retained-suspend");publishState();return true;
}
ResumeResult BigSurfBTController::resumeHardware(bool activate) {
    IOLockLock(stateLock);
    if(!powerRetained || !memory || !interrupt || generation==UINT64_MAX) {
        IOLockUnlock(stateLock);return ResumeResult::Failed;
    }
    if(!be201bt::resumeRequestsD0(retainedTarget)) {
        // The platform removed power after the hibernation image was written.
        state=bigsurfbt::State::Recovering;IOLockUnlock(stateLock);
        owner->setProperty("LastStage","wake-after-d3cold");publishState();
        return ResumeResult::ColdBoot;
    }
    state=bigsurfbt::State::Recovering;powerTransition.begin(DxState::D0);powerTransitioning=true;failed=false;
    IOLockUnlock(stateLock);publishState();
    interrupt->enable();
    const bool reached=transitionPower(DxState::D0);
    IOLockLock(stateLock);
    if(!reached || failed || powerTransition.result!=DxResult::Reached) {
        const bool cold=powerTransition.result==DxResult::ColdBoot;IOLockUnlock(stateLock);
        owner->setProperty("LastStage",cold?"wake-firmware-lost":"d0-handshake-failed");
        return cold?ResumeResult::ColdBoot:ResumeResult::Failed;
    }
    powerRetained=false;state=activate?bigsurfbt::State::Online:bigsurfbt::State::Recovering;
    resumeDrain=activate;lastError=kIOReturnSuccess;
    IOLockUnlock(stateLock);
    owner->setProperty("FirmwarePowerState","D0");
    if(retainedResumes!=UINT64_MAX)++retainedResumes;
    owner->setProperty("RetainedResumeCount",retainedResumes,64);
    owner->setProperty("LastStage","firmware-retained-resume");
    // Keep packet delivery gated until the consumer knows the new generation.
    publishState();
    IOLockLock(stateLock);powerTransitioning=false;IOLockUnlock(stateLock);
    // GP0 may share a vector with RX. Drain any completion whose cause was
    // acknowledged while publication was gated, on the same IRQ workloop.
    if(activate && timer)timer->setTimeoutMS(1);
    return ResumeResult::Resumed;
}
void BigSurfBTController::stopHardware(bigsurfbt::State finalState,IOReturn reason,bool hardwareAccessible,StopAuthority authority) {
    if (!owner || !stateLock) return;
    bigsurfbt::Pending cancelled[be201bt::TxCount] {}; unsigned cancelledCount=0;
    IOLockLock(stateLock);
    const bool startFailed=state==bigsurfbt::State::Starting && finalState==bigsurfbt::State::Failed;
    state=bigsurfbt::State::Stopping; nativeBound=false; lastError=reason;
    IOLockWakeup(stateLock,&powerWait,false);
    for (auto &slot:ledger.slots) if (slot.active) { cancelled[cancelledCount++]=slot; slot={}; }
    ledger.clear();commands.clear();
    if (resetRequest.active) { cancelled[cancelledCount++]=resetRequest; resetRequest={}; }
    internalHCIReset=false;powerTransitioning=false;resumeDrain=false;
    if (authority!=StopAuthority::ExternalComplete && authority!=StopAuthority::ExternalFailed && generation!=UINT64_MAX) ++generation;
    IOLockUnlock(stateLock);
    if (timer) timer->cancelTimeout();
    if (timerAdded) { loop->removeEventSource(timer); timerAdded=false; }
    if (timer) { timer->release(); timer=nullptr; }
    if (bar && published && hardwareAccessible) { write(FHMask,UINT32_MAX); write(HWMask,UINT32_MAX); }
    if (interrupt) interrupt->disable();
    if (interruptAdded) { loop->removeEventSource(interrupt); interruptAdded=false; }
    // Removing the event source synchronizes its work-loop callback before DMA teardown.
    // External prepare deliberately performs no controller reset: Wi-Fi owns the
    // one shared product reset. Completion re-checks PCI mastering after that
    // wait before treating the old firmware-visible mappings as reset.
    const bool resetAttempted=authority==StopAuthority::Local && published && hardwareAccessible;
    const bool resetOK=!published || authority==StopAuthority::ExternalComplete ||
        (authority==StopAuthority::Local && hardwareAccessible && reset());
    const bool externalCompletion=authority==StopAuthority::ExternalComplete || authority==StopAuthority::ExternalFailed;
    const bool masterAttempted=!externalCompletion && masterChanged && hardwareAccessible && pci;
    struct MasterIO {
        IOPCIDevice *pci;
        void disable(){pci->setBusMasterEnable(false);}
        uint16_t command(){return pci->configRead16(kIOPCIConfigCommand);}
    } masterIO{pci};
    const bool masterDisabled=busMasterProof.verify(masterIO,masterAttempted,hardwareAccessible && pci);
    if(masterDisabled)masterChanged=false;
    const bool quiesced=mayReleaseDma(published,resetOK,masterDisabled);
    owner->setProperty("InterruptCount",interruptCount,32);
    owner->setProperty("TXCompletionCount",txCompletionCount,32);
    owner->setProperty("LastTXCompletion",lastTXCompletion,32);
    owner->setProperty("RXCompletionCount",rxCompletionCount,32);
    owner->setProperty("LastInterruptBootStage",lastBoot,32);
    owner->setProperty("TransportFault",failed);
    publishEvidence(startFailed);
    owner->setProperty("TeardownResetAttempted",resetAttempted);
    owner->setProperty("TeardownHardwareAccessAllowed",hardwareAccessible);
    owner->setProperty("BusMasterDisableAttempted",masterAttempted);
    owner->setProperty("BusMasterDisableVerified",masterDisabled);
    if (published && resetOK) owner->setProperty("FirmwareRunning",false);
    else if (published) owner->removeProperty("FirmwareRunning");
    owner->setProperty("FirmwareStateAfterTeardown",published ?
        (resetOK ? "reset" : (masterDisabled?"unknown-bus-master-disabled":"unknown-quarantined")) : "not-started");
    owner->setProperty("TeardownResetComplete",published && resetOK);
    owner->setProperty("FirmwarePowerState",published?(resetOK?"reset":"unknown-quarantined"):"not-started");
    if (interrupt) { interrupt->release(); interrupt=nullptr; }
    if (loop) { loop->release(); loop=nullptr; }
    if(authority==StopAuthority::ExternalPrepare) {
        // Keep the old allocations mapped until product reset completion. A
        // failed PCI Command readback is terminal: retrying prepare cannot turn
        // inaccessible config space into proof that Bluetooth stopped DMA.
        topResetPrepared=masterDisabled;
        topResetPrepareFailed=!masterDisabled;
        if(topResetPrepareFailed){__atomic_store_n(&quarantined,true,__ATOMIC_RELEASE);owner->setProperty("DMAQuarantinedUntilReboot",true);}
        owner->setProperty("TopResetPrepared",topResetPrepared);
        owner->setProperty("TopResetPrepareTerminal",topResetPrepareFailed);
        IOLockLock(stateLock);state=topResetPrepared?bigsurfbt::State::Recovering:bigsurfbt::State::Failed;IOLockUnlock(stateLock);
        for (unsigned i=0;i<cancelledCount;++i)notifyCompletion(cancelled[i],reason);
        publishState();return;
    }
    topResetPrepared=false;topResetPrepareFailed=false;
    owner->setProperty("TopResetPrepared",false);owner->setProperty("TopResetPrepareTerminal",false);
    // PCI bus mastering is disabled before releasing device-visible allocations.
    if (!quiesced) {
        // Quarantine the prepared mapping and backing allocation if device
        // quiescence was not demonstrated. A reboot reclaims this bounded leak.
        owner->setProperty("DMAQuarantinedUntilReboot",true);
        __atomic_store_n(&quarantined,true,__ATOMIC_RELEASE); dma=nullptr; memory=nullptr; bytes=nullptr;
    }
    releaseDebug(quiesced);
    if (dma) { dma->clearMemoryDescriptor(); dma->release(); dma=nullptr; }
    if (memory) { memory->release(); memory=nullptr; bytes=nullptr; }

    // Keep mastering disabled after transport shutdown; never resurrect stale DMA.
    owner->setProperty("BusMasterWasEnabled",masterWasEnabled);
    published=false;powerRetained=false;
    IOLockLock(stateLock); state=finalState; IOLockUnlock(stateLock);
    for (unsigned i=0;i<cancelledCount;++i) notifyCompletion(cancelled[i],reason);
    publishState();
}
bool BigSurfBTController::prepareTopReset() {
    if(topResetPrepared || topResetPrepareFailed || quarantined)return false;
    stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted,true,StopAuthority::ExternalPrepare);
    // Snapshot PCI config and MSI/MSI-X state without changing PMCSR
    // (kIOPCIConfigShadowPermanent) before CNVW._PRR WRST._RST resets the shared
    // CNVi package, matching btintel_pcie_acpi_reset_method pci_save_state
    // (drivers/bluetooth/btintel_pcie.c:2644).
    if(topResetPrepared && pci)pci->saveDeviceState(0x80000000U);
    return topResetPrepared;
}
// Linux btintel_pcie_acpi_reset_method restores PCI config even on ACPI
// failure. AML may have reset BAR decoding before reporting its error, and
// the local Abort reset needs MMIO while DMA is still stopped.
void BigSurfBTController::restoreTopResetPciState() {
    if(pci) {
        pci->restoreDeviceState(0);
        pci->setMemoryEnable(true);
        pci->setBusMasterEnable(false);
    }
}
bool BigSurfBTController::completeTopReset() {
    if(!topResetPrepared)return false;
    restoreTopResetPciState();
    stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted,true,StopAuthority::ExternalComplete);
    return !quarantined && !published && !memory && !dma;
}
bool BigSurfBTController::abortTopReset() {
    if(!topResetPrepared)return false;
    // Without shared-reset completion the local controller reset provides
    // the acknowledgement needed to release Prepare's retained DMA mappings.
    restoreTopResetPciState();
    stopHardware(bigsurfbt::State::Recovering,kIOReturnAborted,true,StopAuthority::Local);
    return !quarantined && !published && !memory && !dma;
}
void BigSurfBTController::abortStartForTopReset() {
    if(!stateLock)return;
    IOLockLock(stateLock);
    abortForTopReset=true;
    if(state==bigsurfbt::State::Starting) {
        failed=true;
        IOLockWakeup(stateLock,&commandWait,false);
    }
    IOLockUnlock(stateLock);
}
bool BigSurfBTController::wasStartAbortedForTopReset() {
    if(!stateLock)return false;
    IOLockLock(stateLock);
    const bool aborted=abortForTopReset;
    IOLockUnlock(stateLock);
    return aborted;
}

bool BigSurfBTController::secure(uint8_t type,const uint8_t *data,size_t size) {
    while (size) {
        const size_t part=size>SecureSendChunk?SecureSendChunk:size;
        uint8_t parameters[SecureSendChunk+1]; parameters[0]=type; memcpy(parameters+1,data,part);
        IOLockLock(stateLock);
        evidence.fragmentType=type; evidence.imageOffset=size_t(data-imageBase); evidence.chunkLength=part;
        IOLockUnlock(stateLock);
        if (!send(0xfc09,parameters,part+1)) return false;
        IOLockLock(stateLock); ++evidence.secureIndex; IOLockUnlock(stateLock);
        data+=part; size-=part;
    }
    return true;
}
bool BigSurfBTController::download(const char *image,const uint8_t *data,size_t size,uint32_t &bootAddress) {
    IOLockLock(stateLock);
    // evidence.secureIndex counts completed 0xfc09 commands of this image; on
    // failure it is the zero-based index of the command that failed.
    evidence.image=image; evidence.phase="preflight"; evidence.secureIndex=0;
    evidence.securePlanned=static_cast<uint32_t>(secureSendPlan(data,size,version.engine));
    evidence.fragmentType=0; evidence.imageOffset=0; evidence.chunkLength=0;
    imageBase=data; downloadDone=false;
    IOLockUnlock(stateLock);
    if (!sfi(data,size,bootAddress) || version.engine>1 || version.limited!=0 || !evidence.securePlanned) {
        IOLockLock(stateLock); note("secure-download-preflight"); IOLockUnlock(stateLock); return false;
    }
    IOLockLock(stateLock); evidence.phase="header"; IOLockUnlock(stateLock);
    const size_t header=version.engine==0?0:644;
    if (!secure(0,data+header,128) ||
        !secure(3,data+header+128,version.engine==0?256:96) ||
        !secure(2,data+(version.engine==0?388:868),version.engine==0?256:96)) return false;
    IOLockLock(stateLock); evidence.phase="payload"; IOLockUnlock(stateLock);
    for (size_t offset=964;offset<size;) {
        const size_t length=payloadFragment(data+offset,size-offset);
        if (!length) return false;
        if (!secure(1,data+offset,length)) return false;
        offset+=length;
    }
    // Linux btintel_download_wait: 5 s for the 0xff/0x06 result event.
    IOLockLock(stateLock); evidence.phase="result-wait"; IOLockUnlock(stateLock);
    for (unsigned i=0;i<500;++i) {
        IOLockLock(stateLock); const bool done=downloadDone,error=failed; IOLockUnlock(stateLock);
        if (error) return false;
        if (done) {
            IOLockLock(stateLock); evidence.image=nullptr; evidence.phase=nullptr; IOLockUnlock(stateLock);
            return true;
        }
        IOSleep(10);
    }
    IOLockLock(stateLock); note("secure-download-result-timeout"); IOLockUnlock(stateLock);
    owner->setProperty("LastStage","secure-download-notification-timeout"); return false;
}
bool BigSurfBTController::boot(uint8_t image,uint32_t bootAddress) {
    uint8_t parameters[8]={0,1,0,1,0,0,0,0}; OSWriteLittleInt32(parameters,4,bootAddress);
    IOLockLock(stateLock);
    expectedImage=image; bootRingsReset=false; gp0=false; bootEvent=false; d0Pending=false; d0Done=false;
    IOLockUnlock(stateLock);
    if (!send(0xfc01,parameters,sizeof(parameters),true)) return false;
    IOLockLock(stateLock); expectedImage=0; IOLockUnlock(stateLock);
    const uint8_t parameter=0xff;
    if (!send(0xfc05,&parameter,1) || !parseVersion(lastEvent,lastEventSize,version)) return false;
    return version.image==(image==2?2:3);
}
bool BigSurfBTController::firmware() {
    // This intentionally supports only the captured Surface configuration and
    // the embedded, pinned 0190-0291 firmware family.
    if (pci->configRead16(kIOPCIConfigSubSystemVendorID)!=0x8086 ||
        pci->configRead16(kIOPCIConfigSubSystemID)!=0x000e ||
        pci->configRead8(kIOPCIConfigRevisionID)!=0x10 ||
        packedTop(version.cnviTop)!=0x0190 || packedTop(version.cnvrTop)!=0x0291 ||
        ((version.cnviBT>>8)&0xff)!=0x37 || ((version.cnviBT>>16)&0x3f)!=0x1e ||
        version.image!=1 || version.limited!=0 || version.engine>1) {
        owner->setProperty("LastStage","firmware-device-or-version-mismatch"); return false;
    }
    auto *iml=OSDynamicCast(OSData,owner->getProperty("IMLFirmware"));
    auto *operational=OSDynamicCast(OSData,owner->getProperty("PCIFirmware"));
    auto *configuration=OSDynamicCast(OSData,owner->getProperty("DDCFirmware"));
    auto *dsbrEnable=OSDynamicCast(OSNumber,owner->getProperty("DSBREnable"));
    auto *dsbrValue=OSDynamicCast(OSNumber,owner->getProperty("DSBRValue"));
    uint32_t imlBoot=0,opBoot=0;
    if (!iml || !operational || !configuration || !dsbrEnable || !dsbrValue ||
        dsbrEnable->unsigned32BitValue()!=1 || dsbrValue->unsigned32BitValue()!=15 ||
        !sfi(static_cast<const uint8_t *>(iml->getBytesNoCopy()),iml->getLength(),imlBoot) ||
        !sfi(static_cast<const uint8_t *>(operational->getBytesNoCopy()),operational->getLength(),opBoot) ||
        !ddc(static_cast<const uint8_t *>(configuration->getBytesNoCopy()),configuration->getLength())) {
        owner->setProperty("LastStage","firmware-data-or-dsbr-preflight-failed"); return false;
    }
    clock_interval_to_deadline(120,kSecondScale,&firmwareDeadline);
    owner->setProperty("DSBRSource","surface-01 Linux capture: enable=1 value=15");
    owner->setProperty("LastStage","iml-secure-download");
    if (!download("iml",static_cast<const uint8_t *>(iml->getBytesNoCopy()),iml->getLength(),imlBoot)) return false;
    owner->setProperty("LastStage","iml-boot");
    if (!boot(2,imlBoot)) return false;
    if (packedTop(version.cnviTop)!=0x0190 || packedTop(version.cnvrTop)!=0x0291 ||
        version.limited!=0 || version.engine>1 || strcmp(version.firmwareID,"pci")) {
        owner->setProperty("LastStage","iml-version-or-transport-mismatch"); return false;
    }
    owner->setProperty("IMLBootComplete",true);
    const uint8_t dsbr[]={1,15};
    if (!send(0xfc0a,dsbr,sizeof(dsbr))) { owner->setProperty("LastStage","dsbr-command-failed"); return false; }
    owner->setProperty("LastStage","operational-secure-download");
    if (!download("operational",static_cast<const uint8_t *>(operational->getBytesNoCopy()),operational->getLength(),opBoot)) return false;
    owner->setProperty("LastStage","operational-boot-and-d0");
    if (!boot(4,opBoot)) return false;
    owner->setProperty("OperationalBootComplete",true);
    const auto *data=static_cast<const uint8_t *>(configuration->getBytesNoCopy());
    owner->setProperty("LastStage","ddc-application");
    for (size_t offset=0;offset<configuration->getLength();) {
        const size_t length=size_t(data[offset])+1;
        if (!send(0xfc8b,data+offset,length)) return false;
        offset+=length;
    }
    const uint8_t parameter=0xff;
    if (!send(0xfc05,&parameter,1) || !parseVersion(lastEvent,lastEventSize,version) || version.image!=3) return false;
    owner->setProperty("FirmwareUploaded",true);
    owner->setProperty("DDCApplied",true);
    owner->setProperty("LastStage","firmware-chain-complete");
    return true;
}

bigsurfbt::Status BigSurfBTController::status() {
    bigsurfbt::Status result;
    IOLockLock(stateLock);
    result.state=state; result.generation=generation;
    result.writableSlots=state==bigsurfbt::State::Online ? ledger.writable() : 0;
    result.commandCredits=state==bigsurfbt::State::Online ? ledger.commandCredits : 0;
    result.lastError=static_cast<uint32_t>(lastError);
    result.nativeAdapterBound=nativeBound?1:0;
    IOLockUnlock(stateLock); return result;
}
void BigSurfBTController::publishState() {
    const auto snapshot=status();
    owner->setProperty("RuntimeState",static_cast<unsigned>(snapshot.state),32);
    owner->setProperty("Generation",snapshot.generation,64);
    owner->setProperty("RuntimeLastError",snapshot.lastError,32);
    bigsurfbt::Consumer destination;
    IOLockLock(stateLock); destination=consumer;
    if (destination.target) destination.target->retain();
    IOLockUnlock(stateLock);
    if (destination.target) {
        destination.stateChanged(destination.target,snapshot);
        destination.target->release();
    }
}
IOReturn BigSurfBTController::bind(const bigsurfbt::Consumer &binding) {
    if (!binding.target || !binding.receive || !binding.complete || !binding.stateChanged) return kIOReturnBadArgument;
    uint64_t deadline=0; clock_interval_to_deadline(2000,kMillisecondScale,&deadline);
    IOLockLock(stateLock);
    for (;;) {
        if (consumer.target) { IOLockUnlock(stateLock); return kIOReturnExclusiveAccess; }
        if (state!=bigsurfbt::State::Online) { IOLockUnlock(stateLock); return kIOReturnNotReady; }
        if (powerTransitioning) { IOLockUnlock(stateLock); return kIOReturnBusy; }
        if (!ledger.count && !commands.count) break;
        // Drain the exited consumer's real DMA and HCI responses with their
        // original 1s/2s deadlines. Never clear live slots or invent credits.
        if (IOLockSleepDeadline(stateLock,&powerWait,deadline,THREAD_UNINT)==THREAD_TIMED_OUT) {
            IOLockUnlock(stateLock); return kIOReturnBusy;
        }
    }
    if (!consumerBinding.attach(ledger,commands)) { IOLockUnlock(stateLock); return kIOReturnNoResources; }
    binding.target->retain(); consumer=binding;
    IOLockUnlock(stateLock); publishState(); return kIOReturnSuccess;
}
void BigSurfBTController::unbind(OSObject *target) {
    OSObject *previous=nullptr;
    IOLockLock(stateLock);
    if (consumer.target==target) {
        previous=consumer.target; consumer={}; consumerBinding.detach();
        nativeBound=false;
        // Kext/device ownership continues: keep firmware, DMA, IRQ and timeout
        // handling alive even when no HCI consumer remains.
    }
    IOLockUnlock(stateLock);
    if (previous) previous->release();
}
void BigSurfBTController::notifyCompletion(const bigsurfbt::Pending &entry,IOReturn result) {
    bigsurfbt::Consumer destination;
    IOLockLock(stateLock); destination=consumerBinding.accepts(entry.binding)?consumer:bigsurfbt::Consumer{};
    if (destination.target) destination.target->retain();
    IOLockUnlock(stateLock);
    if (destination.target) {
        destination.complete(destination.target,entry.generation,entry.token,result);
        destination.target->release();
    }
}
bool BigSurfBTController::deliverPacket(bigsurfbt::PacketType type,const uint8_t *data,size_t size,uint64_t epoch,uint64_t binding) {
    bigsurfbt::Consumer destination;
    IOLockLock(stateLock); destination=consumerBinding.accepts(binding)?consumer:bigsurfbt::Consumer{};
    if (destination.target) destination.target->retain();
    IOLockUnlock(stateLock);
    if (!destination.target) return true; // Unclaimed controller traffic has no consumer.
    const bool delivered=destination.receive(destination.target,epoch,type,data,size);
    destination.target->release(); return delivered;
}
IOReturn BigSurfBTController::submit(OSObject *producer,const bigsurfbt::SubmitHeader &header,const uint8_t *data) {
    if (header.abiVersion!=bigsurfbt::ABIVersion || header.reserved || !header.token ||
        !bigsurfbt::packetLength(header.type,data,header.length,false)) return kIOReturnBadArgument;
    uint64_t deadline=0; clock_interval_to_deadline(1000,kMillisecondScale,&deadline);
    IOLockLock(stateLock);
    if (consumer.target!=producer) { IOLockUnlock(stateLock); return kIOReturnNotOpen; }
    if (state!=bigsurfbt::State::Online) { IOLockUnlock(stateLock); return kIOReturnNotReady; }
    if (header.generation!=generation) { IOLockUnlock(stateLock); return kIOReturnAborted; }
    if (powerTransitioning) { IOLockUnlock(stateLock); return kIOReturnBusy; }
    uint16_t slot=0;
    const bool command=header.type==bigsurfbt::PacketType::Command;
    const uint16_t opcode=command?le16(data):0;
    uint64_t responseDeadline=0;
    if(command)clock_interval_to_deadline(2000,kMillisecondScale,&responseDeadline);
    if(command && !commands.add(opcode,responseDeadline,header.token)) { IOLockUnlock(stateLock);return kIOReturnNoResources; }
    if (!ledger.allocate(header.type,generation,header.token,deadline,slot,consumerBinding.active)) {
        if(command)commands.cancel(header.token);
        IOLockUnlock(stateLock); return kIOReturnNoResources;
    }
    uint8_t *buffer=bytes+be201bt::TxBuffers+slot*be201bt::BufferSize;
    OSWriteLittleInt32(buffer,0,static_cast<uint32_t>(header.type));
    memcpy(buffer+4,data,header.length);
    auto *descriptor=reinterpret_cast<be201bt::TransferDescriptor *>(bytes+be201bt::TxDescriptors+slot*sizeof(be201bt::TransferDescriptor));
    bzero(descriptor,sizeof(*descriptor)); descriptor->size=static_cast<uint16_t>(header.length+4);
    descriptor->address=address+be201bt::TxBuffers+slot*be201bt::BufferSize;
    store16(bytes,be201bt::TRHead,ledger.next); write(Doorbell,ledger.next);
    IOLockUnlock(stateLock); return kIOReturnSuccess;
}
void BigSurfBTController::failRuntime(IOReturn error) {
    bool notify=false;
    IOLockLock(stateLock);
    if (runtimeRingsActive() || powerTransitioning) {
        state=bigsurfbt::State::Failed;lastError=error;failed=true;notify=true;
        IOLockWakeup(stateLock,&powerWait,false);
    }
    IOLockUnlock(stateLock);
    if (notify) {
        publishState();
        auto *service=OSDynamicCast(BigSurfBluetooth,owner);
        if (service) service->transportFailed(error);
    }
}
void BigSurfBTController::timerAction(OSObject *object,IOTimerEventSource *) {
    auto *service=OSDynamicCast(BigSurfBluetooth,object);
    if (service) service->transportTick();
}
void BigSurfBTController::tick() {
    IOLockLock(stateLock);
    const bool drain=resumeDrain && state==bigsurfbt::State::Online && !powerTransitioning;
    if(drain)resumeDrain=false;
    IOLockUnlock(stateLock);
    if(drain)handleRuntime(false);
    uint64_t now=0; clock_get_uptime(&now); bool expired=false;
    IOLockLock(stateLock);
    const bool online=state==bigsurfbt::State::Online;
    if (online && commands.expired(now)) expired=true;
    if (online) for (const auto &slot:ledger.slots) if (slot.active && now>=slot.deadline) expired=true;
    IOLockUnlock(stateLock);
    if (expired) failRuntime(kIOReturnTimeout);
    else if (online && timer) timer->setTimeoutMS(100);
}
void BigSurfBTController::handleRuntime(bool interruptDelivery) {
    bigsurfbt::Pending completions[be201bt::TxCount] {}; unsigned completed=0;
    IOLockLock(stateLock);
    if (!runtimeRingsActive()) { IOLockUnlock(stateLock); return; }
    if(interruptDelivery)++interruptCount;
    const uint32_t fh=read(FHCauses),hw=read(HWCauses);
    bool fault=fh==UINT32_MAX || hw==UINT32_MAX;
    if (!fault) { write(FHCauses,fh); write(HWCauses,hw); }
    if(hw&8u)fault=true;
    if(!fault && (hw&1u)) {
        lastBoot=read(BootStage);
        // A duplicate D0 alive is harmless. A real image/D3/fault transition
        // outside the power/reset protocol invalidates the ring ownership.
        if(!runtimeD0(lastBoot))fault=true;
    }
    uint16_t head=load16(bytes,be201bt::CRHead),tail=load16(bytes,be201bt::CRTail);
    if (!be201bt::validIndex(head,be201bt::TxCount) || !be201bt::validIndex(tail,be201bt::TxCount)) fault=true;
    for (unsigned n=0;!fault && tail!=head && n<be201bt::TxCount;++n) {
        const uint32_t raw=OSReadLittleInt32(bytes,be201bt::TxCompletions+tail*4);
        lastTXCompletion=raw;
        if (!ledger.complete(raw,generation,completions[completed])) { fault=true; break; }
        noteTXCompletion(raw);
        ++completed; ++txCompletionCount;
        tail=uint16_t((tail+1)%be201bt::TxCount); store16(bytes,be201bt::CRTail,tail);
    }
    IOLockUnlock(stateLock);
    for (unsigned i=0;i<completed;++i) notifyCompletion(completions[i],kIOReturnSuccess);
    // Copy and recycle one receive descriptor at a time. The packet callback
    // never owns device memory and may synchronously submit more output.
    for (unsigned n=0;!fault && n<be201bt::RxCount;++n) {
        IOLockLock(stateLock);
        if (!runtimeRingsActive()) { IOLockUnlock(stateLock); break; }
        head=load16(bytes,be201bt::CRHead+2); tail=load16(bytes,be201bt::CRTail+2);
        if (!be201bt::validIndex(head,be201bt::RxCount) || !be201bt::validIndex(tail,be201bt::RxCount)) {
            IOLockUnlock(stateLock); fault=true; break;
        }
        if (head==tail) { IOLockUnlock(stateLock); break; }
        const uint32_t descriptor=OSReadLittleInt32(bytes,be201bt::RxCompletions+tail*4);
        const unsigned tag=descriptor&0xffff;
        if (tag>=be201bt::RxCount || !rxPosted[tag]) { IOLockUnlock(stateLock); fault=true; break; }
        rxPosted[tag]=false;
        const uint8_t *buffer=bytes+be201bt::RxBuffers+tag*be201bt::BufferSize;
        const uint16_t length=load16(buffer,0);
        const auto type=static_cast<bigsurfbt::PacketType>(OSReadLittleInt32(buffer,8));
        const size_t payloadLength=length<4 || length>be201bt::BufferSize-8 ? 0 :
            bigsurfbt::inboundLength(type,buffer+12,length-4);
        if (!payloadLength) { IOLockUnlock(stateLock); fault=true; break; }
        // Capture before observing the final old command response can unblock
        // rebind; that response must never enter the next consumer's queue.
        const uint64_t epoch=generation,binding=consumerBinding.active;
        memcpy(runtimeRX,buffer+12,payloadLength);
        if (type==bigsurfbt::PacketType::Event) { ledger.observeEvent(runtimeRX,payloadLength);commands.observeEvent(runtimeRX,payloadLength); }
        tail=uint16_t((tail+1)%be201bt::RxCount); store16(bytes,be201bt::CRTail+2,tail);
        postRX(); ++rxCompletionCount;
        if (failed) fault=true;
        IOLockUnlock(stateLock);
        if (!deliverPacket(type,runtimeRX,payloadLength,epoch,binding)) fault=true;
    }
    IOLockLock(stateLock);
    if (!fault && runtimeRingsActive()) write(AutoMask,1);
    IOLockWakeup(stateLock,&powerWait,false);
    IOLockUnlock(stateLock);
    if (fault) failRuntime(kIOReturnIOError);
}
void BigSurfBTController::destroy(bool hardwareAccessible) {
    if (!stateLock) return;
    stopHardware(bigsurfbt::State::Stopped,kIOReturnAborted,hardwareAccessible);
    OSObject *previous=nullptr;
    IOLockLock(stateLock); previous=consumer.target; consumer={}; consumerBinding.detach(); IOLockUnlock(stateLock);
    if (previous) previous->release();
    IOLockFree(stateLock); stateLock=nullptr;
    owner=nullptr; pci=nullptr; bar=nullptr;
}

IOReturn BigSurfBTController::prepareHCIReset(OSObject *producer,const bigsurfbt::SubmitHeader &request) {
    if (request.abiVersion!=bigsurfbt::ABIVersion || request.reserved || !request.token) return kIOReturnBadArgument;
    IOLockLock(stateLock);
    if (consumer.target!=producer) { IOLockUnlock(stateLock); return kIOReturnNotOpen; }
    if (state!=bigsurfbt::State::Online || powerTransitioning || ledger.count || commands.count || resetRequest.active || !ledger.commandCredits) {
        IOLockUnlock(stateLock); return kIOReturnBusy;
    }
    if (request.generation!=generation) { IOLockUnlock(stateLock); return kIOReturnAborted; }
    if (generation==UINT64_MAX || request.token<=ledger.lastToken) { IOLockUnlock(stateLock); return kIOReturnNoResources; }
    ledger.lastToken=request.token;
    resetRequest={true,generation,request.token,0,bigsurfbt::PacketType::Command,consumerBinding.active};
    internalHCIReset=true; hciResetSent=false; gp0=false; bootRingsReset=false; expectedImage=0;
    expectedOpcode=0; commandDone=false; txDone=false;
    state=bigsurfbt::State::Recovering;
    IOLockWakeup(stateLock,&powerWait,false);
    IOLockUnlock(stateLock); publishState(); return kIOReturnSuccess;
}
bool BigSurfBTController::performHCIReset() {
    IOLockLock(stateLock);
    if (!resetRequest.active || state!=bigsurfbt::State::Recovering) { IOLockUnlock(stateLock); return false; }
    internalHCIReset=true; hciResetSent=false; gp0=false; bootRingsReset=false; expectedImage=0;
    IOLockUnlock(stateLock);
    bool success=send(0x0c03,nullptr,0);
    IOLockLock(stateLock);
    const auto completed=resetRequest; resetRequest={}; internalHCIReset=false;
    if (success && !be201bt::validIndex(load16(bytes,be201bt::TRHead),be201bt::TxCount)) success=false;
    if (success) {
        ++generation; ledger.clear(); ledger.next=load16(bytes,be201bt::TRHead);
        ledger.observeEvent(lastEvent,lastEventSize);
        state=bigsurfbt::State::Online;
    }
    const uint64_t epoch=generation;
    IOLockUnlock(stateLock);
    notifyCompletion(completed,success?kIOReturnSuccess:kIOReturnIOError);
    if (!success) return false;
    publishState();
    // The response forwarded here is the actual captured controller event.
    // DMA completion and GP0 alone are never converted into Command Complete.
    if (!deliverPacket(bigsurfbt::PacketType::Event,lastEvent,lastEventSize,epoch,completed.binding)) {
        failRuntime(kIOReturnNoSpace); return false;
    }
    if (timer) timer->setTimeoutMS(100);
    return true;
}

void BigSurfBTController::setNativeBound(bool bound) {
    IOLockLock(stateLock); nativeBound=bound && state==bigsurfbt::State::Online; IOLockUnlock(stateLock);
}
