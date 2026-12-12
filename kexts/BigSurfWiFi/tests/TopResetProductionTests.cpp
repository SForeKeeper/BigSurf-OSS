// SPDX-License-Identifier: BSD-3-Clause
// Exercise the production resource lookup, peer transaction and firmware-start
// retry loop against ACPI, PCI, Bluetooth and firmware boot doubles.
#include "../../CNViTopReset.hpp"
#include "../src/AcpiResetResource.hpp"
#include "../src/FirmwareStart.hpp"
constexpr unsigned IFF_UP=1,IFF_RUNNING=2;
constexpr int IEEE80211_S_SCAN=1;
#include "../src/SupplicantRadio.hpp"
#include "../src/Thermal.hpp"
#include "../src/TopResetControl.hpp"
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
using UInt32=uint32_t;using IOReturn=int;using IOLock=std::mutex;
static void IOLockLock(IOLock *lock){lock->lock();}
static void IOLockUnlock(IOLock *lock){lock->unlock();}
constexpr IOReturn kIOReturnSuccess=0,kIOReturnError=-1,kIOReturnOffline=-2;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
using bigsurf::Error;
namespace bigsurf { namespace acpi {
// The Surface CNVW._PRR names its child WRST. A call on CNVW itself or a
// dotted string through IOKit cannot exercise this resource-relative reset.
static int cnvw,wrst;
static unsigned rstCalls;
static uint32_t rstError,firmwareStatus,nextStatus=2;
static bool mutexTimeout;
static uint64_t elapsed,methodMs=50;
static uint64_t milliseconds(){return elapsed;}
extern "C" uint32_t AcpiEvaluateObject(void *scope,const char *name,void *,Buffer *out) {
    if(scope==&cnvw && !strcmp(name,"_PRR") && out) {
        auto *objects=new Object[2]{};
        objects[0].package={4,1,objects+1};
        objects[1].reference={0x14,0x0b,&wrst};
        out->pointer=objects;
        out->length=2*sizeof(Object);
        return 0;
    }
    if(scope==&cnvw && !strcmp(name,"PRRS") && out) {
        static_cast<Object *>(out->pointer)->integer={IntegerType,firmwareStatus};
        return 0;
    }
    check(scope==&wrst && !strcmp(name,"_RST") && !out,"execute _RST on the referenced resource");
    ++rstCalls;
    elapsed+=mutexTimeout?1000:methodMs;
    if(!rstError && !mutexTimeout)firmwareStatus=nextStatus;
    return rstError;
}
extern "C" uint32_t AcpiGetName(void *scope,uint32_t,Buffer *out) {
    check(scope==&wrst,"resolve the name of the actual resource");
    strlcpy(static_cast<char *>(out->pointer),"\\_SB.PC00.CNVW.WRST",out->length);
    return 0;
}
extern "C" void AcpiOsFree(void *object){delete[] static_cast<Object *>(object);}
} }
class OSObject {public:virtual ~OSObject()=default;unsigned retains=1;void retain(){++retains;}void release(){if(retains)--retains;}};
class IOService;
class OSDictionary:public OSObject {};
class OSIterator:public OSObject {
    std::vector<IOService *> entries;size_t index=0;
public:explicit OSIterator(std::vector<IOService *> value):entries(std::move(value)){}
    OSObject *getNextObject();
};
class IOService:public OSObject {
public:
    static std::vector<IOService *> registry;
    IOService *provider=nullptr;bool inactive=false;
    std::map<std::string,uint64_t> numbers;std::map<std::string,std::string> strings;
    virtual IOReturn message(UInt32,IOService *,void *){return kIOReturnError;}
    IOService *getProvider() const{return provider;}
    bool isInactive() const{return inactive;}
    static OSDictionary *serviceMatching(const char *){return new OSDictionary;}
    static OSIterator *getMatchingServices(OSDictionary *){return new OSIterator(registry);}
    void setProperty(const char *key,bool value){numbers[key]=value;}
    void setProperty(const char *key,uint32_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *key,uint64_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *key,const char *value){strings[key]=value;}
};
std::vector<IOService *> IOService::registry;
OSObject *OSIterator::getNextObject(){return index<entries.size()?entries[index++]:nullptr;}
class IOPCIDevice:public IOService {
    uint8_t bus,device,function;
public:IOPCIDevice(IOService *parent,uint8_t b,uint8_t d,uint8_t f):bus(b),device(d),function(f){provider=parent;}
    uint8_t getBusNumber(){return bus;}uint8_t getDeviceNumber(){return device;}uint8_t getFunctionNumber(){return function;}
};
#define OSDynamicCast(Type, object) dynamic_cast<Type *>(object)

