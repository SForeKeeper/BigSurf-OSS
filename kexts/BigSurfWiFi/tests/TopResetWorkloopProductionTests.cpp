// SPDX-License-Identifier: BSD-3-Clause
// Exact MldTransport interrupt selection, MSI-X/MSI/fallback activation, RX
// cause handling, stop quiescence, and CNVi TOP-reset completion bodies run
// against PCI/MMIO doubles and concurrent host threads (#1041, #528).
#include "../../CNViTopReset.hpp"
#include "../src/DmaStop.hpp"
#include "../src/FirmwareStart.hpp"
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using IOReturn=int;
constexpr IOReturn kIOReturnSuccess=0,kIOReturnUnsupported=-1,kIOReturnNotFound=-2,kIOReturnNoInterrupt=-3;
constexpr uint32_t kIOPCIConfigCommand=4;
constexpr uint32_t kInterruptTypePCIMessaged=0x00010000U,kInterruptTypePCIMessagedX=0x00020000U;
using IOLock=std::mutex;
static void IOLockLock(IOLock *lock){lock->lock();}
static void IOLockUnlock(IOLock *lock){lock->unlock();}
static void OSSynchronizeIO(){}
static void IOSleep(unsigned){}
static void IODelay(unsigned){}
static uint16_t OSReadLittleInt16(const void *bytes,size_t offset){uint16_t value;std::memcpy(&value,static_cast<const uint8_t *>(bytes)+offset,sizeof(value));return value;}
static uint32_t OSReadLittleInt32(const void *bytes,size_t offset){uint32_t value;std::memcpy(&value,static_cast<const uint8_t *>(bytes)+offset,sizeof(value));return value;}
static void OSWriteLittleInt16(void *bytes,size_t offset,uint16_t value){std::memcpy(static_cast<uint8_t *>(bytes)+offset,&value,sizeof(value));}
static void OSWriteLittleInt64(void *bytes,size_t offset,uint64_t value){std::memcpy(static_cast<uint8_t *>(bytes)+offset,&value,sizeof(value));}
static uint16_t u16(const uint8_t *bytes){return OSReadLittleInt16(bytes,0);}
static uint32_t u32(const uint8_t *bytes){uint32_t value;std::memcpy(&value,bytes,sizeof(value));return value;}
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}

class OSObject {
public:
    virtual ~OSObject()=default;
};
class OSData:public OSObject {
    std::vector<uint8_t> bytes;
public:
    OSData()=default;
    OSData(uint32_t vector,uint32_t flags):bytes(8) {
        std::memcpy(bytes.data(),&vector,4);
        std::memcpy(bytes.data()+4,&flags,4);
    }
    const void *getBytesNoCopy() const{return bytes.data();}
    size_t getLength() const{return bytes.size();}
};
class OSArray:public OSObject {
    std::vector<OSObject *> items;
public:
    void clear(){items.clear();}
    void push(OSObject *obj){items.push_back(obj);}
    OSObject *getObject(unsigned index) const{return index<items.size()?items[index]:nullptr;}
};
#define OSDynamicCast(Type, object) dynamic_cast<Type *>(object)

struct IOInterruptEventSource {
    unsigned enabled=0,disabled=0;bool active=false;
    void enable(){++enabled;active=true;}
    void disable(){++disabled;active=false;}
};
struct IOTimerEventSource {
    unsigned armed=0,cancelled=0,delay=999;
    void setTimeoutMS(unsigned ms){++armed;delay=ms;}
    void cancelTimeout(){++cancelled;}
};
struct BarFake {
    size_t length=0x4000;
    size_t getLength() const{return length;}
};

// Models IOPCIBridge::resolveInterrupts on 8086:a840 (0x0280 Network controller
// with INTx at index 0 plus MSI and MSI-X capabilities): the first getInterruptType
// or IOInterruptSpecifiers read freezes default plain MSI unless configureInterrupts
// requested MessagedX beforehand.
struct PciFake {
    bool hasMsix=true,hasMsi=true,allowMsixConfigure=true,allowMsiConfigure=true,busMasterDisableSticks=true;
    bool resolved=false;
    uint16_t pciCommand=0x0002;
    uint16_t msixControl=0x000f,msiControl=0x0080;
    uint32_t msixTable=0x2000,controllerVector=3;
    std::vector<uint32_t> sourceTypes;
    OSData intxSpec{0x10,0},messagedSpec{3,kInterruptTypePCIMessaged};
    OSArray specArray;
    unsigned msixConfigureCalls=0,msiConfigureCalls=0;

