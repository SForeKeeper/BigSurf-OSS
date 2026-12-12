// SPDX-License-Identifier: GPL-2.0-or-later
// Exact BigSurfBluetooth power, worker, bounded firmware-start and shared-reset
// message bodies (BigSurfBluetooth.cpp + PowerTransition.hpp) run with real
// mutexes and worker threads against PCI provider and controller boundaries.
#include "../../CNViTopReset.hpp"
#include "../../BigSurfPower/StandbyPeer.hpp"
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include <IOKit/IOReturn.h>
using UInt32=uint32_t;
using thread_call_t=void *;
struct IOLock { std::mutex mutex; };
constexpr IOReturn kIOPMAckImplied=0;

static unsigned checks,threadCalls;
static void check(bool ok,const char *why){
    ++checks;
    if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}
}
static void IOLockLock(IOLock *l){if(l)l->mutex.lock();}
static void IOLockUnlock(IOLock *l){if(l)l->mutex.unlock();}
static void IOSleep(unsigned ms){if(ms)std::this_thread::yield();}
static std::function<void()> threadCallHook;
static void thread_call_enter(thread_call_t){
    ++threadCalls;
    if(threadCallHook)threadCallHook();
}

#include "../PowerTransition.hpp"

class OSObject {
public:
    virtual ~OSObject()=default;
    unsigned retains=1;
    void retain(){++retains;}
    void release(){if(retains)--retains;}
};
class IOService:public OSObject {
public:
    std::mutex propMutex;
    IOService *provider=nullptr;
    std::map<std::string,OSObject *> objects;
    std::map<std::string,uint64_t> numbers;
    std::map<std::string,std::string> strings;
    unsigned registrations=0;
    virtual bool metaCast(const char *) const{return false;}
    virtual IOReturn message(UInt32,IOService *,void *){return kIOReturnBadArgument;}
    IOService *getProvider() const{return provider;}
    OSObject *getProperty(const char *key){std::lock_guard<std::mutex> g(propMutex);auto it=objects.find(key);return it==objects.end()?nullptr:it->second;}
    void setProperty(const char *key,bool value){std::lock_guard<std::mutex> g(propMutex);numbers[key]=value;}
    void setProperty(const char *key,uint64_t value,unsigned){std::lock_guard<std::mutex> g(propMutex);numbers[key]=value;}
    void setProperty(const char *key,const char *value){std::lock_guard<std::mutex> g(propMutex);strings[key]=value;}
    void registerService(){++registrations;}
};
class IOPCIDevice:public IOService {
    uint8_t bus,device,function;
public:
    IOPCIDevice(IOService *parent,uint8_t b,uint8_t d,uint8_t f):bus(b),device(d),function(f){provider=parent;}
    uint8_t getBusNumber(){return bus;}
    uint8_t getDeviceNumber(){return device;}
    uint8_t getFunctionNumber(){return function;}
};
class OSNumber:public OSObject {public:uint32_t unsigned32BitValue() const{return 0;}};
class IOPMrootDomain:public IOService {};
static IOPMrootDomain *getPMRootDomain(){return nullptr;}
#define OSDynamicCast(Type, object) dynamic_cast<Type *>(object)

class BigSurfBluetooth;
class FakeTransport {
public:
    std::mutex stateMutex;
    std::condition_variable downloadCv;
    BigSurfBluetooth *owner=nullptr;
    bigsurfbt::Status current {};
    bool prepareResult=true,completeResult=true,abortResult=true,startResult=true;
    bool retainedPower=false,abortForTopReset=false;
    bool blockInDownload=false,inDownload=false,releaseDownload=false;
    int failFirstNStarts=0;
    unsigned prepares=0,completes=0,aborts=0,starts=0,stops=0;
    std::function<void()> completeHook,startHook,beforeStartLoopHook;

