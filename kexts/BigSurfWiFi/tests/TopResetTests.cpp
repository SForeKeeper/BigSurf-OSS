// SPDX-License-Identifier: BSD-3-Clause
// Production TOP-fatal qualification, CNVi reset mode selection (BE201 BZ+FM
// product reset vs SC2+ context-v2 TOP reset), ACPI _DSM + _PRR/_RST sequence,
// fresh RESET_DONE / SW_READY / TOP_FOLLOWER handling, and WifiResetTransaction.
#include "../../CNViTopReset.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
using namespace bigsurf::cnvi;
static unsigned checks;
static void check(bool ok,const char *why){++checks;if(!ok){std::fprintf(stderr,"FAIL %s\n",why);std::exit(1);}}

struct ResetIO {
    uint32_t flags=0;
    std::vector<uint32_t> states;
    std::vector<bool> resetDones;
    size_t next=0,doneNext=0;
    bool restart=true,kick=true;
    unsigned reads=0,writes=0,syncs=0,kicks=0,restarts=0;
    uint64_t delayed=0;
    uint32_t controlFlags() const {return flags;}
    void controlFlags(uint32_t value){flags=value;++writes;}
    void synchronizeScratch(){++syncs;}
    uint32_t ipcState(){++reads;if(states.empty())return 0;const size_t index=next<states.size()?next++:states.size()-1;return states[index];}
    bool resetDone(){if(resetDones.empty())return false;const size_t index=doneNext<resetDones.size()?doneNext++:resetDones.size()-1;return resetDones[index];}
    bool kickTopReset(){++kicks;return kick;}
    void delayMicroseconds(unsigned us){delayed+=us;}
    bool restartWifiHardware(){++restarts;return restart;}
};

struct AcpiDouble {
    uint64_t dsmMask=(1ULL<<0)|(1ULL<<ProductResetDsmFunction);
    bool queryOk=true,setOk=true,prrOk=true;
    std::vector<std::vector<uint8_t>> setCalls;
    unsigned prrResets=0;
    bool queryProductResetDsm(uint64_t &mask){mask=dsmMask;return queryOk;}
    bool setProductResetDsm(const uint8_t *payload,size_t len){
        setCalls.emplace_back(payload,payload+len);
        return setOk;
    }
    bool evaluatePrrReset(){if(prrOk)++prrResets;return prrOk;}
};

struct ProductIO {
    AcpiDouble acpi;
    bool iamt=false,busMasterOk=true,present=true,restartOk=true;
    unsigned saves=0,restores=0,restarts=0;
    uint64_t delayed=0;
    std::vector<const char *> order;
    bool iamtPresent(){order.push_back("iamt");return iamt;}
    bool disableBusMaster(){order.push_back("master-off");return busMasterOk;}
    void savePciState(){++saves;order.push_back("pci-save");}
    bool acpiProductReset(){order.push_back("acpi-reset");return evaluateAcpiProductReset(acpi);}
    void restorePciState(){++restores;order.push_back("pci-restore");}
    bool devicePresent(){order.push_back("present");return present;}
    void delayMicroseconds(unsigned us){delayed+=us;order.push_back("settle");}
    bool restartWifiHardware(){++restarts;order.push_back("restart");return restartOk;}
};

static void qualificationAndModeSelection() {
    check(topFatal(0,TopFatalBit|1U<<5|1U<<25),"observed 0x02000028 HW cause qualifies");
    check(topFatal(TopFatalBit,TopFatalBit),"qualification follows the HW cause register");
    check(!topFatal(TopFatalBit,0) && !topFatal(0,(1U<<5)|(1U<<25)) && !topFatal(0,1U<<29),
          "CSR bit 3, SW_ERR_BZ, healthy bit 25 and HW_ERR do not request TOP reset");

    // Lunar Lake BE201 (8086:a840): BZ MAC 0x460 + FM RF 0x112000 -> ProductReset.
    check(!isTopResetSupported(0x460,0x112000) &&
          determineCnviResetMode(0x460,0x112000)==CnviResetMode::ProductReset,
          "BE201 BZ+FM rejects context-v2 TOP reset and selects ACPI product reset");
    // SC1 (0x480) and BZ_W (0x4b0) also select ProductReset; SC2 (0x490) + PE (0x114000) selects TopReset.
    check(!isTopResetSupported(0x480,0x114000) && !isTopResetSupported(0x4b0,0x114000) &&
          !isTopResetSupported(0x490,0x112000) && isTopResetSupported(0x490,0x114000),
          "isTopResetSupported matches Linux iwl_trans_is_top_reset_supported");
    check(determineCnviResetMode(0x490,0x114000,false)==CnviResetMode::TopReset &&
          determineCnviResetMode(0x490,0x114000,true)==CnviResetMode::ProductReset,
          "SC2+PE uses TopReset and escalates to ProductReset after TOP_RESET_FAILED");
}