    void resolveDefault() {
        if(resolved)return;
        resolved=true;
        sourceTypes={0};
        specArray.clear();
        specArray.push(&intxSpec);
        if(hasMsi) {
            sourceTypes.push_back(kInterruptTypePCIMessaged);
            messagedSpec=OSData{controllerVector,kInterruptTypePCIMessaged};
            specArray.push(&messagedSpec);
        }
    }
    void findPCICapability(uint8_t id,uint8_t *offset) {
        if(id==0x11 && hasMsix){*offset=0xb0;return;}
        if(id==0x05 && hasMsi){*offset=0xa0;return;}
        *offset=0;
    }
    IOReturn configureInterrupts(uint32_t type,uint32_t required,uint32_t requested) {
        if(required!=1 || requested!=1 || resolved)return kIOReturnUnsupported;
        if(type==kInterruptTypePCIMessagedX) {
            ++msixConfigureCalls;
            if(!hasMsix || !allowMsixConfigure)return kIOReturnUnsupported;
            resolved=true;
            const uint32_t flags=kInterruptTypePCIMessaged|kInterruptTypePCIMessagedX;
            sourceTypes={0,flags};
            messagedSpec=OSData{controllerVector,flags};
            specArray.clear();specArray.push(&intxSpec);specArray.push(&messagedSpec);
            return kIOReturnSuccess;
        }
        if(type==kInterruptTypePCIMessaged) {
            ++msiConfigureCalls;
            if(!hasMsi || !allowMsiConfigure)return kIOReturnUnsupported;
            resolved=true;
            sourceTypes={0,kInterruptTypePCIMessaged};
            messagedSpec=OSData{controllerVector,kInterruptTypePCIMessaged};
            specArray.clear();specArray.push(&intxSpec);specArray.push(&messagedSpec);
            return kIOReturnSuccess;
        }
        return kIOReturnUnsupported;
    }
    // Simulates IOPCIMessagedInterruptController::registerInterrupt -> enableDeviceMSI.
    void simulateRegisterInterrupt(int sourceIndex) {
        resolveDefault();
        if(sourceIndex<=0 || static_cast<size_t>(sourceIndex)>=sourceTypes.size())return;
        if(sourceTypes[static_cast<size_t>(sourceIndex)]&kInterruptTypePCIMessagedX)msixControl|=0x8000U;
        else if(sourceTypes[static_cast<size_t>(sourceIndex)]&kInterruptTypePCIMessaged)msiControl|=0x0001U;
        pciCommand|=0x0404U;
    }
    IOReturn getInterruptType(int index,int *type) {
        resolveDefault();
        if(index<0 || static_cast<size_t>(index)>=sourceTypes.size())return kIOReturnNoInterrupt;
        *type=static_cast<int>(sourceTypes[static_cast<size_t>(index)]);
        return kIOReturnSuccess;
    }
    OSObject *getProperty(const char *key) {
        if(std::strcmp(key,"IOInterruptSpecifiers")==0){resolveDefault();return &specArray;}
        return nullptr;
    }
    uint16_t configRead16(uint32_t offset) const {
        if(offset==kIOPCIConfigCommand)return pciCommand;
        if(offset==0xb0+2)return msixControl;
        if(offset==0xa0+2)return msiControl;
        return 0;
    }
    uint32_t configRead32(uint32_t offset) const {
        if(offset==0xb0+4)return msixTable;
        return 0;
    }
    void setBusMasterEnable(bool enabled) {
        if(enabled)pciCommand|=4U;
        else if(busMasterDisableSticks)pciCommand&=~uint16_t(4U);
    }
};
static IOReturn configurePCIInterrupts(PciFake *pci,uint32_t type,uint32_t required,uint32_t requested) {
    return pci->configureInterrupts(type,required,requested);
}

