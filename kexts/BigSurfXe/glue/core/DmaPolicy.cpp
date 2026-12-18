// SPDX-License-Identifier: MIT
#include "DmaPolicy.hpp"

namespace bsxe {

namespace {
DmaDecision refuse(DmaReason why, uint64_t base) { return {DmaMode::Refuse, kRcDmaRefused, why, base}; }
}  // namespace

DmaDecision decideDma(const DmaInputs &in) {
    uint64_t base = 0;
    if (in.dmarValid && in.dmar && in.dmar->gfxUnit >= 0) base = in.dmar->units[in.dmar->gfxUnit].base;
    if (in.deviceMapper) {
        if (in.force == DmaForce::Identity) return refuse(DmaReason::ForcedMismatch, base);
        return {DmaMode::DeviceMapped, 0, DmaReason::Mapper, base};
    }
    if (in.force == DmaForce::Mapped) return refuse(DmaReason::ForcedMismatch, base);
    if (in.systemMapper != SystemMapper::None) return refuse(DmaReason::SystemMapperSet, base);
    if (in.iommuParent) return refuse(DmaReason::IommuParent, base);
    if (!in.dmarValid || !in.dmar) return refuse(DmaReason::NoDmar, 0);
    if (in.dmar->gfxUnit < 0) return refuse(DmaReason::NoGfxUnit, 0);
    if (!in.gstsRead) return refuse(DmaReason::GstsUnread, base);
    if (in.gsts & kDmarGstsTes) return refuse(DmaReason::TranslationOn, base);
    return {DmaMode::QualifiedIdentity, 0, DmaReason::Identity, base};
}

const char *dmaModeName(DmaMode m) {
    switch (m) {
    case DmaMode::Refuse: return "refuse";
    case DmaMode::DeviceMapped: return "mapped";
    case DmaMode::QualifiedIdentity: return "identity";
    }
    return "refuse";
}

const char *dmaReasonName(DmaReason r) {
    switch (r) {
    case DmaReason::Mapper: return "mapper";
    case DmaReason::Identity: return "identity";
    case DmaReason::ForcedMismatch: return "forced-mismatch";
    case DmaReason::SystemMapperSet: return "system-mapper";
    case DmaReason::IommuParent: return "iommu-parent";
    case DmaReason::NoDmar: return "no-dmar";
    case DmaReason::NoGfxUnit: return "no-gfx-unit";
    case DmaReason::GstsUnread: return "gsts-unread";
    case DmaReason::TranslationOn: return "tes-set";
    }
    return "unknown";
}

bool parseDmaForce(const char *value, DmaForce &out) {
    if (!value || !value[0]) { out = DmaForce::Auto; return true; }
    if (strEq(value, "mapped")) { out = DmaForce::Mapped; return true; }
    if (strEq(value, "identity")) { out = DmaForce::Identity; return true; }
    return false;
}

}  // namespace bsxe