    unsigned submits=0;
    IOReturn submit(OSObject *,const bigsurfbt::SubmitHeader &h,const uint8_t *) {
        ++submits;return h.generation==current.generation?kIOReturnSuccess:kIOReturnAborted;
    }
    IOReturn prepareHCIReset(OSObject *,const bigsurfbt::SubmitHeader &){return kIOReturnBusy;}
    bigsurfbt::Status status(){std::lock_guard<std::mutex> g(stateMutex);return current;}
    bool hasRetainedPower(){return retainedPower;}
    void stopHardware(bigsurfbt::State finalState,IOReturn err) {
        std::lock_guard<std::mutex> g(stateMutex);
        ++stops;
        current.state=finalState;
        current.lastError=static_cast<uint32_t>(err);
        ++current.generation;
    }
    bool startHardware() {
        {
            std::lock_guard<std::mutex> g(stateMutex);
            ++starts;
            abortForTopReset=false;
            current.state=bigsurfbt::State::Starting;
            current.lastError=0;
            ++current.generation;
        }
        if(startHook)startHook();
        {
            std::lock_guard<std::mutex> g(stateMutex);
            if(failFirstNStarts>0){--failFirstNStarts;return false;}
        }
        if(blockInDownload) {
            std::unique_lock<std::mutex> g(stateMutex);
            inDownload=true;
            downloadCv.notify_all();
            downloadCv.wait(g,[&]{return abortForTopReset || releaseDownload;});
            inDownload=false;
            if(abortForTopReset)return false;
        }
        std::lock_guard<std::mutex> g(stateMutex);
        if(!startResult)return false;
        current.state=bigsurfbt::State::Online;
        return true;
    }
    void abortStartForTopReset() {
        std::lock_guard<std::mutex> g(stateMutex);
        abortForTopReset=true;
        downloadCv.notify_all();
    }
    bool wasStartAbortedForTopReset() {
        std::lock_guard<std::mutex> g(stateMutex);
        return abortForTopReset;
    }
    bool prepareTopReset() {
        {
            std::lock_guard<std::mutex> g(stateMutex);
            ++prepares;
            if(!prepareResult)return false;
            current.state=bigsurfbt::State::Recovering;
            current.lastError=static_cast<uint32_t>(kIOReturnAborted);
            ++current.generation;
        }
        return true;
    }
    bool completeTopReset() {
        {
            std::lock_guard<std::mutex> g(stateMutex);
            ++completes;
            if(completeResult) {
                current.state=bigsurfbt::State::Recovering;
                current.lastError=static_cast<uint32_t>(kIOReturnAborted);
            }
        }
        if(completeHook)completeHook();
        return completeResult;
    }
    bool abortTopReset() {
        {
            std::lock_guard<std::mutex> g(stateMutex);
            ++aborts;
            if(abortResult) {
                current.state=bigsurfbt::State::Recovering;
                current.lastError=static_cast<uint32_t>(kIOReturnAborted);
                ++current.generation;
            }
        }
        if(completeHook)completeHook();
        return abortResult;
    }
    be201bt::ResumeResult resumeHardware(bool){return be201bt::ResumeResult::Resumed;}
    bool suspendHardware(be201bt::DxState){std::lock_guard<std::mutex> g(stateMutex);current.state=bigsurfbt::State::Suspended;return true;}
    bool performHCIReset(){std::lock_guard<std::mutex> g(stateMutex);current.state=bigsurfbt::State::Online;++current.generation;return true;}
    bool hasQuarantinedDma() const{return false;}
};

struct LockOps {
    static void lock(IOLock *l){IOLockLock(l);}
    static void unlock(IOLock *l){IOLockUnlock(l);}
};