class IOService:public OSObject {
public:
    unsigned retains=1;
    virtual IOReturn message(uint32_t,IOService *,void *){return -1;}
    void retain(){++retains;}void release(){--retains;}
};
namespace bigsurf {
enum class Error:uint32_t {None,NotReady,DeviceGone,Firmware};
struct CommandId {uint8_t group=0,opcode=0;};
struct Bytes {const uint8_t *data=nullptr;size_t size=0;};
}
using namespace bigsurf;
struct Region {
    uint8_t bytes[8192]={};uint64_t bus=0x1000;
    void *data(){return bytes;}const void *data() const{return bytes;}
    uint8_t *pageData(unsigned index){return bytes+size_t(index)*4096;}
    uint64_t pageBus(unsigned index) const{return bus+uint64_t(index)*0x30000;}
    void release(){}
};
struct DmaFake {
    Region context,rxStatus,rxCompletion,rxBuffers,rxTransfer;
    bool exposed=false;unsigned releases=0;
    void release(){++releases;exposed=false;}
};
struct AuditFake {unsigned releasedWhileMaster=0,rxCompletionNotPosted=0,rxLengthOverBuffer=0;};
struct CommandsFake {
    uint64_t generation=1;
    void reset(){}
    bool complete(uint16_t,CommandId,uint64_t,Error){return true;}
};
struct ThermalFake {void reset(){}};
struct WaitFake {bool active=false;};

class BlockingPeer:public IOService {
public:
    std::mutex lock;std::condition_variable condition;bool entered=false,proceed=false;
    IOReturn message(uint32_t,IOService *,void *argument) override {
        auto *request=static_cast<bigsurf::cnvi::Message *>(argument);
        check(request->operation==bigsurf::cnvi::Operation::Complete,"finish sends completion for a completed product reset");
        std::unique_lock<std::mutex> guard(lock);entered=true;condition.notify_all();condition.wait(guard,[&]{return proceed;});
        request->bluetoothReady=true;return kIOReturnSuccess;
    }
};

class MldTransport:public IOService {
public:
    enum class IrqMode:uint8_t {PollFallback=0,Msi=1,Msix=2};
    static constexpr unsigned kFastPollMS=1,kVerifiedPollWatchdogMS=5000;
    IrqMode irqMode=IrqMode::PollFallback,activeIrqMode=IrqMode::PollFallback;
    int interruptIndex=-1;uint8_t msixCap=0,msiCap=0;uint32_t msixTable=0;
    uint64_t interruptCount=0;
    bool running=true,stopping=false,hardwareTouched=false,faultReported=false,suppressData=false;
    bool msiEnabled=false,interruptVerified=false;
    Error failure=Error::None,startFailure=Error::NotReady;uint32_t errorCause=0,errorHwCause=0;
    IOLock transportMutex,resetMutex;IOLock *lock=&transportMutex,*topResetLock=&resetMutex;
    BarFake barFake;BarFake *bar=&barFake;
    PciFake pciDevice;PciFake *pci=&pciDevice;
    IOInterruptEventSource irqSource;IOInterruptEventSource *irq=&irqSource;
    IOTimerEventSource pollClock,dispatchClock;IOTimerEventSource *pollTimer=&pollClock,*dispatchTimer=&dispatchClock;
    bigsurf::cnvi::WifiResetTransaction topReset;IOService *topResetPeer=nullptr;bool topResetTerminal=false;
    DmaStopObservability dmaStopObservability;ThermalFake criticalTemperature;
    std::map<std::string,uint64_t> properties;std::map<std::string,std::string> stringProperties;
    std::map<std::string,unsigned> propertyWrites;

    bool macGrabSucceeds=true,stopMasterAck=true;
    uint32_t prphAddr=0;
    mutable unsigned regReads=0;
    std::map<uint32_t,uint32_t> regs{{0xd05c00,1U<<24}};
    std::map<uint32_t,uint8_t> ivarBytes;
    std::vector<std::pair<uint32_t,uint32_t>> regWrites;