class MldTransport:public IOService {
    IOLock resetMutex;
public:
    IOPCIDevice *pci=nullptr;IOService *topResetPeer=nullptr;IOLock *topResetLock=&resetMutex;
    bigsurf::cnvi::WifiResetTransaction topReset;bool topResetTerminal=false;
    void releaseTopResetPeer();bool uniqueTopResetPeer(IOService *&);bool prepareTopResetPeer();
    bool abortTopResetPeer();bool finishTopReset(bool);bool abandonTopResetAttempt();
    bool topResetRequired() const;bool topResetPrepared() const;bool topResetPendingCompletion() const;
    void recordTopReset(bigsurf::cnvi::HandshakeResult);
    bool topResetFailed() const;bool topResetHandshakeFailed() const;
    bigsurf::cnvi::WifiResetTransaction::FatalObservation observeTopFatal(uint32_t,uint32_t);
    be201::StartCounters startCounters;
    Error startFailure=Error::None;
    using Result=bigsurf::cnvi::HandshakeResult;
    Result simulatedHandshake=Result::NotRequested;
    bool sawFollowerWait=false;
    bool activated=false,stopped=false,stopOk=true;
    bool prepareFirmwareImage(){return true;}
    void beginFirmwareStart(){}
    void finishFirmwareStart(){}
    bool stopAndQuiesce(){stopped=stopOk;return stopped;}
    bool devicePresent() const{return true;}
    void activateTransport(){activated=true;}
    bool bootOnce(bool &) {
        if(topReset.required()) {
            if(!prepareTopResetPeer())return false;
            if(simulatedHandshake!=Result::NotRequested) {
                // Firmware can yield, fail to restart, or time out waiting for
                // ALIVE after the product reset has already completed.
                recordTopReset(simulatedHandshake);
                return false;
            }
            bigsurf::acpi::ResetEvaluation reset;
            const bool ok=reset.run(&bigsurf::acpi::cnvw,bigsurf::acpi::milliseconds);
            recordTopReset(ok?bigsurf::cnvi::HandshakeResult::Complete:bigsurf::cnvi::HandshakeResult::AcpiFailed);
            return ok;
        }
        sawFollowerWait=topReset.consumeFollowerWait();
        check(stopped && topReset.state()==bigsurf::cnvi::WifiResetTransaction::State::Idle && !topResetPeer,
              "ordinary firmware boot starts after DMA quiescence and Bluetooth Abort");
        return true;
    }
    bool startFirmware();
    Error requestTopReset();
    bool cancelDriverTopReset();
    bool lastTopResetJointSucceeded() const;
    bool dmaQuarantined() const{return !stopOk;}
    bool consumeThermalFault(){return false;}
    uint64_t generation() const{return startCounters.attempts;}
    Error firmwareStartError() const{return startFailure;}

};
class FakeBluetooth:public IOService {
public:
    IOReturn prepareResult=kIOReturnSuccess,completeResult=kIOReturnSuccess,abortResult=kIOReturnSuccess;
    bool ready=true,spawnLate=false,blockComplete=false,completeEntered=false,allowComplete=false;IOService *late=nullptr;
    unsigned prepares=0,completes=0,aborts=0;bool lastProduct=false,lastWifi=false;
    std::mutex completeMutex;std::condition_variable completeCondition;
    IOReturn message(UInt32 type,IOService *,void *argument) override {
        check(type==bigsurf::cnvi::MessageType,"production sends the shared CNVi message type");
        auto *request=static_cast<bigsurf::cnvi::Message *>(argument);
        if(request->operation==bigsurf::cnvi::Operation::Prepare){++prepares;if(spawnLate&&late)IOService::registry.push_back(late);return prepareResult;}
        if(request->operation==bigsurf::cnvi::Operation::Abort){++aborts;return abortResult;}
        ++completes;lastProduct=request->productResetComplete;lastWifi=request->wifiReady;
        if(blockComplete){std::unique_lock<std::mutex> guard(completeMutex);completeEntered=true;completeCondition.notify_all();completeCondition.wait(guard,[&]{return allowComplete;});}
        request->bluetoothReady=ready;return completeResult;
    }
};
#include "MldTransportTopResetProduction.inc"

