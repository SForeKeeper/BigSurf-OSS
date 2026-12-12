// SPDX-License-Identifier: BSD-3-Clause
// The exact bootFirmware() body runs through product reset and a failed ALIVE
// wait. Register/configuration doubles record the local kick/restart order and
// make TOP fatal bit 3 appear only in the later failure snapshot.
#include "../../CNViTopReset.hpp"
#include "../src/FirmwareStart.hpp"
#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
constexpr uint32_t kIOPCIConfigCommand=4;
using IOLock=std::mutex;
static void IOLockLock(IOLock *lock){lock->lock();}
static void IOLockUnlock(IOLock *lock){lock->unlock();}
static void OSSynchronizeIO(){}
static void IOSleep(unsigned){}
static void IOLog(const char *,...){}
static uint16_t OSReadLittleInt16(const void *bytes,size_t offset){uint16_t value;std::memcpy(&value,static_cast<const uint8_t *>(bytes)+offset,sizeof(value));return value;}
static uint32_t OSReadLittleInt32(const void *bytes,size_t offset){uint32_t value;std::memcpy(&value,static_cast<const uint8_t *>(bytes)+offset,sizeof(value));return value;}
static void OSWriteLittleInt16(void *bytes,size_t offset,uint16_t value){std::memcpy(static_cast<uint8_t *>(bytes)+offset,&value,sizeof(value));}
static void OSWriteLittleInt32(void *bytes,size_t offset,uint32_t value){std::memcpy(static_cast<uint8_t *>(bytes)+offset,&value,sizeof(value));}
static void OSWriteLittleInt64(void *bytes,size_t offset,uint64_t value){std::memcpy(static_cast<uint8_t *>(bytes)+offset,&value,sizeof(value));}
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
class OSObject {public:virtual ~OSObject()=default;};
class OSString:public OSObject {
    std::string value;
public:explicit OSString(std::string text=""):value(std::move(text)){}void assign(const char *text){value=text;}
    bool isEqualTo(const char *text) const{return value==text;}const char *getCStringNoCopy() const{return value.c_str();}
};
class OSData:public OSObject {
    std::vector<uint8_t> bytes;
public:explicit OSData(size_t size):bytes(size){}void *getBytesNoCopy(){return bytes.data();}const void *getBytesNoCopy() const{return bytes.data();}size_t getLength() const{return bytes.size();}
};
class OSNumber:public OSObject {uint32_t value;public:explicit OSNumber(uint32_t v):value(v){}uint32_t unsigned32BitValue() const{return value;}};
#define OSDynamicCast(Type, object) dynamic_cast<Type *>(object)
struct DeviceState {
    std::map<uint32_t,uint32_t> registers;std::vector<std::string> operations;unsigned ipcReads=0,romStarts=0,hwReadsAfterNormalKick=0;bool loopTopFatal=false;
    void op(const std::string &name){operations.push_back(name);}
};
class Device {
    DeviceState *state;
public:
    explicit Device(volatile void *address):state(reinterpret_cast<DeviceState *>(const_cast<void *>(address))){}
    uint32_t read(uint32_t offset){
        state->op("read-"+std::to_string(offset));
        if(offset==0x28)return 0x460;if(offset==0x9c)return 0x112000;
        if(offset==0x110)return state->ipcReads++?2U<<4:1U<<4;
        if(offset==8 && state->romStarts>=2)return 1U<<5;
        if(offset==0x2808 && state->romStarts>=2){const bool first=state->hwReadsAfterNormalKick++==0;return first?(state->loopTopFatal?bigsurf::cnvi::TopFatalBit:0):bigsurf::cnvi::TopFatalBit;}
        if(offset==0x24 && (state->registers[offset]&(1U<<21)))return state->registers[offset]|(1U<<20);
        return state->registers[offset];
    }
    void write(uint32_t offset,uint32_t value){state->op("write-"+std::to_string(offset));state->registers[offset]=value;if(offset==0x2c)++state->romStarts;}
    void write64(uint32_t offset,uint64_t){state->op("write64-"+std::to_string(offset));}
    void bits(uint32_t offset,uint32_t value){state->op("bits-"+std::to_string(offset));state->registers[offset]|=value;}
    bool poll(uint32_t offset,uint32_t,unsigned){state->op("poll-"+std::to_string(offset));return true;}
    uint32_t prph(uint32_t address){state->op("prph-read-"+std::to_string(address));if(address==0xa200b0)return 0x01000930;return state->registers[address];}
    void prph(uint32_t address,uint32_t value){state->op("prph-write-"+std::to_string(address));state->registers[address]=value;}
    bool grab(){state->op("grab");return true;}void release(){state->op("release");}void delay(unsigned){state->op("delay");}
};
class FakeBar {DeviceState *state;public:explicit FakeBar(DeviceState *s):state(s){}size_t getLength() const{return 0x4000;}volatile void *getVirtualAddress(){return state;}};
class IOPCIDevice {
public:
    DeviceState *state;uint16_t command=2,savedCommand=2;std::map<std::string,uint64_t> numbers;
    explicit IOPCIDevice(DeviceState *s):state(s){}
    uint16_t configRead16(uint32_t offset){state->op(offset==0?"pci-vendor":"pci-config");return offset==0?0x8086:command;}
    void setBusMasterEnable(bool enabled){state->op(enabled?"pci-master-on":"pci-master-off");if(enabled)command|=4;else command&=~uint16_t(4);}
    void setMemoryEnable(bool enabled){state->op(enabled?"pci-mem-on":"pci-mem-off");if(enabled)command|=2;else command&=~uint16_t(2);}
    void saveDeviceState(uint32_t){state->op("pci-save");savedCommand=command;}
    void restoreDeviceState(uint32_t){state->op("pci-restore");command=savedCommand;}
    void setProperty(const char *key,bool value){numbers[key]=value;}void setProperty(const char *key,uint32_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *key,uint64_t value,unsigned){numbers[key]=value;}void setProperty(const char *,const char *){}
};
namespace be201 {
enum class Result:uint32_t {Valid};
enum class ResetResult:uint32_t {Ready,ActivationTimeout};
struct Image {uint32_t aliveVersion=0;size_t pnvmOffset=0,pnvmLength=0;bool fragmentedPnvm=false;};
struct Alive {uint32_t sku[3]={};};
static Result inspect(const uint8_t *,size_t,Image &image){image=Image{};return Result::Valid;}
static ResetResult resetAndActivate(Device &io){io.bits(0,0);return ResetResult::Ready;}
static uint32_t le32(const uint8_t *bytes){uint32_t value;std::memcpy(&value,bytes,sizeof(value));return value;}
static bool parseAlive(const uint8_t *,size_t,uint32_t,Alive &){return true;}
struct Region {
    std::vector<uint8_t> bytes;uint64_t bus;
    Region(size_t size=64,uint64_t address=0x1000):bytes(size),bus(address){}
    void *data(){return bytes.data();}
    uint8_t *pageData(unsigned index){return bytes.data()+size_t(index)*4096;}
    uint64_t pageBus(unsigned index) const{return bus+uint64_t(index)*0x20000;}
};
struct BootDma {
    Region scratch{64,0x1000},context{64,0x2000},iml{64,0x3000},rxStatus{64,0x4000},rxCompletion{4096,0x5000},rxBuffers{4096,0x6000},rxTransfer{8192,0x7000};
    size_t imlBytes=64;bool exposed=false;void *mapper=nullptr;uint32_t stepMailbox0=0,stepMailbox1=0;
    bool failAllocate=false,failPrepare=false;unsigned releases=0;
    void release(){++releases;exposed=false;}
    bool allocate(){return !failAllocate;}
    bool prepareFirmware(const uint8_t *,size_t,uint16_t){return !failPrepare;}
    bool preparePnvm(const uint8_t *,size_t,const uint32_t *,uint16_t,uint16_t,bool){return true;}
};
}
class MldTransport {
    IOLock resetMutex;std::map<std::string,OSObject *> objects;OSString stage;
public:
    FakeBar *bar=nullptr;IOPCIDevice *pci=nullptr;be201::BootDma dma;be201::Alive alive;
    bool hardwareTouched=false,running=false,stepUrm=false,startCaptured=false,bootDmaNoMemory=false;unsigned startAttempt=1,rxRead=0,rxWrite=504,pendingCount=0,pending[8]={};bool posted[512]={};
    IOLock *topResetLock=&resetMutex;bigsurf::cnvi::WifiResetTransaction topReset;
    std::map<std::string,uint64_t> numbers;std::map<std::string,std::string> strings;unsigned secondFatalPropertyWrites=0;
    MldTransport(){objects["Stage"]=&stage;}
    void firmware(OSData *data){objects["FirmwareImage"]=data;}
    OSObject *getProperty(const char *key){auto found=objects.find(key);return found==objects.end()?nullptr:found->second;}
    void setProperty(const char *key,const char *value){strings[key]=value;if(std::strcmp(key,"Stage")==0)stage.assign(value);}
    void setProperty(const char *key,bool value){numbers[key]=value;if(std::strcmp(key,"TopResetSecondFatal")==0&&value)++secondFatalPropertyWrites;}
    void setProperty(const char *key,uint32_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *key,uint64_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *,const void *,size_t){}
    bool topResetPrepared() const;void recordTopReset(bigsurf::cnvi::HandshakeResult);
    bigsurf::cnvi::WifiResetTransaction::FatalObservation observeTopFatal(uint32_t,uint32_t);
    bool performAcpiProductReset(){pci->state->op("acpi-product-reset");pci->command=0;return true;}
    bool readErrorTable(bool,uint32_t (&)[16]){return false;}bool stopAndQuiesce(){return true;}
    bool bootFirmware();
};
#include "FirmwareBootProduction.inc"