    DmaFake dma;Region commandBuffers,commandFirst;AuditFake dmaAudit;
    unsigned rxRead=0,rxWrite=0,pendingCount=0,pending[8]={};bool posted[512]={};
    unsigned notifyRead=0,notifyWrite=0;WaitFake wait;
    uint32_t recentPackets[16]={};unsigned recentCount=0;CommandsFake commands;
    uint8_t commandResponses[256][4096]={};uint16_t responseLengths[256]={};uint32_t replyMismatch=0;

    unsigned pollDelayMS() const {return msiEnabled && interruptVerified?kVerifiedPollWatchdogMS:kFastPollMS;}
    uint32_t read(uint32_t offset) const {
        ++regReads;
        auto lookup=[&](uint32_t key)->uint32_t {
            auto it=regs.find(key);return it==regs.end()?0:it->second;
        };
        if(offset==0x450)return lookup(prphAddr);
        if(offset==0x24) {
            uint32_t v=lookup(0x24);
            if((v&(1U<<21)) && macGrabSucceeds)v|=1U<<20;
            if((v&(1U<<29)) && stopMasterAck)v|=1U<<28;
            return v;
        }
        return lookup(offset);
    }
    void write(uint32_t offset,uint32_t value) {
        regWrites.emplace_back(offset,value);
        if(offset==0x448 || offset==0x444){prphAddr=value&0xffffffU;return;}
        if(offset==0x44c){regs[prphAddr]=value;return;}
        if(offset==0x130 && value==3){regs[0x2808]|=1U<<2;return;}
        if(offset==0x2800 || offset==8 || offset==0x2808){regs[offset]&=~value;return;}
        if(offset==0x2810){regs[0x2810]&=~value;return;}
        regs[offset]=value;
    }
    void write8(uint32_t offset,uint8_t value){ivarBytes[offset]=value;}
    void publishDmaAudit(bool){}
    void setProperty(const char *key,bool value){properties[key]=value;++propertyWrites[key];}
    void setProperty(const char *key,const char *value){stringProperties[key]=value;++propertyWrites[key];}
    void setProperty(const char *key,uint32_t value,unsigned){properties[key]=value;++propertyWrites[key];}
    void setProperty(const char *key,uint64_t value,unsigned){properties[key]=value;++propertyWrites[key];}
    void queueNotification(CommandId,Bytes){}

    void selectInterruptMode();
    bool verifyRegisteredInterrupt();
    void activateTransport();
    static void interruptAction(OSObject *,IOInterruptEventSource *,int);
    static void pollAction(OSObject *,IOTimerEventSource *);
    bool processRxLocked();
    bool stopAndQuiesce();
    bigsurf::cnvi::WifiResetTransaction::FatalObservation observeTopFatal(uint32_t,uint32_t);
    bool finishTopReset(bool);
    bool topResetFailed() const;
};
#include "MldTransportWorkloopProduction.inc"

