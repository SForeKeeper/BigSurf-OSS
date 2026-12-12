// SPDX-License-Identifier: BSD-3-Clause
// Exercises production TopResetSysctlGate, executeItlMldTopReset,
// topResetSysctlWriteErrno and topResetErrorErrno (TopResetControl.hpp) coupled
// with CNViTopReset.hpp (determineCnviResetMode, evaluateAcpiProductReset,
// requestProductReset, requestTopReset, WifiResetTransaction, SharedResetGate),
// BigSurfBluetooth PowerTransition.hpp (sharedResetRestartEligible,
// runBoundedFirmwareStart, runPowerWorker), TopResetSafety.hpp
// (BusMasterDisableProof), MccPolicy.hpp, SupplicantRecovery.hpp and Thermal.hpp.
constexpr unsigned IFF_UP=1,IFF_RUNNING=2;
constexpr int IEEE80211_S_SCAN=1;
#include "../../CNViTopReset.hpp"
#include "../src/SupplicantRadio.hpp"
#include "../src/Thermal.hpp"
#include "../src/TopResetControl.hpp"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../BigSurfBluetooth/PowerTransition.hpp"
#include "../../BigSurfBluetooth/TopResetSafety.hpp"

static unsigned checks;
static void check(bool ok,const char *why) {
    ++checks;
    if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}
}

struct HostMutexLock {
    std::mutex mutex;
    std::condition_variable cv;
};
struct HostLockOps {
    using Lock=HostMutexLock;
    static void lock(Lock *l){l->mutex.lock();}
    static void unlock(Lock *l){l->mutex.unlock();}
    static void sleep(Lock *l,void *){
        std::unique_lock<std::mutex> guard(l->mutex,std::adopt_lock);
        l->cv.wait(guard);
        guard.release();
    }
    static void wakeup(Lock *l,void *){l->cv.notify_all();}
};

struct PropertyStore {
    std::map<std::string,uint64_t> numbers;
    std::map<std::string,std::string> strings;
    void setProperty(const char *k,bool v){numbers[k]=v?1:0;}
    void setProperty(const char *k,uint32_t v,unsigned){numbers[k]=v;}
    void setProperty(const char *k,uint64_t v,unsigned){numbers[k]=v;}
    void setProperty(const char *k,const char *v){strings[k]=v;}
};

struct AcpiPlDrModel {
    uint64_t dsmMask=(1ULL<<0)|(1ULL<<bigsurf::cnvi::ProductResetDsmFunction);
    bool queryOk=true,enableOk=true,prrResetOk=true,disableOk=true;
    unsigned prrResets=0;
    std::vector<uint16_t> modeValues;
    bool queryProductResetDsm(uint64_t &mask) {
        if(!queryOk)return false;
        mask=dsmMask;
        return true;
    }
    bool setProductResetDsm(const uint8_t *bytes,size_t size) {
        check(size==4,"PLDR _DSM mode payload is 4 bytes");
        const uint16_t cmd=uint16_t(bytes[0])|(uint16_t(bytes[1])<<8);
        const uint16_t mode=uint16_t(bytes[2])|(uint16_t(bytes[3])<<8);
        check(cmd==bigsurf::cnvi::PldrCommandSetMode,"PLDR _DSM uses SET_MODE command 2");
        modeValues.push_back(mode);
        return mode?enableOk:disableOk;
    }
    bool evaluatePrrReset() {
        if(!prrResetOk)return false;
        ++prrResets;
        return true;
    }
};

struct BtPciModel {
    uint16_t cmd=0x0006; // Memory + Bus Master
    bool accessible=true;
    unsigned savedPermanent=0,restored=0;
    void disable(){if(accessible)cmd&=uint16_t(~4U);}
    uint16_t command() const{return accessible?cmd:UINT16_MAX;}
    void saveDeviceState(uint32_t opts){if(opts==0x80000000U)++savedPermanent;}
    void restoreDeviceState(uint32_t){++restored;cmd=0x0002;}
};

struct BluetoothPeer : PropertyStore {
    HostMutexLock lockStorage;
    HostMutexLock *workLock=&lockStorage;
    bigsurf::cnvi::SharedResetGate topResetGate;
    BtPciModel pci;
    bigsurfbt::BusMasterDisableProof bmProof;
    bigsurfbt::Status currentStatus={bigsurfbt::ABIVersion,bigsurfbt::State::Online,1,0,0,0,0};
    bool stopping=false,topResetAdmissionPending=false,workerRunning=false;
    bool pending=false,desiredOn=true,systemOn=true,userOn=true,pmAck=false,resetPending=false;
    bool startExhausted=false,retainedPower=false,startAbortedForTopReset=false;
    bool startSucceeds=true,failFirstTryForTopReset=false;
    unsigned startRearms=0,registerCalls=0,abortStartCalls=0;
    be201bt::DxState suspendTarget=be201bt::DxState::D3Hot;
    IOReturn fault=kIOReturnSuccess;
    BluetoothPeer *transport=this;