class BigSurfBluetooth:public IOService {
public:
    IOPCIDevice *pci=nullptr;FakeTransport *transport=nullptr;IOLock *workLock=nullptr;thread_call_t work=nullptr;
    bool stopping=false,workerRunning=false,pending=false,desiredOn=false,pmAck=false,resetPending=false;
    bool systemOn=true,userOn=true,standbyOn=false,startExhausted=false;
    bool standbyPciHeld=false,standbySuspendFailed=false;uint16_t standbyPmcsr=0xffff;
    uint64_t powerRequestEpoch=0;
    bsp::StandbyPciState standbyPci {};
    bigsurf::cnvi::SharedResetGate topResetGate;IOService *topResetAuthority=nullptr;
    bool topResetAdmissionPending=false,topResetOperationHeld=false;
    IOReturn fault=kIOReturnSuccess;be201bt::DxState suspendTarget=be201bt::DxState::D3Hot;
    unsigned operations=0,standbyWaiters=0,startRearms=0,acknowledgements=0;
    bool beginOperation(){
        IOLockLock(workLock);
        const bool ok=!stopping && transport && !topResetAdmissionPending;
        if(ok)++operations;
        IOLockUnlock(workLock);
        return ok;
    }
    void endOperation(){
        IOLockLock(workLock);
        --operations;
        IOLockUnlock(workLock);
    }
    bool startTransportBounded(){
        if(transport->beforeStartLoopHook)transport->beforeStartLoopHook();
        return be201bt::runBoundedFirmwareStart<BigSurfBluetooth,LockOps>(*this);
    }
    void worker(){be201bt::runPowerWorker<BigSurfBluetooth,LockOps>(*this);}
    void acknowledgeSetPowerState(){++acknowledgements;}
    IOReturn submitPacket(OSObject *,const bigsurfbt::SubmitHeader &,const uint8_t *);
    IOReturn requestPower(bool);
    IOReturn setPowerState(unsigned long,IOService *);
    IOReturn message(UInt32,IOService *,void *argument=0) override;
    void transportFailed(IOReturn);
};
class FakeWifi:public IOService {public:bool metaCast(const char *name) const override{return std::strcmp(name,"MldTransport")==0;}};
#include "BigSurfBluetoothTopResetProduction.inc"

struct Fixture {
    IOService root;IOPCIDevice wifiPci{&root,0,20,0},btPci{&root,0,20,1};FakeWifi wifi;FakeTransport transport;BigSurfBluetooth bt;IOLock lock;
    Fixture(){
        threadCalls=0;threadCallHook={};
        wifi.objects["CNViPCIProvider"]=&wifiPci;
        bt.pci=&btPci;bt.transport=&transport;bt.workLock=&lock;bt.work=reinterpret_cast<void *>(1);
        bt.desiredOn=true;transport.owner=&bt;
    }
    bigsurf::cnvi::Message prepare(){bigsurf::cnvi::Message m;m.operation=bigsurf::cnvi::Operation::Prepare;m.generation=7;m.token=9;m.wifiPci=reinterpret_cast<uintptr_t>(&wifiPci);return m;}
    IOReturn send(bigsurf::cnvi::Message &m,IOService *sender=nullptr){return bt.message(bigsurf::cnvi::MessageType,sender?sender:&wifi,&m);}
    void admit(bool online=true){transport.current.state=online?bigsurfbt::State::Online:bigsurfbt::State::Stopped;auto m=prepare();check(send(m)==kIOReturnSuccess,"production prepare admits exact peer");}
};
static bigsurf::cnvi::Message completion(bigsurf::cnvi::Operation operation=bigsurf::cnvi::Operation::Complete){
    bigsurf::cnvi::Message m;m.operation=operation;m.generation=7;m.token=9;m.productResetComplete=operation==bigsurf::cnvi::Operation::Complete;return m;
}