// Verifies single-vector MSI-X configuration before lazy specifier resolution,
// UREG_CHICK_MSIX_ENABLE + IVAR/mask programming, 1 ms -> 5000 ms pollTimer
// switch, zero BAR0 MMIO reads/writes on idle verified poll ticks, missed-edge
// RX rescue re-arming CSR_MSIX_AUTOMASK_ST_AD once, FH_ERR fault handling, and
// clean masking in stopAndQuiesce (#1041).
static void msixFullLifecycle() {
    MldTransport msix;
    msix.selectInterruptMode();
    check(msix.pciDevice.msixConfigureCalls==1 && msix.pciDevice.msiConfigureCalls==0,
          "selectInterruptMode configures 1 MSI-X vector before reading getInterruptType");
    check(msix.irqMode==MldTransport::IrqMode::Msix && msix.interruptIndex==1 &&
          msix.properties["MSIXConfigureResult"]==0 &&
          msix.properties["MSIXControllerVector"]==3 &&
          msix.properties["MSIXTableSize"]==16 &&
          msix.properties["MSIXTableOffsetBIR"]==0x2000,
          "MSI-X source at index 1 is selected over legacy INTx index 0");
    msix.pciDevice.simulateRegisterInterrupt(msix.interruptIndex);
    check((msix.pciDevice.pciCommand&4U)!=0,
          "IOPCIMessagedInterruptController registration sets PCI Bus Master Enable");
    check(msix.verifyRegisteredInterrupt() && msix.irqMode==MldTransport::IrqMode::Msix &&
          (msix.pciDevice.pciCommand&4U)==0,
          "verifyRegisteredInterrupt confirms MSI-X Enable and clears Bus Master Enable for bootFirmware");

    msix.dma.exposed=true;msix.hardwareTouched=true;msix.pciDevice.setBusMasterEnable(true);
    msix.activateTransport();
    check(msix.msiEnabled && msix.activeIrqMode==MldTransport::IrqMode::Msix &&
          !msix.interruptVerified && msix.pollClock.delay==1 && msix.irqSource.active &&
          msix.stringProperties["InterruptMode"]=="msix-with-poll-watchdog",
          "MSI-X activation enables irq and starts 1 ms poll until delivery is verified");
    check(msix.regs[0xd05c00]==(1U<<25) && (msix.regs[0x24]&(1U<<21))==0,
          "activateTransport switches UREG_CHICK from MSI (bit 24) to MSI-X (bit 25) and releases MAC access");
    check(msix.ivarBytes[0x2880]==0x80 &&
          msix.ivarBytes[0x2890]==0x80 && msix.ivarBytes[0x2891]==0x80 &&
          msix.ivarBytes[0x2893]==0x80 && msix.ivarBytes[0x2895]==0x80 &&
          msix.ivarBytes[0x28a0]==0x80 && msix.ivarBytes[0x28a1]==0x80 &&
          msix.ivarBytes[0x28a2]==0x80 && msix.ivarBytes[0x28a3]==0x80 &&
          msix.ivarBytes[0x28a5]==0x80 && msix.ivarBytes[0x28bd]==0x80 &&
          msix.ivarBytes.count(0x28b9)==0,
          "IVAR maps RX Q0, FH non-RX causes, and BZ HW causes to 0x80 while leaving pre-BZ bit 25 unmapped");
    check(msix.regs[0x2804]==~0x002b0001U && msix.regs[0x280c]==~0x6c0001efU && msix.regs[0xc]==0,
          "CSR_MSIX_FH_INT_MASK_AD and CSR_MSIX_HW_INT_MASK_AD unmask mapped causes while CSR_INT_MASK stays 0");

    // Pre-verification poll stays at 1 ms and keeps 0x2810 unmasked.
    msix.regs[0x2810]=1U;
    MldTransport::pollAction(&msix,nullptr);
    check(!msix.interruptVerified && msix.pollClock.delay==1 && msix.regs[0x2810]==0,
          "pollAction stays at 1 ms and clears automask before the first MSI-X vector arrives");

    // Simulate BE201 raising MSIX_FH_INT_CAUSES_Q0 and automasking vector 0 in 0x2810.
    msix.regs[0x2800]=1U<<0;msix.regs[0x2810]=1U<<0;
    MldTransport::interruptAction(&msix,nullptr,1);
    check(msix.interruptVerified && msix.interruptCount==1 &&
          msix.properties["InterruptDeliveryVerified"]==1 &&
          msix.properties["InterruptCount"]==1 &&
          msix.pollClock.delay==5000 &&
          msix.regs[0x2800]==0 && msix.regs[0x2810]==0,
          "first MSI-X interrupt clears FH cause and automask, verifies delivery, and switches pollTimer to 5000 ms");

    // Second interrupt does not churn IORegistry InterruptCount on every packet.
    const unsigned writesAfterVerify=msix.propertyWrites["InterruptCount"];
    msix.regs[0x2800]=1U<<0;msix.regs[0x2810]=1U<<0;
    MldTransport::interruptAction(&msix,nullptr,1);
    check(msix.interruptCount==2 && msix.propertyWrites["InterruptCount"]==writesAfterVerify &&
          msix.regs[0x2800]==0 && msix.regs[0x2810]==0,
          "subsequent MSI-X interrupts clear causes and automask without per-IRQ registry churn");

    // Verified idle pollAction reads host DRAM rxStatus only: zero BAR0 MMIO reads or writes.
    msix.regReads=0;msix.regWrites.clear();
    MldTransport::pollAction(&msix,nullptr);
    check(msix.pollClock.delay==5000 && msix.regReads==0 && msix.regWrites.empty(),
          "verified MSI-X pollAction performs 0 BAR0 MMIO reads and 0 BAR0 MMIO writes when idle");

    // Missed MSI-X edge leaving unconsumed RX completion in host DRAM: pollAction rescues
    // descriptor id=2 (page index 1), reposts its non-contiguous pageBus into rxTransfer,
    // and writes 0x2810 = 1U once to re-arm vector 0.
    msix.posted[1]=true;
    OSWriteLittleInt16(msix.dma.rxCompletion.data(),0,2);
    uint8_t *rxBuf=msix.dma.rxBuffers.pageData(1);
    const uint32_t rxFlags=12;
    std::memcpy(rxBuf,&rxFlags,4);
    rxBuf[4]=0x01;rxBuf[5]=0x00; // opcode, group
    OSWriteLittleInt16(rxBuf,6,0x8000); // async notification sequence
    OSWriteLittleInt16(msix.dma.rxStatus.data(),0,1); // closedRb = 1 != rxRead (0)
    msix.regs[0x2800]=1U<<0;msix.regs[0x2810]=1U<<0;
    msix.regReads=0;msix.regWrites.clear();
    MldTransport::pollAction(&msix,nullptr);
    unsigned automaskWrites=0;
    for(const auto &w:msix.regWrites)if(w.first==0x2810 && w.second==1U)++automaskWrites;
    uint64_t repostedBus=0;
    std::memcpy(&repostedBus,static_cast<const uint8_t *>(msix.dma.rxTransfer.data())+8,8);
    check(msix.rxRead==1 && automaskWrites==1 && msix.regs[0x2800]==0 && msix.regs[0x2810]==0 &&
          msix.pollClock.delay==5000 && repostedBus==msix.dma.rxBuffers.pageBus(1),
          "verified pollAction rescuing missed RX completion reposts non-contiguous pageBus and writes BAR0 0x2810 once");

    // Next idle tick after rescue is quiet again (0 BAR0 MMIO reads and 0 BAR0 MMIO writes).
    msix.regReads=0;msix.regWrites.clear();
    MldTransport::pollAction(&msix,nullptr);
    check(msix.regReads==0 && msix.regWrites.empty() && msix.pollClock.delay==5000,
          "pollAction returns to 0 BAR0 MMIO reads and writes once rescued RX ring is idle");

    // stopAndQuiesce masks MSI-X/MSI registers, disables irq, publishes final InterruptCount,
    // and retains persistent transport DMA across standby/restart cycles.
    check(msix.stopAndQuiesce() && !msix.irqSource.active &&
          msix.regs[0x2804]==UINT32_MAX && msix.regs[0x280c]==UINT32_MAX && msix.regs[0xc]==0 &&
          msix.properties["InterruptCount"]==2 && msix.dma.releases==0,
          "stopAndQuiesce disables irq, masks registers, records InterruptCount, and retains persistent DMA");

    // MSIX_FH_INT_CAUSES_FH_ERR (bit 21 of 0x2800) faults the epoch and leaves automask set.
    MldTransport fhErr;
    fhErr.selectInterruptMode();
    fhErr.pciDevice.simulateRegisterInterrupt(fhErr.interruptIndex);
    check(fhErr.verifyRegisteredInterrupt(),"MSI-X verifies for FH_ERR test");
    fhErr.activateTransport();
    fhErr.regs[0x2800]=1U<<21;fhErr.regs[0x2810]=1U<<0;
    MldTransport::interruptAction(&fhErr,nullptr,1);
    check(fhErr.failure==Error::Firmware && fhErr.errorCause==(1U<<21) && fhErr.regs[0x2810]==1U,
          "MSIX_FH_INT_CAUSES_FH_ERR faults the epoch and leaves vector 0 automasked");
}

