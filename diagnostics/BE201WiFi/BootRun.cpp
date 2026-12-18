// SPDX-License-Identifier: BSD-3-Clause
#include "BE201WiFi.hpp"
#include "BootCore.hpp"
#include "../../kexts/BigSurfWiFi/src/FirmwareStart.hpp"
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <libkern/c++/OSData.h>

namespace {
struct Device {
    volatile void *base;
    uint32_t read(uint32_t reg) { return OSReadLittleInt32(base,reg); }
    void write(uint32_t reg,uint32_t value) { OSWriteLittleInt32(base,reg,value); OSSynchronizeIO(); }
    void bits(uint32_t reg,uint32_t value) { write(reg,read(reg)|value); }
    void write64(uint32_t reg,uint64_t value) { write(reg,static_cast<uint32_t>(value));write(reg+4,static_cast<uint32_t>(value>>32)); }
    void delay(unsigned us) { if(us>=1000) IOSleep((us+999)/1000);else IODelay(us); }
    uint32_t prph(uint32_t address) {write(0x448,(address&0xffffff)|(3U<<24));return read(0x450);}
    void prph(uint32_t address,uint32_t value) {write(0x444,(address&0xffffff)|(3U<<24));write(0x44c,value);}
    // Linux pcie/gen1_2/trans.c BZ grab/release: request MAC access (bit 21),
    // wait for MAC_STATUS (bit 20) up to 15 ms; release clears bit 21 again.
    bool grab() {bits(0x24,1U<<21);return poll(0x24,1U<<20,15000);}
    void release() {const uint32_t v=read(0x24);if(v!=UINT32_MAX)write(0x24,v&~(1U<<21));}
    bool poll(uint32_t reg,uint32_t mask,unsigned us) {
        for(unsigned elapsed=0;elapsed<us;elapsed+=10) {
            const uint32_t v=read(reg);if(v==UINT32_MAX)return false;if((v&mask)==mask)return true;IODelay(10);
        }return false;
    }
};
// CNVi/CNVR identity and state; Linux get_crf_id reads these after
// activation (cnv-id 0x01080900, crf-id 0x2001910, rfid 0x20112200 here).
// Caller holds MAC access. UMAC periphery addresses carry BZ offset 0x300000.
template<class Owner> void snapshotIdentity(Owner *owner,Device &io,const char *tag) {
    static const struct {const char *name;uint32_t address;} regs[]={
        {"CnviAux",0xa200b0},{"CnvrAux",0xa2b800},{"PmuStepFlow",0xa2d588},
        {"WfpmOtpCfg1",0xa03098+0x300000},{"HpmSecondaryState",0xa03404+0x300000}};
    char key[64];
    for(const auto &r:regs) {
        const uint32_t v=io.prph(r.address);
        snprintf(key,sizeof(key),"%s%s",r.name,tag);owner->setProperty(key,v,32);
        IOLog("BE201WiFi: %s %s=0x%08x\n",tag,r.name,v);
    }
    snprintf(key,sizeof(key),"RfId%s",tag);owner->setProperty(key,io.read(0x9c),32);
    snprintf(key,sizeof(key),"HwRev%s",tag);owner->setProperty(key,io.read(0x28),32);
}
// Read-only snapshot of the VT-d unit that covers 00:14.3 (DMAR DRHD with
// INCLUDE_PCI_ALL, base 0xfc820000 on this Surface). With OpenCore
// DisableIoMapper macOS never programs it, so firmware state decides whether
// device DMA is translated (GSTS.TES) or blocked by protected memory ranges.
template<class Owner> void snapshotVtd(Owner *owner) {
    auto *desc=IOMemoryDescriptor::withPhysicalAddress(0xfc820000,0x1000,kIODirectionIn);
    if(!desc){owner->setProperty("VtdSnapshot","descriptor-failed");return;}
    auto *map=desc->map(kIOMapInhibitCache);
    if(!map){desc->release();owner->setProperty("VtdSnapshot","map-failed");return;}
    auto *r=reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
    const uint32_t version=OSReadLittleInt32(r,0x0),gsts=OSReadLittleInt32(r,0x1c),pmen=OSReadLittleInt32(r,0x64);
    owner->setProperty("VtdVersion",version,32);owner->setProperty("VtdGlobalStatus",gsts,32);
    owner->setProperty("VtdRootTable",OSReadLittleInt64(r,0x20),64);owner->setProperty("VtdProtectedMemoryEnable",pmen,32);
    owner->setProperty("VtdPlmBase",OSReadLittleInt32(r,0x68),32);owner->setProperty("VtdPlmLimit",OSReadLittleInt32(r,0x6c),32);
    owner->setProperty("VtdPhmBase",OSReadLittleInt64(r,0x70),64);owner->setProperty("VtdPhmLimit",OSReadLittleInt64(r,0x78),64);
    owner->setProperty("VtdSnapshot","read");
    IOLog("BE201WiFi: VT-d 0xfc820000 ver=0x%x gsts=0x%08x pmen=0x%08x\n",version,gsts,pmen);
    map->release();desc->release();
}
// Firmware error tables, as Linux fw/dump.c reads them after a SW error:
// addresses from TLV 54 (UMAC_DEBUG_ADDRS) and 55 (LMAC_DEBUG_ADDRS) with
// FW_ADDR_CACHE_CONTROL cleared, read through HBUS_TARG_MEM_RADDR/RDAT.
template<class Owner> void dumpErrorTables(Owner *owner,Device &io,const uint8_t *fw,size_t size) {
    uint32_t umac=0,lmac=0;
    for(size_t pos=88;pos+8<=size;) {
        const uint32_t type=be201::le32(fw+pos),len=be201::le32(fw+pos+4);
        if(len>size-pos-8)break;
        if(type==54 && len>=4)umac=be201::le32(fw+pos+8)&~0xC0000000U;
        if(type==55 && len>=4)lmac=be201::le32(fw+pos+8)&~0xC0000000U;
        pos+=8+((size_t(len)+3)&~size_t(3));
    }
    const struct {const char *name;uint32_t address;} tables[]={{"UmacErrorTable",umac},{"LmacErrorTable",lmac}};
    for(const auto &table:tables) {
        if(!table.address)continue;
        uint32_t words[16];
        io.write(0x40c,table.address);
        for(auto &w:words)w=io.read(0x41c);
        if(auto *data=OSData::withBytes(words,sizeof(words))){owner->setProperty(table.name,data);data->release();}
        IOLog("BE201WiFi: %s@0x%x valid=0x%x error_id=0x%08x w2=0x%08x w3=0x%08x w4=0x%08x w5=0x%08x data1..3=0x%08x 0x%08x 0x%08x\n",
              table.name,table.address,words[0],words[1],words[2],words[3],words[4],words[5],words[6],words[7],words[8]);
    }
}
struct ActivationGuard {
    Device &io;
    uint32_t interfaceBits,mailboxBits;
    ActivationGuard(Device &device):io(device),interfaceBits(io.read(0)&0x00480000),mailboxBits(io.read(0x88)&32) {}
    ~ActivationGuard() {
        uint32_t value=io.read(0x24);
        if(value!=UINT32_MAX)io.write(0x24,value&~((1U<<21)|64));
        value=io.read(0);
        if(value!=UINT32_MAX)io.write(0,(value&~0x00480000U)|interfaceBits);
        value=io.read(0x88);
        if(value!=UINT32_MAX)io.write(0x88,(value&~32U)|mailboxBits);
    }
};
}

