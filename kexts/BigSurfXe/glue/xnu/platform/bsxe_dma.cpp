// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
/*
 * Device-visible (DMA) addresses for the port, through IODMACommand, so the address a GPU is given is correct
 * whether or not the system's IOMMU (VT-d / AMD-Vi, xnu's IOMapper) is active. Compiled with Apple's headers only.
 *
 * Derived from NullMoth gpu-port xkpi/xnu/nmx_dma.cpp (d96eaca with the NullMoth-Xe series applied; vendored
 * unchanged at kexts/BigSurfXe/shim/nullmoth/xnu/nmx_dma.cpp, Required Notice in kexts/BigSurfXe/NOTICE). It
 * replaces that file whole (PLAN.md D6). BigSurf changes (PLAN.md D22, §5.4 E-SHIM-DMA; glue-plan §4.1-4.2):
 *  - one policy, set once by stage 2a with bsxe_dma_set_policy(): 0 refuse (the default), 1 device-mapped,
 *    2 qualified identity. Identity is never inferred from "no IOMapper": it needs the read-only GSTS.TES = 0
 *    qualification of the DMAR GFX unit (dmaQualifyAndSet), because absence of a mapper is not qualification;
 *  - device-mapped uses GFX0's own mapper (IOMapper::copyMapperForDevice), not IOMapper::gSystem;
 *  - every address is bounded by the 46-bit Xe2 mask as well as the caller's: refused, never bounced;
 *  - a mapped range is one IODMACommand mapping, generated as one segment: the caller is handed a single device
 *    address, so the whole range must be one IOVA run, and that run must end inside the mask (AUDIT-OV F-03: the
 *    mapper's own translation is trusted; no per-page segments or reverse lookups);
 *  - nmx_xnu_iommu_active() answers "not identity", so LinuxKPI's bus_dma_id_mapped shortcut
 *    (bsdcompat/src/nmx_busdma.c:115) can never bypass the policy.
 */
#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <sys/errno.h>

#include "nmx_xnu.h"
#include "bsxe_hooks.h"
#include "bsxe_platform.hpp"

namespace bsxe {
namespace {

constexpr uint64_t kPage = 4096;

struct DmaState {
    int mode;               // DmaMode; __atomic accessed
    IOMapper *mapper;       // retained; device-mapped mode only
};

DmaState gDma;

struct DmaMap {
    IODMACommand *cmd;
    IOMemoryDescriptor *md;
};

uint64_t effectiveMask(uint64_t dmaMask) {
    uint64_t m = dmaMask ? dmaMask : ~0ULL;
    return m < kDmaMask46 ? m : kDmaMask46;
}

uint8_t maskBits(uint64_t mask) {
    uint8_t bits = 0;
    while (bits < 64 && (mask >> bits)) ++bits;
    return bits;
}

SystemMapper classifySystemMapper() {
    uintptr_t v = reinterpret_cast<uintptr_t>(IOMapper::gSystem);  // read only; never waits (checkForSystemMapper)
    if (v == 0) return SystemMapper::None;
    if (v == 1) return SystemMapper::Unknown;
    if (v & 3) return SystemMapper::Pending;
    return SystemMapper::Live;
}

// Mapped mode: one prepared IODMACommand per range with GFX0's mapper and 46-bit (or narrower) addressing; the
// range is generated in one call as one segment, and its IOVA run must lie inside the mask (never bounced).
int mapThroughMapper(IOMapper *mapper, uint64_t pa, size_t size, uint64_t mask, uint64_t *dma, void **handle) {
    uint64_t base = pa & ~(kPage - 1);
    uint64_t len = ((pa + size + kPage - 1) & ~(kPage - 1)) - base;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(static_cast<IOPhysicalAddress>(base),
                                                                     static_cast<IOByteCount>(len), kIODirectionInOut);
    if (md == nullptr) return ENOMEM;
    IODMACommand::SegmentOptions spec{};
    spec.fStructSize = sizeof(spec);
    spec.fNumAddressBits = maskBits(mask);
    spec.fMaxSegmentSize = len;
    spec.fMaxTransferSize = len;
    spec.fAlignment = spec.fAlignmentLength = spec.fAlignmentInternalSegments = static_cast<uint32_t>(kPage);
    IODMACommand *cmd = IODMACommand::withSpecification(kIODMACommandOutputHost64, &spec, IODMACommand::kMapped,
                                                        mapper, nullptr);
    if (cmd == nullptr) {
        md->release();
        return ENOMEM;
    }
    if (cmd->setMemoryDescriptor(md, true) != kIOReturnSuccess) {
        cmd->release();
        md->release();
        return EFBIG;
    }
    IODMACommand::Segment64 seg{};
    UInt32 nseg = 1;
    UInt64 offset = 0;
    int err = 0;
    if (cmd->gen64IOVMSegments(&offset, &seg, &nseg) != kIOReturnSuccess || nseg != 1 || seg.fLength != len ||
        seg.fIOVMAddr + len - 1 > mask)
        err = EFBIG;   /* split, bounced or out of reach: never handed to the GPU */
    DmaMap *m = err == 0 ? static_cast<DmaMap *>(IOMalloc(sizeof(DmaMap))) : nullptr;
    if (err == 0 && m == nullptr) err = ENOMEM;
    if (err != 0) {
        cmd->clearMemoryDescriptor(true);
        cmd->release();
        md->release();
        return err;
    }
    m->cmd = cmd;
    m->md = md;
    *dma = seg.fIOVMAddr + (pa - base);
    *handle = m;
    return 0;
}

}  // namespace

DmaMode dmaPolicy() { return static_cast<DmaMode>(__atomic_load_n(&gDma.mode, __ATOMIC_ACQUIRE)); }

void dmaGatherInputs(IOPCIDevice *gfx, DmaForce force, DmaInputs &in, DmarInfo &dmar) {
    in = DmaInputs{};
    in.force = force;
    in.systemMapper = classifySystemMapper();
    if (gfx == nullptr) return;
    IOMapper *m = IOMapper::copyMapperForDevice(gfx);
    in.deviceMapper = m != nullptr;
    if (m) m->release();
    OSObject *parent = gfx->copyProperty("iommu-parent");
    in.iommuParent = parent != nullptr;
    if (parent) parent->release();
    IOPlatformExpert *pe = IOService::getPlatform();
    OSObject *tablesObj = pe ? pe->copyProperty("ACPI Tables") : nullptr;
    OSDictionary *tables = OSDynamicCast(OSDictionary, tablesObj);
    OSData *raw = tables ? OSDynamicCast(OSData, tables->getObject("DMAR")) : nullptr;
    if (raw != nullptr &&
        parseDmar(static_cast<const uint8_t *>(raw->getBytesNoCopy()), raw->getLength(), dmar) == 0) {
        in.dmarValid = true;
        in.dmar = &dmar;
        if (dmar.gfxUnit >= 0) {
            uint32_t gsts = 0;
            in.gstsRead = readPhys32Uc(dmar.units[dmar.gfxUnit].base + kDmarGstsOffset, &gsts);
            in.gsts = gsts;
        }
    }
    if (tablesObj) tablesObj->release();
}

DmaDecision dmaQualifyAndSet(IOPCIDevice *gfx, DmaForce force) {
    DmaInputs in;
    DmarInfo dmar;
    dmaGatherInputs(gfx, force, in, dmar);
    DmaDecision d = decideDma(in);
    if (d.mode == DmaMode::DeviceMapped && gfx != nullptr) {
        IOMapper *m = IOMapper::copyMapperForDevice(gfx);
        IOMapper *old = gDma.mapper;
        gDma.mapper = m;   /* reference kept for the mode's lifetime */
        if (old) old->release();
        if (m == nullptr) {
            d.mode = DmaMode::Refuse;
            d.rc = kRcDmaRefused;
        }
    }
    bsxe_dma_set_policy(static_cast<int>(d.mode));
    return d;
}

}  // namespace bsxe