// Verifies MSI fallback when MSI-X configuration is refused and checks that
// processRxLocked clears CSR_FH_INT_STATUS (0x10) alongside CSR_INT (0x08).
static void msiFallbackAndFhStatusClear() {
    MldTransport msi;
    msi.pciDevice.allowMsixConfigure=false;
    msi.selectInterruptMode();
    check(msi.pciDevice.msixConfigureCalls==1 && msi.pciDevice.msiConfigureCalls==1 &&
          msi.irqMode==MldTransport::IrqMode::Msi && msi.interruptIndex==1,
          "refused MSI-X configure falls back cleanly to plain MSI at index 1");
    msi.pciDevice.simulateRegisterInterrupt(msi.interruptIndex);
    check(msi.verifyRegisteredInterrupt() && (msi.pciDevice.pciCommand&4U)==0,
          "MSI registration clears Bus Master Enable until bootFirmware");
    msi.activateTransport();
    check(msi.msiEnabled && msi.activeIrqMode==MldTransport::IrqMode::Msi &&
          msi.stringProperties["InterruptMode"]=="msi-with-poll-watchdog" &&
          msi.regs[0xd05c00]==(1U<<24) &&
          msi.regs[0xc]==((1U<<31)|(1U<<29)|(1U<<25)|(1U<<5)|1U),
          "MSI activation keeps UREG_CHICK_MSI_ENABLE and unmasks CSR_INT_MASK");

    msi.regWrites.clear();
    msi.regs[8]=1U<<31;
    MldTransport::interruptAction(&msi,nullptr,1);
    bool clearedCsrInt=false,clearedFhIntStatus=false;
    for(const auto &w:msi.regWrites) {
        if(w.first==8 && w.second==(1U<<31))clearedCsrInt=true;
        if(w.first==0x10 && w.second==UINT32_MAX)clearedFhIntStatus=true;
    }
    check(msi.interruptVerified && msi.pollClock.delay==5000 && clearedCsrInt && clearedFhIntStatus,
          "MSI RX interrupt clears both CSR_INT (0x08) and CSR_FH_INT_STATUS (0x10) and switches to 5000 ms");
}

