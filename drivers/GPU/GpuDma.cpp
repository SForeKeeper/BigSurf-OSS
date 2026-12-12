// SPDX-License-Identifier: MIT
#include "GpuDma.hpp"
#ifndef BIGSURF_GPU_DMA_HOST
#include <IOKit/IOMapper.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#endif

namespace BigSurfGpu {
namespace {
uint16_t le16(const uint8_t *p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t(le32(p + 4)) << 32); }
constexpr uint32_t headerBytes = 48;
DmaDecision refuse(DmaReason why, uint64_t base, uint32_t gsts = 0) {
    return {DmaChoice::Refuse, why, base, gsts};
}
}
bool parseDmar(const uint8_t *t, size_t size, DmarInfo &out) {
    out = DmarInfo{};
    out.gfxUnit = -1;
    if (!t || size < headerBytes) return false;
    if (t[0] != 'D' || t[1] != 'M' || t[2] != 'A' || t[3] != 'R') return false;
    const uint32_t length = le32(t + 4);
    if (length < headerBytes || length > size) return false;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < length; ++i) sum = uint8_t(sum + t[i]);
    if (sum) return false;
    out.hostAddressWidth = t[36];
    out.flags = t[37];
    uint32_t off = headerBytes;
    while (off < length) {
        if (length - off < 4) return false;
        const uint16_t type = le16(t + off), slen = le16(t + off + 2);
        if (slen < 4 || slen > length - off) return false;
        ++out.structureCount;
        if (type == 0) { // DRHD
            if (slen < 16) return false;
            DmarUnit u{};
            u.flags = t[off + 4];
            u.segment = le16(t + off + 6);
            u.base = le64(t + off + 8);
            const uint32_t end = off + slen;
            for (uint32_t s = off + 16; s < end;) {
                if (end - s < 2) return false;
                const uint8_t scope = t[s], sl = t[s + 1];
                if (sl < 6 || sl > end - s || ((sl - 6) & 1)) return false;
                ++u.scopes;
                // Endpoint, bus 0, one path entry: device 2, function 0.
                if (scope == 1 && u.segment == 0 && t[s + 5] == 0 && sl == 8 &&
                    t[s + 6] == 2 && t[s + 7] == 0) {
                    if (u.gfx) return false;
                    u.gfx = true;
                }
                s += sl;
            }
            if (u.gfx) {
                if (out.gfxUnit >= 0) return false;
                if (out.unitCount < dmarMaxUnits) out.gfxUnit = int(out.unitCount);
            }
            if (out.unitCount < dmarMaxUnits) out.units[out.unitCount] = u;
            ++out.unitCount;
        }
        off += slen;
    }
    return true;
}
DmaDecision decideDma(const DmaInputs &in) {
    uint64_t base = 0;
    if (in.dmarValid && in.dmar && in.dmar->gfxUnit >= 0) base = in.dmar->units[in.dmar->gfxUnit].base;
    if (in.deviceMapper) return {DmaChoice::DeviceMapped, DmaReason::Mapper, base, 0};
    if (in.systemMapper != SystemMapper::None) return refuse(DmaReason::SystemMapperSet, base);
    if (in.iommuParent) return refuse(DmaReason::IommuParent, base);
    if (!in.dmarValid || !in.dmar) return refuse(DmaReason::NoDmar, 0);
    if (in.dmar->gfxUnit < 0) return refuse(DmaReason::NoGfxUnit, 0);
    if (!in.gstsRead) return refuse(DmaReason::GstsUnread, base);
    if (in.gsts & dmarGstsTes) return refuse(DmaReason::TranslationOn, base, in.gsts);
    return {DmaChoice::QualifiedIdentity, DmaReason::Identity, base, in.gsts};
}
const char *dmaChoiceName(DmaChoice c) {
    switch (c) {
    case DmaChoice::DeviceMapped: return "mapped";
    case DmaChoice::QualifiedIdentity: return "identity";
    default: return "refuse";
    }
}
const char *dmaReasonName(DmaReason r) {
    switch (r) {
    case DmaReason::Mapper: return "mapper";
    case DmaReason::Identity: return "identity";
    case DmaReason::SystemMapperSet: return "system-mapper";
    case DmaReason::IommuParent: return "iommu-parent";
    case DmaReason::NoDmar: return "no-dmar";
    case DmaReason::NoGfxUnit: return "no-gfx-unit";
    case DmaReason::GstsUnread: return "gsts-unread";
    case DmaReason::TranslationOn: return "tes-set";
    }
    return "unknown";
}

#ifndef BIGSURF_GPU_DMA_HOST
namespace {
SystemMapper classifySystemMapper() {
    // Read only; never waits for the system mapper to appear.
    const auto v = reinterpret_cast<uintptr_t>(IOMapper::gSystem);
    if (v == 0) return SystemMapper::None;
    if (v == 1) return SystemMapper::Unknown;
    if (v & 3) return SystemMapper::Pending;
    return SystemMapper::Live;
}
bool insideBar(IOPCIDevice *device, unsigned bar, uint64_t address) {
    auto memory = device->getDeviceMemoryWithRegister(bar);
    if (!memory) return false;
    IOByteCount contiguous = 0;
    const uint64_t base = memory->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    return base && address >= base && address - base < memory->getLength();
}
bool readGsts(IOPCIDevice *device, uint64_t unit, uint32_t &value) {
    value = 0;
    const uint64_t address = unit + dmarGstsOffset;
    // A VT-d unit is a chipset register page, never this GPU's BAR0/BAR2.
    if (!unit || (unit & 4095) || address < unit || insideBar(device, kIOPCIConfigBaseAddress0, address) ||
        insideBar(device, kIOPCIConfigBaseAddress2, address)) return false;
    auto descriptor = IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress(unit), 4096, kIODirectionIn);
    if (!descriptor) return false;
    auto map = descriptor->map(kIOMapInhibitCache | kIOMapReadOnly);
    descriptor->release();
    if (!map) return false;
    const auto va = map->getVirtualAddress();
    if (va) value = *reinterpret_cast<const volatile uint32_t *>(va + dmarGstsOffset);
    map->release();
    return va != 0;
}
}
DmaDecision qualifyDma(IOPCIDevice *device) {
    if (!device) return refuse(DmaReason::NoDmar, 0);
    DmaInputs in;
    DmarInfo dmar;
    in.systemMapper = classifySystemMapper();
    auto mapper = IOMapper::copyMapperForDevice(device);
    in.deviceMapper = mapper != nullptr;
    if (mapper) mapper->release();
    auto parent = device->copyProperty("iommu-parent");
    in.iommuParent = parent != nullptr;
    if (parent) parent->release();
    auto platform = IOService::getPlatform();
    auto tablesObject = platform ? platform->copyProperty("ACPI Tables") : nullptr;
    auto tables = OSDynamicCast(OSDictionary, tablesObject);
    auto raw = tables ? OSDynamicCast(OSData, tables->getObject("DMAR")) : nullptr;
    if (raw && parseDmar(static_cast<const uint8_t *>(raw->getBytesNoCopy()), raw->getLength(), dmar)) {
        in.dmarValid = true;
        in.dmar = &dmar;
        // Only the unknown-mapper case reads hardware: a mapper wins anyway.
        if (!in.deviceMapper && dmar.gfxUnit >= 0)
            in.gstsRead = readGsts(device, dmar.units[dmar.gfxUnit].base, in.gsts);
    }
    if (tablesObject) tablesObject->release();
    return decideDma(in);
}
#endif
}