    bigsurfbt::Status status() const {return currentStatus;}
    bool hasRetainedPower() const {return retainedPower;}
    void abortStartForTopReset() {++abortStartCalls;startAbortedForTopReset=true;}
    bool wasStartAbortedForTopReset() const {return startAbortedForTopReset;}
    void stopHardware(bigsurfbt::State next,IOReturn err) {
        if(!bmProof.verify(pci,true,pci.accessible)) {
            currentStatus={bigsurfbt::ABIVersion,bigsurfbt::State::Failed,currentStatus.generation+1,0,0,0,static_cast<uint32_t>(err)};
            return;
        }
        const uint32_t lastErr=err==kIOReturnAborted?0U:static_cast<uint32_t>(err);
        currentStatus={bigsurfbt::ABIVersion,next,currentStatus.generation+1,0,0,0,lastErr};
    }
    bool startHardware() {
        startAbortedForTopReset=false;
        if(!pci.accessible || bmProof.terminal())return false;
        if(failFirstTryForTopReset) {
            failFirstTryForTopReset=false;
            topResetAdmissionPending=true;
            startAbortedForTopReset=true;
            return false;
        }
        if(!startSucceeds)return false;
        pci.cmd=0x0006;
        currentStatus={bigsurfbt::ABIVersion,bigsurfbt::State::Online,currentStatus.generation+1,0,0,0,0};
        return true;
    }
    be201bt::ResumeResult resumeHardware(bool){return be201bt::ResumeResult::Resumed;}
    bool suspendHardware(be201bt::DxState){currentStatus.state=bigsurfbt::State::Suspended;return true;}
    bool performHCIReset(){return true;}
    void registerService(){++registerCalls;}
    void acknowledgeSetPowerState(){}
    bool startTransportBounded(){return be201bt::runBoundedFirmwareStart<BluetoothPeer,HostLockOps>(*this);}

    bool prepareFromWifi(const bigsurf::cnvi::Message &msg) {
        HostLockOps::lock(workLock);
        if(stopping || topResetGate.active()) {
            HostLockOps::unlock(workLock);
            return false;
        }
        topResetAdmissionPending=true;
        abortStartForTopReset();
        const auto snap=status();
        const bool restart=be201bt::sharedResetRestartEligible(
            startExhausted,desiredOn,systemOn,userOn,snap.state);
        HostLockOps::unlock(workLock);

        stopHardware(bigsurfbt::State::Stopped,kIOReturnAborted);
        if(bmProof.terminal()) {
            HostLockOps::lock(workLock);
            topResetAdmissionPending=false;
            HostLockOps::unlock(workLock);
            return false;
        }
        pci.saveDeviceState(0x80000000U);

        HostLockOps::lock(workLock);
        const bool ok=!stopping && topResetGate.begin(msg.generation,msg.token,restart,msg.wifiPci);
        topResetAdmissionPending=false;
        HostLockOps::unlock(workLock);
        return ok;
    }

    bool completeFromWifi(bigsurf::cnvi::Message &msg) {
        HostLockOps::lock(workLock);
        const bool wasRestart=topResetGate.restartRequired();
        const bool released=topResetGate.finish(msg.generation,msg.token,msg.wifiPci);
        const bool restart=bigsurf::cnvi::bluetoothRestartRequired(
            released,msg.productResetComplete,wasRestart,systemOn,userOn);
        if(restart){startExhausted=false;++startRearms;}
        HostLockOps::unlock(workLock);
        if(!released)return false;
        if(msg.productResetComplete)pci.restoreDeviceState(0);
        if(restart) {
            msg.bluetoothReady=startTransportBounded();
        } else {
            msg.bluetoothReady=status().state==bigsurfbt::State::Online || (!desiredOn && !bmProof.terminal());
        }
        return true;
    }

    bool abortFromWifi(const bigsurf::cnvi::Message &msg) {
        HostLockOps::lock(workLock);
        const bool wasRestart=topResetGate.restartRequired();
        const bool released=topResetGate.finish(msg.generation,msg.token,msg.wifiPci);
        const bool restart=released && wasRestart && !stopping && systemOn && userOn;
        if(restart){startExhausted=false;++startRearms;}
        HostLockOps::unlock(workLock);
        if(!released)return false;
        if(restart)(void)startTransportBounded();
        return true;
    }
};