static void submitDuringSharedReset(){
    Fixture f;
    uint8_t version[]={1,0x10,0};
    bigsurfbt::SubmitHeader h{bigsurfbt::ABIVersion,bigsurfbt::PacketType::Command,
                              f.transport.current.generation,1,sizeof(version),0};
    auto send=[&]{return f.bt.submitPacket(&f.wifi,h,version);};
    f.bt.topResetAdmissionPending=true;
    check(send()==kIOReturnNotReady && !f.bt.operations,"Prepare admission defers TX before publishing a state");
    f.bt.topResetAdmissionPending=false;
    f.admit();
    check(send()==kIOReturnNotReady && f.bt.operations==1 && !f.transport.submits,"held generation excludes TX");
    auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
    check(f.send(m)==kIOReturnSuccess && send()==kIOReturnAborted,"completed generation rejects an old packet");
    h.generation=f.transport.current.generation;
    check(send()==kIOReturnSuccess && !f.bt.operations,"new generation accepts TX and releases its operation");
}
static void authenticationAndAbortRestoresOnline(){
    {Fixture f;IOService wrong;wrong.objects["CNViPCIProvider"]=&f.wifiPci;auto m=f.prepare();check(f.send(m,&wrong)==kIOReturnNotPrivileged,"wrong metaclass provider is rejected");}
    {Fixture f;IOService otherRoot;IOPCIDevice wrongPci{&otherRoot,0,20,0};f.wifi.objects["CNViPCIProvider"]=&wrongPci;auto m=f.prepare();m.wifiPci=reinterpret_cast<uintptr_t>(&wrongPci);
     check(f.send(m)==kIOReturnNotPrivileged,"wrong PCI segment/package authority is rejected");}
    {Fixture f;f.admit(true);FakeWifi stale;stale.objects["CNViPCIProvider"]=&f.wifiPci;auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
     check(f.send(m,&stale)==kIOReturnAborted && f.bt.topResetGate.active(),"different retained provider cannot complete a generation");
     auto abort=completion(bigsurf::cnvi::Operation::Abort);abort.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
     check(f.send(abort)==kIOReturnSuccess && f.transport.aborts==1 && !f.bt.topResetGate.active() &&
           f.transport.status().state==bigsurfbt::State::Online && f.bt.desiredOn,
           "pre-kick Abort performs local reset and brings formerly online Bluetooth back Online");}
}

static void powerEpochBoundaries(){
    {Fixture f;f.bt.userOn=false;f.bt.desiredOn=false;f.admit(false);check(f.bt.requestPower(true)==kIOReturnSuccess && f.bt.pending && threadCalls==0,"power-on while held is latched without shared-gate work");
     auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);check(f.send(m)==kIOReturnSuccess && !m.bluetoothReady && f.bt.pending && f.bt.workerRunning && threadCalls==1,
        "offline follower power-on survives completion and schedules ordinary start after gate release");
     f.bt.worker();
     check(f.transport.status().state==bigsurfbt::State::Online && !f.bt.pending && !f.bt.workerRunning,
           "post-gate worker executes real startTransportBounded and brings Bluetooth Online");}
    {Fixture f;f.admit();f.transport.completeHook=[&]{check(f.bt.requestPower(false)==kIOReturnSuccess,"power-off callback accepted");};
     auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);check(f.send(m)==kIOReturnSuccess && m.bluetoothReady && f.bt.pending && threadCalls==1,
        "power-off during product completion is preserved and no stale restart is required");}
    {Fixture f;f.admit();f.transport.startHook=[&]{check(f.bt.requestPower(false)==kIOReturnSuccess,"power-off during restart accepted");};
     auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);check(f.send(m)==kIOReturnSuccess && m.bluetoothReady && f.bt.pending && threadCalls==1,
        "power-off during Bluetooth restart schedules the final ordinary stop");
     f.bt.worker();
     check(f.transport.status().state==bigsurfbt::State::Suspended,"scheduled power-off worker stops Bluetooth cleanly");}
    {Fixture f;f.admit();f.transport.completeHook=[&]{check(f.bt.setPowerState(0,nullptr)==150000000,"PM-off during completion is asynchronous");};
     auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);check(f.send(m)==kIOReturnSuccess && f.bt.pmAck && !f.bt.acknowledgements && f.bt.pending && threadCalls==1,
        "PM acknowledgement and request remain pending until post-gate worker reaches final state");}
    {Fixture f;f.admit();f.transport.startHook=[&]{check(f.bt.setPowerState(1,nullptr)==150000000,"PM-on epoch during restart is accepted");};
     auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);check(f.send(m)==kIOReturnSuccess && f.bt.pmAck && f.bt.pending && threadCalls==1,
        "PM request during restart is not cleared by completion");}
}

