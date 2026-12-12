// SPDX-License-Identifier: MIT
#pragma once
#include <stddef.h>
#include <stdint.h>

// DMA qualification for GFX0 (00:02.0). Ported from Lane D's qualified
// identity policy (kexts/BigSurfXe/glue/core/DmaPolicy.{hpp,cpp} and Dmar.
// {hpp,cpp}, MIT; inputs gathered as in glue/xnu/platform/bsxe_dma.cpp).
// Identity is never inferred from "no IOMapper": it additionally needs no
// system mapper, no iommu-parent, a valid DMAR whose DRHD names 00:02.0, and a
// read-only GSTS of that unit with TES (translation enable) clear.
namespace BigSurfGpu {
constexpr unsigned dmarMaxUnits = 8;
constexpr uint32_t dmarGstsOffset = 0x1c;
constexpr uint32_t dmarGstsTes = 1U << 31;

struct DmarUnit {
    uint64_t base;
    uint16_t segment;
    uint8_t flags;   // bit 0 INCLUDE_PCI_ALL
    unsigned scopes; // device scope entries
    bool gfx;        // explicit endpoint scope 00:02.0 on segment 0
};
struct DmarInfo {
    uint8_t hostAddressWidth;
    uint8_t flags;
    unsigned unitCount, structureCount;
    DmarUnit units[dmarMaxUnits];
    int gfxUnit; // index into units, -1 if none
};
// False for a malformed table: bad signature/length/checksum, an overrunning
// structure or scope, a DRHD under 16 bytes, a scope under 6 bytes or with an
// odd path, or more than one DRHD (or scope) claiming 00:02.0.
bool parseDmar(const uint8_t *table, size_t bytes, DmarInfo &out);

enum class DmaChoice : uint8_t { Refuse, DeviceMapped, QualifiedIdentity };
// IOMapper::gSystem as Lane D classifies it: 0 none, 1 unknown, low bits
// set pending, otherwise a live system mapper.
enum class SystemMapper : uint8_t { None, Unknown, Pending, Live };
enum class DmaReason : uint8_t {
    Mapper, Identity, SystemMapperSet, IommuParent, NoDmar, NoGfxUnit, GstsUnread, TranslationOn
};
struct DmaInputs {
    bool deviceMapper=false;
    SystemMapper systemMapper=SystemMapper::Unknown;
    bool iommuParent=false;
    bool dmarValid=false;
    const DmarInfo *dmar=nullptr; // required when dmarValid
    bool gstsRead=false;
    uint32_t gsts=0;
};
struct DmaDecision {
    DmaChoice choice=DmaChoice::Refuse;
    DmaReason reason=DmaReason::NoDmar;
    uint64_t gfxUnitBase=0;
    uint32_t gsts=0;
};
// A device mapper always wins: its translations are used and checked per page.
DmaDecision decideDma(const DmaInputs &);
const char *dmaChoiceName(DmaChoice);
const char *dmaReasonName(DmaReason);
}

#ifndef BIGSURF_GPU_DMA_HOST
class IOPCIDevice;
namespace BigSurfGpu {
// Sleepable, outside every workloop gate. Gathers the inputs from IOKit and the
// ACPI DMAR, then reads only the GFX unit's GSTS through a temporary UC,
// read-only mapping. Never writes a VT-d register.
DmaDecision qualifyDma(IOPCIDevice *);
}
#endif
