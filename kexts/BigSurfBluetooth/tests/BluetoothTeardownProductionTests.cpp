// SPDX-License-Identifier: GPL-2.0-or-later
// Exact shared-reset message and releaseResources() bodies run concurrently.
// Teardown waits on the held operation while only the retained exact Wi-Fi
// provider may complete the generation and release transport ownership.
#include "../../CNViTopReset.hpp"
#include "../../BigSurfPower/StandbyPeer.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <IOKit/IOReturn.h>
using UInt32=uint32_t;using thread_call_t=void *;
constexpr int THREAD_UNINT=0;
struct IOLock {std::mutex mutex;std::condition_variable wake,state;std::atomic<unsigned> sleepers{0};};
static void IOLockLock(IOLock *lock){lock->mutex.lock();}
static void IOLockUnlock(IOLock *lock){lock->mutex.unlock();}
static void IOLockSleep(IOLock *lock,void *,int){std::unique_lock<std::mutex> guard(lock->mutex,std::adopt_lock);++lock->sleepers;lock->state.notify_all();lock->wake.wait(guard);--lock->sleepers;guard.release();}
static void IOLockWakeup(IOLock *lock,void *,bool){lock->wake.notify_all();}
static void IOSleep(unsigned){}
static void thread_call_enter(thread_call_t){}
static void thread_call_cancel_wait(thread_call_t){}
static void thread_call_free(thread_call_t){}
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
class OSObject {public:virtual ~OSObject()=default;unsigned retains=1;void retain(){++retains;}void release(){--retains;}};
class IOService:public OSObject {
public:
    IOService *provider=nullptr;std::map<std::string,OSObject *> objects;std::map<std::string,uint64_t> numbers;std::map<std::string,std::string> strings;
    virtual bool metaCast(const char *) const{return false;}virtual IOReturn message(UInt32,IOService *,void *){return kIOReturnBadArgument;}
    IOService *getProvider() const{return provider;}OSObject *getProperty(const char *key){auto found=objects.find(key);return found==objects.end()?nullptr:found->second;}
    void setProperty(const char *key,bool value){numbers[key]=value;}void setProperty(const char *key,uint64_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *key,const char *value){strings[key]=value;}
};
class IOPCIDevice:public IOService {
    uint8_t bus,device,function;
public:
    uint8_t cfg[256] {};
    bool locked=false;
    unsigned saves=0,restores=0;
    IOPCIDevice(IOService *parent,uint8_t b,uint8_t d,uint8_t f):bus(b),device(d),function(f){
        provider=parent;
        cfg[0x00]=0x86;cfg[0x01]=0x80;cfg[0x02]=0x76;cfg[0x03]=0xa8;
        cfg[0x04]=0x02;cfg[0x06]=0x10;cfg[0x10]=0x04;cfg[0x13]=0x80;
        cfg[0x34]=0xc8;cfg[0xc8]=0x01;cfg[0xcc]=0x08;
    }
    uint8_t getBusNumber(){return bus;}uint8_t getDeviceNumber(){return device;}uint8_t getFunctionNumber(){return function;}
    bool lockForArbitration(){locked=true;return true;}
    void unlockForArbitration(){locked=false;}
    uint8_t configRead8(uint8_t off){return cfg[off];}
    uint16_t configRead16(uint8_t off){return uint16_t(cfg[off])|(uint16_t(cfg[uint8_t(off+1U)])<<8);}
    uint32_t configRead32(uint8_t off){return uint32_t(configRead16(off))|(uint32_t(configRead16(uint8_t(off+2U)))<<16);}
    void configWrite8(uint8_t off,uint8_t v){cfg[off]=v;}
    void configWrite16(uint8_t off,uint16_t v){cfg[off]=uint8_t(v&0xffU);cfg[uint8_t(off+1U)]=uint8_t(v>>8);}
    int saveDeviceState(uint32_t=0){++saves;return 0;}
    int restoreDeviceState(uint32_t=0){++restores;return 0;}
    void setMemoryEnable(bool on){if(on)cfg[0x04]|=0x02;else cfg[0x04]&=uint8_t(~0x02U);}void close(IOService *){}
};
#define OSDynamicCast(Type, object) dynamic_cast<Type *>(object)
#include "../PowerTransition.hpp"
class FakeTransport {
public:
    bigsurfbt::Status current;unsigned prepares=0,completes=0,aborts=0,destroys=0;bool completeResult=true,lastDestroyAccessible=false;
    bigsurfbt::Status status(){return current;}bool prepareTopReset(){++prepares;return true;}
    bool completeTopReset(){++completes;return completeResult;}bool abortTopReset(){++aborts;return true;}
    bool hasQuarantinedDma() const{return false;}
    void abortStartForTopReset(){}
    void destroy(bool accessible){++destroys;lastDestroyAccessible=accessible;}
};
class BigSurfBluetooth:public IOService {
public:
    IOPCIDevice *pci=nullptr;FakeTransport *transport=nullptr;IOLock *workLock=nullptr;thread_call_t work=nullptr;OSObject *bar=nullptr;
    bool stopping=false,workerRunning=false,pending=false,desiredOn=false,pmAck=false,resetPending=false,systemOn=true,userOn=false,standbyOn=false,startExhausted=false;
    bool standbyPciHeld=false,standbySuspendFailed=false;uint16_t standbyPmcsr=0xffff;
    uint64_t powerRequestEpoch=0;bsp::StandbyPciState standbyPci {};
    bigsurf::cnvi::SharedResetGate topResetGate;IOService *topResetAuthority=nullptr;
    bool topResetAdmissionPending=false,topResetOperationHeld=false;IOReturn fault=kIOReturnSuccess;unsigned operations=0,standbyWaiters=0,startRearms=0;
    bool memoryChanged=false,memoryWasEnabled=false,opened=false;
    void publishStandbyProperties(){setProperty("StandbyHeld",standbyPciHeld);}
    bool beginOperation();void endOperation();bool startTransportBounded(){return false;}void acknowledgeSetPowerState(){}
    IOReturn message(UInt32,IOService *,void *argument=nullptr) override;void releaseResources();
};
class FakeWifi:public IOService {public:bool metaCast(const char *name) const override{return std::strcmp(name,"MldTransport")==0;}};
#include "BigSurfBluetoothTeardownProduction.inc"