static void peerFailureDoesNotOwnWifi(){
    Fixture f;f.admit();f.transport.startResult=false;auto m=completion();m.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
    check(f.send(m)==kIOReturnSuccess && !m.bluetoothReady && f.bt.fault==kIOReturnIOError &&
          f.bt.startExhausted && f.transport.starts==be201bt::FirmwareStartTries && !f.bt.topResetGate.active(),
          "real startTransportBounded exhausts 2 tries on permanent failure and reports !bluetoothReady");
    auto second=f.prepare();second.generation=8;second.token=10;
    check(f.send(second)==kIOReturnSuccess && !f.bt.topResetGate.restartRequired(),
          "a prior failed Bluetooth restart does not block a later Wi-Fi CNVi reset or bypass startExhausted");
    auto secondDone=completion();secondDone.generation=8;secondDone.token=10;secondDone.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
    check(f.send(secondDone)==kIOReturnSuccess && !secondDone.bluetoothReady && f.bt.strings["TopResetState"]=="completed-stopped",
          "exhausted follower completes stopped without claiming pending power work");
}

// Multi-threaded worker handoff: Prepare interrupts an in-flight 120 s download
// on attempt 2 without exhausting startExhausted, and Complete restarts Bluetooth.
static void midDownloadWorkerPreemptionAndRetryPreservation(){
    Fixture f;
    f.transport.failFirstNStarts=1; // Attempt 1 fails; attempt 2 enters firmware download.
    f.transport.blockInDownload=true;
    check(f.bt.requestPower(true)==kIOReturnSuccess && f.bt.workerRunning,"schedule boot power-on worker");

    std::thread workerThread([&]{f.bt.worker();});
    {
        std::unique_lock<std::mutex> g(f.transport.stateMutex);
        f.transport.downloadCv.wait(g,[&]{return f.transport.inDownload;});
    }
    check(f.transport.starts==2,"worker reached attempt 2 firmware download");

    // Wi-Fi sends Prepare concurrently; abortStartForTopReset wakes the download immediately.
    auto prep=f.prepare();
    check(f.send(prep)==kIOReturnSuccess,"Prepare wakes mid-download worker and acquires shared gate");
    workerThread.join();
    check(!f.bt.workerRunning && !f.bt.startExhausted && f.bt.topResetGate.restartRequired(),
          "pre-empted attempt 2 does not mark startExhausted and records restartAfterReset");

    f.transport.blockInDownload=false;
    auto done=completion();done.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
    check(f.send(done)==kIOReturnSuccess && done.bluetoothReady &&
          f.transport.status().state==bigsurfbt::State::Online && f.bt.desiredOn,
          "Complete restarts the pre-empted Bluetooth controller to Online");
}