struct TransportDouble {
    static constexpr uintptr_t kWifiPci=0xbeef1403ULL;
    // Default hardware identity: Lunar Lake BE201 (BZ MAC 0x460 + FM RF 0x112000).
    uint32_t hwRev=0x460U,hwRfId=0x112000U;
    uint32_t scratchFlags=0;
    std::vector<uint32_t> ipcReads={1U<<4,2U<<4};
    size_t ipcCursor=0;
    bool resetDoneFlag=true,iamtUp=false,busMasterStopOk=true,devicePresentOk=true;
    bool wifiRestartOk=true,timeoutTopReset=false,dmaQuarantine=false,topTerminal=false;
    bool thermalLatch=false,uniquePeer=true;
    uint64_t epoch=1;
    unsigned pciSaves=0,pciRestores=0,topKicks=0,productRuns=0,wifiRestarts=0;
    bigsurf::Error lastStartError=bigsurf::Error::Firmware;
    AcpiPlDrModel acpi;
    bigsurf::cnvi::WifiResetTransaction topReset;
    BluetoothPeer *bt=nullptr;

    uint64_t generation() const {return epoch;}
    bool topResetFailed() const {return topTerminal || !topReset.allowsFirmwareRetry();}
    bool dmaQuarantined() const {return dmaQuarantine;}
    bool consumeThermalFault() {const bool v=thermalLatch;thermalLatch=false;return v;}
    bool lastTopResetJointSucceeded() const {return topReset.lastJointResult();}
    bigsurf::Error firmwareStartError() const {return lastStartError;}

    bigsurf::Error requestTopReset() {
        if(topResetFailed() || dmaQuarantine)return bigsurf::Error::NotReady;
        if(topReset.state()!=bigsurf::cnvi::WifiResetTransaction::State::Idle)return bigsurf::Error::Busy;
        if(!uniquePeer || !bt)return bigsurf::Error::NotReady;
        return topReset.request()?bigsurf::Error::None:bigsurf::Error::Busy;
    }

    void cancelDriverTopReset() {
        if(topReset.prepared() && bt) {
            bigsurf::cnvi::Message msg{};
            msg.operation=bigsurf::cnvi::Operation::Abort;
            msg.generation=topReset.generation();
            msg.token=topReset.token();
            msg.wifiPci=kWifiPci;
            bt->abortFromWifi(msg);
            topReset.markPrepareFailed();
        }
        if(!topTerminal)topReset.cancelDriverRequest();
    }

    void abandonTopResetAttempt() {
        cancelDriverTopReset();
    }

    bool startFirmware() {
        if(topResetFailed() || dmaQuarantine) {
            lastStartError=bigsurf::Error::NotReady;
            return false;
        }
        if(topReset.required()) {
            if(!uniquePeer || !bt) {
                lastStartError=bigsurf::Error::NotReady;
                return false;
            }
            bigsurf::cnvi::Message prep{};
            prep.operation=bigsurf::cnvi::Operation::Prepare;
            prep.generation=topReset.generation();
            prep.token=topReset.token();
            prep.wifiPci=kWifiPci;
            if(!bt->prepareFromWifi(prep)) {
                lastStartError=bigsurf::Error::Busy;
                return false;
            }
            topReset.markPrepared(true);
        }

        if(topReset.prepared()) {
            struct ProductIo {
                TransportDouble *t;
                bool iamtPresent() const {return t->iamtUp;}
                bool disableBusMaster() {
                    if(!t->busMasterStopOk){t->dmaQuarantine=true;return false;}
                    return true;
                }
                void savePciState() {++t->pciSaves;}
                bool acpiProductReset() {return bigsurf::cnvi::evaluateAcpiProductReset(t->acpi);}
                void restorePciState() {++t->pciRestores;}
                bool devicePresent() const {return t->devicePresentOk;}
                void delayMicroseconds(unsigned) {}
                bool restartWifiHardware() {++t->wifiRestarts;return t->wifiRestartOk;}
            } productIo{this};

            const auto mode=bigsurf::cnvi::determineCnviResetMode(
                hwRev,hwRfId,topReset.topAttemptFailed());
            bigsurf::cnvi::HandshakeResult hs=bigsurf::cnvi::HandshakeResult::NotRequested;
            if(mode==bigsurf::cnvi::CnviResetMode::ProductReset) {
                ++productRuns;
                hs=bigsurf::cnvi::requestProductReset(productIo);
            } else {
                struct TopIo {
                    TransportDouble *t;
                    uint32_t controlFlags() const {return t->scratchFlags;}
                    void controlFlags(uint32_t v) {t->scratchFlags=v;}
                    void synchronizeScratch() {}
                    uint32_t ipcState() {
                        return t->ipcCursor<t->ipcReads.size()?t->ipcReads[t->ipcCursor++]:t->ipcReads.back();
                    }
                    bool resetDone() const {return t->resetDoneFlag;}
                    bool kickTopReset() {
                        ++t->topKicks;
                        if(!t->busMasterStopOk){t->dmaQuarantine=true;return false;}
                        t->ipcCursor=0;
                        if(t->timeoutTopReset) {
                            t->resetDoneFlag=false;
                            t->ipcReads={1U<<4};
                        } else {
                            t->resetDoneFlag=true;
                            t->ipcReads={1U<<4};
                        }
                        return true;
                    }
                    void delayMicroseconds(unsigned) {}
                    bool restartWifiHardware() {++t->wifiRestarts;return t->wifiRestartOk;}
                } topIo{this};
                hs=bigsurf::cnvi::requestTopReset(topIo);
                if(!bigsurf::cnvi::productResetCompleted(hs) &&
                   hs!=bigsurf::cnvi::HandshakeResult::Follower &&
                   hs!=bigsurf::cnvi::HandshakeResult::DeviceGone) {
                    topReset.noteTopAttemptFailed(true);
                    ++productRuns;
                    hs=bigsurf::cnvi::requestProductReset(productIo);
                }
            }
            topReset.record(hs);
            if(hs!=bigsurf::cnvi::HandshakeResult::Complete) {
                lastStartError=hs==bigsurf::cnvi::HandshakeResult::DeviceGone?
                    bigsurf::Error::DeviceGone:bigsurf::Error::Firmware;
                return false;
            }
        }
        ++epoch;
        return true;
    }

