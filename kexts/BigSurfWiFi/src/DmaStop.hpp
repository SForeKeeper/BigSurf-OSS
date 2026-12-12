// SPDX-License-Identifier: BSD-3-Clause
#pragma once
#include <stdint.h>
namespace bigsurf {
struct DmaStopResult {
    bool requested=false,acknowledged=false,pciDisabled=false,resetIssued=false;
    bool releasedWithoutHardware=false;
    // `acknowledged` and `pciDisabled` are per-call evidence. They remain false
    // for an untouched/unpublished no-op even though `safe()` permits release.
    bool safe() const {return releasedWithoutHardware || (acknowledged && pciDisabled);}
};

enum class DmaStopReason:uint32_t {NoneForEpoch=0,NoHardwareRequired=1,HardwareStopSucceeded=2,HardwareStopFailed=3};

// Shared state for bounded stop diagnostics. No-op stops update the current
// reason but never overwrite evidence from the last attempted hardware stop.
struct DmaStopObservability {
    uint64_t firmwareEpoch=0,lastHardwareStopEpoch=0;
    DmaStopReason reason=DmaStopReason::NoneForEpoch;
    bool hasHardwareStopEvidence=false,lastHardwareStopAcknowledged=false;
    bool lastHardwarePciDisabled=false,lastHardwareResetIssued=false;
    void beginFirmwareEpoch(){++firmwareEpoch;if(!firmwareEpoch)++firmwareEpoch;reason=DmaStopReason::NoneForEpoch;}
    void record(const DmaStopResult &result){
        if(!result.requested){reason=DmaStopReason::NoHardwareRequired;return;}
        reason=result.safe()?DmaStopReason::HardwareStopSucceeded:DmaStopReason::HardwareStopFailed;
        hasHardwareStopEvidence=true;lastHardwareStopEpoch=firmwareEpoch;
        lastHardwareStopAcknowledged=result.acknowledged;
        lastHardwarePciDisabled=result.pciDisabled;lastHardwareResetIssued=result.resetIssued;
    }
};
// #676 readout. Without an IOMMU a bus address is a raw physical address.
// Each count is taken where the transport already ends the epoch, except
// txQueueReleasedLive: a removed TX queue, memory the device only reads
// (Linux maps TX buffers DMA_TO_DEVICE, tx-gen2.c:36,332,428).
struct DmaAudit {
    // Device-written regions released with PCI bus mastering on; RX
    // completions for a buffer the device does not hold; frames that did not
    // fit one 4 KiB receive buffer (length over it, or IWL_RX_CD_FLAGS_FRAGMENTED).
    uint32_t releasedWhileMaster=0,txQueueReleasedLive=0,rxCompletionNotPosted=0,rxLengthOverBuffer=0;
};
// Lowest address, end and 4 GiB crossings of the regions the device was
// given (tx-gen2.c:73 iwl_txq_crosses_4g_boundary: the hardware mishandles a
// buffer that crosses one). A panic's page address is compared with these.
struct DmaSpan {
    uint64_t lowest=UINT64_MAX,end=0;uint32_t regions=0,crossing4G=0;
    void add(uint64_t bus,uint64_t size) {
        if(!bus || !size)return;
        ++regions;if(bus<lowest)lowest=bus;if(bus+size>end)end=bus+size;
        if((bus>>32)!=((bus+size-1)>>32))++crossing4G;
    }
};
// Linux _iwl_trans_pcie_gen2_stop_device (pcie/gen1_2/trans-gen2.c:157-174)
// first asks a live firmware to reset itself: iwl_mld_configure_trans always
// enables it (mld/mld.c:368), _iwl_trans_pcie_fw_reset_handshake on BZ rings
// CSR_DOORBELL_VECTOR 0x130 with UREG_DOORBELL_TO_ISR6_RESET_HANDSHAKE
// (trans-gen2.c:113-115) and waits FW_RESET_TIMEOUT (HZ/5, 200 ms) for
// RESET_DONE, bit 2 of CSR_INT and of the MSI-X HW cause register
// (iwl-csr.h:205/634). A SW/HW error in iwl_pcie_irq_handler /
// iwl_pcie_irq_msix_handler ends the wait (rx.c:2040,2393). Linux logs a
// timeout and stops anyway, so the caller always continues with stopBzDma().
// Skipped after a firmware error, as iwl_trans_fw_error sets IWL_TRANS_NO_FW.
enum class ResetHandshake:uint32_t {Skipped=0,Acknowledged=1,Timeout=2,FirmwareError=3,Inaccessible=4};
template<class IO> ResetHandshake requestResetHandshake(IO &io) {
    constexpr uint32_t done=1U<<2,errors=(1U<<29)|(1U<<5);
    uint32_t cause=io.read(8),hw=io.read(0x2808);
    if(cause==UINT32_MAX || hw==UINT32_MAX)return ResetHandshake::Inaccessible;
    if(io.observeFatal(cause,hw) || ((cause|hw)&errors))return ResetHandshake::FirmwareError;
    // Only this request's acknowledgement counts (write-one-to-clear).
    if(cause&done)io.write(8,done);if(hw&done)io.write(0x2808,done);
    io.write(0x130,3);
    for(unsigned elapsed=0;;elapsed+=1000) {
        cause=io.read(8);hw=io.read(0x2808);
        if(cause==UINT32_MAX || hw==UINT32_MAX)return ResetHandshake::Inaccessible;
        if(io.observeFatal(cause,hw))return ResetHandshake::FirmwareError;
        if((cause|hw)&done) {
            if(cause&done)io.write(8,done);if(hw&done)io.write(0x2808,done);
            return ResetHandshake::Acknowledged;
        }
        if((cause|hw)&errors)return ResetHandshake::FirmwareError;
        if(elapsed>=200000)return ResetHandshake::Timeout;
        io.delay(1000);
    }
}
// Linux BZ stop-master/SW-reset ordering in iwl_pcie_gen2_apm_stop and
// iwl_trans_pcie_sw_reset (pcie/gen1_2/trans-gen2.c, trans.c). In addition,
// require PCI Command readback before allowing device-visible mappings to go.
// The caller has already stopped producers and serialized IRQ/RX processing.
template<class IO> DmaStopResult stopBzDma(IO &io,bool published,bool touched) {
    DmaStopResult result;
    if(!published && !touched){result.releasedWithoutHardware=true;return result;}
    result.requested=true;
    io.write(0xc,0);io.write(0x2804,UINT32_MAX);io.write(0x280c,UINT32_MAX);
    const uint32_t initial=io.read(0x24);
    if(initial!=UINT32_MAX) {
        io.write(0x24,initial|(1U<<29));
        for(unsigned elapsed=0;elapsed<100;elapsed+=10) {
            const auto value=io.read(0x24);
            if(value==UINT32_MAX)break;
            if(value&(1U<<28)){result.acknowledged=true;break;}
            io.delay(10);
        }
    }
    io.disablePciMaster();
    const uint16_t command=io.pciCommand();
    result.pciDisabled=command!=UINT16_MAX && !(command&4);
    io.delay(10000);
    const uint32_t value=io.read(0x24);
    if(value!=UINT32_MAX) {
        io.write(0x24,value|(1U<<31));result.resetIssued=true;io.delay(10000);
        const uint32_t final=io.read(0x24);
        if(final!=UINT32_MAX)io.write(0x24,final&~((1U<<21)|64));
    }
    return result;
}
}
