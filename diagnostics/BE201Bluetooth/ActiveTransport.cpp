// SPDX-License-Identifier: GPL-2.0-or-later
// PCI wire protocol/sequences adapted from Linux btintel_pcie.c/.h,
// Copyright (C) 2024 Intel Corporation. See README.md for pinned provenance.
#include "ActiveTransport.hpp"
#include "BE201Bluetooth.hpp"
#include "ProbeCore.hpp"
#include "TransportLayout.hpp"
#include <IOKit/IOMapper.h>
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <libkern/libkern.h>
#include <libkern/OSAtomic.h>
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
}
uint32_t BE201ActiveTransport::read(size_t offset) const {
    return OSReadLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()),offset);
}
void BE201ActiveTransport::write(size_t offset,uint32_t value) {
    OSWriteLittleInt32(reinterpret_cast<volatile void *>(bar->getVirtualAddress()),offset,value);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    (void)read(offset);
}
bool BE201ActiveTransport::allocate() {
    stateLock=IOLockAlloc(); if (!stateLock) return false;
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
    auto *ci=reinterpret_cast<Context *>(bytes+ContextOffset);
    ci->version=1; ci->size=sizeof(Context); ci->trHead=address+TRHead;
    ci->trTail=address+TRTail; ci->crHead=address+CRHead; ci->crTail=address+CRTail;
    ci->trCount=2; ci->crCount=2; ci->rbdSize=4;
    ci->txDescriptors=address+TxDescriptors; ci->txCompletions=address+TxCompletions;
    ci->txCount=TxCount; ci->txCompletionCount=TxCount;
    ci->rxDescriptors=address+RxDescriptors; ci->rxCompletions=address+RxCompletions;
    ci->rxCount=RxCount; ci->rxCompletionCount=RxCount;
    ci->rxDoorbell=1; ci->rxCompletionDoorbell=1;
    // SRAM debug (zero), no optional external debug DMA buffers.
    owner->setProperty("DMAAllocatedBytes", static_cast<unsigned long long>(AllocationSize),64);
    return true;
}
void BE201ActiveTransport::action(OSObject *object,IOInterruptEventSource *,int) {
    auto *service=OSDynamicCast(BigSurfBE201Bluetooth,object);
    if (service) service->transportInterrupt();
}
bool BE201ActiveTransport::setupInterrupt() {
    UInt8 msix=0; pci->findPCICapability(0x11,&msix);
    if (!msix) { owner->setProperty("ProbeStage","msix-capability-missing"); return false; }
    int type=0,index=-1;
    for (int i=0;i<32;++i) {
        if (pci->getInterruptType(i,&type)!=kIOReturnSuccess) break;
        if (type & kIOInterruptTypePCIMessaged) { index=i; break; }
    }
    if (index<0) { owner->setProperty("ProbeStage","message-interrupt-unavailable"); return false; }
    loop=IOWorkLoop::workLoop(); if (!loop) return false;
    interrupt=IOInterruptEventSource::interruptEventSource(owner,action,pci,index);
    if (!interrupt || loop->addEventSource(interrupt)!=kIOReturnSuccess) return false;
    interruptAdded=true; interrupt->enable();
    // The controller's IVAR addresses an MSI-X vector, not an MSI message.
    // Never program the MSI-X table or treat MSI allocation as equivalent.
    if ((pci->configRead16(msix+2) & 0xc000) != 0x8000) {
        owner->setProperty("ProbeStage","msix-not-enabled-by-iopcifamily"); return false;
    }
    owner->setProperty("InterruptSourceIndex",static_cast<unsigned>(index),32);
    return true;
}
bool BE201ActiveTransport::reset() {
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
    // Linux btintel_pcie_reset_bt proceeds whatever BUS_MASTER_STS reports;
    // a clear boot stage is its only success criterion. Record the poll result.
    owner->setProperty("ResetBusMasterQuiesced",quiesced);
    return read(BootStage)==0;
}
bool BE201ActiveTransport::startROM() {
    interrupt->disable();
    if (!reset()) { owner->setProperty("ProbeStage","controller-reset-failed"); return false; }
    write(FHMask,UINT32_MAX); write(HWMask,UINT32_MAX);
    write(FHCauses,read(FHCauses)); write(HWCauses,read(HWCauses));
    IOLockLock(stateLock); gp0=false; failed=false; lastBoot=0; IOLockUnlock(stateLock);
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
    uint32_t control=read(FunctionControl);
    control &= ~((1u<<7)|(1u<<29)|(1u<<31)); control |= (1u<<0)|(1u<<6);
    write(FunctionControl,control); write(FunctionControl,control|(1u<<7));
    for (unsigned i=0;i<300;++i) {
        IOLockLock(stateLock); bool ready=gp0, error=failed; IOLockUnlock(stateLock);
        if (error) return false;
        if (ready) return expectedBoot(read(BootStage),1);
        IOSleep(10);
    }
    owner->setProperty("ProbeStage","rom-gp0-timeout"); return false;
}
void BE201ActiveTransport::postRX() {
    const uint16_t index=load16(bytes,TRHead+2);
    if (!validIndex(index,RxCount)) { failed=true; return; }
    auto *descriptor=reinterpret_cast<FreeDescriptor *>(bytes+RxDescriptors+index*sizeof(FreeDescriptor));
    descriptor->tag=index; descriptor->reserved=0; descriptor->address=address+RxBuffers+index*BufferSize;
    const uint16_t next=(index+1)%RxCount; store16(bytes,TRHead+2,next);
    write(Doorbell,(513u<<16)|next);
}
bool BE201ActiveTransport::send(uint16_t opcode,const uint8_t *parameters,size_t length,bool isBoot) {
    uint64_t now=0; clock_get_uptime(&now);
    if (firmwareDeadline && now>=firmwareDeadline) {
        owner->setProperty("ProbeStage","firmware-global-timeout"); return false;
    }
    if (length>255 || (length && !parameters)) return false;
    IOLockLock(stateLock);
    const uint16_t index=load16(bytes,TRHead);
    if (failed || !validIndex(index,TxCount)) { IOLockUnlock(stateLock); return false; }
    expectedOpcode=opcode; commandDone=false; txDone=false; outstandingTX=index; txPending=true;
    uint8_t *buffer=bytes+TxBuffers+index*BufferSize;
    OSWriteLittleInt32(buffer,0,1); OSWriteLittleInt16(buffer,4,opcode);
    buffer[6]=static_cast<uint8_t>(length);
    if (length) memcpy(buffer+7,parameters,length);
    auto *descriptor=reinterpret_cast<TransferDescriptor *>(bytes+TxDescriptors+index*sizeof(TransferDescriptor));
    bzero(descriptor,sizeof(*descriptor)); descriptor->size=static_cast<uint16_t>(length+7);
    descriptor->address=address+TxBuffers+index*BufferSize;
    const uint16_t next=(index+1)%TxCount;
    store16(bytes,TRHead,next); write(Doorbell,next);
    IOLockUnlock(stateLock);
    for (unsigned i=0;i<(isBoot?500u:300u);++i) {
        IOLockLock(stateLock);
        const bool complete=isBoot ? (gp0 && bootEvent && d0Done) : (commandDone && txDone);
        const bool error=failed;
        IOLockUnlock(stateLock);
        if (error) return false;
        if (complete) return true;
        IOSleep(10);
    }
    owner->setProperty("TimedOutOpcode",opcode,16); return false;
}
bool BE201ActiveTransport::command() {
    IOLockLock(stateLock); for (unsigned i=0;i<RxCount-3;++i) postRX(); IOLockUnlock(stateLock);
    const uint8_t parameter=0xff;
    if (!send(0xfc05,&parameter,1)) {
        owner->setProperty("ProbeStage","hci-read-version-timeout-or-fault"); return false;
    }
    if (!parseVersion(lastEvent,lastEventSize,version)) {
        owner->setProperty("ProbeStage","hci-version-tlv-invalid"); return false;
    }
    return true;
}
void BE201ActiveTransport::event(const uint8_t *data,size_t size) {
    if (size<2 || size_t(data[1])+2!=size) { failed=true; return; }
    if (data[0]==0x0e) {
        if (size<6) { failed=true; return; }
        const uint16_t opcode=le16(data+3);
        if (opcode!=expectedOpcode) return;
        if (data[5]) { owner->setProperty("FailedOpcode",opcode,16); owner->setProperty("HCIStatus",data[5],8); failed=true; return; }
        if (opcode==0xfc05) {
            if (!readVersionComplete(data,size)) { failed=true; return; }
            response=true; memcpy(lastEvent,data,size); lastEventSize=size;
            owner->setProperty("ReadVersionEvent",const_cast<uint8_t *>(data),static_cast<unsigned>(size));
        }
        commandDone=true;
    } else if (data[0]==0xff && size>=3) {
        if (data[2]==6) {
            if (size!=7 || data[3]!=0 || le16(data+4)!=0xfc09 || data[6]!=0) failed=true;
            else downloadDone=true;
        } else if (data[2]==2 && expectedImage) {
            if (size!=9) { failed=true; return; }
            bootEvent=true;
            if (expectedImage==4) { d0Pending=true; write(0x114,0); }
            else d0Done=true;
        }
    }
}
void BE201ActiveTransport::handle() {
    IOLockLock(stateLock);
    ++interruptCount;
    const uint32_t fh=read(FHCauses),hw=read(HWCauses);
    if (fh==UINT32_MAX || hw==UINT32_MAX) { failed=true; IOLockUnlock(stateLock); return; }
    write(FHCauses,fh); write(HWCauses,hw);
    if (hw&8) failed=true;
    if (hw&1) {
        lastBoot=read(BootStage);
        if (lastBoot & ((1u<<10)|(1u<<11)|(1u<<13)|(1u<<14))) failed=true;
        if (d0Pending) { d0Done=expectedBoot(lastBoot,4) && !(lastBoot&(1u<<24)); d0Pending=false; if (!d0Done) failed=true; }
        else if (expectedImage && !bootRingsReset && expectedBoot(lastBoot,expectedImage)) {
            bootRingsReset=true; txPending=false;
            bzero(bytes+TRHead,4); bzero(bytes+TRTail,4);
            bzero(bytes+CRHead,4); bzero(bytes+CRTail,4);
            for (unsigned i=0;i<RxCount-3;++i) postRX();
            gp0=true;
        } else if (!expectedImage && expectedBoot(lastBoot,1)) gp0=true;
    }
    // Ring indices are untrusted device input; cap work at one ring traversal.
    uint16_t head=load16(bytes,CRHead),tail=load16(bytes,CRTail);
    if (!validIndex(head,TxCount)||!validIndex(tail,TxCount)) failed=true;
    else for (unsigned n=0;tail!=head && n<TxCount;++n) {
        const uint32_t completion=OSReadLittleInt32(bytes,TxCompletions+tail*4);
        owner->setProperty("LastTXCompletion",completion,32);
        if (!txPending || outstandingTX>=TxCount) {
            owner->setProperty("UnexpectedTXCompletion",completion,32); failed=true; break;
        }
        // Linux never faults on the raw tfd_index; keep it as evidence only.
        if (!be201bt::validTxCompletion(completion)) owner->setProperty("OutOfRangeTXCompletion",completion,32);
        txPending=false; ++txCompletionCount; txDone=true;
        tail=(tail+1)%TxCount; store16(bytes,CRTail,tail);
    }
    head=load16(bytes,CRHead+2); tail=load16(bytes,CRTail+2);
    if (!validIndex(head,RxCount)||!validIndex(tail,RxCount)) failed=true;
    else for (unsigned n=0;!failed && tail!=head && n<RxCount;++n) {
        const uint32_t completion=OSReadLittleInt32(bytes,RxCompletions+tail*4);
        const unsigned tag=completion&0xffff;
        if (tag>=RxCount) { failed=true; break; }
        const uint8_t *buffer=bytes+RxBuffers+tag*BufferSize;
        const uint16_t length=load16(buffer,0);
        if (!receiveLength(length)) { failed=true; break; }
        const uint32_t type=OSReadLittleInt32(buffer,8);
        if (type==4) event(buffer+12,length-4);
        ++rxCompletionCount;
        tail=(tail+1)%RxCount; store16(bytes,CRTail+2,tail); postRX();
    }
    write(AutoMask,1);
    IOLockUnlock(stateLock);
}
bool BE201ActiveTransport::run(IOService *service,IOPCIDevice *device,IOMemoryMap *mapping) {
    owner=service; pci=device; bar=mapping;
    if (bar->getLength()<IVAR+36) { owner->setProperty("ProbeStage","active-bar-too-short"); return false; }
    if (!allocate()) { owner->setProperty("ProbeStage","dma-allocation-failed"); return false; }
    if (!setupInterrupt()) return false;
    masterWasEnabled=(pci->configRead16(kIOPCIConfigCommand)&4)!=0;
    pci->setBusMasterEnable(true); masterChanged=true;
    if (!(pci->configRead16(kIOPCIConfigCommand)&4)) return false;
    if (!startROM()) return false;
    owner->setProperty("ProbeStage","rom-ready");
    const bool success=command();
    if (success) {
        owner->setProperty("ProbeStage","rom-hci-read-version-complete");
        owner->setProperty("HCIReadVersionComplete",true);
    }
    if (!success) return false;
    int firmwareRequested=0;
    PE_parse_boot_argn("be201bt-firmware",&firmwareRequested,sizeof(firmwareRequested));
    owner->setProperty("FirmwareRequested",firmwareRequested==1);
    return firmwareRequested==1 ? firmware() : true;
}
void BE201ActiveTransport::finish() {
    if (!owner) return;
    if (bar && published) { write(FHMask,UINT32_MAX); write(HWMask,UINT32_MAX); }
    if (interrupt) interrupt->disable();
    if (interruptAdded) { loop->removeEventSource(interrupt); interruptAdded=false; }
    // Removing the event source synchronizes its work-loop callback before DMA teardown.
    bool resetOK=true;
    if (published) resetOK=reset();
    bool masterDisabled=!masterChanged;
    if (masterChanged) {
        pci->setBusMasterEnable(false); masterChanged=false;
        const uint16_t command=pci->configRead16(kIOPCIConfigCommand);
        masterDisabled=command!=UINT16_MAX && !(command&4);
    }
    owner->setProperty("BusMasterDisableVerified",masterDisabled);
    owner->setProperty("InterruptCount",interruptCount,32);
    owner->setProperty("TXCompletionCount",txCompletionCount,32);
    owner->setProperty("RXCompletionCount",rxCompletionCount,32);
    owner->setProperty("LastInterruptBootStage",lastBoot,32);
    owner->setProperty("TransportFault",failed);
    owner->setProperty("TeardownResetAttempted",published);
    if (published && resetOK) owner->setProperty("FirmwareRunning",false);
    owner->setProperty("FirmwareStateAfterTeardown",published ?
        (resetOK ? "reset" : "unknown-bus-master-disabled") : "not-started");
    owner->setProperty("TeardownResetComplete",published && resetOK);
    if (interrupt) { interrupt->release(); interrupt=nullptr; }
    if (loop) { loop->release(); loop=nullptr; }
    // PCI bus mastering is disabled before releasing device-visible allocations.
    if (!resetOK || !masterDisabled) {
        // Quarantine the prepared mapping and backing allocation if device
        // quiescence was not demonstrated. A reboot reclaims this bounded leak.
        owner->setProperty("DMAQuarantinedUntilReboot",true);
        dma=nullptr; memory=nullptr; bytes=nullptr;
    }
    if (dma) { dma->clearMemoryDescriptor(); dma->release(); dma=nullptr; }
    if (memory) { memory->release(); memory=nullptr; bytes=nullptr; }
    if (stateLock) { IOLockFree(stateLock); stateLock=nullptr; }
    // Keep mastering disabled after an active diagnostic; never resurrect stale DMA.
    owner->setProperty("BusMasterWasEnabled",masterWasEnabled);
    owner=nullptr;
}