// Verifies graceful PollFallback degradation across every MSI-X refusal /
// bounds / hardware-grab / masked-entry failure without failing Wi-Fi.
static void pollFallbackDegradations() {
    // 1. Controller vector outside MSI-X table (>= 16).
    {
        MldTransport outOfTable;
        outOfTable.pciDevice.controllerVector=16;
        outOfTable.selectInterruptMode();
        check(outOfTable.irqMode==MldTransport::IrqMode::PollFallback && outOfTable.interruptIndex==0 &&
              outOfTable.stringProperties["MSIXFallbackReason"]=="msix-controller-vector-outside-table",
              "controller vector >= MSI-X table size degrades to PollFallback at index 0");
    }
    // 2. MSI-X table outside mapped BAR0.
    {
        MldTransport badBar;
        badBar.pciDevice.msixTable=0x3f10;
        badBar.selectInterruptMode();
        check(badBar.irqMode==MldTransport::IrqMode::PollFallback && badBar.interruptIndex==0 &&
              badBar.stringProperties["MSIXFallbackReason"]=="msix-table-outside-mapped-bar",
              "MSI-X table outside BAR0 degrades to PollFallback");
    }
    // 3. IOPCIFamily failed to set MSI-X Enable during registration.
    {
        MldTransport notEnabled;
        notEnabled.selectInterruptMode();
        check(notEnabled.verifyRegisteredInterrupt() &&
              notEnabled.irqMode==MldTransport::IrqMode::PollFallback &&
              notEnabled.stringProperties["MSIXFallbackReason"]=="msix-not-enabled-by-iopcifamily",
              "missing MSI-X Enable after registration degrades cleanly to PollFallback");
    }
    // 4. MAC grab failure during activateTransport().
    {
        MldTransport grabFail;
        grabFail.selectInterruptMode();
        grabFail.pciDevice.simulateRegisterInterrupt(grabFail.interruptIndex);
        check(grabFail.verifyRegisteredInterrupt(),"MSI-X verified before MAC grab test");
        grabFail.macGrabSucceeds=false;
        grabFail.activateTransport();
        check(!grabFail.msiEnabled && grabFail.activeIrqMode==MldTransport::IrqMode::PollFallback &&
              !grabFail.irqSource.active && grabFail.pollClock.delay==1 &&
              grabFail.stringProperties["InterruptMode"]=="masked-poll-fallback" &&
              grabFail.stringProperties["MSIXFallbackReason"]=="mac-grab-failed",
              "MAC grab failure during MSI-X activation falls back to 1 ms masked polling");
        MldTransport::interruptAction(&grabFail,nullptr,1);
        MldTransport::pollAction(&grabFail,nullptr);
        check(!grabFail.interruptVerified && grabFail.pollClock.delay==1,
              "masked-poll fallback never marks InterruptDeliveryVerified or slows pollTimer to 5000 ms");
    }
    // 5. BAR0 MSI-X table entry 0 still masked after irq->enable().
    {
        MldTransport maskedEntry;
        maskedEntry.selectInterruptMode();
        maskedEntry.pciDevice.simulateRegisterInterrupt(maskedEntry.interruptIndex);
        check(maskedEntry.verifyRegisteredInterrupt(),"MSI-X verified before entry0 mask test");
        maskedEntry.regs[0x200c]=1U;
        maskedEntry.activateTransport();
        check(!maskedEntry.msiEnabled && maskedEntry.activeIrqMode==MldTransport::IrqMode::PollFallback &&
              !maskedEntry.irqSource.active && maskedEntry.regs[0xd05c00]==(1U<<24) &&
              maskedEntry.regs[0x2804]==UINT32_MAX && maskedEntry.regs[0x280c]==UINT32_MAX &&
              maskedEntry.stringProperties["InterruptMode"]=="masked-poll-fallback" &&
              maskedEntry.stringProperties["MSIXFallbackReason"]=="msix-entry0-masked",
              "masked MSI-X entry 0 disables irq, restores UREG_CHICK_MSI_ENABLE, and falls back to 1 ms polling");
    }
}