static void acpiProductResetSequence() {
    ProductIO io;
    check(requestProductReset(io)==HandshakeResult::Complete,"BE201 ACPI product reset succeeds");
    check(io.saves==1 && io.restores==1 && io.acpi.prrResets==1 && io.restarts==1 && io.delayed==TopResetSettleUs,
          "product reset saves PCI state, evaluates _DSM + _PRR->_RST, restores PCI state, settles 10 ms, and restarts Wi-Fi");
    check(io.acpi.setCalls.size()==2 &&
          io.acpi.setCalls[0]==std::vector<uint8_t>({2,0,1,0}) &&
          io.acpi.setCalls[1]==std::vector<uint8_t>({2,0,0,0}),
          "product reset enables DSM PLDR mode ({cmd=2, mode=1}) before _RST and clears it ({cmd=2, mode=0}) afterwards");

    ProductIO iamt;iamt.iamt=true;
    check(requestProductReset(iamt)==HandshakeResult::Unsupported && iamt.saves==0 && iamt.acpi.prrResets==0,
          "IAMT/CSME presence refuses product reset before touching PCI or ACPI");

    ProductIO noAcpi;noAcpi.acpi.dsmMask=1ULL; // bit 2 missing
    check(requestProductReset(noAcpi)==HandshakeResult::AcpiFailed && noAcpi.saves==1 && noAcpi.restores==1 && noAcpi.restarts==0,
          "missing ACPI product-reset DSM function restores PCI state and reports AcpiFailed");

    ProductIO restartFail;restartFail.restartOk=false;
    check(requestProductReset(restartFail)==HandshakeResult::RestartFailed &&
          productResetCompleted(HandshakeResult::RestartFailed),
          "completed _PRR _RST with failed Wi-Fi restart still counts as productResetCompleted so Bluetooth is released");
}

static void successfulHandshakeAndFreshResetDone() {
    ResetIO io;io.states={0,0,2U<<4};
    check(requestTopReset(io)==HandshakeResult::Complete,"TOP_READY completes the requested reset");
    check(io.kicks==1 && io.restarts==1 && io.delayed==11000,"one kick, Linux 10 ms settle and one Wi-Fi hardware restart");
    check(!(io.flags&TopResetScratchBit) && io.syncs==2,"scratch request is visible before kick and cleared after restart");
    check(io.reads==3 && io.reads+io.writes<=5,"completion poll stays within its fixed register-operation budget");

    // Linux iwl_trans_pcie_handle_reset_interrupt (rx.c:1857-1871): a fresh
    // RESET_DONE accepts SW_READY by fallthrough and accepts TOP_READY even if
    // CSR_IPC_STATE already held TOP_READY prior to kick.
    ResetIO swReady;swReady.states={0,1U<<4};swReady.resetDones={true};
    check(requestTopReset(swReady)==HandshakeResult::Complete && swReady.restarts==1,
          "fresh RESET_DONE with SW_READY completes TOP reset by Linux fallthrough");

    ResetIO preReadyWithFreshIrq;preReadyWithFreshIrq.states={2U<<4,2U<<4};preReadyWithFreshIrq.resetDones={true};
    check(requestTopReset(preReadyWithFreshIrq)==HandshakeResult::Complete && preReadyWithFreshIrq.restarts==1,
          "fresh RESET_DONE completes TOP reset without waiting for a sampled !TOP_READY gap");
}