bool BE201ActiveTransport::secure(uint8_t type,const uint8_t *data,size_t size) {
    while (size) {
        const size_t part=size>252?252:size;
        uint8_t parameters[253]; parameters[0]=type; memcpy(parameters+1,data,part);
        if (!send(0xfc09,parameters,part+1)) return false;
        data+=part; size-=part;
    }
    return true;
}
bool BE201ActiveTransport::download(const uint8_t *data,size_t size,uint32_t &bootAddress) {
    if (!sfi(data,size,bootAddress) || version.engine>1 || version.limited!=0) return false;
    IOLockLock(stateLock); downloadDone=false; IOLockUnlock(stateLock);
    const size_t header=version.engine==0?0:644;
    if (!secure(0,data+header,128) ||
        !secure(3,data+header+128,version.engine==0?256:96) ||
        !secure(2,data+(version.engine==0?388:868),version.engine==0?256:96)) return false;
    for (size_t offset=964;offset<size;) {
        const size_t length=payloadFragment(data+offset,size-offset);
        if (!length) return false;
        if (!secure(1,data+offset,length)) return false;
        offset+=length;
    }
    for (unsigned i=0;i<500;++i) {
        IOLockLock(stateLock); const bool done=downloadDone,error=failed; IOLockUnlock(stateLock);
        if (error) return false;
        if (done) return true;
        IOSleep(10);
    }
    owner->setProperty("ProbeStage","secure-download-notification-timeout"); return false;
}
bool BE201ActiveTransport::boot(uint8_t image,uint32_t bootAddress) {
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
bool BE201ActiveTransport::firmware() {
    // This intentionally supports only the captured Surface configuration and
    // the embedded, pinned 0190-0291 firmware family.
    if (pci->configRead16(kIOPCIConfigSubSystemVendorID)!=0x8086 ||
        pci->configRead16(kIOPCIConfigSubSystemID)!=0x000e ||
        pci->configRead8(kIOPCIConfigRevisionID)!=0x10 ||
        packedTop(version.cnviTop)!=0x0190 || packedTop(version.cnvrTop)!=0x0291 ||
        ((version.cnviBT>>8)&0xff)!=0x37 || ((version.cnviBT>>16)&0x3f)!=0x1e ||
        version.image!=1 || version.limited!=0 || version.engine>1) {
        owner->setProperty("ProbeStage","firmware-device-or-version-mismatch"); return false;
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
        owner->setProperty("ProbeStage","firmware-data-or-dsbr-preflight-failed"); return false;
    }
    clock_interval_to_deadline(120,kSecondScale,&firmwareDeadline);
    owner->setProperty("DSBRSource","surface-01 Linux capture: enable=1 value=15");
    owner->setProperty("ProbeStage","iml-secure-download");
    if (!download(static_cast<const uint8_t *>(iml->getBytesNoCopy()),iml->getLength(),imlBoot)) return false;
    owner->setProperty("ProbeStage","iml-boot");
    if (!boot(2,imlBoot)) return false;
    if (packedTop(version.cnviTop)!=0x0190 || packedTop(version.cnvrTop)!=0x0291 ||
        version.limited!=0 || version.engine>1 || strcmp(version.firmwareID,"pci")) {
        owner->setProperty("ProbeStage","iml-version-or-transport-mismatch"); return false;
    }
    owner->setProperty("IMLBootComplete",true);
    const uint8_t dsbr[]={1,15};
    if (!send(0xfc0a,dsbr,sizeof(dsbr))) { owner->setProperty("ProbeStage","dsbr-command-failed"); return false; }
    owner->setProperty("ProbeStage","operational-secure-download");
    if (!download(static_cast<const uint8_t *>(operational->getBytesNoCopy()),operational->getLength(),opBoot)) return false;
    owner->setProperty("ProbeStage","operational-boot-and-d0");
    if (!boot(4,opBoot)) return false;
    owner->setProperty("OperationalBootComplete",true);
    const auto *data=static_cast<const uint8_t *>(configuration->getBytesNoCopy());
    owner->setProperty("ProbeStage","ddc-application");
    for (size_t offset=0;offset<configuration->getLength();) {
        const size_t length=size_t(data[offset])+1;
        if (!send(0xfc8b,data+offset,length)) return false;
        offset+=length;
    }
    const uint8_t parameter=0xff;
    if (!send(0xfc05,&parameter,1) || !parseVersion(lastEvent,lastEventSize,version) || version.image!=3) return false;
    owner->setProperty("FirmwareUploaded",true);
    owner->setProperty("DDCApplied",true);
    owner->setProperty("ProbeStage","firmware-chain-complete-before-teardown");
    return true;
}
