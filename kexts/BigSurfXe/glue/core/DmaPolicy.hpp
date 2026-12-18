// SPDX-License-Identifier: MIT
// DMA policy decision for stage 2a (glue-plan.md §4.1, PLAN.md D22). The result is handed to
// bsxe_dma_set_policy(): 0 refuse, 1 device-mapped, 2 qualified identity.
#ifndef BSXE_DMAPOLICY_HPP
#define BSXE_DMAPOLICY_HPP

#include "Core.hpp"
#include "Dmar.hpp"

namespace bsxe {

enum class DmaMode : uint8_t { Refuse = 0, DeviceMapped = 1, QualifiedIdentity = 2 };
enum class DmaForce : uint8_t { Auto, Mapped, Identity };  // xe.dma tunable: unset, "mapped", "identity"
// IOMapper::gSystem as WTL classifies it (xg_dma.cpp:50-61): 0 none, 1 unknown, 2 pending, else live.
enum class SystemMapper : uint8_t { None = 0, Unknown = 1, Pending = 2, Live = 3 };

enum class DmaReason : uint8_t {
    Mapper,          // copyMapperForDevice(GFX0) returned a mapper
    Identity,        // all identity qualifications held
    ForcedMismatch,  // xe.dma forced a mode that is not available
    SystemMapperSet, // gSystem not None
    IommuParent,     // GFX0 has iommu-parent
    NoDmar,          // DMAR missing or malformed
    NoGfxUnit,       // no DRHD with scope 00:02.0
    GstsUnread,      // GSTS could not be read
    TranslationOn,   // GSTS.TES = 1
};

struct DmaInputs {
    bool deviceMapper;
    SystemMapper systemMapper;
    bool iommuParent;
    bool dmarValid;        // parseDmar returned 0
    const DmarInfo *dmar;  // required when dmarValid
    bool gstsRead;
    uint32_t gsts;         // GSTS of the GFX unit (base + 0x1c), read-only UC mapping
    DmaForce force;
};

struct DmaDecision {
    DmaMode mode;
    int32_t rc;   // 0 or kRcDmaRefused
    DmaReason reason;
    uint64_t gfxUnitBase;  // 0 if none
};

DmaDecision decideDma(const DmaInputs &in);
const char *dmaModeName(DmaMode m);      // "refuse", "mapped", "identity"
const char *dmaReasonName(DmaReason r);
// Parses the xe.dma value: null/"" → Auto, "mapped", "identity"; anything else → false.
bool parseDmaForce(const char *value, DmaForce &out);

}  // namespace bsxe

#endif
