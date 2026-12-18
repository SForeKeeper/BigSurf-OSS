// SPDX-License-Identifier: MIT
// Runtime D3hot owner for enumerated Lunar Lake Bus-0 PCI leaf endpoints that have no bound macOS driver (#1041).
// Owned by the system sleep service or the boot-resident runtime standby controller; matching callbacks run on IOKit matching threads, sleep/wake on
// IOPMrootDomain's priority power thread, and busy/open notifications on the caller's thread, with every per-slot
// transition serialized by IOPCIDevice::lockForArbitration.
//
// Linux correspondence:
// - drivers/platform/x86/intel/pmc/lnl.c lnl_d3_fixup (pmc_core_set_device_d3 in core.c) puts driverless Lunar Lake
//   IPU (0x645d, 00:05.0, D2D_IPU_PGD0_PG_STS) and NPU (0x643e, 00:0b.0) into PCI_D3hot at init and resume so they do
//   not block Package C-state or S0ix entry.
// - On Linux, bound subsystem drivers enable runtime-PM PCI_D3hot on the remaining Lunar Lake Bus-0 leaf endpoints:
//   Intel VSEC PMT (0x647d, 00:0a.0; PCI_DEVICE_ID_INTEL_VSEC_LNL_M in drivers/platform/x86/intel/vsec.c, PMT_D3_STS),
//   OSSE (0xa862, 00:13.0; OSSE_D3_STS and OSSE_VNN_REQ_STS in lnl.c), CNVi Wi-Fi MAC (0xa840, 00:14.3;
//   drivers/net/wireless/intel/iwlwifi/pcie/drv.c, CNVI_D3_STS and CNVI_PGD0_PG_STS), CSME HECI1 (0xa870, 00:16.0;
//   mei_me runtime-suspends to PCI_D3hot, CSE_D3_STS), and LPSS I2C0/I2C3/I2C5 (0xa878 at 00:15.0, 0xa87b at 00:15.3,
//   0xa851 at 00:19.1; intel_lpss_pci_probe in drivers/mfd/intel-lpss-pci.c and intel_lpss_suspend in intel-lpss.c,
//   LPSS_D3_STS and LPSS_VNN_REQ_STS).
// - Deliberate differences on Surface Lunar Lake (25G241): macOS has no drivers for IPU0, NPU0, VSEC PMT, OSE0, HECI,
//   or the clientless I2C0/I2C3/I2C5 controllers (VoodooI2C matches only 0xa8508086 I2C4@19,0 where TPL1 MSHW0584 sits,
//   leaving I2C0/I2C3/I2C5 in power-on LPSS reset). CNVW (0xa8408086) is managed only on boots where BigSurfWiFi is not
//   attached; reconcile() acts only while !getBusyState() && !getChildEntry(gIOServicePlane) && !isOpen(), and
//   interest() restores D0 on gIOBusyInterest / gIOGeneralInterest before any driver probes or opens. 0xa8238086
//   (00:1f.5 BIOS SPI flash, no PCI PM capability) and 0xa87f8086 (00:14.2 SOCM PMC SSRAM bound by
//   BigSurfPmtRequirements, SUSRAM_D3_STS already asserted) are excluded.
#pragma once

#include "UnboundD3.hpp"
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>

namespace bsp { namespace s0ix {

class UnboundPci {
public:
    // Register the nub observers in sleepable initialization context. Runtime standby defers its
    // D3 transitions to the dark interval; the system sleep driver enables it at start.
    void start(bool enabled = true);
    bool setEnabled(bool enabled);
    void stop();
private:
    struct Slot {
        const char *primaryId;
        IOPCIDevice *device {};
        IONotifier *match {}, *busy {}, *general {};
        UnboundD3 policy {};
        bool relinquished {};
    };
    Slot slots_[UnboundPciSlotCount] {
        {UnboundPciPrimaryIds[0]}, {UnboundPciPrimaryIds[1]}, {UnboundPciPrimaryIds[2]},
        {UnboundPciPrimaryIds[3]}, {UnboundPciPrimaryIds[4]}, {UnboundPciPrimaryIds[5]},
        {UnboundPciPrimaryIds[6]}, {UnboundPciPrimaryIds[7]}, {UnboundPciPrimaryIds[8]},
    };
    IONotifier *rootMatch_ {}, *power_ {};
    bool awake_ {}, enabled_ {};
    static bool rootMatched(void *, void *, IOService *, IONotifier *);
    static bool pciMatched(void *, void *, IOService *, IONotifier *);
    static IOReturn power(void *, void *, UInt32, IOService *, void *, vm_size_t);
    static IOReturn interest(void *, void *, UInt32, IOService *, void *, vm_size_t);
    bool reconcile(Slot &slot, bool release = false, bool giveUp = false);
};

} }