static void staleAndFollowerStates() {
    ResetIO stale;stale.states={2U<<4,2U<<4,0,2U<<4};
    check(requestTopReset(stale)==HandshakeResult::Complete,"without RESET_DONE, stale TOP_READY must leave and re-enter before completion");
    check(stale.reads==4 && stale.restarts==1,"stale completion does not restart Wi-Fi early");

    ResetIO initialFollower;initialFollower.states={3U<<4};
    check(requestTopReset(initialFollower)==HandshakeResult::Follower && initialFollower.kicks==0,
          "initial TOP_FOLLOWER yields before context kick");
    ResetIO laterFollower;laterFollower.states={0,3U<<4};
    check(requestTopReset(laterFollower)==HandshakeResult::Follower && laterFollower.kicks==1 && laterFollower.restarts==0,
          "TOP_FOLLOWER during request yields to Bluetooth-led reset");

    // Follower is non-terminal and schedules the 180 ms follower wait.
    WifiResetTransaction followerTx;
    followerTx.observe(0,TopFatalBit);
    followerTx.markPrepared(true);
    followerTx.record(HandshakeResult::Follower);
    check(followerTx.followerYielded() && followerTx.pendingCompletion() &&
          followerTx.allowsFirmwareRetry() && followerTx.consumeFollowerWait() &&
          !followerTx.consumeFollowerWait(),
          "TOP_FOLLOWER enters non-terminal FollowerYielded and arms one 180 ms follower wait");
}

static void timeoutDeviceLossAndMasterFailure() {
    ResetIO timeout;timeout.states={0};
    check(requestTopReset(timeout)==HandshakeResult::Timeout,"missing TOP_READY times out");
    check(timeout.reads==TopResetTimeoutMs+1 && timeout.kicks==1 && timeout.restarts==0 &&
          timeout.delayed==uint64_t(TopResetTimeoutMs)*1000,"timeout has one kick and exactly the Linux HZ/4 (250 ms) budget");
    check(!(timeout.flags&TopResetScratchBit),"timeout clears the host scratch request");
    ResetIO gone;gone.states={0,UINT32_MAX};
    check(requestTopReset(gone)==HandshakeResult::DeviceGone && gone.restarts==0,"all-ones completion read propagates device loss");
    ResetIO master;master.states={0};master.kick=false;
    check(requestTopReset(master)==HandshakeResult::BusMasterFailed && master.kicks==1 && master.reads==1,
          "failed PCI bus-master proof prevents DMA publication and completion polling");
}

static void restartFailureAndSnapshots() {
    ResetIO io;io.states={0,2U<<4};io.restart=false;
    check(requestTopReset(io)==HandshakeResult::RestartFailed && io.restarts==1,"post-reset Wi-Fi hardware restart failure is explicit");
    check(productResetCompleted(HandshakeResult::RestartFailed) && (io.flags&TopResetScratchBit),
          "TOP_READY is retained as product completion and Linux leaves scratch set when start_hw fails");

    WifiResetTransaction prepared;prepared.observe(0,TopFatalBit);prepared.markPrepared(true);
    check(newFailureSnapshotTopFatal(false,1U<<5,TopFatalBit),"fatal first appearing in snapshot is new");
    prepared.observe(1U<<5,TopFatalBit);
    check(prepared.secondFatal() && !prepared.allowsFirmwareRetry(),"snapshot fatal terminally marks prepared generation");
    check(!newFailureSnapshotTopFatal(true,1U<<5,TopFatalBit),"snapshot does not recount boot-loop fatal");
}

static void transactionLifecycle() {
    WifiResetTransaction second;
    check(second.observe(0,TopFatalBit)==WifiResetTransaction::FatalObservation::Requested,"first fatal starts a generation");
    check(!second.cancelDriverRequest(),"hardware TOP_FATAL_ERR generation cannot be cancelled as voluntary");
    second.markPrepared(true);second.record(HandshakeResult::Complete);
    check(second.observe(0,TopFatalBit)==WifiResetTransaction::FatalObservation::DuringActive && second.secondFatal(),
          "second fatal before joint completion is terminal");
    check(!second.allowsFirmwareRetry() && !second.finish(true),"second fatal cannot become ordinary firmware retry");

    WifiResetTransaction promoted;
    check(promoted.request() && promoted.driverRequested(),"driver request arms generation");
    const uint64_t gen=promoted.generation(),tok=promoted.token();
    check(promoted.observe(0,TopFatalBit)==WifiResetTransaction::FatalObservation::Requested &&
          promoted.generation()==gen && promoted.token()==tok && !promoted.secondFatal() && !promoted.driverRequested(),
          "pre-prepare hardware TOP_FATAL_ERR promotes pending driver request without secondFatal");
    check(!promoted.cancelDriverRequest() && promoted.required(),"hardware-promoted generation cannot be dropped");
}

int main(){
    qualificationAndModeSelection();
    acpiProductResetSequence();
    successfulHandshakeAndFreshResetDone();
    staleAndFollowerStates();
    timeoutDeviceLossAndMasterFailure();
    restartFailureAndSnapshots();
    transactionLifecycle();
    std::printf("PASS TopResetTests checks=%u\n",checks);
}