int main() {
    msixFullLifecycle();
    msiFallbackAndFhStatusClear();
    pollFallbackDegradations();

    MldTransport transport;BlockingPeer peer;
    check(transport.topReset.observe(0,bigsurf::cnvi::TopFatalBit)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested,
          "first fatal creates the generation used by the production bodies");
    transport.topReset.markPrepared(true);transport.topReset.record(bigsurf::cnvi::HandshakeResult::Complete);
    const uint64_t generation=transport.topReset.generation(),token=transport.topReset.token();
    transport.topResetPeer=&peer;peer.retain();
    bool usable=true;
    std::thread finish([&]{usable=transport.finishTopReset(true);});
    {std::unique_lock<std::mutex> guard(peer.lock);peer.condition.wait(guard,[&]{return peer.entered;});}
    transport.regs[0x2808]=bigsurf::cnvi::TopFatalBit;
    std::thread irq([&]{transport.processRxLocked();});irq.join();
    check(transport.topReset.generation()==generation && transport.topReset.token()==token && transport.topReset.secondFatal(),
          "processRxLocked attaches the sampled fatal to the exact active generation and token");
    {std::lock_guard<std::mutex> guard(peer.lock);peer.proceed=true;}peer.condition.notify_all();finish.join();
    check(!usable && transport.topResetFailed() && !transport.properties["TopResetJointResult"],
          "finishTopReset clears TopResetJointResult and makes the concurrently observed second fatal terminal");
    check(transport.failure==Error::Firmware && transport.errorHwCause==bigsurf::cnvi::TopFatalBit,
          "the IRQ body reports the exact bit-3 hardware cause as firmware failure");

    // Unsolicited RESET_DONE with CSR_IPC_STATE_RESET_TOP_FOLLOWER faults the
    // running epoch without latching topResetTerminal and arms the 180 ms wait.
    MldTransport followerIrq;
    followerIrq.regs[0x2808]=bigsurf::cnvi::ResetDoneBit;
    followerIrq.regs[0x110]=3U<<4;
    check(!followerIrq.processRxLocked() && followerIrq.failure==Error::Firmware &&
          !followerIrq.topResetFailed() && followerIrq.topReset.consumeFollowerWait() &&
          followerIrq.stringProperties["TopResetSource"]=="bluetooth-top-follower",
          "processRxLocked handles RESET_DONE + TOP_FOLLOWER as a non-terminal Bluetooth-led reset");
    std::printf("PASS TopResetWorkloopProductionTests checks=%u\n",checks);
}