    bool finishTopReset(bool wifiReady) {
        if(!topReset.pendingCompletion())return wifiReady;
        const bool productOk=topReset.productComplete();
        const bool follower=topReset.followerYielded();
        const bool second=topReset.secondFatal();
        const bool attemptTop=
            bigsurf::cnvi::determineCnviResetMode(hwRev,hwRfId,false)==bigsurf::cnvi::CnviResetMode::TopReset &&
            topReset.topAttemptFailed() && !productOk;
        bool btReady=!topReset.peerPrepared();
        if(topReset.peerPrepared() && bt) {
            bigsurf::cnvi::Message comp{};
            comp.operation=bigsurf::cnvi::Operation::Complete;
            comp.generation=topReset.generation();
            comp.token=topReset.token();
            comp.wifiPci=kWifiPci;
            comp.productResetComplete=productOk;
            comp.wifiReady=wifiReady;
            const bool matched=bt->completeFromWifi(comp);
            check(matched,"Bluetooth Complete matches exact generation, token and Wi-Fi PCI pointer");
            btReady=comp.bluetoothReady;
        }
        if((!productOk && !follower && !attemptTop) || second)
            topTerminal=true;
        const bool usable=topReset.finish(wifiReady) && !topTerminal;
        const bool jointOk=usable && productOk && wifiReady && btReady && !second;
        topReset.setLastJointResult(jointOk);
        return usable;
    }
};

struct MldDouble {
    struct RadioIf {unsigned if_flags=0;};
    struct Radio {RadioIf ic_if;};
    bool attached=true,sleeping=false,enabled=true,lossPending=false,restartAfterFault=false;
    bool stopOk=true,thermalDuringStop=false,thermalDuringInit=false,legacyScanOk=true;
    unsigned supplicantOperations=0,watchdogTicks=7,legacyScans=0,replayedMccCount=0;
    bool watchdogIdleCadence=true;
    uint16_t replayedMcc=0;
    uint8_t replayedSource=0;
    uint64_t recoveryRequests=0;
    bigsurf::Error initError=bigsurf::Error::None,lastFailError=bigsurf::Error::None;
    Radio radio={};
    PropertyStore controllerStore;
    PropertyStore *controller=&controllerStore;
    TransportDouble *transport=nullptr;
    bigsurf::RadioPower radioPower;
    bigsurf::SupplicantChannel supplicantChannel;
    bigsurf::RecoveryBudget recoveryBudget;
    bigsurf::ThermalHoldoff thermalHoldoff;
    bigsurf::MccDeferred mccWork;
    bigsurf::MccRestartIntent mccRestart;

    void seedActiveMcc(uint16_t mcc,bigsurf::MccSource src) {
        mccWork.reset(true);
        mccWork.bind(transport->generation());
        mccWork.starting=false;
        mccWork.valid=true;
        mccWork.applied={mcc,static_cast<uint8_t>(src),bigsurf::ChubAction::RequestUpdate};
    }

    bool disable(bool) {
        enabled=false;
        radio.ic_if.if_flags&=~(IFF_UP|IFF_RUNNING);
        mccWork.reset(false);
        if(thermalDuringStop) {
            thermalDuringStop=false;
            transport->thermalLatch=true;
        }
        if(!stopOk) {
            transport->dmaQuarantine=true;
            return false;
        }
        return true;
    }

    void fail(bigsurf::Error err) {
        lastFailError=err;
        (void)disable(false);
        if(err==bigsurf::Error::Thermal) {
            thermalHoldoff.enter(10000);
            controller->setProperty("ThermalHoldoff",true);
        }
    }

