// SPDX-License-Identifier: MIT
// Pure PCI Power Management capability walk (findPmcsrOffset / readConfigPmcsr) and runtime D3hot transition policy
// for unbound on-package PCI leaf endpoints (#1041). Driven by UnboundPci.cpp under IOPCIDevice::lockForArbitration
// and read by S0ixPlatform.cpp; compiled directly into host unit tests (tests/UnboundD3Tests.cpp) without kernel headers.
#pragma once

#include <stdint.h>

namespace bsp { namespace s0ix {

constexpr uint8_t PciVendorId = 0x00;
constexpr uint8_t PciStatus = 0x06;
constexpr uint16_t PciStatusCapList = 0x0010;
constexpr uint8_t PciCapabilityList = 0x34;
constexpr uint8_t PciCapIdPm = 0x01;
constexpr uint8_t PciPmCtrlOffset = 0x04;
constexpr unsigned PciCapWalkLimit = 48;

enum class PciPmcsrKind : uint8_t {
    Absent = 0,      // no IOPCIDevice nub registered at this Bus-0 BDF
    Unreadable = 1,  // nub present, Vendor ID or PMCSR read all-ones (D3cold or inaccessible config space)
    NoPmCap = 2,     // nub present and readable, no PCI_CAP_ID_PM capability
    Valid = 3,       // nub present and readable, pmcsr holds the 16-bit PMCSR register
};

// Enumerated Bus-0 PCI leaf endpoints on Surface Lunar Lake (25G241) eligible for UnboundPci runtime D3hot (#1041):
//   0x645d8086  00:05.0 IPU0          Lunar Lake IPU (lnl_d3_fixup in lnl.c; D2D_IPU_PGD0_PG_STS)
//   0x643e8086  00:0b.0 NPU0          Lunar Lake NPU (lnl_d3_fixup in lnl.c)
//   0x647d8086  00:0a.0 pci8086,647d  Intel VSEC PMT (PCI_DEVICE_ID_INTEL_VSEC_LNL_M in vsec.c; PMT_D3_STS)
//   0xa8628086  00:13.0 OSE0          Lunar Lake OSSE (OSSE_D3_STS, OSSE_VNN_REQ_STS in lnl.c)
//   0xa8408086  00:14.3 CNVW          Lunar Lake CNVi Wi-Fi MAC (CNVI_D3_STS, CNVI_PGD0_PG_STS when BigSurfWiFi is absent)
//   0xa8708086  00:16.0 HECI          CSME HECI1 (Linux mei_me runtime-suspends to PCI_D3hot; CSE_D3_STS)
//   0xa8788086  00:15.0 I2C0          Clientless LPSS I2C0 (intel-lpss-pci.c; LPSS_D3_STS, LPSS_VNN_REQ_STS)
//   0xa87b8086  00:15.3 I2C3          Clientless camera LPSS I2C3 (intel-lpss-pci.c; LPSS_D3_STS, LPSS_VNN_REQ_STS)
//   0xa8518086  00:19.1 I2C5          Clientless camera LPSS I2C5 (intel-lpss-pci.c; LPSS_D3_STS, LPSS_VNN_REQ_STS)
constexpr unsigned UnboundPciSlotCount = 9;
constexpr const char *const UnboundPciPrimaryIds[UnboundPciSlotCount] = {
    "0x645d8086",
    "0x643e8086",
    "0x647d8086",
    "0xa8628086",
    "0xa8408086",
    "0xa8708086",
    "0xa8788086",
    "0xa87b8086",
    "0xa8518086",
};

constexpr bool samePrimaryId(const char *a, const char *b) {
    if (!a || !b) return false;
    for (unsigned i = 0; ; ++i) {
        if (a[i] != b[i]) return false;
        if (a[i] == '\0') return true;
    }
}

constexpr bool validIntelPrimaryId(const char *s) {
    if (!s || s[0] != '0' || s[1] != 'x') return false;
    for (unsigned i = 2; i < 6; ++i) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return s[6] == '8' && s[7] == '0' && s[8] == '8' && s[9] == '6' && s[10] == '\0';
}

// Guards the slot table against malformed IDs, duplicate slots, 0xa8238086 (00:1f.5 BIOS SPI flash, no PCI PM
// capability), 0xa87f8086 (00:14.2 SOCM PMC SSRAM bound by BigSurfPmtRequirements, SUSRAM_D3_STS already asserted),
// and 0xa8508086 (00:19.0 I2C4 touchscreen/pen bus bound by VoodooI2C).
template <unsigned N>
constexpr bool validUnboundPciTable(const char *const (&ids)[N]) {
    for (unsigned i = 0; i < N; ++i) {
        if (!validIntelPrimaryId(ids[i])) return false;
        if (samePrimaryId(ids[i], "0xa8238086") || samePrimaryId(ids[i], "0xa87f8086") ||
            samePrimaryId(ids[i], "0xa8508086")) return false;
        for (unsigned j = 0; j < i; ++j)
            if (samePrimaryId(ids[i], ids[j])) return false;
    }
    return true;
}
static_assert(validUnboundPciTable(UnboundPciPrimaryIds), "Surface Lunar Lake unbound PCI D3hot slot invariants");

// Walks standard Type 0 PCI configuration space from PCI_CAPABILITY_LIST (0x34) to PCI_CAP_ID_PM (0x01), matching
// Linux's __pci_bus_find_cap_start / __pci_find_next_cap_ttl (drivers/pci/pci.c, PCI_FIND_CAP_TTL = 48). Returns
// the config-space offset of PCI_PM_CTRL (PMCSR, ptr + 4), or 0 when capabilities are absent, the function answers
// all-ones, a pointer leaves [0x40, 0xf8] (8-byte PM capability inside the 256-byte header), or a corrupt cycle
// exhausts PciCapWalkLimit hops. Uses only configRead8(uint8_t) and configRead16(uint8_t).
template <class Cfg>
inline uint8_t findPmcsrOffset(Cfg &cfg) {
    const uint16_t status = cfg.configRead16(uint8_t(PciStatus));
    if (status == 0xffffU || !(status & PciStatusCapList)) return 0;
    uint8_t ptr = uint8_t(cfg.configRead8(uint8_t(PciCapabilityList)) & 0xfcU);
    for (unsigned hops = 0; hops < PciCapWalkLimit && ptr >= 0x40U && ptr <= 0xf8U; ++hops) {
        const uint8_t id = cfg.configRead8(ptr);
        if (id == 0xffU) return 0;
        if (id == PciCapIdPm) return uint8_t(ptr + PciPmCtrlOffset);
        ptr = uint8_t(cfg.configRead8(uint8_t(ptr + 1U)) & 0xfcU);
    }
    return 0;
}

template <class Cfg>
inline uint16_t readConfigPmcsr(Cfg &cfg) {
    const uint8_t pmcsr = findPmcsrOffset(cfg);
    return pmcsr ? cfg.configRead16(pmcsr) : 0xffffU;
}

template <class Cfg>
inline PciPmcsrKind classifyDevicePmcsr(Cfg &cfg, uint16_t &pmcsrOut) {
    pmcsrOut = 0xffffU;
    const uint16_t vendor = cfg.configRead16(PciVendorId);
    if (vendor == 0xffffU || vendor == 0x0000U) return PciPmcsrKind::Unreadable;
    const uint8_t offset = findPmcsrOffset(cfg);
    if (!offset) return PciPmcsrKind::NoPmCap;
    const uint16_t value = cfg.configRead16(offset);
    if (value == 0xffffU) return PciPmcsrKind::Unreadable;
    pmcsrOut = value;
    return PciPmcsrKind::Valid;
}

// Invoked with the PCI nub's arbitration lock held. Saving may enter Doze even
// when the bridge reports a configuration-save error, so unwind that path too.
struct UnboundD3 {
    bool managed {}, failed {};
    const char *status {"waiting"};
    int result {};
    uint16_t pmcsr {0xffff};

    template <class PCI> void restore(PCI &pci) {
        if (!managed) return;
        result = pci.restore();
        pmcsr = pci.read();
        if (!result && (pmcsr == 0xffff || (pmcsr & 3))) result = pci.ioError();
        if (!result) result = pci.enable(0);
        managed = result != 0;
        if (managed) failed = true;
        status = managed ? "restore-failed" : "released";
    }

    template <class PCI> void apply(PCI &pci) {
        if (failed) return;
        pmcsr = pci.read();
        if (pmcsr == 0xffff || (pmcsr & 3) != 0) {
            status = pmcsr == 0xffff ? "unavailable" :
                     (pmcsr & 3) == 3 ? (managed ? "d3hot" : "already-d3hot") : "other-state";
            return;
        }
        result = pci.enable(3);
        if (!result) {
            managed = true;
            result = pci.save();
            pmcsr = pci.read();
            if (!result && (pmcsr == 0xffff || (pmcsr & 3) != 3)) result = pci.ioError();
            if (!result) { status = "d3hot"; return; }
            const int entryError = result;
            restore(pci);
            if (!managed) result = entryError;
        }
        failed = true;
        status = managed ? "restore-failed" : "entry-failed";
    }
};

} }
