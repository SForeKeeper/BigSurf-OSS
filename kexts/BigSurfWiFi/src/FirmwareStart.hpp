// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>

namespace be201 {
// Linux mld/mld.c:394,430-433 (NUM_FW_LOAD_RETRIES): iwl_op_mode_mld_start
// runs iwl_mld_load_fw up to three times; each try is start_hw (prepare card,
// SW reset, APM init) -> start_fw -> wait for ALIVE, and a failed try ends in
// iwl_mld_stop_fw -> iwl_trans_stop_device (stop master, SW reset).
constexpr unsigned firmwareLoadAttempts=3;

// Ops: bool boot() runs one full attempt from reset; bool stop() stops the
// device and reports whether DMA stop was acknowledged (mappings released);
// bool present() reads the PCI vendor ID. A stop that is not acknowledged or a
// device that left the bus ends the sequence: Linux iwl_trans_is_dead.
struct StartCounters {unsigned attempts=0,retries=0;};
template<class Ops> bool startWithRetry(Ops &ops,StartCounters &counters) {
    counters.attempts=0;
    for(unsigned attempt=1;attempt<=firmwareLoadAttempts;++attempt) {
        ++counters.attempts;
        if(ops.boot())return true;
        if(!ops.stop() || !ops.present())return false;
        if(attempt<firmwareLoadAttempts)++counters.retries;
    }
    return false;
}

// Error causes while waiting for ALIVE. On BZ Linux takes the firmware error
// as SW_ERR_BZ, bit 5, and the hardware error as bit 29 (rx.c:2366-2367,
// trans.c:3750-3751, iwl-csr.h:636,643). Bit 25 is SW_ERR only before BZ:
// Linux unmasks it only in causes_list_pre_bz (trans.c:1066-1072) and drops
// every masked cause (rx.c:2418), so on BZ it is never an error. Linux's MSI
// path tests CSR_INT_BIT_SW_ERR (rx.c:2036) without a family check, but BZ runs
// MSI-X there (trans.c:1613,1653). In our MSI mode the BE201 mirrors the BZ HW
// causes in CSR_INT: a healthy start raises bit 25 in both registers after
// they were cleared, around ALIVE (d413a668, kit060; run R4 CSR_INT =
// MSIX_HW_CAUSE = 0x02000000 with IML_RESP 1 and no error ids), so the same
// BZ bits apply to both.
constexpr uint32_t startErrorBitsBz=(1U<<29)|(1U<<5);
constexpr uint32_t preBzSwErrBit=1U<<25;
inline bool firmwareStartError(uint32_t csrInt,uint32_t msixHwCause) {
    return ((csrInt|msixHwCause)&startErrorBitsBz)!=0;
}

// BZ periphery access (pcie/gen1_2/trans.c): HBUS_TARG_PRPH_RADDR/RDAT, and
// MAC access requested with GP_CNTRL bit 21 until MAC_STATUS (bit 20), 15 ms.
template<class IO> uint32_t prphRead(IO &io,uint32_t address) {io.write(0x448,(address&0xffffff)|(3U<<24));return io.read(0x450);}
template<class IO> void prphWrite(IO &io,uint32_t address,uint32_t value) {io.write(0x444,(address&0xffffff)|(3U<<24));io.write(0x44c,value);}
template<class IO> bool macGrab(IO &io) {
    const uint32_t control=io.read(0x24);
    if(control==UINT32_MAX)return false;
    io.write(0x24,control|(1U<<21));
    for(unsigned elapsed=0;elapsed<15000;elapsed+=10) {
        const uint32_t value=io.read(0x24);
        if(value==UINT32_MAX)return false;
        if(value&(1U<<20))return true;
        io.delay(10);
    }
    return false;
}
template<class IO> void macRelease(IO &io) {const uint32_t value=io.read(0x24);if(value!=UINT32_MAX)io.write(0x24,value&~(1U<<21));}

// The registers Linux prints when a start fails: iwl_pcie_dump_csr
// (trans.c:2719) for the CSR block, iwl_mld_print_alive_notif_timeout
// (mld/fw.c:201) and iwl_fwrt_dump_iml_error_log (fw/dump.c:293) for the
// UMAC periphery (umac_prph_offset 0x300000 on AX210 and later).
struct StartFailureRegisters {
    bool captured=false,periphery=false;unsigned attempt=0;
    uint32_t hwIfConfig=0,interrupt=0,reset=0,gpControl=0,funcScratch=0,imlResponse=0,msixHwCause=0;
    uint32_t sbCpu1=0,sbCpu2=0,lmac1PdNotification=0,hpmSecondaryState=0,otpCfg7Address=0,otpCfg7Data=0;
};
// One read of each register, once per failed attempt.
template<class IO> void captureStartFailure(IO &io,unsigned attempt,StartFailureRegisters &out) {
    out=StartFailureRegisters{};out.captured=true;out.attempt=attempt;
    out.hwIfConfig=io.read(0);out.interrupt=io.read(8);out.reset=io.read(0x20);out.gpControl=io.read(0x24);
    out.funcScratch=io.read(0x2c);out.imlResponse=io.read(0x12c);out.msixHwCause=io.read(0x2808);
    if(out.gpControl==UINT32_MAX)return;
    if(macGrab(io)) {
        out.periphery=true;
        out.sbCpu1=prphRead(io,0xd038c0);out.sbCpu2=prphRead(io,0xd038c4);
        out.lmac1PdNotification=prphRead(io,0xd0338c);out.hpmSecondaryState=prphRead(io,0xd03404);
        out.otpCfg7Address=prphRead(io,0xd03338);out.otpCfg7Data=prphRead(io,0xd0333c);
    }
    macRelease(io);
}

// Linux trans.c:544 iwl_pcie_prepare_card_hw: when PCI_OWN_SET does not stick
// within HW_READY_TIMEOUT, disable link power management, then up to ten
// times set WAKE_ME and retry for 150 ms with 25 ms between rounds.
// iwl_pcie_set_hw_ready: 1 ready, 0 not yet, -1 reads all-ones.
template<class IO> int ownershipReady(IO &io) {
    constexpr uint32_t own=0x00400000;
    uint32_t value=io.read(0);
    if(value==UINT32_MAX)return -1;
    io.write(0,value|own);
    for(unsigned elapsed=0;elapsed<50;elapsed+=10) {
        value=io.read(0);
        if(value==UINT32_MAX)return -1;
        if(value&own)return 1;
        io.delay(10);
    }
    return 0;
}
template<class IO> bool prepareCardHw(IO &io) {
    int ready=ownershipReady(io);
    if(ready)return ready>0;
    const uint32_t link=io.read(0x250);
    if(link==UINT32_MAX)return false;
    io.write(0x250,link|0x80000000U);io.delay(1000);
    for(unsigned round=0;round<10;++round) {
        const uint32_t value=io.read(0);
        if(value==UINT32_MAX)return false;
        io.write(0,value|0x08000000U);
        for(unsigned waited=0;waited<150000;waited+=200) {
            if((ready=ownershipReady(io)))return ready>0;
            io.delay(200);
        }
        io.delay(25000);
    }
    return false;
}
}