    bigsurf::Error initializePhy() {return bigsurf::Error::None;}
    bigsurf::Error loadNvm() {return bigsurf::Error::None;}
    bigsurf::Error configureRuntime() {
        if(thermalDuringInit) {
            thermalDuringInit=false;
            transport->thermalLatch=true;
        }
        if(initError!=bigsurf::Error::None)return initError;
        mccWork.bind(transport->generation());
        mccWork.starting=false;
        mccWork.valid=true;
        mccWork.applied={uint16_t(('0'<<8)|'0'),static_cast<uint8_t>(bigsurf::MccSource::GetCurrent),
                         bigsurf::ChubAction::RequestUpdate};
        const uint64_t expectedGen=supplicantChannel.bound()?supplicantChannel.generation():0ULL;
        if(mccRestart.valid && mccRestart.generation==expectedGen) {
            const auto replay=mccRestart.target;
            mccRestart.reset();
            mccWork.applied=replay;
            replayedMcc=replay.mcc;
            replayedSource=replay.source;
            ++replayedMccCount;
        }
        return bigsurf::Error::None;
    }

    void armWatchdog() {}
    static int newState(Radio *r,int state,int) {
        if(state!=IEEE80211_S_SCAN)return -1;
        auto *self=reinterpret_cast<MldDouble *>(
            reinterpret_cast<char *>(r)-offsetof(MldDouble,radio));
        if(!self->legacyScanOk)return -1;
        ++self->legacyScans;
        return 0;
    }
};

struct Harness {
    BluetoothPeer bt;
    TransportDouble trans;
    MldDouble mld;
    uint64_t nowMs=10000;
    int ownerTag=1;
    Harness() {
        trans.bt=&bt;
        mld.transport=&trans;
        mld.radio.ic_if.if_flags=IFF_UP|IFF_RUNNING;
        mld.seedActiveMcc(uint16_t(('U'<<8)|'S'),bigsurf::MccSource::Wifi);
    }
    bigsurf::Error runDriverReset() {
        return bigsurf::executeItlMldTopReset(mld,[this]{return nowMs;});
    }
};

// Mirrors userspace/wpa_supplicant/src/drivers/driver_bigsurf.c:457-480:
// drains queued STATE and RECOVERY events and verifies that RECOVERY carries
// previousGeneration == trackedGeneration and generation == trackedGeneration + 1.
static bool consumeSupplicantRecoveryEpoch(MldDouble &mld,uint64_t &trackedGen,
                                           uint32_t *outReason=nullptr) {
    bool sawRecovery=false;
    while(const auto *ev=mld.supplicantChannel.front()) {
        if(ev->kind==BS_SUPPLICANT_EVENT_STATE) {
            mld.supplicantChannel.pop();
            continue;
        }
        if(ev->kind==BS_SUPPLICANT_EVENT_RECOVERY) {
            if(ev->length!=sizeof(BSSupplicantRecovery))return false;
            BSSupplicantRecovery rec={};
            std::memcpy(&rec,ev->data,sizeof(rec));
            if(rec.previousGeneration!=trackedGen || ev->generation!=trackedGen+1)
                return false;
            trackedGen=ev->generation;
            if(outReason)*outReason=rec.reason;
            mld.supplicantChannel.pop();
            mld.restartAfterFault=false;
            sawRecovery=true;
            continue;
        }
        break;
    }
    return sawRecovery;
}

