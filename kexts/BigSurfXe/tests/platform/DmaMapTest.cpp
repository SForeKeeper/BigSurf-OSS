// SPDX-License-Identifier: MIT
// Host suite platform/dma-map (AUDIT-OV F-03). Compiles glue/xnu/platform/bsxe_dma.cpp unchanged against the IOKit
// stand-ins in tests/platform/stubs and drives nmx_xnu_dma_map/unmap in the three policy modes. The fake mapper
// gives each descriptor one contiguous IOVA run, as IOMapper::iovmMapMemory does; the fake IODMACommand generates
// segments of at most fMaxSegmentSize. Every gen64IOVMSegments and mapToPhysicalAddress call is counted: a
// device-mapped map of an N-page range must cost one segment call and no reverse lookups (before F-03: N of each).
// Prints the suite JSON ({"PASS", "FAIL"}).
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "bsxe_platform.hpp"
#include "nmx_xnu.h"

extern "C" void bsxe_dma_set_policy(int mode);

namespace {

unsigned checks = 0, failures = 0;
#define CHECK(c)                                                                                  \
    do {                                                                                          \
        ++checks;                                                                                 \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; }     \
    } while (0)

struct Counts {
    unsigned gen = 0, reverse = 0, liveMd = 0, liveCmd = 0, liveMaps = 0;
} gCount;

uint64_t gNextIova = 0x100000000ull;  // the fake mapper's IOVA allocator
uint64_t gIovaOverride = 0;           // non-zero: the next mapping lands here (out-of-mask cases)
uint64_t gSplitAt = 0;                // non-zero: segments end at this offset (a split mapping)

// The runs the fake mapper has handed out (IOVA -> CPU address), so a reverse lookup answers like IOMapper's.
struct Run {
    uint64_t iova, pa, len;
} gRuns[8];

class FakeMapper : public IOMapper {
public:
    uint64_t mapToPhysicalAddress(uint64_t iova) override {
        ++gCount.reverse;
        for (const Run &r : gRuns)
            if (r.len && iova >= r.iova && iova - r.iova < r.len) return r.pa + (iova - r.iova);
        return 0;
    }
};

IOPCIDevice gPci;

}  // namespace

IOMapper *IOMapper::gSystem = nullptr;
IOMapper *IOMapper::copyMapperForDevice(IOService *device) {
    return device == &gPci ? new FakeMapper : nullptr;
}

IOMemoryDescriptor *IOMemoryDescriptor::withPhysicalAddress(IOPhysicalAddress pa, IOByteCount len, unsigned) {
    IOMemoryDescriptor *md = new IOMemoryDescriptor;
    md->pa = pa;
    md->len = len;
    ++gCount.liveMd;
    return md;
}
IOMemoryDescriptor::~IOMemoryDescriptor() { --gCount.liveMd; }

bool kIODMACommandOutputHost64(IODMACommand *, IODMACommand::Segment64, void *, UInt32) { return true; }

IODMACommand *IODMACommand::withSpecification(SegmentFunction, const SegmentOptions *spec, MappingOptions,
                                              IOMapper *mapper, void *) {
    IODMACommand *cmd = new IODMACommand;
    cmd->spec = *spec;
    cmd->mapper = mapper;
    ++gCount.liveCmd;
    return cmd;
}
IODMACommand::~IODMACommand() { --gCount.liveCmd; }

IOReturn IODMACommand::setMemoryDescriptor(const IOMemoryDescriptor *d, bool) {
    md = const_cast<IOMemoryDescriptor *>(d);
    iova = gIovaOverride ? gIovaOverride : gNextIova;
    gIovaOverride = 0;
    gNextIova += md->len + 0x1000;  // a guard page between runs
    for (Run &r : gRuns)
        if (!r.len) {
            r = Run{iova, md->pa, md->len};
            break;
        }
    return kIOReturnSuccess;
}
IOReturn IODMACommand::clearMemoryDescriptor(bool) {
    for (Run &r : gRuns)
        if (md && r.len && r.iova == iova) r = Run{};
    md = nullptr;
    return kIOReturnSuccess;
}
IOReturn IODMACommand::gen64IOVMSegments(UInt64 *offset, Segment64 *segments, UInt32 *numSegments) {
    ++gCount.gen;
    if (!md || *offset >= md->len || *numSegments < 1) return kIOReturnError;
    uint64_t n = md->len - *offset;
    if (spec.fMaxSegmentSize && n > spec.fMaxSegmentSize) n = spec.fMaxSegmentSize;
    if (gSplitAt && *offset < gSplitAt && *offset + n > gSplitAt) n = gSplitAt - *offset;
    segments[0].fIOVMAddr = iova + *offset;
    segments[0].fLength = n;
    *offset += n;
    *numSegments = 1;
    return kIOReturnSuccess;
}