static size_t findAfter(const std::vector<std::string> &ops,const char *name,size_t start=0){auto it=std::find(ops.begin()+static_cast<ptrdiff_t>(start),ops.end(),name);return it==ops.end()?ops.size():static_cast<size_t>(it-ops.begin());}
int main(){
    DeviceState state;FakeBar bar(&state);IOPCIDevice pci(&state);OSData firmware(256);MldTransport transport;
    transport.bar=&bar;transport.pci=&pci;transport.firmware(&firmware);
    transport.observeTopFatal(0,bigsurf::cnvi::TopFatalBit);transport.topReset.markPrepared(true);
    check(!transport.bootFirmware(),"production boot reaches the failed firmware-start capture path");
    check(transport.strings["TopResetMode"]=="product",
          "BE201 BZ+FM bootFirmware selects ACPI product reset instead of SC2+ scratch bit 30");
    check(transport.topReset.productComplete() && transport.topReset.secondFatal() && !transport.topReset.allowsFirmwareRetry(),
          "bit 3 first seen in the failure snapshot terminally marks the product-complete generation");
    check(transport.secondFatalPropertyWrites==1,"the snapshot contributes one new fatal observation");
    const auto &ops=state.operations;
    const size_t masterOffBeforeReset=findAfter(ops,"pci-master-off"),
                 proofOff=findAfter(ops,"pci-config",masterOffBeforeReset),
                 pciSave=findAfter(ops,"pci-save",proofOff),
                 acpiReset=findAfter(ops,"acpi-product-reset",pciSave),
                 pciRestore=findAfter(ops,"pci-restore",acpiReset),
                 masterOnForBoot=findAfter(ops,"pci-master-on",pciRestore),
                 bootContext=findAfter(ops,"write64-280",masterOnForBoot);
    check(masterOffBeforeReset<proofOff && proofOff<pciSave && pciSave<acpiReset &&
          acpiReset<pciRestore && pciRestore<masterOnForBoot && masterOnForBoot<bootContext,
          "production BE201 reset proves Bus Master off, saves PCI state, runs ACPI _DSM+_PRR/_RST, restores PCI state, then boots firmware");
    check(ops.size()<=112,"bootFirmware product-reset failure path stays within its 112-operation MMIO/config budget");
    check((OSReadLittleInt32(transport.dma.scratch.data(),8)&bigsurf::cnvi::TopResetScratchBit)==0,
          "BE201 BZ+FM never sets SC2+ IWL_PRPH_SCRATCH_TOP_RESET bit 30");

    DeviceState sampledState;sampledState.loopTopFatal=true;FakeBar sampledBar(&sampledState);IOPCIDevice sampledPci(&sampledState);MldTransport sampled;
    sampled.bar=&sampledBar;sampled.pci=&sampledPci;sampled.firmware(&firmware);
    sampled.observeTopFatal(0,bigsurf::cnvi::TopFatalBit);sampled.topReset.markPrepared(true);
    check(!sampled.bootFirmware() && sampled.secondFatalPropertyWrites==1,
          "a fatal sampled by the boot loop is not counted again from the uncleared failure snapshot");

    // DMA allocation failure reports bootDmaNoMemory without releasing persistent DMA beforehand.
    DeviceState noMemState;FakeBar noMemBar(&noMemState);IOPCIDevice noMemPci(&noMemState);MldTransport noMem;
    noMem.bar=&noMemBar;noMem.pci=&noMemPci;noMem.firmware(&firmware);
    noMem.dma.failAllocate=true;
    check(!noMem.bootFirmware() && noMem.bootDmaNoMemory && noMem.strings["Stage"]=="boot-dma-allocation-failed" &&
          noMem.dma.releases==0,
          "boot-dma-allocation-failed sets bootDmaNoMemory and does not release persistent DMA before allocate");
    std::printf("PASS FirmwareBootProductionTests checks=%u operations=%zu\n",checks,ops.size());
}
