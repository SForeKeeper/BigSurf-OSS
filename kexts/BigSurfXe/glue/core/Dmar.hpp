// SPDX-License-Identifier: MIT
// DMAR (ACPI DMA remapping table) parser: finds the DRHD unit whose device scope names 00:02.0
// (glue-plan.md §4.1 step 2.3). Input is the raw table from IOACPIPlatformExpert "ACPI Tables" → "DMAR".
#ifndef BSXE_DMAR_HPP
#define BSXE_DMAR_HPP

#include "Core.hpp"

namespace bsxe {

constexpr size_t kDmarHeaderBytes = 48;
constexpr unsigned kDmarMaxUnits = 8;
constexpr uint32_t kDmarGstsOffset = 0x1c;
constexpr uint32_t kDmarGstsTes = 1u << 31;

struct DmarUnit {
    uint64_t base;
    uint16_t segment;
    uint8_t flags;      // bit 0 INCLUDE_PCI_ALL
    unsigned scopes;    // device scope entries
    bool gfx;           // explicit endpoint scope 00:02.0 on segment 0
};

struct DmarInfo {
    uint8_t hostAddressWidth;  // HAW field + 1 = address bits
    uint8_t flags;             // bit 0 INTR_REMAP, bit 2 DMA_CTRL_PLATFORM_OPT_IN
    unsigned unitCount;        // DRHD units (only the first kDmarMaxUnits are recorded)
    unsigned structureCount;   // all remapping structures
    DmarUnit units[kDmarMaxUnits];
    int gfxUnit;               // index into units, -1 if none
};

// Returns 0, or -kEINVAL for a malformed table (bad signature/length/checksum, a structure or scope that
// overruns its parent, a DRHD shorter than 16 bytes, a scope shorter than 6 bytes or with an odd path, or
// more than one DRHD claiming 00:02.0).
int parseDmar(const uint8_t *table, size_t size, DmarInfo &out);

}  // namespace bsxe

#endif
