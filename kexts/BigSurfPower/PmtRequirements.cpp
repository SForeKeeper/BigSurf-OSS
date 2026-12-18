// SPDX-License-Identifier: MIT
// Boot-time owner of Lunar Lake's SOCM PMT requirement endpoint. IOPCIFamily matches the 0xa87f function; this
// service opens it only long enough to enable its memory decode, take BAR0's base address, run
// PmtRequirements.hpp's Linux-compatible discovery over physical memory from that base, restore memory decode to
// false when firmware left it off, and publish one immutable copy for BigSurfPower's standby snapshots. No interval
// path touches the PCI provider.
// An endpoint that cannot be decoded is published as invalid and the service stays attached with
// BigSurfPmtRequirementsValid false: the standby runs without the requirement masks and reports them unreadable.
// The service's registry properties then say where the discovery stopped (BigSurfPmtRequirementsFailure) and carry
// every value the hardware supplied up to that point.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/c++/OSNumber.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include "PmtRequirements.hpp"

namespace {
bsp::pmt::Requirements publishedRequirements;
uint32_t publishedSequence;

void publish(const bsp::pmt::Requirements &requirements) {
    __atomic_add_fetch(&publishedSequence, 1U, __ATOMIC_ACQ_REL);
    publishedRequirements = requirements;
    __atomic_add_fetch(&publishedSequence, 1U, __ATOMIC_RELEASE);
}

// bsp::pmt::discover's address space: physical memory from the SOCM function's BAR0 base upward, one uncached
// window at a time. A window is mapped by physical address, as Linux's ioremap maps it, so it may lie
// past the end of BAR0. Used only on the thread that runs BigSurfPmtRequirements::start; map() may block.
class PhysicalSpace {
public:
    explicit PhysicalSpace(uint64_t base) : base_(base) {}
    ~PhysicalSpace() { unmap(); }
    PhysicalSpace(const PhysicalSpace &) = delete;
    PhysicalSpace &operator=(const PhysicalSpace &) = delete;

    bool map(uint64_t offset, uint64_t bytes) {
        unmap();
        uint64_t first = 0, end = 0, pagesEnd = 0;
        if (!bytes || __builtin_add_overflow(base_, offset, &first) || __builtin_add_overflow(first, bytes, &end) ||
            __builtin_add_overflow(end, uint64_t(PAGE_MASK), &pagesEnd))
            return false;
        // Whole pages are mapped and the window's offset in its first page is added back here.
        const uint64_t pages = first & ~uint64_t(PAGE_MASK);
        auto *memory = IODeviceMemory::withRange(pages, (pagesEnd & ~uint64_t(PAGE_MASK)) - pages);
        if (!memory) return false;
        // The options BigSurfPower.cpp maps the PMC's PWRM block with. Nothing writes through the window.
        map_ = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
        memory->release();
        if (!map_ || !map_->getVirtualAddress()) { unmap(); return false; }
        window_ = reinterpret_cast<const volatile uint8_t *>(map_->getVirtualAddress()) + (first - pages);
        offset_ = offset;
        return true;
    }
    uint32_t read32(uint64_t offset) const {
        return *reinterpret_cast<const volatile uint32_t *>(window_ + (offset - offset_));
    }
private:
    void unmap() {
        if (map_) map_->release();
        map_ = nullptr;
        window_ = nullptr;
    }
    const uint64_t base_;
    IOMemoryMap *map_ {};
    const volatile uint8_t *window_ {};   // the current window's first byte
    uint64_t offset_ {};                  // that byte's offset from base_
};
}

namespace bsp { namespace pmt {

bool copyRequirements(Requirements &out) {
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        const uint32_t before = __atomic_load_n(&publishedSequence, __ATOMIC_ACQUIRE);
        if (before & 1U) continue;
        out = publishedRequirements;
        const uint32_t after = __atomic_load_n(&publishedSequence, __ATOMIC_ACQUIRE);
        if (before == after) return out.valid;
    }
    out = {};
    return false;
}

} }

class BigSurfPmtRequirements : public IOService {
    OSDeclareDefaultStructors(BigSurfPmtRequirements)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(BigSurfPmtRequirements, IOService)

// IOKit's matching thread, once per boot; may block in the mappings. The provider is open only inside this call.
bool BigSurfPmtRequirements::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    auto *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || !pci->open(this)) return false;

    // Linux's pmc_ssram_telemetry_probe (drivers/platform/x86/intel/pmc/ssram_telemetry.c) enables the function
    // (pcim_enable_device) before its first read and keeps it enabled while its driver serves runtime telemetry reads.
    // With memory decode off every read returns all-ones, the DVSEC pointer included. Because this service copies the
    // static requirement table into publishedRequirements once at boot and never reads BAR0 again, memory decode is
    // restored to false after unmapping when firmware left it disabled (!memoryWasEnabled) before closing pci (#1041).
    bool memoryWasEnabled = false;
    bsp::pmt::Requirements requirements;
    bsp::pmt::Discovery trace;
    uint64_t bar0Length = 0;
    const bool decoded = bsp::pmt::discoverWithMemoryDecode(*pci, memoryWasEnabled, [&] {
        auto *bar0 = pci->getDeviceMemoryWithIndex(0);
        if (!bar0) {
            trace.failure = bsp::pmt::Failure::Bar0Absent;
            return false;
        }
        bar0Length = bar0->getLength();
        PhysicalSpace space(bar0->getPhysicalAddress());
        return bsp::pmt::discover(space, requirements, trace);
    });
    publish(requirements);

    setProperty("BigSurfPmtRequirementsValid", decoded ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BigSurfPmtRequirementsReads", uint64_t(requirements.reads), 16);
    setProperty("BigSurfPmtRequirementsEntries", uint64_t(requirements.discoveryEntries), 16);
    setProperty("BigSurfPmtRequirementsBlocks", uint64_t(requirements.blocks), 8);
    // The discovery's trace (bsp::pmt::Discovery): offsets are relative to BAR0's base.
    setProperty("BigSurfPmtRequirementsFailure", bsp::pmt::failureName(trace.failure));
    setProperty("BigSurfPmtRequirementsMemoryWasEnabled", memoryWasEnabled ? kOSBooleanTrue : kOSBooleanFalse);
    setProperty("BigSurfPmtRequirementsBar0Length", bar0Length, 64);
    setProperty("BigSurfPmtRequirementsDvsecPointer", uint64_t(trace.dvsecPointer), 32);
    setProperty("BigSurfPmtRequirementsDvsecHeader1", uint64_t(trace.dvsecHeader1), 32);
    setProperty("BigSurfPmtRequirementsDvsecHeader2", uint64_t(trace.dvsecHeader2), 32);
    setProperty("BigSurfPmtRequirementsDvsecTable", uint64_t(trace.dvsecTable), 32);
    setProperty("BigSurfPmtRequirementsEntryDescriptor", uint64_t(trace.entryDescriptor), 32);
    setProperty("BigSurfPmtRequirementsEntryBase", uint64_t(trace.entryBase), 32);
    setProperty("BigSurfPmtRequirementsWindowOffset", trace.windowOffset, 64);
    setProperty("BigSurfPmtRequirementsWindowBytes", trace.windowBytes, 64);
    setProperty("BigSurfPmtRequirementsEndpointOffset", requirements.endpointOffset, 64);
    setProperty("BigSurfPmtRequirementsEndpointBytes", uint64_t(requirements.endpointBytes), 32);
    pci->close(this);
    registerService();
    return true;
}

void BigSurfPmtRequirements::stop(IOService *provider) {
    publish({});
    IOService::stop(provider);
}