void BigSurfBE201WiFi::bootFirmware() {
    setProperty("BootTransportMode","polling-masked-causes");
    setProperty("InterruptDeliveryVerified",false);
    if(!bar || bar->getLength()<0x3000) {setProperty("Stage","boot-bar-too-small");return;}
    if(pci->configRead16(kIOPCIConfigCommand)&4) {setProperty("Stage","boot-requires-bus-master-disabled");return;}
    auto *fw=OSDynamicCast(OSData,getProperty("FirmwareImage"));
    auto *pnvm=OSDynamicCast(OSData,getProperty("PNVMImage"));
    be201::Image image;
    if(!fw || be201::inspect(static_cast<const uint8_t *>(fw->getBytesNoCopy()),fw->getLength(),image)!=be201::Result::Valid) {
        setProperty("Stage","boot-firmware-validation-failed");return;
    }
    Device io {reinterpret_cast<volatile void *>(bar->getVirtualAddress())};
    const uint32_t revision=io.read(0x28),rfid=io.read(0x9c);
    if(io.read(0x24)&(1U<<21)) {setProperty("Stage","boot-mac-access-preowned");return;}
    if(((revision>>4)&0xfff)!=0x46 || ((rfid>>12)&0xfff)!=0x112) {
        setProperty("Stage","boot-unsupported-mac-rf");return;
    }
    if(dma.context.data())dma.release();
    if(!dma.allocate()) {setProperty("Stage","boot-dma-allocation-failed");return;}
    setProperty("DmaMappingsPrepared",true);
    setProperty("DeviceMapperPresent",dma.mapper!=nullptr);
    snapshotVtd(this);
    setProperty("DmaContextBus",dma.context.bus,64);setProperty("DmaRxBuffersBus",dma.rxBuffers.bus,64);
    const auto reset=be201::resetAndActivate(io);
    setProperty("ResetResult",static_cast<uint32_t>(reset),32);
    if(reset!=be201::ResetResult::Ready) {setProperty("Stage","boot-reset-activation-failed");return;}
    ActivationGuard activation {io};
    // Minimal gen2 APM setup. No RF/PHY commands are sent by this prototype.
    io.bits(0,0x00400000|0x00080000);io.bits(0x88,32);
    io.bits(0x100,0x00800000);io.bits(0x240,0xffff0000);io.bits(0x3c,2);
    io.bits(0x24,(1U<<21)|64);
    if(!io.poll(0x24,1U<<20,25000)) {setProperty("Stage","boot-mac-access-timeout");return;}
    // BZ stepping is derived from the CNVI auxiliary register, not CSR low bits.
    // WFPM_CTRL_REG AUX_IF_MAC_OWNER only for this read, then hand it back.
    // Leaving it set makes the runtime firmware assert NMI_INTERRUPT_PREG
    // (error 0x20000088, data3 0xd03030) before ALIVE; in Linux the start_hw
    // software reset clears it after probe's get_crf_id.
    const uint32_t wfpmCtrl=io.prph(0xd03030);
    io.prph(0xd03030,wfpmCtrl|0x80000000);
    const uint32_t cnvi=io.prph(0xa200b0);
    io.prph(0xd03030,wfpmCtrl&~0x80000000U);
    unsigned step=(cnvi>>24)&15;
    if((cnvi&0xfff)==0x930 && step==0)step=1;
    setProperty("CNVIAuxChip",cnvi,32);
    if(cnvi==UINT32_MAX || step!=1) {setProperty("Stage","boot-firmware-mac-step-mismatch");io.write(0x24,io.read(0x24)&~((1U<<21)|64));return;}
    // Linux order: probe reads the CNVI/CRF ids, then start_hw software-resets
    // the NIC and runs APM init before firmware load, so no host WFPM access
    // survives into the firmware. Restoring the register alone still left the
    // PREG NMI on 0xd03030; reset and re-activate here as Linux does.
    const auto second=be201::resetAndActivate(io);
    setProperty("SecondResetResult",static_cast<uint32_t>(second),32);
    if(second!=be201::ResetResult::Ready) {setProperty("Stage","boot-second-reset-activation-failed");return;}
    io.bits(0,0x00400000|0x00080000);io.bits(0x88,32);
    io.bits(0x100,0x00800000);io.bits(0x240,0xffff0000);io.bits(0x3c,2);
    io.bits(0x24,(1U<<21)|64);
    if(!io.poll(0x24,1U<<20,25000)) {setProperty("Stage","boot-second-mac-access-timeout");return;}
    // Exact-Surface STEP data from the personality (UEFI UefiCnvCommonSTEP).
    if(auto *n=OSDynamicCast(OSNumber,getProperty("StepMailbox0")))dma.stepMailbox0=n->unsigned32BitValue();
    if(auto *n=OSDynamicCast(OSNumber,getProperty("StepMailbox1")))dma.stepMailbox1=n->unsigned32BitValue();
    setProperty("StepMailboxUsed0",dma.stepMailbox0,32);setProperty("StepMailboxUsed1",dma.stepMailbox1,32);
    if(!dma.prepareFirmware(static_cast<const uint8_t *>(fw->getBytesNoCopy()),fw->getLength(),
                            static_cast<uint16_t>(revision|step))) {
        setProperty("Stage","boot-firmware-dma-preparation-failed");io.write(0x24,io.read(0x24)&~((1U<<21)|64));return;
    }
    io.write(0xc,0);io.write(0x2804,UINT32_MAX);io.write(0x280c,UINT32_MAX);
    // Record and clear every latched cause before ROM start, including the
    // MSI-X FH/HW cause registers (0x2800/0x2808) that the reset may leave set
    // (Linux clears causes before relying on them).
    setProperty("PreStartCause",io.read(8),32);setProperty("PreStartHwCause",io.read(0x2808),32);
    setProperty("PreStartFhCause",io.read(0x2800),32);
    io.write(8,UINT32_MAX);io.write(0x10,UINT32_MAX);
    io.write(0x2800,UINT32_MAX);io.write(0x2808,UINT32_MAX);
    io.write(0x5c,6);io.bits(0xa8,0x800fffff);
    // MSI cause format; host interrupt masks remain disabled. Polling verifies
    // firmware progress independently of macOS interrupt routing.
    io.prph(0xd05c00,(io.prph(0xd05c00)&~(1U<<25))|(1U<<24));
    // Linux probe parity: PCI_CFG_RETRY_TIMEOUT (config 0x41) = 0 (drv.c and
    // trans.c) and CSR_INT_COALESCING = IWL_HOST_INT_TIMEOUT_DEF (gen2 rx init).
    setProperty("PciRetryTimeoutBefore",pci->configRead8(0x41),8);
    pci->configWrite8(0x41,0);
    *(reinterpret_cast<volatile uint8_t *>(io.base)+4)=0x40;OSSynchronizeIO();
    pci->setBusMasterEnable(true);
    if(!(pci->configRead16(kIOPCIConfigCommand)&4)) {setProperty("Stage","boot-bus-master-enable-failed");return;}
    dma.exposed=true;
    setProperty("DmaAddressesPublishedToHardware",true);
    setProperty("DmaImlBus",dma.iml.bus,64);setProperty("DmaScratchBus",dma.scratch.bus,64);
    io.write64(0x118,dma.context.bus);io.write64(0x120,dma.iml.bus);
    io.write(0x128,static_cast<uint32_t>(dma.imlBytes));io.bits(0,2);
    // Linux never holds MAC access across ROM start: every periphery access is
    // a grab/release pair, so bit 21 is clear when ROM_START is set.
    io.release();setProperty("MacAccessHeldAtRomStart",(io.read(0x24)&(1U<<21))!=0);
    io.write(0x2c,0x01010101);io.bits(0x24,1U<<7);
    setProperty("Stage","rom-started-waiting-hardware-alive");
    bool stocked=false,alive=false,complete=false,failed=false,pnvmRequested=false;
    unsigned readIndex=0,writeIndex=504;
    bool posted[512]={};
    for(unsigned i=0;i<504;++i)posted[i]=true;
    unsigned pending[8]={},pendingCount=0;
    unsigned completions=0,bit25Events=0;
    be201::Alive aliveData;
    // Three seconds total, including PNVM; no indefinite firmware waits.
    for(unsigned elapsed=0;elapsed<3000 && !complete && !failed;++elapsed) {
        const uint32_t cause=io.read(8),hw=io.read(0x2808);
        if((cause || hw) && !getProperty("FirstCauseElapsedMs")) {
            setProperty("FirstCause",cause,32);setProperty("FirstHwCause",hw,32);
            setProperty("FirstCauseElapsedMs",elapsed,32);
            IOLog("BE201WiFi: first cause=0x%08x hw=0x%08x at %u ms\n",cause,hw,elapsed);
        }
        if(cause==UINT32_MAX || hw==UINT32_MAX) {setProperty("Stage","boot-device-inaccessible");break;}
        // BZ error bits 29 (HW) and 5 (SW_ERR_BZ) in both registers; the BE201
        // mirrors the BZ HW causes in CSR_INT, and bit 25, the pre-BZ SW_ERR, fires
        // around ALIVE in a healthy start (be201::firmwareStartError, as the driver).
        // Bit25FirstElapsedMs records the first bit 25.
        if(((cause|hw)&(1U<<25)) && !(bit25Events++))setProperty("Bit25FirstElapsedMs",elapsed,32);
        if(be201::firmwareStartError(cause,hw)) {
            setProperty("ErrorCause",cause,32);setProperty("ErrorHwCause",hw,32);setProperty("ErrorElapsedMs",elapsed,32);
            IOLog("BE201WiFi: firmware error cause=0x%08x hw=0x%08x at %u ms\n",cause,hw,elapsed);
            setProperty("Stage","boot-firmware-error");break;
        }
        if((cause&1 || hw&1) && !stocked) {
            stocked=true;io.write(0x460,(512U<<16)|writeIndex);
            setProperty("HardwareAliveCauseObserved",true);setProperty("HardwareAliveElapsedMs",elapsed,32);
            IOLog("BE201WiFi: hardware ALIVE cause=0x%08x hw=0x%08x at %u ms\n",cause,hw,elapsed);
            setProperty("Stage","hardware-alive-waiting-notification");
        }
        if(cause)io.write(8,cause);if(hw)io.write(0x2808,hw);
        const auto *status=static_cast<const uint8_t *>(dma.rxStatus.data());
        OSSynchronizeIO();
        const unsigned closed=be201::rxClosedIndex(OSReadLittleInt16(status,0));
        unsigned budget=512;
        while(readIndex!=closed && budget-- && !failed) {
            const auto *completion=static_cast<const uint8_t *>(dma.rxCompletion.data())+readIndex*4;
            unsigned id=OSReadLittleInt16(completion,0);
            if(!stocked || !id || id>512 || !posted[id-1] || (completion[2]&1)) {setProperty("Stage","boot-invalid-rx-completion");failed=true;break;}
            posted[id-1]=false;++completions;
            const auto *buffer=static_cast<const uint8_t *>(dma.rxBuffers.data())+(id-1)*4096;
            // BZ carries one packet per buffer; never parse recycled tail bytes.
            const uint32_t lenFlags=be201::le32(buffer);
            const size_t length=be201::firstRxPacketLength(buffer,4096);
            if(lenFlags && lenFlags!=0x55550000 && !length) {setProperty("Stage","boot-invalid-rx-packet");failed=true;break;}
            if(length) {
                const uint8_t command=buffer[4],group=buffer[5];
                const uint8_t *payload=buffer+8;
                if(command==1 && group==0 && !alive) {
                    if(!be201::parseAlive(payload,length-4,image.aliveVersion,aliveData)) {setProperty("Stage","boot-invalid-alive-notification");failed=true;break;}
                    alive=true;setProperty("FirmwareAlive",true);setProperty("Stage","firmware-alive");
                    setProperty("FirmwareRunning",true);
                    setProperty("AliveSKU",aliveData.sku,sizeof(aliveData.sku));
                }
                if(command==0xfe && group==0xc && pnvmRequested) {
                    if(length-4<4) {setProperty("Stage","boot-short-pnvm-completion");failed=true;break;}
                    const uint32_t statusCode=be201::le32(payload);setProperty("PNVMStatus",statusCode,32);
                    // Linux fw/pnvm.c:iwl_pnvm_complete_fn accepts the notification
                    // whatever its status and only logs it; this Surface reports
                    // 0x00050001 with c107. Record it, do not fail on it.
                    complete=true;
                    setProperty("PNVMComplete",complete);setProperty("Stage","pnvm-complete");
                }
            }
            // Return this receive buffer to the free ring, leaving one slot empty.
            OSWriteLittleInt16(dma.rxTransfer.data(),writeIndex*16,static_cast<uint16_t>(id));
            OSWriteLittleInt64(dma.rxTransfer.data(),writeIndex*16+8,dma.rxBuffers.bus+(id-1)*4096);
            writeIndex=(writeIndex+1)&511;readIndex=(readIndex+1)&511;
            pending[pendingCount++]=id;
            if(pendingCount==8) {
                for(unsigned i=0;i<8;++i)posted[pending[i]-1]=true;
                pendingCount=0;
                OSSynchronizeIO();io.write(0x460,(512U<<16)|writeIndex);
            }
        }
        if(alive && !pnvmRequested && !failed) {
            // c107 Intel BZ uses its embedded PNVM, as Linux fw/pnvm.c does.
            // Keep external PNVM only for the older c101 comparison image.
            const auto *pnvmBytes=image.pnvmLength?
                static_cast<const uint8_t *>(fw->getBytesNoCopy())+image.pnvmOffset:
                pnvm?static_cast<const uint8_t *>(pnvm->getBytesNoCopy()):nullptr;
            const size_t pnvmLength=image.pnvmLength?image.pnvmLength:pnvm?pnvm->getLength():0;
            setProperty("PNVMSource",image.pnvmLength?"firmware-tlv74":"external-c101");
            if(!dma.preparePnvm(pnvmBytes,pnvmLength,aliveData.sku,
                                static_cast<uint16_t>((revision>>4)&0xfff),static_cast<uint16_t>((rfid>>12)&0xfff),image.fragmentedPnvm)) {
                setProperty("Stage","pnvm-selection-or-mapping-failed");break;
            }
            OSSynchronizeIO();
            if(!io.grab()) {io.release();setProperty("Stage","pnvm-doorbell-mac-access-failed");break;}
            io.prph(0xd05c04,1U<<20);io.release();pnvmRequested=true;
            setProperty("Stage","pnvm-doorbell-waiting-completion");
        }
        IOSleep(1);
    }
    if(!complete && !failed) {
        // Preserve concrete error stages; only replace an outstanding wait.
        if(auto *stage=OSDynamicCast(OSString,getProperty("Stage")))
            if(stage->isEqualTo("rom-started-waiting-hardware-alive") || stage->isEqualTo("hardware-alive-waiting-notification") ||
               stage->isEqualTo("pnvm-doorbell-waiting-completion"))setProperty("Stage",alive?"pnvm-timeout":"firmware-alive-timeout");
    }
    if(!complete) {
        // Linux fw/dump.c:iwl_fwrt_dump_iml_error_log plus the PCs it samples;
        // BZ UMAC periphery addresses carry umac_prph_offset 0x300000 (cfg/bz.c).
        static const struct {const char *name;uint32_t address;} rom[]={
            {"RomErrorState",0xa038c4+0x300000},{"RomData1",0xa038c0+0x300000},
            {"RomWfpmAuthKey0",0xa03088+0x300000},{"RomUmacPC",0xa05c18+0x300000},
            {"RomLmacPC",0xa05c1c+0x300000},{"RomWfpmGp2",0xa030b4+0x300000}};
        setProperty("RomDumpMacAccess",io.grab());
        for(const auto &r:rom) {
            const uint32_t value=io.prph(r.address);setProperty(r.name,value,32);
            IOLog("BE201WiFi: %s=0x%08x\n",r.name,value);
        }
        snapshotIdentity(this,io,"AtFailure");
        // RX side at failure: did the firmware write any completion or status?
        OSSynchronizeIO();
        auto capture=[this](const char *name,const void *bytes,size_t n){
            if(auto *d=OSData::withBytes(bytes,static_cast<unsigned>(n))){setProperty(name,d);d->release();}};
        capture("RxStatusRaw",dma.rxStatus.data(),16);
        capture("RxCompletionHead",dma.rxCompletion.data(),32);
        capture("RxTransferHead",dma.rxTransfer.data(),32);
        capture("RxBuffer1Head",dma.rxBuffers.data(),64);
        capture("RxBuffer2Head",static_cast<const uint8_t *>(dma.rxBuffers.data())+4096,64);
        setProperty("RxReadIndexAtFailure",readIndex,32);setProperty("RxWriteIndexAtFailure",writeIndex,32);
        dumpErrorTables(this,io,static_cast<const uint8_t *>(fw->getBytesNoCopy()),fw->getLength());
        io.release();
        setProperty("RomFuncScratch",io.read(0x2c),32);setProperty("RomGpControl",io.read(0x24),32);
    }
    setProperty("BlockedAt",complete?"initial-endpoint-complete-no-phy-or-network":"firmware-startup-did-not-complete");
    setProperty("RxCompletionsObserved",completions,32);setProperty("Bit25Events",bit25Events,32);
    // Stop DMA first. A failure keeps every IOVM mapping pinned permanently,
    // rather than return device-reachable pages to the allocator.
    io.write(0xc,0);io.write(0x2804,UINT32_MAX);io.write(0x280c,UINT32_MAX);
    const bool stopped=be201::stopBusMaster(io);
    pci->setBusMasterEnable(false);
    setProperty("PCIBusMasterDisabled",!(pci->configRead16(kIOPCIConfigCommand)&4));
    setProperty("DmaStopAcknowledged",stopped);
    io.bits(0x24,1U<<31);IOSleep(10);
    const uint32_t control=io.read(0x24);
    if(control!=UINT32_MAX)io.write(0x24,control&~((1U<<21)|64));
    dma.exposed=!stopped;
    if(stopped)setProperty("FirmwareRunning",false);
    else removeProperty("FirmwareRunning");
    setProperty("FirmwareStateAfterShutdown",stopped?"stopped-reset-issued":"reset-issued-stop-unconfirmed");
    setProperty("DmaMappingsRetainedForSafety",!stopped);
    if(stopped)dma.release();
}