void *IOMalloc(size_t size) {
    ++gCount.liveMaps;
    return malloc(size);
}
void IOFree(void *p, size_t) {
    --gCount.liveMaps;
    free(p);
}

// The rest of the platform layer bsxe_dma.cpp links against.
extern "C" void bsxe_log_v1(const char *, int, const char *) {}
namespace bsxe {
IOPCIDevice *pciBound() { return &gPci; }
bool readPhys32Uc(uint64_t, uint32_t *value) {
    *value = 0;
    return true;
}
}  // namespace bsxe

namespace {

constexpr uint64_t kPg = 4096;
constexpr uint64_t kMask46 = (1ull << 46) - 1;

void deviceMapped() {
    using namespace bsxe;
    CHECK(dmaQualifyAndSet(&gPci, DmaForce::Mapped).mode == DmaMode::DeviceMapped);
    CHECK(nmx_xnu_iommu_active() == 1);

    // F-03 acceptance: one 512-page BO, one segment call, no reverse lookups, one IOVA run.
    gCount.gen = gCount.reverse = 0;
    uint64_t dma = 0;
    void *h = nullptr;
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, 512 * kPg, kMask46, &dma, &h) == 0);
    CHECK(gCount.gen == 1);
    CHECK(gCount.reverse == 0);
    CHECK(h != nullptr && (dma & (kPg - 1)) == 0);
    fprintf(stderr, "dma-map 512 pages: gen64IOVMSegments=%u mapToPhysicalAddress=%u\n", gCount.gen, gCount.reverse);
    nmx_xnu_dma_unmap(h);
    CHECK(gCount.liveMd == 0 && gCount.liveCmd == 0 && gCount.liveMaps == 0);

    // an unaligned range: the device address keeps the offset into the first page; the run covers both pages
    gCount.gen = 0;
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000ff0, 0x20, kMask46, &dma, &h) == 0);
    CHECK(gCount.gen == 1 && (dma & (kPg - 1)) == 0xff0);
    nmx_xnu_dma_unmap(h);

    // a run that ends above the caller's mask is refused, never bounced; nothing leaks
    gIovaOverride = (1ull << 32) - 2 * kPg;
    h = reinterpret_cast<void *>(1);
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, 4 * kPg, 0xffffffffull, &dma, &h) == EFBIG);
    CHECK(h == nullptr);
    CHECK(gCount.liveMd == 0 && gCount.liveCmd == 0 && gCount.liveMaps == 0);
    // the 46-bit device mask applies even when the caller asks for 64 bits
    gIovaOverride = 1ull << 46;
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, kPg, ~0ull, &dma, &h) == EFBIG);
    // a mapping split into two runs cannot be handed out as one device address
    gSplitAt = 2 * kPg;
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, 4 * kPg, kMask46, &dma, &h) == EFBIG);
    gSplitAt = 0;
    CHECK(gCount.liveMd == 0 && gCount.liveCmd == 0 && gCount.liveMaps == 0);

    // argument and binding checks ahead of the policy
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, 0, kMask46, &dma, &h) == EFBIG);
    CHECK(nmx_xnu_dma_map(&gPci, ~0ull - 10, 0x100, kMask46, &dma, &h) == EFBIG);
    IOPCIDevice other;
    CHECK(nmx_xnu_dma_map(&other, 0x40000000, kPg, kMask46, &dma, &h) == ENODEV);
}

void identityAndRefuse() {
    using namespace bsxe;
    uint64_t dma = 0;
    void *h = nullptr;
    bsxe_dma_set_policy(2);
    CHECK(dmaPolicy() == DmaMode::QualifiedIdentity && nmx_xnu_iommu_active() == 0);
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, kPg, kMask46, &dma, &h) == 0 && dma == 0x40000000 && h == nullptr);
    CHECK(nmx_xnu_dma_map(&gPci, kMask46, 2, kMask46, &dma, &h) == EFBIG);
    bsxe_dma_set_policy(0);
    CHECK(dmaPolicy() == DmaMode::Refuse);
    CHECK(nmx_xnu_dma_map(&gPci, 0x40000000, kPg, kMask46, &dma, &h) == ENODEV);
    bsxe_dma_set_policy(1);  // device-mapped without a mapper (released by the refuse above) stays refused
    CHECK(dmaPolicy() == DmaMode::Refuse);
}

}  // namespace

int main() {
    deviceMapped();
    identityAndRefuse();
    printf("{\"PASS\": %u, \"FAIL\": %u}\n", checks - failures, failures);
    return failures ? 1 : 0;
}
