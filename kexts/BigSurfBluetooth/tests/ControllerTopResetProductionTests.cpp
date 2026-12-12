// SPDX-License-Identifier: GPL-2.0-or-later
// Exact controller stop/prepare/complete/abort bodies run with PCI Command,
// mapping and controller-reset boundaries replaced. The cases cover retained
// ownership, terminal readback failure and the local reset required by abort.
#include "../TopResetSafety.hpp"
#include "../PowerTransition.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
constexpr uint32_t kIOPCIConfigCommand=4;
constexpr uint32_t FHMask=0x2804,HWMask=0x280c;
using IOLock=std::mutex;
static void IOLockLock(IOLock *lock){lock->lock();}
static void IOLockUnlock(IOLock *lock){lock->unlock();}
static void IOLockWakeup(IOLock *,void *,bool){}
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}
using namespace be201bt;
class Owner {
public:
    std::map<std::string,uint64_t> numbers;std::map<std::string,std::string> strings;
    void setProperty(const char *key,bool value){numbers[key]=value;}void setProperty(const char *key,uint32_t value,unsigned){numbers[key]=value;}
    void setProperty(const char *key,uint64_t value,unsigned){numbers[key]=value;}void setProperty(const char *key,const char *value){strings[key]=value;}
    void removeProperty(const char *key){numbers.erase(key);strings.erase(key);}
};
class IOPCIDevice {
public:
    uint16_t command=6,savedCommand=0;bool disableSticks=true,inaccessible=false;
    unsigned disables=0,reads=0,saves=0,restores=0;
    void setBusMasterEnable(bool enabled){if(!enabled){++disables;if(disableSticks)command&=~uint16_t(4);}else command|=4;}
    void setMemoryEnable(bool enabled){if(enabled)command|=2;else command&=~uint16_t(2);}
    void saveDeviceState(uint32_t){++saves;savedCommand=command;}
    void restoreDeviceState(uint32_t){++restores;command=savedCommand;}
    uint16_t configRead16(uint32_t){++reads;return inaccessible?UINT16_MAX:command;}
};
class Timer {public:void cancelTimeout(){}void release(){}};
class Loop {public:void removeEventSource(void *){}void release(){}};
class Interrupt {public:void disable(){}void release(){}};
class Mapping {public:bool cleared=false,released=false;void clearMemoryDescriptor(){cleared=true;}void release(){released=true;}};
class Memory {public:bool released=false;void release(){released=true;}};
struct Ledger {bigsurfbt::Pending slots[be201bt::TxCount];void clear(){}};
struct Commands {void clear(){}};
class BigSurfBTController {
public:
    enum class StopAuthority:uint8_t {Local,ExternalPrepare,ExternalComplete,ExternalFailed};
    Owner *owner=nullptr;IOLock *stateLock=nullptr;IOPCIDevice *pci=nullptr;
    bigsurfbt::State state=bigsurfbt::State::Online;bool nativeBound=true,internalHCIReset=false,powerTransitioning=false,resumeDrain=false;
    bool timerAdded=false,published=true,interruptAdded=false,masterChanged=true,topResetPrepared=false,topResetPrepareFailed=false;
    bool quarantined=false,powerRetained=false,masterWasEnabled=true;uint64_t generation=1;int powerWait=0;IOReturn lastError=0;
    Timer *timer=nullptr;Loop *loop=nullptr;Interrupt *interrupt=nullptr;void *bar=reinterpret_cast<void *>(1);
    Mapping *dma=nullptr;Memory *memory=nullptr;uint8_t *bytes=reinterpret_cast<uint8_t *>(1);
    Ledger ledger;Commands commands;bigsurfbt::Pending resetRequest;unsigned interruptCount=0,txCompletionCount=0,lastTXCompletion=0,rxCompletionCount=0,lastBoot=0;bool failed=false;
    bigsurfbt::BusMasterDisableProof busMasterProof;bool resetResult=true;unsigned resets=0,writes=0,completions=0,statePublishes=0;
    bool reset(){++resets;return resetResult && (pci->command & 2);}void write(uint32_t,uint32_t){++writes;}void publishEvidence(bool){}
    void releaseDebug(bool){}void notifyCompletion(const bigsurfbt::Pending &,IOReturn){++completions;}void publishState(){++statePublishes;}
    void restoreTopResetPciState();
    void stopHardware(bigsurfbt::State,IOReturn,bool,StopAuthority);bool prepareTopReset();bool completeTopReset();bool abortTopReset();
};
#include "ControllerTopResetProduction.inc"

