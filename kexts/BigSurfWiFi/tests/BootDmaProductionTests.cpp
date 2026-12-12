// SPDX-License-Identifier: BSD-3-Clause
// Exercises production BootDma::allocate(), prepareFirmware(), preparePnvm(),
// and release() across repeated boot cycles. Simulates in-place BE201 firmware
// mutation of DRAM/paging/PNVM buffers (including page-padding tails) during
// Boot #1 and verifies Boot #2 reuses the exact DMA mappings with zero new
// allocations while restoring pristine image bytes and zeroed tails.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <vector>

using IOReturn = int;
using UInt32 = uint32_t;
using UInt64 = uint64_t;
using task_t = void *;
static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr uint32_t kIODirectionInOut = 0x3;
static constexpr uint32_t kIOMemoryPhysicallyContiguous = 0x10;
static task_t kernel_task = nullptr;

static unsigned gBufferAllocations = 0;
static uint64_t gNextBusAddress = 0x10000000ULL;

static void *IOMalloc(size_t size) { return std::malloc(size); }
static void IOFree(void *ptr, size_t) { std::free(ptr); }

static uint64_t readLe64(const void *bytes, size_t offset) {
    uint64_t value = 0;
    std::memcpy(&value, static_cast<const uint8_t *>(bytes) + offset, sizeof(value));
    return value;
}
static uint32_t readLe32(const void *bytes, size_t offset) {
    uint32_t value = 0;
    std::memcpy(&value, static_cast<const uint8_t *>(bytes) + offset, sizeof(value));
    return value;
}
static void OSWriteLittleInt16(void *bytes, size_t offset, uint16_t value) {
    std::memcpy(static_cast<uint8_t *>(bytes) + offset, &value, sizeof(value));
}
static void OSWriteLittleInt32(void *bytes, size_t offset, uint32_t value) {
    std::memcpy(static_cast<uint8_t *>(bytes) + offset, &value, sizeof(value));
}
static void OSWriteLittleInt64(void *bytes, size_t offset, uint64_t value) {
    std::memcpy(static_cast<uint8_t *>(bytes) + offset, &value, sizeof(value));
}

class IOMapper {};

class IOBufferMemoryDescriptor {
    std::vector<uint8_t> storage;
    uint64_t baseBus = 0;
    explicit IOBufferMemoryDescriptor(size_t bytes) : storage(bytes) {
        ++gBufferAllocations;
        uint64_t alignment = 4096;
        while (alignment < bytes && alignment < (2ULL << 20)) alignment <<= 1;
        gNextBusAddress = (gNextBusAddress + alignment - 1) & ~(alignment - 1);
        baseBus = gNextBusAddress;
        gNextBusAddress += (bytes + 4095) & ~size_t(4095);
    }
public:
    static IOBufferMemoryDescriptor *withCapacity(size_t bytes, uint32_t) {
        return new IOBufferMemoryDescriptor(bytes);
    }
    static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(task_t, uint32_t, size_t bytes, uint64_t) {
        return new IOBufferMemoryDescriptor(bytes);
    }
    static IOBufferMemoryDescriptor *inTaskWithOptions(task_t, uint32_t, size_t bytes, size_t) {
        return new IOBufferMemoryDescriptor(bytes);
    }
    void *getBytesNoCopy() { return storage.data(); }
    size_t capacity() const { return storage.size(); }
    uint64_t busAddress() const { return baseBus; }
    void release() { delete this; }
};

class IODMACommand {
    IOBufferMemoryDescriptor *descriptor = nullptr;
    UInt64 maxSegmentSize = 0;
public:
    enum { OutputHost64 = 1, kMapped = 1 };
    struct Segment64 { UInt64 fIOVMAddr; UInt64 fLength; };
    static IODMACommand *withSpecification(int, uint8_t, UInt64 maxSeg, int, UInt64, UInt32, IOMapper *) {
        auto *cmd = new IODMACommand();
        cmd->maxSegmentSize = maxSeg;
        return cmd;
    }
    IOReturn setMemoryDescriptor(IOBufferMemoryDescriptor *mem) {
        descriptor = mem;
        return kIOReturnSuccess;
    }
    void clearMemoryDescriptor() { descriptor = nullptr; }
    IOReturn gen64IOVMSegments(UInt64 *offset, Segment64 *segment, UInt32 *count) {
        if (!descriptor || !offset || !segment || !count || *count == 0) return -1;
        if (*offset >= descriptor->capacity()) return -1;
        UInt64 remaining = descriptor->capacity() - *offset;
        UInt64 length = remaining < maxSegmentSize ? remaining : maxSegmentSize;
        segment->fIOVMAddr = descriptor->busAddress() + *offset;
        segment->fLength = length;
        *offset += length;
        *count = 1;
        return kIOReturnSuccess;
    }
    void release() { delete this; }
};