// Suspended power-on yield and Recovering retry after Abort.
static void suspendedYieldAndRecoveringRetryPreservePowerOn(){
    // 1. User power-off -> Suspended -> requestPower(true) -> worker consumes pending
    // and yields at startTransportBounded before leaving Suspended -> Prepare + Complete.
    {
        Fixture f;
        f.admit(true);
        auto initDone=completion();initDone.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
        check(f.send(initDone)==kIOReturnSuccess && f.transport.status().state==bigsurfbt::State::Online,"initial Online");
        check(f.bt.requestPower(false)==kIOReturnSuccess,"user power-off");
        f.bt.worker();
        check(f.transport.status().state==bigsurfbt::State::Suspended && !f.bt.desiredOn,"entered Suspended");

        check(f.bt.requestPower(true)==kIOReturnSuccess && f.bt.pending && f.bt.desiredOn,"subsequent user power-on");
        std::mutex syncMutex;std::condition_variable syncCv;bool enteredStart=false;
        f.transport.beforeStartLoopHook=[&]{
            {
                std::lock_guard<std::mutex> g(syncMutex);
                enteredStart=true;
            }
            syncCv.notify_all();
            // Wait until Prepare sets topResetAdmissionPending while state is still Suspended.
            for(;;) {
                IOLockLock(f.bt.workLock);
                const bool pendingAdmission=f.bt.topResetAdmissionPending;
                IOLockUnlock(f.bt.workLock);
                if(pendingAdmission)break;
                std::this_thread::yield();
            }
        };
        std::thread workerThread([&]{f.bt.worker();});
        {
            std::unique_lock<std::mutex> g(syncMutex);
            syncCv.wait(g,[&]{return enteredStart;});
        }
        check(!f.bt.pending && f.transport.status().state==bigsurfbt::State::Suspended,
              "worker consumed pending while transport is still in State::Suspended");

        auto prep=f.prepare();prep.generation=12;prep.token=14;
        check(f.send(prep)==kIOReturnSuccess && f.bt.topResetGate.restartRequired(),
              "Prepare marks Suspended controller with desiredOn=true for post-reset restart");
        workerThread.join();
        f.transport.beforeStartLoopHook={};

        auto done=completion();done.generation=12;done.token=14;done.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
        check(f.send(done)==kIOReturnSuccess && done.bluetoothReady &&
              f.transport.status().state==bigsurfbt::State::Online,
              "Complete brings yielded Suspended power-on controller Online");
    }
    // 2. Pre-kick Wi-Fi failure sends Abort (where restart during Abort is pre-empted
    // leaving Recovering), followed by Wi-Fi retry Prepare -> Complete.
    {
        Fixture f;
        f.admit(true);
        // Simulate retry Prepare arriving while Bluetooth is in State::Recovering with desiredOn=true.
        f.bt.topResetAdmissionPending=true;
        auto abort=completion(bigsurf::cnvi::Operation::Abort);abort.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
        check(f.send(abort)==kIOReturnSuccess && f.transport.status().state==bigsurfbt::State::Recovering &&
              !f.bt.startExhausted && f.bt.desiredOn,
              "Abort whose restart yielded leaves Bluetooth in Recovering with desiredOn preserved");
        f.bt.topResetAdmissionPending=false;

        auto retryPrep=f.prepare();retryPrep.generation=15;retryPrep.token=16;
        check(f.send(retryPrep)==kIOReturnSuccess && f.bt.topResetGate.restartRequired(),
              "retry Prepare marks Recovering controller with desiredOn=true for restart");
        auto retryDone=completion();retryDone.generation=15;retryDone.token=16;retryDone.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
        check(f.send(retryDone)==kIOReturnSuccess && retryDone.bluetoothReady &&
              f.transport.status().state==bigsurfbt::State::Online,
              "retry Complete brings Recovering Bluetooth controller Online");
    }
}

static void simultaneousCnviFaultCoordination(){
    {Fixture f;f.bt.transportFailed(kIOReturnIOError);
     check(f.bt.pending && !f.bt.desiredOn && threadCalls==1,"pre-gate transport fault schedules local fail stop");
     f.bt.worker();
     check(f.transport.status().state==bigsurfbt::State::Failed && !f.bt.pending,"real worker stops faulted transport into Failed");
     threadCalls=0;
     auto prep=f.prepare();check(f.send(prep)==kIOReturnSuccess && f.bt.topResetGate.restartRequired(),
           "simultaneously faulted follower with user/system power on is marked for post-reset restart");
     auto done=completion();done.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
     check(f.send(done)==kIOReturnSuccess && done.bluetoothReady && f.bt.desiredOn && threadCalls==0 &&
           f.transport.status().state==bigsurfbt::State::Online &&
           f.bt.strings["TopResetState"]=="restarted-after-wifi",
           "product completion restarts simultaneously faulted Bluetooth to Online and restores desiredOn");}
    {Fixture f;f.admit(true);threadCalls=0;
     f.bt.transportFailed(kIOReturnIOError);
     check(!f.bt.pending && f.bt.fault==kIOReturnSuccess && f.bt.desiredOn && threadCalls==0,
           "mid-gate pre-reset hardware exception is superseded without poisoning post-Complete worker state");
     auto done=completion();done.wifiPci=reinterpret_cast<uintptr_t>(&f.wifiPci);
     check(f.send(done)==kIOReturnSuccess && done.bluetoothReady &&
           f.transport.status().state==bigsurfbt::State::Online && !f.bt.pending && threadCalls==0,
           "restarted Bluetooth stays Online without scheduling a stale PowerWork::Fail teardown");}
}

int main(){
    submitDuringSharedReset();
    authenticationAndAbortRestoresOnline();
    powerEpochBoundaries();
    peerFailureDoesNotOwnWifi();
    midDownloadWorkerPreemptionAndRetryPreservation();
    simultaneousCnviFaultCoordination();
    suspendedYieldAndRecoveringRetryPreservePowerOn();
    std::printf("PASS BluetoothTopResetProductionTests checks=%u\n",checks);
}