static void sysctlGateSynchronizesConcurrentWritesAndStop() {
    check(bigsurf::topResetSysctlWriteErrno(1)==0 && bigsurf::topResetSysctlWriteErrno(0)==EINVAL &&
          bigsurf::topResetSysctlWriteErrno(2)==EINVAL && bigsurf::topResetSysctlWriteErrno(-1)==EINVAL,
          "sysctl write accepts only 1 and rejects other integers with EINVAL");
    check(bigsurf::topResetErrorErrno(bigsurf::Error::None)==0 &&
          bigsurf::topResetErrorErrno(bigsurf::Error::Busy)==EBUSY &&
          bigsurf::topResetErrorErrno(bigsurf::Error::NotReady)==EINVAL &&
          bigsurf::topResetErrorErrno(bigsurf::Error::DeviceGone)==ENXIO &&
          bigsurf::topResetErrorErrno(bigsurf::Error::Firmware)==EIO,
          "driver errors map to BSD sysctl errnos matching Linux iwl_dbgfs_reset_write");

    struct GateController {
        std::atomic<bool> isStopping{false};
        std::atomic<bool> freedAfterStop{false};
        std::atomic<unsigned> postStopCalls{0};
        bool stopping() const {return isStopping.load(std::memory_order_acquire);}
        void markStopping() {isStopping.store(true,std::memory_order_release);}
    };

    for(unsigned round=0;round<24;++round) {
        HostMutexLock lockStorage;
        bigsurf::TopResetSysctlGate<GateController,HostLockOps> gate;
        GateController ctrl;
        check(gate.init(&lockStorage),"initialize sysctl gate lock");
        check(gate.registerController(&ctrl),"first controller registers sysctl");

        std::atomic<bool> go{false};
        std::atomic<int> succeededWrites{0};
        std::vector<std::thread> writers;
        for(unsigned w=0;w<4;++w) {
            writers.emplace_back([&,w]{
                while(!go.load(std::memory_order_acquire))std::this_thread::yield();
                for(unsigned iter=0;iter<25;++iter) {
                    GateController *target=nullptr;
                    if(!gate.beginWrite(target))continue;
                    if(target->freedAfterStop.load(std::memory_order_acquire))
                        target->postStopCalls.fetch_add(1,std::memory_order_relaxed);
                    std::this_thread::yield();
                    const auto err=(iter+w)%2==0?bigsurf::Error::None:bigsurf::Error::Firmware;
                    if(err==bigsurf::Error::None)
                        succeededWrites.fetch_add(1,std::memory_order_relaxed);
                    gate.endWrite(err);
                }
            });
        }
        std::thread stopper([&]{
            while(!go.load(std::memory_order_acquire))std::this_thread::yield();
            for(unsigned spin=0;spin<8;++spin)std::this_thread::yield();
            const bool unregister=gate.stopController(&ctrl);
            check(unregister,"stopController drains in-flight writes and unregisters once");
            ctrl.freedAfterStop.store(true,std::memory_order_release);
        });
        go.store(true,std::memory_order_release);
        for(auto &t:writers)t.join();
        stopper.join();
        check(ctrl.postStopCalls.load()==0,
              "no writer touches controller after stopController returns");
        check(gate.readCompleted()==succeededWrites.load(),
              "completed count increments only for Error::None writes");
        GateController *after=nullptr;
        check(!gate.beginWrite(after) && after==nullptr,
              "post-stop beginWrite rejects with ENXIO path");
    }
}

static void jointBe201ProductResetAndMccReplay() {
    Harness h;
    check(h.mld.supplicantChannel.bind(&h.ownerTag),"bind supplicant");
    uint64_t trackedGen=h.mld.supplicantChannel.generation();
    check(h.runDriverReset()==bigsurf::Error::None,
          "BE201 joint Wi-Fi + Bluetooth ACPI product reset succeeds");
    check(h.trans.productRuns==1 && h.trans.topKicks==0 && h.trans.acpi.prrResets==1 &&
          h.trans.acpi.modeValues==std::vector<uint16_t>{1,0} &&
          h.trans.pciSaves==1 && h.trans.pciRestores==1,
          "BE201 uses CNVW._DSM(EN_PROD_RESET=1) + _PRR->_RST + _DSM(0) with PCI state save/restore");
    check(h.bt.pci.savedPermanent==1 && h.bt.pci.restored==1 &&
          h.bt.status().state==bigsurfbt::State::Online && !h.bt.topResetGate.active(),
          "Bluetooth saves kIOPCIConfigShadowPermanent in Prepare, restores PCI state in Complete, and returns Online");
    check(h.mld.enabled && h.mld.replayedMccCount==1 &&
          h.mld.replayedMcc==uint16_t(('U'<<8)|'S') &&
          h.mld.replayedSource==static_cast<uint8_t>(bigsurf::MccSource::Wifi),
          "Wi-Fi replays prior country MCC after GetCurrent during configureRuntime");
    uint32_t reason=0;
    check(consumeSupplicantRecoveryEpoch(h.mld,trackedGen,&reason) &&
          reason==BS_SUPPLICANT_RECOVERY_FIRMWARE,
          "wpa_supplicant consumes exact previousGeneration -> previousGeneration + 1 epoch");

    // Legacy unbound interface also replays MCC and resumes IEEE80211_S_SCAN.
    Harness legacy;
    check(legacy.runDriverReset()==bigsurf::Error::None &&
          legacy.mld.enabled && legacy.mld.legacyScans==1 &&
          legacy.mld.replayedMccCount==1 &&
          legacy.mld.replayedMcc==uint16_t(('U'<<8)|'S'),
          "unbound enabled interface replays MCC and restarts legacy scanning");
}

