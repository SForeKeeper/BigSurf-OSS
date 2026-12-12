// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stddef.h>
#include <stdint.h>

// Shared CNVi product/TOP reset coordination between the Wi-Fi function
// (MldTransport) and the Bluetooth function (BigSurfBluetooth).
// Entry points: topFatal, sameCnviPackage, isTopResetSupported,
// determineCnviResetMode, evaluateAcpiProductReset, requestProductReset,
// requestTopReset, SharedResetGate and WifiResetTransaction. MMIO, PCI
// configuration, ACPI evaluation and IOKit messaging stay in each kext.
namespace bigsurf { namespace cnvi {
constexpr uint32_t MessageType=0x42535452; // 'BSTR'
constexpr uint32_t MessageVersion=2;
constexpr uint32_t ResetDoneBit=1U<<2;
constexpr uint32_t TopFatalBit=1U<<3;
constexpr uint32_t IamtUpBit=1U<<24;
constexpr uint32_t TopResetScratchBit=1U<<30;
constexpr uint32_t IpcResetMask=0x30;
constexpr unsigned TopResetTimeoutMs=250; // Linux FW_TOP_RESET_TIMEOUT (HZ / 4, trans-gen2.c:610)
constexpr unsigned TopResetSettleUs=10000; // Linux msleep(10) after TOP/product reset (trans-gen2.c:630)
constexpr unsigned TopFollowerWaitMs=180; // Linux IWL_TRANS_TOP_FOLLOWER_WAIT (iwl-trans.c:198)

// Linux fw/acpi.h:117-141 and pcie/gen1_2/trans.c:2041-2090:
// GUID 7266172C-220B-4B29-814F-75E4DD26B5FD in little-endian wire layout.
constexpr uint8_t ProductResetDsmGuid[16]={
    0x2c,0x17,0x66,0x72,0x0b,0x22,0x29,0x4b,0x81,0x4f,0x75,0xe4,0xdd,0x26,0xb5,0xfd
};
constexpr unsigned ProductResetDsmRevision=0;
constexpr unsigned ProductResetDsmFunction=2; // DSM_INTERNAL_FUNC_PRODUCT_RESET
constexpr uint16_t PldrCommandSetMode=2; // DSM_INTERNAL_PLDR_CMD_SET_MODE
constexpr uint16_t PldrModeEnableProductReset=1; // DSM_INTERNAL_PLDR_MODE_EN_PROD_RESET (BIT(0))

enum class Operation : uint32_t { Prepare=1, Complete=2, Abort=3 };
struct Message {
    uint32_t version=MessageVersion;
    Operation operation=Operation::Prepare;
    uint64_t generation=0;
    uint64_t token=0;
    uintptr_t wifiPci=0;
    bool productResetComplete=false;
    bool wifiReady=false;
    bool bluetoothReady=false;
};

// Linux iwl_pcie_irq_msix_handler (pcie/gen1_2/rx.c:2371-2380) tests
// TOP_FATAL_ERR only in inta_hw. A simultaneous SW_ERR_BZ or the healthy BZ
// bit 25 does not qualify by itself.
inline bool topFatal(uint32_t csrInt,uint32_t msixHwCause) {
    (void)csrInt;
    return (msixHwCause&TopFatalBit)!=0;
}
inline bool newFailureSnapshotTopFatal(bool bootLoopObserved,uint32_t csrInt,uint32_t msixHwCause) {
    return !bootLoopObserved && topFatal(csrInt,msixHwCause);
}

// Linux iwl_trans_is_top_reset_supported (iwl-trans.h:1191-1207): context-v2
// IWL_PRPH_SCRATCH_TOP_RESET is supported only on SC2/SC2F+ MACs (CSR_HW_REV_TYPE
// >= 0x49, excluding BZ_W 0x4b) paired with PE+ RF (CSR_HW_RFID_TYPE >= 0x114).
// On Lunar Lake BE201 (BZ MAC 0x46 + FM RF 0x112, 8086:a840) this is false.
inline bool isTopResetSupported(uint32_t hwRev,uint32_t hwRfId) {
    const uint32_t macType=(hwRev&0x000fff0U)>>4;
    const uint32_t rfType=(hwRfId&0x0fff000U)>>12;
    if(macType<0x49U || macType==0x4bU)return false;
    return rfType>=0x114U;
}

enum class CnviResetMode : uint8_t { TopReset, ProductReset };

// Linux iwl_trans_determine_restart_mode (iwl-trans.c:154-163): a failed
// context-v2 TOP reset escalates to IWL_RESET_MODE_PROD_RESET, and any device
// where iwl_trans_is_top_reset_supported is false (including BE201 BZ+FM) uses
// IWL_RESET_MODE_PROD_RESET directly.
inline CnviResetMode determineCnviResetMode(uint32_t hwRev,uint32_t hwRfId,bool topResetFailed=false) {
    if(topResetFailed || !isTopResetSupported(hwRev,hwRfId))return CnviResetMode::ProductReset;
    return CnviResetMode::TopReset;
}

// CNVi Wi-Fi and Bluetooth are functions of one multifunction PCI package.
// Equal immediate PCI parents identify the segment/package on IOPCIFamily;
// bus and device must also match, while the functions must differ.
template<class Device> bool sameCnviPackage(Device *wifi,Device *bluetooth) {
    return wifi && bluetooth && wifi!=bluetooth && wifi->getProvider() &&
        wifi->getProvider()==bluetooth->getProvider() &&
        wifi->getBusNumber()==bluetooth->getBusNumber() &&
        wifi->getDeviceNumber()==bluetooth->getDeviceNumber() &&
        wifi->getFunctionNumber()!=bluetooth->getFunctionNumber();
}

enum class ResetState : uint32_t { None=0,SoftwareReady=1,TopReady=2,TopFollower=3 };
inline ResetState resetState(uint32_t ipc) {
    return static_cast<ResetState>((ipc&IpcResetMask)>>4);
}
enum class HandshakeResult : uint32_t {
    NotRequested,Complete,Timeout,DeviceGone,Follower,BusMasterFailed,RestartFailed,AcpiFailed,Unsupported
};
inline bool productResetCompleted(HandshakeResult result) {
    return result==HandshakeResult::Complete || result==HandshakeResult::RestartFailed;
}

// Linux acpi_check_dsm (drivers/acpi/utils.c:830-850): bit 0 advertises
// non-zero functions and bit ProductResetDsmFunction (bit 2) advertises PLDR.
inline bool productResetDsmSupported(uint64_t mask) {
    constexpr uint64_t required=(1ULL<<0)|(1ULL<<ProductResetDsmFunction);
    return (mask&required)==required;
}

// Evaluates Linux's integrated CNVi product-reset ACPI sequence from
// iwl_trans_pcie_set_product_reset and iwl_trans_pcie_call_reset
// (pcie/gen1_2/trans.c:2028-2167): query CNVW._DSM rev 0 func 0, set func 2
// PLDR mode EN_PROD_RESET ({cmd=2, value=1}), evaluate _RST on the single
// power-resource reference returned by CNVW._PRR, and clear PLDR mode ({cmd=2,
// value=0}) afterwards so a later function reset is not promoted to PLDR.
template<class Access> bool evaluateAcpiProductReset(Access &acpi) {
    uint64_t mask=0;
    if(!acpi.queryProductResetDsm(mask) || !productResetDsmSupported(mask))return false;
    const uint8_t enableCmd[4]={
        static_cast<uint8_t>(PldrCommandSetMode&0xffU),static_cast<uint8_t>(PldrCommandSetMode>>8),
        static_cast<uint8_t>(PldrModeEnableProductReset&0xffU),static_cast<uint8_t>(PldrModeEnableProductReset>>8)
    };
    if(!acpi.setProductResetDsm(enableCmd,sizeof(enableCmd)))return false;
    const bool resetOk=acpi.evaluatePrrReset();
    const uint8_t disableCmd[4]={
        static_cast<uint8_t>(PldrCommandSetMode&0xffU),static_cast<uint8_t>(PldrCommandSetMode>>8),0,0
    };
    (void)acpi.setProductResetDsm(disableCmd,sizeof(disableCmd));
    return resetOk;
}

// Executes IWL_RESET_MODE_PROD_RESET (pcie/gen1_2/trans.c:2245-2287) in place.
// Departure from Linux iwl_trans_pcie_removal_wk (trans.c:2181-2266), which
// calls pci_stop_and_remove_bus_device and pci_rescan_bus: IOPCIFamily child
// drivers cannot safely unplug and rescan sibling PCI functions from inside
// their own command gate, so BigSurfBluetooth quiesces DMA and snapshots PCI
// state in Prepare (matching btintel_pcie_acpi_reset_method pci_save_state /
// pci_restore_state, drivers/bluetooth/btintel_pcie.c:2643-2650), Wi-Fi saves
// its PCI config shadow, runs CNVW._DSM + _PRR->_RST, restores PCI state, and
// restarts Wi-Fi before Complete restores and restarts Bluetooth.
template<class IO> HandshakeResult requestProductReset(IO &io) {
    if(io.iamtPresent())return HandshakeResult::Unsupported;
    if(!io.disableBusMaster())return HandshakeResult::BusMasterFailed;
    io.savePciState();
    const bool acpiOk=io.acpiProductReset();
    io.restorePciState();
    if(!acpiOk)return HandshakeResult::AcpiFailed;
    if(!io.devicePresent())return HandshakeResult::DeviceGone;
    io.delayMicroseconds(TopResetSettleUs);
    if(!io.restartWifiHardware())return HandshakeResult::RestartFailed;
    return HandshakeResult::Complete;
}

namespace detail {
template<class IO> auto pollResetDone(IO &io,int) -> decltype(io.resetDone()) {
    return io.resetDone();
}
template<class IO> bool pollResetDone(IO &,long) {
    return false;
}
}

// Context-v2 TOP-reset sequence for SC2/SC2F+ + PE+ devices from Linux
// iwl_trans_pcie_gen2_start_fw (pcie/gen1_2/trans-gen2.c:573-641),
// iwl_pcie_ctxt_info_v2_alloc / iwl_pcie_ctxt_info_v2_kick (pcie/ctxt-info-v2.c:172-310)
// and iwl_trans_pcie_handle_reset_interrupt (pcie/gen1_2/rx.c:1842-1893).
// When kickTopReset() clears CSR_INT and MSIX_HW_INT_CAUSES, a subsequent
// RESET_DONE bit (io.resetDone()) is a fresh hardware reset indication: per
// iwl_trans_pcie_handle_reset_interrupt (rx.c:1857-1871), both SW_READY (by
// fallthrough) and TOP_READY complete FW_RESET_TOP_REQUESTED immediately. When
// RESET_DONE is not yet observed (or in register-only doubles without CSR_INT),
// a sampled non-TOP_READY -> TOP_READY transition on CSR_IPC_STATE also
// completes within FW_TOP_RESET_TIMEOUT (HZ / 4 = 250 ms) followed by 10 ms settle.
template<class IO> HandshakeResult requestTopReset(IO &io) {
    io.controlFlags(io.controlFlags()|TopResetScratchBit);
    io.synchronizeScratch();
    const uint32_t initial=io.ipcState();
    if(initial==UINT32_MAX) {
        io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
        return HandshakeResult::DeviceGone;
    }
    const auto initialState=resetState(initial);
    if(initialState==ResetState::TopFollower) {
        io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
        return HandshakeResult::Follower;
    }
    bool armed=initialState!=ResetState::TopReady;
    if(!io.kickTopReset()) {
        io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
        return HandshakeResult::BusMasterFailed;
    }
    for(unsigned elapsed=0;elapsed<TopResetTimeoutMs;++elapsed) {
        const bool freshResetDone=detail::pollResetDone(io,0);
        const uint32_t value=io.ipcState();
        if(value==UINT32_MAX) {
            io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
            return HandshakeResult::DeviceGone;
        }
        const auto state=resetState(value);
        if(state==ResetState::TopFollower) {
            io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
            return HandshakeResult::Follower;
        }
        if(state!=ResetState::TopReady)armed=true;
        const bool ready=freshResetDone ?
            (state==ResetState::SoftwareReady || state==ResetState::TopReady) :
            (armed && state==ResetState::TopReady);
        if(ready) {
            io.delayMicroseconds(TopResetSettleUs);
            if(!io.restartWifiHardware())return HandshakeResult::RestartFailed;
            // Linux clears IWL_PRPH_SCRATCH_TOP_RESET only after start_hw has
            // succeeded; a failed restart retains the request for diagnosis.
            io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
            return HandshakeResult::Complete;
        }
        io.delayMicroseconds(1000);
    }
    io.controlFlags(io.controlFlags()&~TopResetScratchBit);io.synchronizeScratch();
    return HandshakeResult::Timeout;
}

inline bool bluetoothRestartRequired(bool released,bool productResetComplete,
                                     bool wasOnline,bool systemOn,bool userOn) {
    return released && productResetComplete && wasOnline && systemOn && userOn;
}

// The gate binds one exact Wi-Fi IOService pointer to the generation/token.
// Stale messages and a different Wi-Fi instance cannot release ownership.
class SharedResetGate {
    bool active_=false,restart_=false;
    uint64_t generation_=0,token_=0;
    uintptr_t owner_=0;
public:
    bool begin(uint64_t generation,uint64_t token,bool restart,uintptr_t owner=1) {
        if(active_ || !generation || !token || !owner)return false;
        active_=true;restart_=restart;generation_=generation;token_=token;owner_=owner;return true;
    }
    bool matches(uint64_t generation,uint64_t token,uintptr_t owner) const {
        return active_ && generation==generation_ && token==token_ && owner==owner_;
    }
    bool finish(uint64_t generation,uint64_t token,uintptr_t owner=1) {
        if(!matches(generation,token,owner))return false;
        active_=false;generation_=token_=0;owner_=0;restart_=false;return true;
    }
    bool active() const {return active_;}
    bool restartRequired() const {return active_ && restart_;}
    bool allowsLocalRecovery() const {return !active_;}
    uint64_t generation() const {return generation_;}
    uint64_t token() const {return token_;}
    uintptr_t owner() const {return owner_;}
};

// Tracks one Wi-Fi-owned CNVi reset transaction. A second TOP fatal while a
// generation still owns Bluetooth is terminally latched. A peer-led reset
// (HandshakeResult::Follower, Linux IWL_ERR_TYPE_TOP_RESET_BY_BT in
// iwl_trans_restart_wk, iwl-trans.c:208-211) enters FollowerYielded rather than
// terminal Failed so Wi-Fi releases its prepared peer, waits 180 ms, and
// retries firmware load cleanly. A voluntary driver request enters Required
// without fabricating a hardware cause; a hardware TOP_FATAL_ERR arriving
// before Prepare promotes that Required generation to hardware-owned.
class WifiResetTransaction {
public:
    enum class State : uint32_t { Idle,Required,Prepared,ProductComplete,FollowerYielded,Failed };
    enum class FatalObservation : uint32_t { None,Requested,DuringActive };
private:
    State state_=State::Idle;
    HandshakeResult result_=HandshakeResult::NotRequested;
    uint64_t sequence_=0,generation_=0,token_=0;
    bool peerPrepared_=false,secondFatal_=false,driverRequested_=false;
    bool followerWaitPending_=false,lastJointResult_=false,topAttemptFailed_=false;
public:
    FatalObservation observe(uint32_t csrInt,uint32_t msixHwCause) {
        if(!topFatal(csrInt,msixHwCause))return FatalObservation::None;
        if(state_==State::Required && driverRequested_ && !secondFatal_) {
            driverRequested_=false;return FatalObservation::Requested;
        }
        if(state_!=State::Idle){secondFatal_=true;return FatalObservation::DuringActive;}
        if(sequence_!=UINT64_MAX)++sequence_;
        if(!sequence_)sequence_=1;
        generation_=token_=sequence_;state_=State::Required;result_=HandshakeResult::NotRequested;
        secondFatal_=false;driverRequested_=false;lastJointResult_=false;topAttemptFailed_=false;
        return FatalObservation::Requested;
    }
    bool request() {
        if(state_!=State::Idle)return false;
        if(sequence_!=UINT64_MAX)++sequence_;
        if(!sequence_)sequence_=1;
        generation_=token_=sequence_;state_=State::Required;result_=HandshakeResult::NotRequested;
        secondFatal_=false;driverRequested_=true;lastJointResult_=false;topAttemptFailed_=false;
        return true;
    }
    bool cancelDriverRequest() {
        if(state_!=State::Required || !driverRequested_ || secondFatal_)return false;
        state_=State::Idle;result_=HandshakeResult::NotRequested;generation_=token_=0;
        peerPrepared_=false;driverRequested_=false;lastJointResult_=false;topAttemptFailed_=false;
        return true;
    }
    bool required() const {return state_==State::Required;}
    bool prepared() const {return state_==State::Prepared;}
    bool pendingCompletion() const {
        return state_==State::ProductComplete || state_==State::FollowerYielded || state_==State::Failed;
    }
    bool productComplete() const {return state_==State::ProductComplete;}
    bool followerYielded() const {return state_==State::FollowerYielded;}
    bool allowsFirmwareRetry() const {return state_!=State::Failed && !secondFatal_;}
    void markPrepared(bool peerPrepared) {if(state_==State::Required){peerPrepared_=peerPrepared;state_=State::Prepared;}}
    void markPrepareFailed() {if(state_==State::Prepared)state_=State::Required;peerPrepared_=false;}
    void record(HandshakeResult result) {
        if(state_!=State::Prepared)return;
        result_=result;
        if(result==HandshakeResult::Follower)followerWaitPending_=true;
        state_=productResetCompleted(result)?State::ProductComplete:
               result==HandshakeResult::Follower?State::FollowerYielded:State::Failed;
    }
    bool finish(bool wifiReady) {
        const bool usable=state_==State::ProductComplete && wifiReady && !secondFatal_;
        state_=State::Idle;result_=HandshakeResult::NotRequested;generation_=token_=0;
        peerPrepared_=false;secondFatal_=false;driverRequested_=false;topAttemptFailed_=false;
        return usable;
    }
    void setLastJointResult(bool ok) {lastJointResult_=ok;}
    bool lastJointResult() const {return lastJointResult_;}
    void noteFollowerReset() {followerWaitPending_=true;}
    bool consumeFollowerWait() {const bool v=followerWaitPending_;followerWaitPending_=false;return v;}
    void noteTopAttemptFailed(bool failed) {topAttemptFailed_=failed;}
    bool topAttemptFailed() const {return topAttemptFailed_;}
    State state() const {return state_;}
    HandshakeResult result() const {return result_;}
    uint64_t generation() const {return generation_;}
    uint64_t token() const {return token_;}
    bool peerPrepared() const {return peerPrepared_;}
    bool secondFatal() const {return secondFatal_;}
    bool driverRequested() const {return driverRequested_;}
};

} }