static bigsurf::cnvi::Message request(bigsurf::cnvi::Operation operation,IOPCIDevice *pci){
    bigsurf::cnvi::Message message;message.operation=operation;message.generation=11;message.token=13;
    message.wifiPci=reinterpret_cast<uintptr_t>(pci);message.productResetComplete=operation==bigsurf::cnvi::Operation::Complete;return message;
}
int main(){
    IOService root;IOPCIDevice wifiPci(&root,0,20,0),btPci(&root,0,20,1);FakeWifi wifi,stale;wifi.objects["CNViPCIProvider"]=&wifiPci;stale.objects["CNViPCIProvider"]=&wifiPci;
    IOLock lock;BigSurfBluetooth bluetooth;bluetooth.pci=&btPci;bluetooth.workLock=&lock;bluetooth.transport=new FakeTransport;
    auto prepare=request(bigsurf::cnvi::Operation::Prepare,&wifiPci);
    check(bluetooth.message(bigsurf::cnvi::MessageType,&wifi,&prepare)==kIOReturnSuccess && bluetooth.operations==1 && bluetooth.topResetOperationHeld,
          "production prepare retains one operation for the exact Wi-Fi provider");
    std::thread teardown([&]{bluetooth.releaseResources();});
    {std::unique_lock<std::mutex> guard(lock.mutex);lock.state.wait(guard,[&]{return lock.sleepers.load()!=0;});}
    auto complete=request(bigsurf::cnvi::Operation::Complete,&wifiPci);
    check(bluetooth.message(bigsurf::cnvi::MessageType,&stale,&complete)==kIOReturnAborted && bluetooth.operations==1,
          "teardown rejects a same-CNVi provider that is not the retained authority");
    check(bluetooth.message(bigsurf::cnvi::MessageType,&wifi,&complete)==kIOReturnSuccess,
          "the retained exact provider completes while releaseResources waits");
    teardown.join();
    check(bluetooth.operations==0 && !bluetooth.topResetOperationHeld && bluetooth.transport==nullptr,
          "completion wakes the real operation wait before transport destruction");
    check(wifi.retains==1,"teardown completion releases the retained provider after the gate closes");
    {
        IOLock standbyLock;BigSurfBluetooth parked;parked.pci=&btPci;parked.workLock=&standbyLock;
        auto * parkedTransport=new FakeTransport;parked.transport=parkedTransport;
        parked.standbyOn=true;
        check(parked.standbyPci.enter(btPci) && parked.standbyPci.restoreDue,"parked 00:14.7 in standby D3hot");
        parked.standbyPciHeld=parked.standbyPci.restoreDue;
        auto rejected=request(bigsurf::cnvi::Operation::Prepare,&wifiPci);
        check(parked.message(bigsurf::cnvi::MessageType,&wifi,&rejected)==kIOReturnBusy && parked.operations==0,
              "shared reset prepare rejected while Bluetooth is in standby D3hot");
        parked.releaseResources();
        check(!parked.standbyPci.restoreDue && !parked.standbyPciHeld && btPci.restores==1,
              "releaseResources restores 00:14.7 to D0 before destroy");
    }
    std::printf("PASS BluetoothTeardownProductionTests checks=%u\n",checks);
}
