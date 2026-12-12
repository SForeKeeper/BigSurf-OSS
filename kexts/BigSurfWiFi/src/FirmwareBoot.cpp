// SPDX-License-Identifier: BSD-3-Clause
#include "MldTransport.hpp"
#include "FirmwareImage.hpp"
#include <IOKit/IOLib.h>
#include <libkern/OSByteOrder.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>

namespace {
struct Device {
    volatile void *base;
    uint32_t read(uint32_t reg) { return OSReadLittleInt32(base,reg); }
    void write(uint32_t reg,uint32_t value) { OSWriteLittleInt32(base,reg,value); OSSynchronizeIO(); }
    void bits(uint32_t reg,uint32_t value) { write(reg,read(reg)|value); }
    void write64(uint32_t reg,uint64_t value) { write(reg,static_cast<uint32_t>(value));write(reg+4,static_cast<uint32_t>(value>>32)); }
    void delay(unsigned us) { if(us>=1000) IOSleep((us+999)/1000);else IODelay(us); }
    uint32_t prph(uint32_t address) {return be201::prphRead(*this,address);}
    void prph(uint32_t address,uint32_t value) {be201::prphWrite(*this,address,value);}
    // Linux pcie/gen1_2/trans.c BZ grab/release: request MAC access (bit 21),
    // wait for MAC_STATUS (bit 20) up to 15 ms; release clears bit 21 again.
    bool grab() {return be201::macGrab(*this);}
    void release() {be201::macRelease(*this);}
    bool poll(uint32_t reg,uint32_t mask,unsigned us) {
        for(unsigned elapsed=0;elapsed<us;elapsed+=10) {
            const uint32_t v=read(reg);if(v==UINT32_MAX)return false;if((v&mask)==mask)return true;IODelay(10);
        }return false;
    }
};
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

bool MldTransport::bootFirmware() {
    setProperty("BootTransportMode","polling-masked-causes");
    setProperty("InterruptDeliveryVerified",false);
    if(!bar || bar->getLength()<0x3000) {setProperty("Stage","boot-bar-too-small");return false;}
    if(pci->configRead16(kIOPCIConfigCommand)&4) {setProperty("Stage","boot-requires-bus-master-disabled");return false;}
    auto *fw=OSDynamicCast(OSData,getProperty("FirmwareImage"));
    be201::Image image;
    if(!fw || be201::inspect(static_cast<const uint8_t *>(fw->getBytesNoCopy()),fw->getLength(),image)!=be201::Result::Valid) {
        setProperty("Stage","boot-firmware-validation-failed");return false;
    }
    Device io {reinterpret_cast<volatile void *>(bar->getVirtualAddress())};
    const uint32_t revision=io.read(0x28),rfid=io.read(0x9c);
    if(io.read(0x24)&(1U<<21)) {setProperty("Stage","boot-mac-access-preowned");return false;}
    if(((revision>>4)&0xfff)!=0x46 || ((rfid>>12)&0xfff)!=0x112) {
        setProperty("Stage","boot-unsupported-mac-rf");return false;
    }
    setProperty("RfIdCdb",(rfid & (1U<<28))!=0); // CSR_HW_RFID_IS_CDB, from the probe read above.
    if(!dma.allocate()) {bootDmaNoMemory=true;setProperty("Stage","boot-dma-allocation-failed");return false;}
    setProperty("DmaMappingsPrepared",true);
    setProperty("DeviceMapperPresent",dma.mapper!=nullptr);
    const auto reset=be201::resetAndActivate(io);
    hardwareTouched=reset==be201::ResetResult::Ready || reset==be201::ResetResult::ActivationTimeout;
    setProperty("ResetResult",static_cast<uint32_t>(reset),32);
    if(reset!=be201::ResetResult::Ready) {setProperty("Stage","boot-reset-activation-failed");return false;}
    // Persistent transport retains active ownership until stopAndQuiesce().
    // Minimal gen2 APM setup. No RF/PHY commands are sent by this prototype.
    io.bits(0,0x00400000|0x00080000);io.bits(0x88,32);
    io.bits(0x100,0x00800000);io.bits(0x240,0xffff0000);io.bits(0x3c,2);
    io.bits(0x24,(1U<<21)|64);
    if(!io.poll(0x24,1U<<20,25000)) {setProperty("Stage","boot-mac-access-timeout");return false;}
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
    if(cnvi==UINT32_MAX || step!=1) {setProperty("Stage","boot-firmware-mac-step-mismatch");io.write(0x24,io.read(0x24)&~((1U<<21)|64));return false;}
    // Linux order: probe reads the CNVI/CRF ids, then start_hw software-resets
    // and runs APM init, so no host WFPM access precedes firmware load. Without
    // this the firmware asserts NMI_INTERRUPT_PREG on WFPM_CTRL_REG (0xd03030).
    const auto second=be201::resetAndActivate(io);
    setProperty("SecondResetResult",static_cast<uint32_t>(second),32);
    if(second!=be201::ResetResult::Ready) {setProperty("Stage","boot-second-reset-activation-failed");return false;}
    io.bits(0,0x00400000|0x00080000);io.bits(0x88,32);
    io.bits(0x100,0x00800000);io.bits(0x240,0xffff0000);io.bits(0x3c,2);
    io.bits(0x24,(1U<<21)|64);
    if(!io.poll(0x24,1U<<20,25000)) {setProperty("Stage","boot-second-mac-access-timeout");return false;}
    // Exact-Surface STEP data from the personality (UEFI UefiCnvCommonSTEP).
    dma.stepMailbox0=dma.stepMailbox1=0;
    if(auto *n=OSDynamicCast(OSNumber,getProperty("StepMailbox0")))dma.stepMailbox0=n->unsigned32BitValue();
    if(auto *n=OSDynamicCast(OSNumber,getProperty("StepMailbox1")))dma.stepMailbox1=n->unsigned32BitValue();
    // Keep effective inputs on the PCI nub even if initialization later fails.
    pci->setProperty("BigSurfWiFiStepMailbox0",dma.stepMailbox0,32);
    pci->setProperty("BigSurfWiFiStepMailbox1",dma.stepMailbox1,32);
    if(!dma.prepareFirmware(static_cast<const uint8_t *>(fw->getBytesNoCopy()),fw->getLength(),
                            static_cast<uint16_t>(revision|step))) {
        bootDmaNoMemory=true;
        setProperty("Stage","boot-firmware-dma-preparation-failed");io.write(0x24,io.read(0x24)&~((1U<<21)|64));return false;
    }
    if(topResetPrepared()) {
        // Linux iwl_trans_determine_restart_mode (iwl-trans.c:154-163) selects
        // IWL_RESET_MODE_PROD_RESET on BE201 (BZ MAC 0x46 + FM RF 0x112, where
        // iwl_trans_is_top_reset_supported is false) and IWL_RESET_MODE_TOP_RESET
        // only on SC2/SC2F+ + PE+ devices, escalating to PROD_RESET if TOP_RESET
        // fails. FirmwareBootProductionTests caps this boot/reset failure path at
        // 112 MMIO and PCI configuration operations.
        auto restartHardware=[&]() {
            pci->setBusMasterEnable(false);
            const uint16_t command=pci->configRead16(kIOPCIConfigCommand);
            if(command==UINT16_MAX || (command&4))return false;
            const auto resetResult=be201::resetAndActivate(io);
            setProperty("TopResetWifiRestartResult",static_cast<uint32_t>(resetResult),32);
            if(resetResult!=be201::ResetResult::Ready)return false;
            io.bits(0,0x00400000|0x00080000);io.bits(0x88,32);
            io.bits(0x100,0x00800000);io.bits(0x240,0xffff0000);io.bits(0x3c,2);
            io.bits(0x24,(1U<<21)|64);
            return io.poll(0x24,1U<<20,25000);
        };
        struct ProductResetIO {
            MldTransport *self;Device &io;IOPCIDevice *pci;decltype(restartHardware) &restart;
            bool iamtPresent(){return (io.read(0)&bigsurf::cnvi::IamtUpBit)!=0;}
            bool disableBusMaster(){
                pci->setBusMasterEnable(false);
                const uint16_t command=pci->configRead16(kIOPCIConfigCommand);
                if(command==UINT16_MAX || (command&4)) {
                    self->setProperty("Stage","top-reset-bus-master-disable-failed");
                    return false;
                }
                return true;
            }
            void savePciState(){pci->saveDeviceState(0x80000000U);} // kIOPCIConfigShadowPermanent
            bool acpiProductReset(){return self->performAcpiProductReset();}
            void restorePciState(){
                pci->restoreDeviceState(0);
                pci->setMemoryEnable(true);
                pci->setBusMasterEnable(false);
            }
            bool devicePresent(){
                const uint16_t vendor=pci->configRead16(0),command=pci->configRead16(kIOPCIConfigCommand);
                return vendor!=UINT16_MAX && command!=UINT16_MAX && (command&2)!=0 && (command&4)==0;
            }
            void delayMicroseconds(unsigned us){io.delay(us);}
            bool restartWifiHardware(){return restart();}
        } productIO{this,io,pci,restartHardware};
        struct TopResetIO {
            MldTransport *self;Device &io;IOPCIDevice *pci;be201::BootDma &dma;decltype(restartHardware) &restart;
            uint32_t controlFlags() const {return OSReadLittleInt32(dma.scratch.data(),8);}
            void controlFlags(uint32_t value){OSWriteLittleInt32(dma.scratch.data(),8,value);}
            void synchronizeScratch(){OSSynchronizeIO();}
            uint32_t ipcState(){return io.read(0x110);}
            bool resetDone(){
                const uint32_t csr=io.read(8),hw=io.read(0x2808);
                if(csr==UINT32_MAX || hw==UINT32_MAX)return false;
                const bool done=((csr|hw)&bigsurf::cnvi::ResetDoneBit)!=0;
                if(csr&bigsurf::cnvi::ResetDoneBit)io.write(8,bigsurf::cnvi::ResetDoneBit);
                if(hw&bigsurf::cnvi::ResetDoneBit)io.write(0x2808,bigsurf::cnvi::ResetDoneBit);
                return done;
            }
            void delayMicroseconds(unsigned us){io.delay(us);}
            bool kickTopReset(){
                io.write(0xc,0);io.write(0x2804,UINT32_MAX);io.write(0x280c,UINT32_MAX);
                io.write(8,UINT32_MAX);io.write(0x10,UINT32_MAX);io.write(0x2800,UINT32_MAX);io.write(0x2808,UINT32_MAX);
                io.write(0x5c,6);io.bits(0xa8,0x800fffff);
                io.prph(0xd05c00,(io.prph(0xd05c00)&~(1U<<25))|(1U<<24));
                pci->setBusMasterEnable(true);
                const uint16_t command=pci->configRead16(kIOPCIConfigCommand);
                if(command==UINT16_MAX || !(command&4)) {
                    self->setProperty("Stage","top-reset-bus-master-enable-failed");return false;
                }
                dma.exposed=true;io.write64(0x118,dma.context.bus);io.write64(0x120,dma.iml.bus);
                io.write(0x128,static_cast<uint32_t>(dma.imlBytes));io.bits(0,2);
                io.release();io.write(0x2c,0x01010101);io.bits(0x24,1U<<7);
                self->setProperty("Stage","top-reset-waiting-completion");return true;
            }
            bool restartWifiHardware(){return restart();}
        } resetIO{this,io,pci,dma,restartHardware};

        bool escalateToProduct=false;
        IOLockLock(topResetLock);escalateToProduct=topReset.topAttemptFailed();IOLockUnlock(topResetLock);
        const auto mode=bigsurf::cnvi::determineCnviResetMode(revision,rfid,escalateToProduct);
        setProperty("TopResetMode",mode==bigsurf::cnvi::CnviResetMode::ProductReset?"product":"top");
        auto result=mode==bigsurf::cnvi::CnviResetMode::ProductReset ?
            bigsurf::cnvi::requestProductReset(productIO) :
            bigsurf::cnvi::requestTopReset(resetIO);
        if(mode==bigsurf::cnvi::CnviResetMode::TopReset &&
           !bigsurf::cnvi::productResetCompleted(result) &&
           result!=bigsurf::cnvi::HandshakeResult::Follower &&
           result!=bigsurf::cnvi::HandshakeResult::DeviceGone) {
            // Linux iwl_trans_determine_restart_mode (iwl-trans.c:155-156):
            // IWL_ERR_TYPE_TOP_RESET_FAILED escalates immediately to PROD_RESET.
            IOLockLock(topResetLock);topReset.noteTopAttemptFailed(true);IOLockUnlock(topResetLock);
            setProperty("TopResetMode","product-escalated");
            result=bigsurf::cnvi::requestProductReset(productIO);
        }
        recordTopReset(result);
        setProperty("TopResetHandshake",static_cast<uint32_t>(result),32);
        setProperty("TopResetProductResetComplete",bigsurf::cnvi::productResetCompleted(result));
        if(result!=bigsurf::cnvi::HandshakeResult::Complete) {
            setProperty("Stage",bigsurf::cnvi::productResetCompleted(result)?
                        "top-reset-complete-wifi-restart-failed":
                        result==bigsurf::cnvi::HandshakeResult::Follower?
                        "top-reset-follower-yielded":"top-reset-failed");
            return false;
        }
        setProperty("Stage","top-reset-complete-restarting-wifi");
    }
    io.write(0xc,0);io.write(0x2804,UINT32_MAX);io.write(0x280c,UINT32_MAX);
    io.write(8,UINT32_MAX);io.write(0x10,UINT32_MAX);
    io.write(0x2800,UINT32_MAX);io.write(0x2808,UINT32_MAX);
    io.write(0x5c,6);io.bits(0xa8,0x800fffff);
    // MSI cause format; host interrupt masks remain disabled. Polling verifies
    // firmware progress independently of macOS interrupt routing.
    io.prph(0xd05c00,(io.prph(0xd05c00)&~(1U<<25))|(1U<<24));
    pci->setBusMasterEnable(true);
    const auto pciCommand=pci->configRead16(kIOPCIConfigCommand);
    if(pciCommand==UINT16_MAX || !(pciCommand&4)) {setProperty("Stage","boot-bus-master-enable-failed");return false;}
    dma.exposed=true;
    setProperty("DmaAddressesPublishedToHardware",true);
    io.write64(0x118,dma.context.bus);io.write64(0x120,dma.iml.bus);
    io.write(0x128,static_cast<uint32_t>(dma.imlBytes));io.bits(0,2);
    // As in the hardware-tested diagnostic and Linux: no MAC access is held
    // across ROM start; periphery accesses after this are grab/release pairs.
    io.release();
    io.write(0x2c,0x01010101);io.bits(0x24,1U<<7);
    setProperty("Stage","rom-started-waiting-hardware-alive");
    bool stocked=false,aliveObserved=false,complete=false,failed=false,pnvmRequested=false;
    bool bootLoopTopFatalObserved=false;
    unsigned &readIndex=rxRead, &writeIndex=rxWrite;
    readIndex=0;writeIndex=504;
    for(auto &entry:posted)entry=false;
    for(unsigned i=0;i<504;++i)posted[i]=true;
    pendingCount=0;
    unsigned completions=0;
    // First poll (ms after ROM start) with bit 25, the pre-BZ SW_ERR that a
    // healthy BE201 start raises after the clear above; not an error on BZ.
    uint32_t bit25FirstMs=UINT32_MAX;
    be201::Alive &aliveData=alive;
    // Three seconds total, including PNVM; no indefinite firmware waits.
    for(unsigned elapsed=0;elapsed<3000 && !complete && !failed;++elapsed) {
        const uint32_t cause=io.read(8),hw=io.read(0x2808);
        if(cause==UINT32_MAX || hw==UINT32_MAX) {setProperty("Stage","boot-device-inaccessible");break;}
        const auto topFatal=observeTopFatal(cause,hw);
        if(topFatal!=bigsurf::cnvi::WifiResetTransaction::FatalObservation::None) {
            bootLoopTopFatalObserved=true;
            setProperty("Stage",topFatal==bigsurf::cnvi::WifiResetTransaction::FatalObservation::DuringActive?
                        "boot-second-top-fatal":"boot-top-fatal");break;
        }
        if(((cause|hw)&be201::preBzSwErrBit) && bit25FirstMs==UINT32_MAX)bit25FirstMs=elapsed;
        if(be201::firmwareStartError(cause,hw)) {setProperty("Stage","boot-firmware-error");break;}
        if((cause&1 || hw&1) && !stocked) {
            stocked=true;io.write(0x460,(512U<<16)|writeIndex);
            setProperty("HardwareAliveCauseObserved",true);
            setProperty("Stage","hardware-alive-waiting-notification");
        }
        if(cause)io.write(8,cause);if(hw)io.write(0x2808,hw);
        const auto *status=static_cast<const uint8_t *>(dma.rxStatus.data());
        OSSynchronizeIO();
        unsigned closed=OSReadLittleInt16(status,0)&511;
        unsigned budget=512;
        while(readIndex!=closed && budget-- && !failed) {
            const auto *completion=static_cast<const uint8_t *>(dma.rxCompletion.data())+readIndex*4;
            unsigned id=OSReadLittleInt16(completion,0);
            if(!stocked || !id || id>512 || !posted[id-1] || (completion[2]&1)) {setProperty("Stage","boot-invalid-rx-completion");failed=true;break;}
            posted[id-1]=false;++completions;
            const auto *buffer=dma.rxBuffers.pageData(id-1);
            // One packet per receive buffer on AX210 and later.
            for(size_t offset=0;offset==0;) {
                const uint32_t lenFlags=be201::le32(buffer+offset);
                if(lenFlags==0 || lenFlags==0x55550000)break;
                const size_t length=lenFlags&0x3fff;
                if(length<4 || length>4092-offset) {setProperty("Stage","boot-invalid-rx-packet");failed=true;break;}
                const uint8_t command=buffer[offset+4],group=buffer[offset+5];
                const uint8_t *payload=buffer+offset+8;
                if(command==1 && group==0 && !aliveObserved) {
                    if(!be201::parseAlive(payload,length-4,image.aliveVersion,aliveData)) {setProperty("Stage","boot-invalid-alive-notification");failed=true;break;}
                    aliveObserved=true;setProperty("FirmwareAlive",true);setProperty("Stage","firmware-alive");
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
                offset+=(length+4+63)&~size_t(63);
            }
            // Return this receive buffer to the free ring, leaving one slot empty.
            OSWriteLittleInt16(dma.rxTransfer.data(),writeIndex*16,static_cast<uint16_t>(id));
            OSWriteLittleInt64(dma.rxTransfer.data(),writeIndex*16+8,dma.rxBuffers.pageBus(id-1));
            writeIndex=(writeIndex+1)&511;readIndex=(readIndex+1)&511;
            pending[pendingCount++]=id;
            if(pendingCount==8) {
                for(unsigned i=0;i<8;++i)posted[pending[i]-1]=true;
                pendingCount=0;
                OSSynchronizeIO();io.write(0x460,(512U<<16)|writeIndex);
            }
        }
        if(aliveObserved && !pnvmRequested && !failed) {
            // Linux selects embedded PNVM for Intel-SKU BZ. The standalone
            // file can be from another firmware generation despite matching
            // SKU/hardware IDs. Firmware inspection bounds and requires TLV74.
            const auto *pnvm=static_cast<const uint8_t *>(fw->getBytesNoCopy())+image.pnvmOffset;
            pci->setProperty("BigSurfWiFiPNVMSource","firmware-tlv74");
            pci->setProperty("BigSurfWiFiPNVMImageBytes",static_cast<uint64_t>(image.pnvmLength),32);
            if(!dma.preparePnvm(pnvm,image.pnvmLength,aliveData.sku,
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
    pci->setProperty("BigSurfWiFiFirmwareStartBit25FirstMs",bit25FirstMs,32);
    if(!complete && !failed) {
        // Preserve concrete error stages; only replace an outstanding wait.
        if(auto *stage=OSDynamicCast(OSString,getProperty("Stage")))
            if(stage->isEqualTo("rom-started-waiting-hardware-alive") || stage->isEqualTo("hardware-alive-waiting-notification") ||
               stage->isEqualTo("pnvm-doorbell-waiting-completion"))setProperty("Stage",aliveObserved?"pnvm-timeout":"firmware-alive-timeout");
    }
    setProperty("BlockedAt",complete?"initial-endpoint-complete-no-phy-or-network":"firmware-startup-did-not-complete");
    if(!complete && !startCaptured) {
        // What Linux prints on a failed start (iwl_pcie_dump_csr, the ALIVE
        // timeout and IML/ROM registers), read once before the stop resets it.
        // CSR_INT and the MSI-X HW cause are not acknowledged on an error exit.
        startCaptured=true;
        be201::StartFailureRegisters r;be201::captureStartFailure(io,startAttempt,r);
        // The loop leaves an observed fatal cause unacknowledged, so its failure
        // snapshot is the same event. A bit first seen in this later snapshot is
        // a distinct observation even while a reset generation remains active.
        if(bigsurf::cnvi::newFailureSnapshotTopFatal(bootLoopTopFatalObserved,r.interrupt,r.msixHwCause))
            observeTopFatal(r.interrupt,r.msixHwCause);
        auto *stage=OSDynamicCast(OSString,getProperty("Stage"));
        char text[640];size_t used=0;
        auto clamp=[&](int n){used+=n>0?size_t(n):0;if(used>=sizeof(text))used=sizeof(text)-1;};
        clamp(snprintf(text,sizeof(text),"attempt=%u stage=%s HW_IF_CONFIG=0x%08x CSR_INT=0x%08x CSR_RESET=0x%08x GP_CNTRL=0x%08x "
                       "FUNC_SCRATCH=0x%08x IML_RESP=0x%08x MSIX_HW_CAUSE=0x%08x",r.attempt,stage?stage->getCStringNoCopy():"-",
                       r.hwIfConfig,r.interrupt,r.reset,r.gpControl,r.funcScratch,r.imlResponse,r.msixHwCause));
        if(r.periphery)
            clamp(snprintf(text+used,sizeof(text)-used," SB_CPU1=0x%08x SB_CPU2=0x%08x LMAC1_PD=0x%08x HPM_SECONDARY=0x%08x OTP_CFG7=0x%08x/0x%08x",
                           r.sbCpu1,r.sbCpu2,r.lmac1PdNotification,r.hpmSecondaryState,r.otpCfg7Address,r.otpCfg7Data));
        uint32_t u[16]={},l[16]={};
        if(r.periphery && ((r.interrupt|r.msixHwCause)&((1U<<29)|(1U<<25)|(1U<<5))) && readErrorTable(true,u) && readErrorTable(false,l))
            clamp(snprintf(text+used,sizeof(text)-used," UMAC id=0x%08x data1=0x%08x data2=0x%08x data3=0x%08x LMAC id=0x%08x data1=0x%08x",
                           u[1],u[6],u[7],u[8],l[1],l[7]));
        setProperty("FirmwareStartFailure",text);pci->setProperty("BigSurfWiFiFirmwareStartFailure",text);
        IOLog("BigSurfWiFi: firmware start failed: %s\n",text);
    }
    setProperty("RxCompletionsObserved",completions,32);
    if(!complete) {stopAndQuiesce();return false;}
    running=true;
    // trans-gen2.c iwl_trans_pcie_gen2_fw_alive: step_urm from the BZ PMU
    // step-flow register once firmware is alive; it trims EHT 320 MHz MCS.
    stepUrm=false;
    if(io.grab())stepUrm=(io.prph(0xa2d588)&(1U<<2))!=0;
    io.release();setProperty("StepUrm",stepUrm);
    setProperty("FirmwareRunning",true);
    setProperty("Stage","persistent-firmware-ready");
    return true;
}