struct Fixture {
    Owner owner;IOLock lock;IOPCIDevice pci;Mapping mapping;Memory memory;BigSurfBTController controller;
    Fixture(){controller.owner=&owner;controller.stateLock=&lock;controller.pci=&pci;controller.dma=&mapping;controller.memory=&memory;}
};
static void prepareAndComplete(){
    Fixture f;
    check(f.controller.prepareTopReset(),"production prepare accepts verified PCI bus-master disable");
    check(f.pci.disables==1 && f.pci.reads==1 && !(f.pci.command&4),"prepare disables PCI mastering and proves Command bit 2 clear");
    check(f.controller.topResetPrepared && f.controller.published && f.controller.dma==&f.mapping && f.controller.memory==&f.memory && f.controller.resets==0 && f.pci.saves==1,
          "external prepare snapshots PCI state and retains firmware-visible mappings without a competing reset");
    // Simulate WRST._RST clearing PCI Command before Complete restores config space.
    f.pci.command=0;
    check(f.controller.completeTopReset(),"external product completion restores PCI state and releases retained controller ownership");
    check(f.pci.restores==1 && (f.pci.command&2)!=0 && !(f.pci.command&4),
          "external completion restores PCI Memory Space while keeping Bus Master disabled");
    check(f.controller.dma==nullptr && f.controller.memory==nullptr && f.mapping.cleared && f.mapping.released && f.memory.released,
          "completion releases mappings only after product reset and a fresh PCI Command proof");
    check(f.pci.reads==2 && f.controller.resets==0,"external completion rechecks PCI mastering without a local reset");
}
static void failedProofIsTerminal(){
    Fixture f;f.pci.disableSticks=false;
    check(!f.controller.prepareTopReset(),"stuck PCI Command bit rejects production prepare");
    check(f.controller.topResetPrepareFailed && f.controller.quarantined && f.controller.dma==&f.mapping && f.controller.memory==&f.memory,
          "failed readback terminally quarantines the retained mappings");
    const unsigned reads=f.pci.reads;
    check(!f.controller.prepareTopReset() && f.pci.reads==reads,"a second production prepare cannot infer safety from masterChanged");
}
static void inaccessibleProofIsTerminal(){
    Fixture f;f.pci.inaccessible=true;
    check(!f.controller.prepareTopReset() && f.controller.topResetPrepareFailed && f.controller.quarantined,
          "all-ones PCI Command readback terminally rejects external prepare");
}
static void abortUsesLocalReset(){
    Fixture f;check(f.controller.prepareTopReset(),"abort case prepares retained ownership");
    f.pci.command=0; // The shared reset can clear Memory Space before AML reports failure.
    check(f.controller.abortTopReset() && f.pci.restores==1 && f.pci.command==2,
          "Abort restores PCI memory decoding with Bus Master off before local reset");
    check(f.controller.resets==1 && f.controller.dma==nullptr && f.controller.memory==nullptr,
          "abort performs the local controller reset before releasing firmware-visible mappings");
}
static void unchangedMasterStillRequiresProof(){
    Fixture f;f.controller.masterChanged=false;f.pci.command=0;
    check(f.controller.prepareTopReset() && f.pci.disables==0 && f.pci.reads==1,
          "prepare verifies accessible Command bit 2 clear even when this instance did not enable mastering");
}
int main(){prepareAndComplete();failedProofIsTerminal();inaccessibleProofIsTerminal();abortUsesLocalReset();unchangedMasterStillRequiresProof();
    std::printf("PASS ControllerTopResetProductionTests checks=%u\n",checks);
}