#include "../src/BootDma.cpp"

static unsigned checks = 0;
static void check(bool ok, const char *why) {
    ++checks;
    if (!ok) {
        std::fprintf(stderr, "FAIL %s\n", why);
        std::exit(1);
    }
}

static void appendLe32(std::vector<uint8_t> &out, uint32_t value) {
    uint8_t buf[4];
    OSWriteLittleInt32(buf, 0, value);
    out.insert(out.end(), buf, buf + 4);
}

static void appendTlv(std::vector<uint8_t> &out, uint32_t type, const std::vector<uint8_t> &payload) {
    appendLe32(out, type);
    appendLe32(out, static_cast<uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    while (out.size() & 3) out.push_back(0);
}

static std::vector<uint8_t> makePattern(size_t length, uint8_t seed) {
    std::vector<uint8_t> data(length);
    for (size_t i = 0; i < length; ++i)
        data[i] = static_cast<uint8_t>((seed + i * 37 + (i >> 3)) & 0xff);
    return data;
}

static std::vector<uint8_t> makeSection(uint32_t address, const std::vector<uint8_t> &body) {
    std::vector<uint8_t> payload;
    appendLe32(payload, address);
    payload.insert(payload.end(), body.begin(), body.end());
    return payload;
}

static bool matchesWithZeroTail(const be201::DmaRegion &region, const std::vector<uint8_t> &expected) {
    if (!region.data() || region.size < expected.size()) return false;
    const auto *bytes = static_cast<const uint8_t *>(region.data());
    if (std::memcmp(bytes, expected.data(), expected.size()) != 0) return false;
    for (size_t i = expected.size(); i < region.size; ++i)
        if (bytes[i] != 0) return false;
    return true;
}

int main() {
    const uint32_t sku[3] = {0x11112222U, 0x33334444U, 0x55556666U};
    const uint16_t mac = 0x0460, rf = 0x0930;

    // Build a minimal valid BE201 TLV image with non-page-aligned IML, UMAC,
    // LMAC, paging, and 2-chunk PNVM sections so every region has a zero tail.
    const auto imlBody = makePattern(517, 0x11);
    const std::vector<std::vector<uint8_t>> fwBodies = {
        makePattern(311, 0x21),  // group 0 (UMAC -> map 1, slot 0)
        makePattern(4200, 0x22), // group 0 (UMAC -> map 1, slot 1)
        makePattern(777, 0x31),  // group 1 (LMAC -> map 0, slot 0)
        makePattern(100, 0x32),  // group 1 (LMAC -> map 0, slot 1)
        makePattern(1234, 0x41), // group 2 (paging -> map 2, slot 0)
        makePattern(50, 0x42),   // group 2 (paging -> map 2, slot 1)
    };
    const auto pnvmChunk0 = makePattern(300, 0x51);
    const auto pnvmChunk1 = makePattern(450, 0x52);

    std::vector<uint8_t> pnvmBlob;
    {
        std::vector<uint8_t> skuPayload;
        appendLe32(skuPayload, sku[0]);
        appendLe32(skuPayload, sku[1]);
        appendLe32(skuPayload, sku[2]);
        appendTlv(pnvmBlob, 64, skuPayload);

        std::vector<uint8_t> hwPayload(4);
        OSWriteLittleInt16(hwPayload.data(), 0, mac);
        OSWriteLittleInt16(hwPayload.data(), 2, rf);
        appendTlv(pnvmBlob, 58, hwPayload);

        appendTlv(pnvmBlob, 19, makeSection(0x00001000U, pnvmChunk0));
        appendTlv(pnvmBlob, 19, makeSection(0x00002000U, pnvmChunk1));
    }

    std::vector<uint8_t> firmware(88, 0);
    OSWriteLittleInt32(firmware.data(), 4, be201::FirmwareMagic);
    {
        std::vector<uint8_t> version(12, 0);
        OSWriteLittleInt32(version.data(), 0, 107);
        appendTlv(firmware, 36, version);
    }
    appendTlv(firmware, 48, {1, 0, 0, 8}); // ALIVE notification v8
    appendTlv(firmware, 52, imlBody);
    appendTlv(firmware, 19, makeSection(0x00100000U, fwBodies[0]));
    appendTlv(firmware, 19, makeSection(0x00102000U, fwBodies[1]));
    appendTlv(firmware, 19, makeSection(0xffffccccU, {}));
    appendTlv(firmware, 19, makeSection(0x00200000U, fwBodies[2]));
    appendTlv(firmware, 19, makeSection(0x00202000U, fwBodies[3]));
    appendTlv(firmware, 19, makeSection(0xaaaabbbbU, {}));
    appendTlv(firmware, 19, makeSection(0x00300000U, fwBodies[4]));
    appendTlv(firmware, 19, makeSection(0x00302000U, fwBodies[5]));
    appendTlv(firmware, 74, pnvmBlob);

    be201::Image inspected {};
    check(be201::inspect(firmware.data(), firmware.size(), inspected) == be201::Result::Valid,
          "synthetic BE201 image validates");

    be201::BootDma dma;
    // Boot #1: initial allocation and fragmented PNVM preparation.
    check(dma.allocate(), "Boot #1 allocate");
    check(dma.prepareFirmware(firmware.data(), firmware.size(), 0x0460), "Boot #1 prepareFirmware");
    check(dma.preparePnvm(firmware.data() + inspected.pnvmOffset, inspected.pnvmLength,
                          sku, mac, rf, true), "Boot #1 preparePnvm fragmented");
    check(dma.firmwareCount == fwBodies.size(), "Boot #1 firmwareCount matches");
    check(dma.pnvmCount == 2, "Boot #1 fragmented pnvmCount matches");

    const unsigned allocsAfterBoot1 = gBufferAllocations;
    const uint64_t imlBus1 = dma.iml.bus;
    const uint64_t pnvmDescBus1 = dma.pnvmDescriptors.bus;
    std::vector<uint64_t> fwBus1(dma.firmwareCount);
    for (unsigned i = 0; i < dma.firmwareCount; ++i) fwBus1[i] = dma.firmwareSections[i].bus;
    const uint64_t pnvmBus1[2] = {dma.pnvmSections[0].bus, dma.pnvmSections[1].bus};

    // Simulate in-place firmware mutation of IML, DRAM/paging sections, PNVM
    // descriptors, PNVM payload sections (including padding tails), and scratch.
    std::memset(dma.iml.data(), 0xa5, dma.iml.size);
    for (unsigned i = 0; i < dma.firmwareCount; ++i)
        std::memset(dma.firmwareSections[i].data(), 0xa5, dma.firmwareSections[i].size);
    std::memset(dma.pnvmDescriptors.data(), 0xa5, dma.pnvmDescriptors.size);
    for (unsigned i = 0; i < dma.pnvmCount; ++i)
        std::memset(dma.pnvmSections[i].data(), 0xa5, dma.pnvmSections[i].size);
    std::memset(dma.scratch.data(), 0x5a, dma.scratch.size);

    // Boot #2: cache hit path must perform zero new allocations and restore
    // every byte (including zeroed padding tails) from the pristine image.
    check(dma.allocate(), "Boot #2 allocate reuses persistent rings");
    check(dma.prepareFirmware(firmware.data(), firmware.size(), 0x0460), "Boot #2 prepareFirmware cache hit");
    check(dma.preparePnvm(firmware.data() + inspected.pnvmOffset, inspected.pnvmLength,
                          sku, mac, rf, true), "Boot #2 preparePnvm fragmented cache hit");
    check(gBufferAllocations == allocsAfterBoot1, "Boot #2 performs zero new DMA allocations");
    check(dma.iml.bus == imlBus1, "Boot #2 reuses IML bus address");
    check(matchesWithZeroTail(dma.iml, imlBody), "Boot #2 restores pristine IML bytes and zero tail");
    for (unsigned i = 0; i < dma.firmwareCount; ++i) {
        check(dma.firmwareSections[i].bus == fwBus1[i], "Boot #2 reuses firmware section bus address");
        check(matchesWithZeroTail(dma.firmwareSections[i], fwBodies[i]),
              "Boot #2 restores pristine firmware section bytes and zero tail");
        const size_t scratchOff = 124 + unsigned(dma.firmwareMap[i]) * 512 + unsigned(dma.firmwareMapIndex[i]) * 8;
        check(readLe64(dma.scratch.data(), scratchOff) == fwBus1[i],
              "Boot #2 rewrites firmware section bus address in scratch");
    }
    check(dma.pnvmDescriptors.bus == pnvmDescBus1, "Boot #2 reuses PNVM descriptor bus address");
    for (unsigned i = 0; i < 2; ++i) {
        check(dma.pnvmSections[i].bus == pnvmBus1[i], "Boot #2 reuses fragmented PNVM section bus address");
        check(readLe64(dma.pnvmDescriptors.data(), i * 8) == pnvmBus1[i],
              "Boot #2 restores PNVM descriptor entry");
    }
    for (size_t off = 16; off < dma.pnvmDescriptors.size; ++off)
        check(static_cast<const uint8_t *>(dma.pnvmDescriptors.data())[off] == 0,
              "Boot #2 zeros unused PNVM descriptor tail");
    check(matchesWithZeroTail(dma.pnvmSections[0], pnvmChunk0), "Boot #2 restores PNVM chunk 0 and zero tail");
    check(matchesWithZeroTail(dma.pnvmSections[1], pnvmChunk1), "Boot #2 restores PNVM chunk 1 and zero tail");
    check(readLe64(dma.scratch.data(), 16) == pnvmDescBus1, "Boot #2 rewrites fragmented PNVM base in scratch");
    check(readLe32(dma.scratch.data(), 24) == pnvmChunk0.size() + pnvmChunk1.size(),
          "Boot #2 rewrites fragmented PNVM total in scratch");

    // Contiguous 2-chunk PNVM cache hit test.
    check(dma.preparePnvm(firmware.data() + inspected.pnvmOffset, inspected.pnvmLength,
                          sku, mac, rf, false), "Boot #2b preparePnvm contiguous");
    const unsigned allocsAfterContig = gBufferAllocations;
    const uint64_t contigBus = dma.pnvmSections[0].bus;
    std::memset(dma.pnvmSections[0].data(), 0xc3, dma.pnvmSections[0].size);

    check(dma.allocate(), "Boot #3 allocate reuses persistent rings");
    check(dma.prepareFirmware(firmware.data(), firmware.size(), 0x0460), "Boot #3 prepareFirmware cache hit");
    check(dma.preparePnvm(firmware.data() + inspected.pnvmOffset, inspected.pnvmLength,
                          sku, mac, rf, false), "Boot #3 preparePnvm contiguous cache hit");
    check(gBufferAllocations == allocsAfterContig, "Boot #3 performs zero new DMA allocations");
    check(dma.pnvmSections[0].bus == contigBus, "Boot #3 reuses contiguous PNVM bus address");
    std::vector<uint8_t> expectedContig = pnvmChunk0;
    expectedContig.insert(expectedContig.end(), pnvmChunk1.begin(), pnvmChunk1.end());
    check(matchesWithZeroTail(dma.pnvmSections[0], expectedContig),
          "Boot #3 restores contiguous PNVM bytes and zero tail");
    check(readLe64(dma.scratch.data(), 16) == contigBus, "Boot #3 rewrites contiguous PNVM base in scratch");
    check(readLe32(dma.scratch.data(), 24) == expectedContig.size(),
          "Boot #3 rewrites contiguous PNVM total in scratch");

    dma.release();
    std::printf("PASS BootDmaProductionTests checks=%u\n", checks);
}