static void bluetoothReloadFailureReportsEioWhileKeepingWifiUp() {
    Harness h;
    check(h.mld.supplicantChannel.bind(&h.ownerTag),"bind supplicant");
    uint64_t trackedGen=h.mld.supplicantChannel.generation();
    h.bt.startSucceeds=false;

    HostMutexLock lockStorage;
    struct DummyCtrl {
        bool stopping() const{return false;}
        void markStopping(){}
    } dummy;
    bigsurf::TopResetSysctlGate<DummyCtrl,HostLockOps> countGate;
    countGate.init(&lockStorage);
    countGate.registerController(&dummy);
    DummyCtrl *out=nullptr;
    check(countGate.beginWrite(out),"begin sysctl write");
    const auto err=h.runDriverReset();
    countGate.endWrite(err);

    check(err==bigsurf::Error::Firmware && bigsurf::topResetErrorErrno(err)==EIO &&
          countGate.readCompleted()==0,
          "Bluetooth reload failure returns EIO and never increments completed reset counter");
    check(h.mld.enabled && (h.mld.radio.ic_if.if_flags&(IFF_UP|IFF_RUNNING))==(IFF_UP|IFF_RUNNING) &&
          h.mld.controllerStore.strings["RecoveryState"]=="runtime-restarted-port-closed" &&
          consumeSupplicantRecoveryEpoch(h.mld,trackedGen),
          "healthy Wi-Fi stays enabled and delivers RECOVERY even when Bluetooth reload fails");
}

static void backToBackWritesPreserveSingleStepSupplicantGeneration() {
    Harness h;
    check(h.mld.supplicantChannel.bind(&h.ownerTag),"bind supplicant");
    uint64_t trackedGen=h.mld.supplicantChannel.generation();

    check(h.runDriverReset()==bigsurf::Error::None,"first sysctl reset succeeds");
    const uint64_t genAfterFirst=h.mld.supplicantChannel.generation();
    check(genAfterFirst==trackedGen+1,"first reset advances supplicant generation by 1");

    // Second write arrives before wpa_supplicant drains event 1.
    const unsigned resetsBefore=h.trans.productRuns;
    check(h.runDriverReset()==bigsurf::Error::Busy &&
          h.trans.productRuns==resetsBefore &&
          h.mld.supplicantChannel.generation()==genAfterFirst &&
          h.mld.enabled,
          "second sysctl write returns EBUSY without advancing generation or tearing down Wi-Fi");

    check(consumeSupplicantRecoveryEpoch(h.mld,trackedGen) && trackedGen==genAfterFirst,
          "wpa_supplicant observes unbroken previous + 1 transition");

    check(h.runDriverReset()==bigsurf::Error::None &&
          consumeSupplicantRecoveryEpoch(h.mld,trackedGen) &&
          trackedGen==genAfterFirst+1,
          "subsequent sysctl write succeeds cleanly once wpa_supplicant drains prior epoch");
}

static void admissionBudgetAndThermalHoldoff() {
    // Bound-but-disabled and unbound-disabled both return NotReady (EINVAL).
    {
        Harness stoppedBound;
        check(stoppedBound.mld.supplicantChannel.bind(&stoppedBound.ownerTag),"bind");
        stoppedBound.mld.enabled=false;
        check(stoppedBound.runDriverReset()==bigsurf::Error::NotReady &&
              stoppedBound.trans.productRuns==0 && !stoppedBound.mld.enabled,
              "bound-but-disabled interface refuses TOP reset with EINVAL (STATUS_DEVICE_ENABLED)");
    }
    {
        Harness stoppedUnbound;
        stoppedUnbound.mld.enabled=false;
        check(stoppedUnbound.runDriverReset()==bigsurf::Error::NotReady &&
              stoppedUnbound.trans.productRuns==0,
              "unbound disabled interface refuses TOP reset with EINVAL");
    }

    // 3 voluntary resets in 60s succeed; 4th returns Busy without latching exhausted_;
    // after 60s window expires, voluntary reset succeeds again.
    {
        Harness window;
        check(window.mld.supplicantChannel.bind(&window.ownerTag),"bind");
        uint64_t tracked=window.mld.supplicantChannel.generation();
        for(unsigned i=0;i<3;++i) {
            window.nowMs+=1000;
            check(window.runDriverReset()==bigsurf::Error::None,"reset within 3/60s budget");
            check(consumeSupplicantRecoveryEpoch(window.mld,tracked),"drain recovery event");
        }
        window.nowMs+=1000;
        const unsigned runsBefore=window.trans.productRuns;
        check(window.runDriverReset()==bigsurf::Error::Busy &&
              window.trans.productRuns==runsBefore &&
              !window.mld.recoveryBudget.exhausted() &&
              window.mld.enabled,
              "4th voluntary reset within 60s returns EBUSY without latching permanent exhaustion");
        window.nowMs+=60001;
        check(window.runDriverReset()==bigsurf::Error::None &&
              consumeSupplicantRecoveryEpoch(window.mld,tracked),
              "voluntary reset succeeds once the 60s sliding window expires");
    }

    // CT-kill during runtime initialization enters ThermalHoldoff and publishes THERMAL reason.
    {
        Harness ct;
        check(ct.mld.supplicantChannel.bind(&ct.ownerTag),"bind");
        uint64_t tracked=ct.mld.supplicantChannel.generation();
        ct.mld.thermalDuringInit=true;
        check(ct.runDriverReset()==bigsurf::Error::Thermal &&
              !ct.mld.enabled && ct.mld.thermalHoldoff.blocked(ct.nowMs) &&
              ct.mld.controllerStore.numbers["ThermalHoldoff"]==1,
              "CT-kill during reinit stops Wi-Fi and enters 5s thermal holdoff");
        uint32_t reason=0;
        check(consumeSupplicantRecoveryEpoch(ct.mld,tracked,&reason) &&
              reason==BS_SUPPLICANT_RECOVERY_THERMAL,
              "CT-kill publishes BS_SUPPLICANT_RECOVERY_THERMAL to wpa_supplicant");
    }
}