struct Fixture {
    IOService root;IOPCIDevice wifiPci{&root,0,20,0},btPci{&root,0,20,1};MldTransport wifi;FakeBluetooth bt;
    Fixture(){IOService::registry.clear();wifi.pci=&wifiPci;bt.provider=&btPci;}
    void requireReset(){check(wifi.observeTopFatal(0,bigsurf::cnvi::TopFatalBit)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested,"fatal creates production transaction");}
};
static void peerAuthentication(){
    {Fixture f;f.requireReset();check(!f.wifi.prepareTopResetPeer() && f.wifi.topReset.required(),"zero Bluetooth peers are rejected without preparing");}
    {Fixture f;IOService otherRoot;IOPCIDevice wrong{&otherRoot,0,20,1};f.bt.provider=&wrong;IOService::registry={&f.bt};f.requireReset();
     check(!f.wifi.prepareTopResetPeer(),"wrong PCI segment/package peer is rejected");}
    {Fixture f;f.bt.inactive=true;IOService::registry={&f.bt};f.requireReset();check(!f.wifi.prepareTopResetPeer(),"stale inactive peer is rejected");}
    {Fixture f;FakeBluetooth second;second.provider=&f.btPci;IOService::registry={&f.bt,&second};f.requireReset();check(!f.wifi.prepareTopResetPeer(),"multiple qualified peers are rejected");}
    {Fixture f;FakeBluetooth late;late.provider=&f.btPci;f.bt.spawnLate=true;f.bt.late=&late;IOService::registry={&f.bt};f.requireReset();
     check(!f.wifi.prepareTopResetPeer() && f.bt.prepares==1 && f.bt.aborts==1 && f.wifi.topReset.required(),
           "a concurrent late Bluetooth load aborts the prepared generation");}
}
static void completionIndependence(){
    {Fixture f;IOService::registry={&f.bt};f.requireReset();check(f.wifi.prepareTopResetPeer(),"unique peer prepares");
     f.wifi.recordTopReset(bigsurf::cnvi::HandshakeResult::RestartFailed);
     check(!f.wifi.finishTopReset(false) && f.bt.completes==1 && f.bt.lastProduct && !f.bt.lastWifi && !f.wifi.topResetTerminal,
           "TOP_READY releases and restarts Bluetooth even when Wi-Fi hardware restart fails");}
    {Fixture f;IOService::registry={&f.bt};f.bt.ready=false;f.requireReset();check(f.wifi.prepareTopResetPeer(),"peer prepares for Bluetooth failure case");
     f.wifi.recordTopReset(bigsurf::cnvi::HandshakeResult::Complete);
     check(f.wifi.finishTopReset(true) && !f.wifi.topResetTerminal && !f.wifi.numbers["TopResetJointResult"],
           "Bluetooth restart failure leaves successfully initialized Wi-Fi usable");}
    {Fixture f;IOService::registry={&f.bt};f.requireReset();check(f.wifi.prepareTopResetPeer(),"peer prepares before destructive disappearance");
     IOService::registry.clear();f.bt.inactive=true;f.wifi.recordTopReset(bigsurf::cnvi::HandshakeResult::Complete);
     check(f.wifi.finishTopReset(true) && f.bt.completes==1,"retained exact peer receives completion after registry disappearance");}
    {Fixture f;IOService::registry={&f.bt};f.bt.completeResult=kIOReturnOffline;f.requireReset();check(f.wifi.prepareTopResetPeer(),"peer prepares before destructive completion failure");
     f.wifi.recordTopReset(bigsurf::cnvi::HandshakeResult::Complete);
     check(f.wifi.finishTopReset(true) && !f.wifi.topResetTerminal,"destructive peer loss changes joint telemetry but not Wi-Fi readiness");}
}
static void concurrentFinishPreservesSecondFatal(){
    Fixture f;IOService::registry={&f.bt};f.requireReset();check(f.wifi.prepareTopResetPeer(),"peer prepares before concurrent finish");
    f.wifi.recordTopReset(bigsurf::cnvi::HandshakeResult::Complete);
    const uint64_t generation=f.wifi.topReset.generation(),token=f.wifi.topReset.token();
    f.bt.blockComplete=true;bool usable=true;
    std::thread finish([&]{usable=f.wifi.finishTopReset(true);});
    {std::unique_lock<std::mutex> guard(f.bt.completeMutex);f.bt.completeCondition.wait(guard,[&]{return f.bt.completeEntered;});}
    check(f.wifi.observeTopFatal(0,bigsurf::cnvi::TopFatalBit)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::DuringActive,
          "fatal observed while production finish waits is attached to the active generation");
    check(f.wifi.topReset.generation()==generation && f.wifi.topReset.token()==token,
          "overlapping observation preserves active generation and token ownership");
    {std::lock_guard<std::mutex> guard(f.bt.completeMutex);f.bt.allowComplete=true;}f.bt.completeCondition.notify_all();finish.join();
    check(!usable && f.wifi.topResetFailed() && !f.wifi.numbers["TopResetJointResult"] &&
          !f.wifi.topReset.lastJointResult() &&
          f.wifi.topReset.state()==bigsurf::cnvi::WifiResetTransaction::State::Idle,
          "production finish consumes the same generation, clears TopResetJointResult, and leaves second fatal terminal");
}
static void localBootAfterHandshake(){
    using Result=bigsurf::cnvi::HandshakeResult;
    for(auto result:{Result::Follower,Result::RestartFailed,Result::Complete,Result::Unsupported}) {
        Fixture f;IOService::registry={&f.bt};f.requireReset();
        f.wifi.simulatedHandshake=result;
        check(f.wifi.startFirmware() && f.wifi.finishTopReset(true),"next local boot remains usable");
        const bool complete=bigsurf::cnvi::productResetCompleted(result);
        check(f.wifi.startCounters.attempts==2 && f.bt.prepares==1 && f.bt.completes==unsigned(complete) &&
              f.bt.aborts==unsigned(!complete) && f.wifi.sawFollowerWait==(result==Result::Follower) &&
              !f.wifi.topResetFailed() && !f.wifi.lastTopResetJointSucceeded(),
              "one peer handoff, then a local boot with the follower delay only on Bluetooth yield");
    }
}
// The controller gate and transport run together. Only net80211, the device
// commands for PHY/NVM/runtime configuration, and firmware hardware are doubles.
struct ResetInterface {
    MldTransport *transport;
    IOService *controller;
    bigsurf::SupplicantChannel supplicantChannel;
    bigsurf::RecoveryBudget recoveryBudget;
    bigsurf::RadioPower radioPower;
    bigsurf::ThermalHoldoff thermalHoldoff;
    bigsurf::MccDeferred mccWork;
    bigsurf::MccRestartIntent mccRestart;
    bool attached=true,enabled=true,sleeping=false,lossPending=false,restartAfterFault=false;
    bool watchdogIdleCadence=false,configured=false;
    unsigned supplicantOperations=0,watchdogTicks=0;
    uint64_t recoveryRequests=0;
    struct Radio {struct {unsigned if_flags=IFF_UP|IFF_RUNNING;} ic_if;} radio;
    ResetInterface(MldTransport *t,IOService *c):transport(t),controller(c){}
    bool disable(bool){enabled=false;radio.ic_if.if_flags=0;return true;}
    void armWatchdog(){}
    void fail(Error){check(false,"unexpected thermal fault");}
    Error initializePhy(){return Error::None;}
    Error loadNvm(){return Error::None;}
    Error configureRuntime(){configured=true;return Error::None;}
    static int newState(Radio *,int,int){return 0;}
};
static void failedAcpiRestartsWifi() {
    using namespace bigsurf::acpi;
    ResetEvaluation reset;
    rstError=0;
    firmwareStatus=0;
    methodMs=1100;
    check(reset.run(&cnvw,milliseconds),"a fresh status transition proves even a slow successful reset");
    mutexTimeout=true;
    check(!reset.run(&cnvw,milliseconds) && reset.rstStatus==0 && reset.firmwareStatus==2,
          "mutex timeout leaves a previous success latched but cannot complete the next reset");
    mutexTimeout=false;
    methodMs=50;
    check(reset.run(&cnvw,milliseconds),"consecutive uncontended product resets complete");
    nextStatus=4;
    check(!reset.run(&cnvw,milliseconds),"a normal AML return after a rejected sideband reset triggers Abort");
    struct Failure {uint32_t amlError;bool timeout,abortSucceeds;};
    const Failure failures[]={
        {5,false,true}, {5,false,false}, // AE_NOT_FOUND from the resource method
        {0,true,true},                   // retained success after CNMT timeout
        {0,false,true}                   // sideband command returns PRRS = 4
    };
    for(const auto &fault:failures) {
        Fixture f;
        IOService::registry={&f.bt};
        const bool abortSucceeds=fault.abortSucceeds;
        f.bt.abortResult=abortSucceeds?kIOReturnSuccess:kIOReturnOffline;
        rstError=fault.amlError;mutexTimeout=fault.timeout;firmwareStatus=2;rstCalls=0;
        ResetInterface interface(&f.wifi,&f.root);
        check(interface.supplicantChannel.bind(&f),"bind the running interface's supplicant");
        const auto previous=interface.supplicantChannel.generation();
        const Error result=bigsurf::executeItlMldTopReset(interface,[]{return uint64_t{10000};});
        check(bigsurf::topResetErrorErrno(result)==EIO,"failed ACPI returns EIO with either Abort outcome");
        check(f.wifi.activated==abortSucceeds && interface.configured==abortSucceeds &&
              interface.enabled==abortSucceeds,"local recovery restores firmware, runtime and interface together");
        if(abortSucceeds) {
            const auto *event=interface.supplicantChannel.front();
            check(interface.radio.ic_if.if_flags==(IFF_UP|IFF_RUNNING) &&
                  interface.supplicantChannel.generation()==previous+1 && event &&
                  event->kind==BS_SUPPLICANT_EVENT_RECOVERY && interface.recoveryRequests==1 &&
                  f.root.strings["RecoveryState"]=="runtime-restarted-port-closed",
                  "restarted Wi-Fi delivers a single recovery epoch for reassociation");
        }
        check(f.wifi.startCounters.attempts==(abortSucceeds?2U:1U) && bigsurf::acpi::rstCalls==1 &&
              f.bt.prepares==1 && f.bt.aborts==1 && f.bt.completes==0,
              "ACPI failure triggers one Abort and never repeats the shared reset");
        check(!f.wifi.topReset.lastJointResult() && !f.wifi.numbers["TopResetProductResetComplete"],
              "local Wi-Fi recovery leaves the shared reset unsuccessful");
    }
}
static void fatalAndAbortBoundaries(){
    {Fixture f;check(f.wifi.observeTopFatal(0,bigsurf::cnvi::TopFatalBit)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested,
                     "firmware-start bit 3 alone is observed by the production body");}
    {Fixture f;check(f.wifi.observeTopFatal(0,0x02000028)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::Requested,
                     "firmware-start 0x02000028 is observed by the production body");}
    {Fixture f;IOService::registry={&f.bt};f.requireReset();check(f.wifi.prepareTopResetPeer(),"peer prepares before second fatal");
     f.wifi.recordTopReset(bigsurf::cnvi::HandshakeResult::Complete);
     check(f.wifi.observeTopFatal(0,bigsurf::cnvi::TopFatalBit)==bigsurf::cnvi::WifiResetTransaction::FatalObservation::DuringActive,
           "second fatal is latched before first joint completion");
     check(!f.wifi.finishTopReset(true) && f.wifi.topResetTerminal && f.wifi.topResetHandshakeFailed(),
           "second fatal is terminal and remains non-retryable after finish resets transaction state");}
    {Fixture f;IOService::registry={&f.bt};f.requireReset();check(f.wifi.prepareTopResetPeer(),"teardown case reaches prepared state");
     check(f.wifi.abandonTopResetAttempt() && f.bt.aborts==1 && f.wifi.topReset.required() && !f.wifi.topResetPeer,
           "pre-reset teardown explicitly aborts and releases the held peer");}
    {Fixture f;f.requireReset();check(f.wifi.abandonTopResetAttempt() && f.wifi.topReset.required() && !f.wifi.topResetPeer,
           "budget/no-supplicant abandonment retains an unprepared request without stranding Bluetooth");}
}
int main(){failedAcpiRestartsWifi();peerAuthentication();completionIndependence();concurrentFinishPreservesSecondFatal();localBootAfterHandshake();fatalAndAbortBoundaries();
    std::printf("PASS TopResetProductionTests checks=%u\n",checks);}
