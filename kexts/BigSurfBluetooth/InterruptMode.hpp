// SPDX-License-Identifier: GPL-2.0-or-later
// Pure MSI-X selection and verification rules. Linux btintel_pcie requests
// exactly one MSI-X vector (BTINTEL_PCIE_MSIX_VEC_MIN/MAX == 1, PCI_IRQ_MSIX)
// and routes causes through IVAR; no plain-MSI or INTx mode exists for it.
#pragma once
#include <stddef.h>
#include <stdint.h>
namespace be201bt {
// IOPCIFamilyDefinitions.h getInterruptType bits. IOPCIFamily keeps the MSI bit
// set in MSI-X mode, so only MessagedX identifies an MSI-X source.
constexpr uint32_t InterruptPCIMessaged=0x00010000, InterruptPCIMessagedX=0x00020000;
enum class InterruptMode { Ready, CapabilityMissing, ConfigureRefused, NoMSIXSource, VectorOutsideTable, TableOutsideBAR };
inline const char *interruptStage(InterruptMode mode) {
    switch (mode) {
    case InterruptMode::Ready: return "msix-configured";
    case InterruptMode::CapabilityMissing: return "msix-capability-missing";
    // kIOReturnUnsupported here normally means vectors were already resolved
    // as MSI. IOPCIDevice::resetNubState cannot undo that first allocation;
    // only a boot that configures MSI-X before any specifier read recovers.
    case InterruptMode::ConfigureRefused: return "msix-configure-refused";
    case InterruptMode::NoMSIXSource: return "msix-source-missing";
    case InterruptMode::VectorOutsideTable: return "msix-controller-vector-outside-table";
    case InterruptMode::TableOutsideBAR: return "msix-table-outside-mapped-bar";
    }
    return "msix-unknown";
}
// MSI-X Message Control: bits 10:0 table size minus one, 14 function mask, 15 enable.
inline uint32_t msixTableSize(uint16_t control) { return (control & 0x7ffu) + 1; }
inline bool msixEnabledUnmasked(uint16_t control) { return (control & 0xc000u) == 0x8000u; }
inline bool msiEnabled(uint16_t control) { return (control & 1u) != 0; }
// IOPCIFamily-726 allocates one vector with msiPhysVectors=numVectors, so the
// vector is not shared. Its enableVector/disableVectorHard then index the
// MSI-X table with the controller-wide vector number from the specifier, not
// the per-device entry. Accept only numbers whose stray mask write stays inside
// the table; entry zero itself is checked after the first enable.
inline bool controllerVectorInTable(uint32_t controllerVector, uint16_t control) {
    return controllerVector < msixTableSize(control);
}
// MSI-X Table Offset/BIR register (capability + 4). Entry zero vector control
// must be readable through the already mapped BAR0 for the read-only check.
inline bool tableEntryZeroInBar0(uint32_t tableRegister, uint16_t control, uint64_t barLength) {
    if (tableRegister & 7u) return false;
    const uint64_t offset = tableRegister & ~7u;
    const uint64_t bytes = uint64_t(msixTableSize(control)) * 16u;
    return offset <= barLength && barLength - offset >= bytes;
}
inline uint64_t tableEntryZeroControl(uint32_t tableRegister) { return (tableRegister & ~7u) + 12u; }
inline bool vectorMasked(uint32_t vectorControl) { return (vectorControl & 1u) != 0; }
}