static void bluetoothMidStartPreemptionAndSuspendedRestart() {
    // Bluetooth mid-download start pre-empted by Prepare never sets startExhausted,
    // and Complete brings Bluetooth Online.
    {
        Harness h;
        h.bt.currentStatus={bigsurfbt::ABIVersion,bigsurfbt::State::Stopped,1,0,0,0,0};
        h.bt.failFirstTryForTopReset=true;
        check(!h.bt.startTransportBounded() && !h.bt.startExhausted &&
              h.bt.status().state==bigsurfbt::State::Recovering,
              "pre-empted Bluetooth start yields in Recovering without setting startExhausted");
        h.bt.topResetAdmissionPending=false;
        check(h.runDriverReset()==bigsurf::Error::None &&
              h.bt.status().state==bigsurfbt::State::Online,
              "Complete restarts Recovering Bluetooth to Online after pre-empted download");
    }

    // Suspended Bluetooth with desiredOn==true (power-off -> power-on race) is
    // restarted both on Abort (cancelled reset) and on Complete.
    {
        Harness h;
        h.bt.currentStatus={bigsurfbt::ABIVersion,bigsurfbt::State::Suspended,2,0,0,0,0};
        h.bt.desiredOn=true;
        h.bt.systemOn=true;
        h.bt.userOn=true;
        bigsurf::cnvi::Message prep{};
        prep.operation=bigsurf::cnvi::Operation::Prepare;
        prep.generation=9;
        prep.token=9;
        prep.wifiPci=TransportDouble::kWifiPci;
        check(h.bt.prepareFromWifi(prep) && h.bt.topResetGate.restartRequired(),
              "Prepare preserves restart obligation when desiredOn is true in Suspended");
        bigsurf::cnvi::Message ab{};
        ab.operation=bigsurf::cnvi::Operation::Abort;
        ab.generation=9;
        ab.token=9;
        ab.wifiPci=TransportDouble::kWifiPci;
        check(h.bt.abortFromWifi(ab) && h.bt.status().state==bigsurfbt::State::Online,
              "Abort restarts stopped peer when Prepare interrupted a desired-on transition");
    }
}

static void sc2TopResetEscalatesToProductResetAndBusMasterQuarantine() {
    Harness sc2;
    sc2.trans.hwRev=0x490U; // SC2 MAC
    sc2.trans.hwRfId=0x114000U; // PE RF
    sc2.trans.timeoutTopReset=true;
    check(sc2.mld.supplicantChannel.bind(&sc2.ownerTag),"bind");
    uint64_t tracked=sc2.mld.supplicantChannel.generation();

    check(sc2.runDriverReset()==bigsurf::Error::None &&
          sc2.trans.topKicks==1 && sc2.trans.productRuns==1 &&
          sc2.bt.status().state==bigsurfbt::State::Online &&
          consumeSupplicantRecoveryEpoch(sc2.mld,tracked),
          "SC2+ context-v2 TOP-reset timeout escalates to ACPI ProductReset and recovers both peers");

    // Unacknowledged bus-master disable quarantines DMA terminally.
    Harness bmFail;
    check(bmFail.mld.supplicantChannel.bind(&bmFail.ownerTag),"bind");
    bmFail.mld.stopOk=false;
    check(bmFail.runDriverReset()==bigsurf::Error::Timeout &&
          bmFail.trans.dmaQuarantined() &&
          bmFail.mld.controllerStore.strings["RecoveryState"]=="failed-dma-quarantined",
          "failed bus-master disable quarantines DMA terminally");
}

int main() {
    sysctlGateSynchronizesConcurrentWritesAndStop();
    jointBe201ProductResetAndMccReplay();
    bluetoothReloadFailureReportsEioWhileKeepingWifiUp();
    backToBackWritesPreserveSingleStepSupplicantGeneration();
    admissionBudgetAndThermalHoldoff();
    bluetoothMidStartPreemptionAndSuspendedRestart();
    sc2TopResetEscalatesToProductResetAndBusMasterQuarantine();
    std::printf("PASS DriverTopResetProductionTests checks=%u\n",checks);
    return 0;
}