using namespace bsxe;

/* 0 refuse, 1 device-mapped (needs dmaQualifyAndSet to have taken GFX0's mapper), 2 qualified identity */
extern "C" void bsxe_dma_set_policy(int mode)
{
    if (mode == static_cast<int>(DmaMode::DeviceMapped) && gDma.mapper == nullptr)
        mode = static_cast<int>(DmaMode::Refuse);
    if (mode != static_cast<int>(DmaMode::DeviceMapped) && mode != static_cast<int>(DmaMode::QualifiedIdentity))
        mode = static_cast<int>(DmaMode::Refuse);
    __atomic_store_n(&gDma.mode, mode, __ATOMIC_RELEASE);   /* published before any stage maps */
    if (mode == static_cast<int>(DmaMode::Refuse) && gDma.mapper != nullptr) {
        /* agy review 4, F-07: the mapper reference lives as long as the mode; refuseDma/platform teardown end it */
        IOMapper *old = gDma.mapper;
        gDma.mapper = nullptr;
        old->release();
    }
    char pairs[32];
    Text t(pairs, sizeof pairs);
    t.put("dma-mode="); t.put(dmaModeName(static_cast<DmaMode>(mode)));
    bsxe_log_v1("step", 0, pairs);
}

/* "not identity": the shim then always asks nmx_xnu_dma_map, which applies the policy */
extern "C" int nmx_xnu_iommu_active(void)
{
    return dmaPolicy() != DmaMode::QualifiedIdentity;
}

extern "C" int nmx_xnu_dma_map(void *pci, uint64_t pa, size_t size, uint64_t dma_mask, uint64_t *dma_addr, void **handle)
{
    *handle = nullptr;
    if (size == 0 || pa + size < pa)
        return EFBIG;
    if (pci == nullptr || pci != pciBound())
        return ENODEV;
    uint64_t mask = effectiveMask(dma_mask);
    switch (dmaPolicy()) {
    case DmaMode::QualifiedIdentity:
        if (pa + size - 1 > mask)
            return EFBIG;     /* beyond what the device can address; nothing is bounced */
        *dma_addr = pa;
        return 0;
    case DmaMode::DeviceMapped:
        if (gDma.mapper == nullptr)
            return ENODEV;
        return mapThroughMapper(gDma.mapper, pa, size, mask, dma_addr, handle);
    default:
        return ENODEV;        /* no qualified DMA mode (-1005 at the stage level) */
    }
}

extern "C" void nmx_xnu_dma_unmap(void *handle)
{
    DmaMap *m = static_cast<DmaMap *>(handle);
    if (m == nullptr)
        return;
    m->cmd->clearMemoryDescriptor(true);
    m->cmd->release();
    m->md->release();
    IOFree(m, sizeof(*m));
}
