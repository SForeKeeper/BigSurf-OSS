// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of PmtRequirements.hpp: the discovery BigSurfPmtRequirements runs over physical memory from the SOCM
// function's BAR0 base, and the decoding BigSurfPower's standby snapshot runs on each boundary's LPM_EN and
// LPM_PRI. The images are laid out as Linux 7.3 pmc_core_pmt_get_lpm_req addresses the endpoint: block k belongs
// to the k-th enabled mode in priority order.
#include "../PmtRequirements.hpp"
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace bsp::pmt;

namespace {

// Synthetic discovery structures beyond a short BAR exercise the independent window mappings.
constexpr uint32_t Bar0Bytes = 0x4000;
constexpr uint32_t Dvsec = Bar0Bytes + 0x1000;
constexpr uint32_t Table = Dvsec + 0x40;
constexpr uint32_t Endpoint = Bar0Bytes + 0x2000;
constexpr uint32_t EndpointBytes = 1024;
constexpr uint32_t ImageBytes = Bar0Bytes + 0x3000;

void put32(std::vector<uint8_t> &bar, uint32_t offset, uint32_t value) {
    assert(offset + 4 <= bar.size());
    bar[offset] = uint8_t(value);
    bar[offset + 1] = uint8_t(value >> 8);
    bar[offset + 2] = uint8_t(value >> 16);
    bar[offset + 3] = uint8_t(value >> 24);
}

// discover()'s address space over a byte image that starts at BAR0's base. Physical memory the image does not
// cover reads all-ones, as an address nothing decodes does. A read outside the window mapped last aborts the
// test: on the device it would go through no mapping at all. refuse makes the n-th map() fail (1 is the first),
// the way the kernel declines a mapping.
struct ImageSpace {
    explicit ImageSpace(const std::vector<uint8_t> &image, unsigned refuse = 0) : image_(image), refuse_(refuse) {}
    bool map(uint64_t offset, uint64_t bytes) {
        windowBytes_ = 0;
        if (++maps == refuse_) return false;
        windowOffset_ = offset;
        windowBytes_ = bytes;
        return true;
    }
    uint32_t read32(uint64_t offset) const {
        assert(offset >= windowOffset_ && offset - windowOffset_ + 4 <= windowBytes_);
        uint32_t value = 0;
        for (unsigned i = 0; i < 4; ++i)
            value |= uint32_t(offset + i < image_.size() ? image_[size_t(offset + i)] : 0xff) << (8 * i);
        return value;
    }
    unsigned maps {};
private:
    const std::vector<uint8_t> &image_;
    unsigned refuse_;
    uint64_t windowOffset_ {}, windowBytes_ {};
};

bool discover(const std::vector<uint8_t> &image, Requirements &out, Discovery *trace = nullptr, unsigned refuse = 0) {
    ImageSpace space(image, refuse);
    Discovery local;
    return discover(space, out, trace ? *trace : local);
}

uint32_t header2(uint8_t entries, uint8_t entryDwords, uint16_t id = TelemetryDvsecId) {
    return uint32_t(id) | uint32_t(entries) << 16 | uint32_t(entryDwords) << 24;
}

std::vector<uint8_t> image(uint8_t access = AccessBar, uint32_t guid = RequirementGuid,
                           uint32_t endpointBytes = EndpointBytes) {
    std::vector<uint8_t> bar(ImageBytes);
    put32(bar, SsramDvsecOffset, Dvsec);
    put32(bar, Dvsec + 8, header2(1, 3));
    put32(bar, Dvsec + 12, Table);
    put32(bar, Table, (endpointBytes << 10) | access);
    put32(bar, Table + 4, guid);
    put32(bar, Table + 8, Endpoint);
    for (unsigned block = 0; block < Modes; ++block) {
        for (unsigned map = 0; map < Maps; ++map) {
            const unsigned sample = HeaderSamples + block * BlockSamples + RegisterIndex[map];
            put32(bar, Endpoint + sample * 4, 0xa0000000U | block << 16 | map);
        }
    }
    return bar;
}

// The DVSEC pointer leads past the end of BAR0 and the whole walk stays there: one window each for the SSRAM
// header, the DVSEC, the table and the endpoint, every read inside its window, and the endpoint decoded.
void discoveryFollowsPointerPastBar0() {
    auto bar = image();
    Requirements out;
    Discovery trace;
    ImageSpace space(bar);
    assert(discover(space, out, trace) && space.maps == 4);
    assert(out.valid && out.endpointOffset == Endpoint && out.endpointBytes == EndpointBytes);
    assert(out.endpointOffset >= Bar0Bytes && trace.dvsecPointer == Dvsec && trace.dvsecPointer >= Bar0Bytes);
    assert(trace.failure == Failure::None && trace.dvsecTable == Table && trace.dvsecHeader2 == header2(1, 3));
    assert(trace.windowOffset == Endpoint && trace.windowBytes == EndpointBytes);
    assert(out.discoveryEntries == 1);
    assert(out.blocks == Modes && out.reads == 4 + 3 + RequirementWords && out.reads <= TotalReadBudget);
    for (unsigned block = 0; block < Modes; ++block)
        for (unsigned map = 0; map < Maps; ++map)
            assert(out.block[block][map] == (0xa0000000U | block << 16 | map));
}

// Enable modes 0 through 3 and set the global enable bit. With an LPM_PRI the
// PMC rejects, Linux's default order walks them as 0, 3, 1, 2, so mode 3 owns block 1, mode 1 block 2 and mode 2
// block 3. A valid LPM_PRI reorders the same blocks.
void blocksFollowEnabledModesInPriorityOrder() {
    auto bar = image();
    Requirements req;
    assert(discover(bar, req));
    uint32_t live[Maps] {};
    live[3] = 0x0000000f;

    IntervalState fallback = interval(req, 0x8000000f, 0, live, true);
    assert(fallback.maskValid && !fallback.modes.priorityValid && fallback.modes.count == 4);
    const uint8_t fallbackOrder[4] {0, 3, 1, 2};
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned mode = fallbackOrder[i];
        assert(fallback.modes.order[i] == mode);
        for (unsigned map = 0; map < Maps; ++map)
            assert(fallback.mask[mode][map] == (0xa0000000U | i << 16 | map));
        assert(fallback.unmet[mode][3] == (0xa0000000U | i << 16 | 3U) - 3U);
    }
    for (unsigned mode = 4; mode < Modes; ++mode)
        for (unsigned map = 0; map < Maps; ++map) assert(fallback.mask[mode][map] == 0);

    // LPM_PRI 0x76540123: mode 0 has level 3, mode 1 level 2, mode 2 level 1, mode 3 level 0.
    IntervalState ordered = interval(req, 0x8000000f, 0x76540123, live, true);
    assert(ordered.maskValid && ordered.modes.priorityValid && ordered.modes.count == 4);
    for (unsigned i = 0; i < 4; ++i) {
        assert(ordered.modes.order[i] == i);
        assert(ordered.mask[i][0] == (0xa0000000U | i << 16));
    }

    // A duplicate level is rejected whole: the default order stays intact, as Linux keeps pri_order.
    IntervalState rejected = interval(req, 0x8000000f, 0x76543200, live, true);
    assert(!rejected.modes.priorityValid);
    for (unsigned i = 0; i < 4; ++i) assert(rejected.modes.order[i] == fallbackOrder[i]);
}

// An endpoint whose size field covers fewer blocks than there are enabled modes: Linux's per-sample bound fails
// the read of the first block past the end, and with it the whole table. The PMC words are still reported.
void shortEndpointIsUnreadableNotFatal() {
    const uint32_t twoBlocks = (HeaderSamples + BlockSamples + RegisterIndex[Maps - 1] + 1) * 4;
    auto bar = image(AccessBar, RequirementGuid, twoBlocks);
    Requirements req;
    assert(discover(bar, req));
    assert(req.valid && req.blocks == 2 && req.reads == 4 + 3 + 2 * Maps);
    uint32_t live[Maps] {};
    live[0] = 0x55;
    IntervalState four = interval(req, 0x8000000f, 0, live, true);
    assert(!four.maskValid && four.liveValid && four.live[0] == 0x55 && four.modes.count == 4);
    for (unsigned map = 0; map < Maps; ++map) assert(four.mask[0][map] == 0 && four.unmet[0][map] == 0);
    IntervalState two = interval(req, 0x80000009, 0, live, true);
    assert(two.maskValid && two.modes.count == 2 && two.modes.order[0] == 0 && two.modes.order[1] == 3);
    assert(two.mask[3][0] == (0xa0000000U | 1U << 16));

    // No readable endpoint at all (the decode at boot failed): the same boundary still carries the PMC state.
    IntervalState none = interval(Requirements {}, 0x8000000f, 0, live, true);
    assert(!none.maskValid && none.liveValid && none.modes.count == 4 && none.live[0] == 0x55);
}

// What the hardware can hand the walk that ends it, and what the trace then says: the step, and the values read
// on the way to it.
void discoveryNamesWhereItStopped() {
    Requirements out;
    Discovery trace;

    // The function's memory decode is off, or nothing answers at the base: every read is all-ones. The pointer
    // is followed, as Linux follows it, and the DVSEC there is no telemetry DVSEC.
    std::vector<uint8_t> nothing;
    assert(!discover(nothing, out, &trace) && !out.valid && out.reads == 4);
    assert(trace.failure == Failure::DvsecHeader && trace.dvsecPointer == 0xffffffffU);
    assert(trace.dvsecHeader2 == 0xffffffffU && trace.windowOffset == 0xffffffffU && trace.windowBytes == DvsecBytes);

    // A DVSEC of another kind (the crashlog id), one without entries, and one whose entries have no base field.
    auto wrongId = image();
    put32(wrongId, Dvsec + 8, header2(1, 3, 4));
    assert(!discover(wrongId, out, &trace) && trace.failure == Failure::DvsecHeader && trace.dvsecPointer == Dvsec);
    auto noEntries = image();
    put32(noEntries, Dvsec + 8, header2(0, 3));
    assert(!discover(noEntries, out, &trace) && trace.failure == Failure::DvsecHeader);
    auto shortEntries = image();
    put32(shortEntries, Dvsec + 8, header2(1, 2));
    assert(!discover(shortEntries, out, &trace) && trace.failure == Failure::DvsecHeader);

    auto wrongGuid = image(AccessBar, 0x12345678);
    assert(!discover(wrongGuid, out, &trace) && trace.failure == Failure::GuidAbsent && out.reads == 4 + 3);
    auto wrongAccess = image(1);
    assert(!discover(wrongAccess, out, &trace) && trace.failure == Failure::AccessType);
    assert(trace.entryDescriptor == ((EndpointBytes << 10) | 1) && trace.entryBase == Endpoint);
    auto shortEndpoint = image(AccessBar, RequirementGuid, 64);  // ends inside block 0
    assert(!discover(shortEndpoint, out, &trace) && !out.valid && out.blocks == 0);
    assert(trace.failure == Failure::EndpointShort && trace.windowOffset == Endpoint && trace.windowBytes == 64);

    // The kernel declines one of the four mappings: the trace names the step and the window asked for.
    const Failure steps[4] {Failure::MapHeader, Failure::MapDvsec, Failure::MapTable, Failure::MapEndpoint};
    const uint64_t offsets[4] {0, Dvsec, Table, Endpoint};
    const uint64_t sizes[4] {SsramHeaderBytes, DvsecBytes, 12, EndpointBytes};
    auto bar = image();
    for (unsigned step = 0; step < 4; ++step) {
        assert(!discover(bar, out, &trace, step + 1) && !out.valid);
        assert(trace.failure == steps[step] && trace.windowOffset == offsets[step] && trace.windowBytes == sizes[step]);
    }
}

// Linux pmt_telem_post_decode skips a discovery entry that has no data buffer or the reserved access type, so the
// requirement endpoint is the first entry with the GUID that has neither. Entries of four DWORDs, three of them.
void reservedEntriesAreSkipped() {
    auto bar = image();
    put32(bar, Dvsec + 8, header2(3, 4));
    put32(bar, Table, AccessBar);                                   // size 0
    put32(bar, Table + 4, RequirementGuid);
    put32(bar, Table + 16, (EndpointBytes << 10) | AccessReserved);
    put32(bar, Table + 20, RequirementGuid);
    put32(bar, Table + 32, (EndpointBytes << 10) | AccessBar);
    put32(bar, Table + 36, RequirementGuid);
    put32(bar, Table + 40, Endpoint | 2);                           // BARID's BAR index bits do not move it
    Requirements out;
    Discovery trace;
    assert(discover(bar, out, &trace) && out.discoveryEntries == 3 && out.reads == 4 + 9 + RequirementWords);
    assert(out.endpointOffset == Endpoint && trace.entryBase == (Endpoint | 2) && trace.windowBytes == EndpointBytes);
    assert(out.block[7][13] == (0xa0000000U | 7U << 16 | 13U));
}

void localEndpointAddressing() {
    auto bar = image(AccessLocal);
    constexpr uint32_t LocalEndpoint = Table + 12 + 0x178;
    put32(bar, Table + 8, 0x178);
    for (unsigned block = 0; block < Modes; ++block)
        for (unsigned map = 0; map < Maps; ++map) {
            const unsigned sample = HeaderSamples + block * BlockSamples + RegisterIndex[map];
            put32(bar, LocalEndpoint + sample * 4, 0xb0000000U | block << 16 | map);
        }
    Requirements out;
    assert(discover(bar, out));
    assert(out.endpointOffset == LocalEndpoint && out.block[7][13] == (0xb0000000U | 7U << 16 | 13U));

    Discovery trace;
    put32(bar, Table + 8, 0x17a);   // a LOCAL base that names a BAR
    assert(!discover(bar, out, &trace) && trace.failure == Failure::AccessType && trace.entryBase == 0x17a);
}

void priorityAndUnmetMasks() {
    uint8_t byPriority[Modes] {};
    assert(priorityOrder(0x76543210, byPriority));
    for (unsigned level = 0; level < Modes; ++level) assert(byPriority[level] == level);
    assert(!priorityOrder(0, byPriority));
    assert(!priorityOrder(0x76543218, byPriority));
    assert(!priorityOrder(0x76543200, byPriority));

    ModeState valid = modes((1U << 0) | (1U << 3) | (1U << 7), 0x76543210);
    assert(valid.priorityValid && valid.count == 3);
    assert(valid.order[0] == 7 && valid.order[1] == 3 && valid.order[2] == 0);
    ModeState fallback = modes((1U << 0) | (1U << 2) | (1U << 7), 0);
    assert(!fallback.priorityValid && fallback.count == 3);
    assert(fallback.order[0] == 0 && fallback.order[1] == 2 && fallback.order[2] == 7);

    Requirements req;
    req.valid = true;
    req.blocks = 1;
    req.block[0][0] = 0xf0f0;
    req.block[2][0] = 0xffff;
    uint32_t live[Maps] {};
    live[0] = 0x00f0;
    IntervalState state = interval(req, (1U << 7), 0x76543210, live, true);
    assert(state.maskValid && state.modes.count == 1 && state.modes.order[0] == 7);
    assert(state.mask[7][0] == 0xf0f0 && state.unmet[7][0] == 0xf000);
    assert(state.unmet[2][0] == 0);
}

// Boot-time SOCM PCI memory-decode bracket (discoverWithMemoryDecode): when firmware left memory decode off,
// discovery temporarily enables decode to read the static requirement table (which reads all-ones while decode is
// off) and restores decode to false after unmapping, on both valid and failed walks; when firmware already enabled
// memory decode, decode remains true.
void memoryDecodeRestoredWhenInitiallyDisabled() {
    struct FakePci {
        bool decode {};
        std::vector<bool> calls;
        bool setMemoryEnable(bool enable) {
            const bool prev = decode;
            decode = enable;
            calls.push_back(enable);
            return prev;
        }
    };

    const auto bar = image();
    const std::vector<uint8_t> allOnes;

    // Firmware left memory decode off, valid PMT table: enabled during discover(), restored to false afterwards.
    {
        FakePci pci {false, {}};
        bool wasEnabled = true;
        Requirements out;
        Discovery trace;
        bool unmappedBeforeRestore = false;
        const bool ok = discoverWithMemoryDecode(pci, wasEnabled, [&] {
            struct Guard {
                FakePci &p;
                bool &flag;
                ~Guard() { flag = p.decode; }  // runs like ~PhysicalSpace() before setMemoryEnable(false)
            } guard {pci, unmappedBeforeRestore};
            ImageSpace space(pci.decode ? bar : allOnes);
            return discover(space, out, trace);
        });
        assert(ok && out.valid && !wasEnabled && unmappedBeforeRestore && !pci.decode);
        assert((pci.calls == std::vector<bool>{true, false}));
    }
    // Firmware left memory decode off, BAR0 absent or malformed DVSEC: decode still restored to false.
    {
        FakePci pci {false, {}};
        bool wasEnabled = true;
        assert(!discoverWithMemoryDecode(pci, wasEnabled, [&] { return false; }));
        assert(!wasEnabled && !pci.decode && (pci.calls == std::vector<bool>{true, false}));
    }
    // Firmware already had memory decode enabled: kept enabled with no setMemoryEnable(false) call.
    {
        FakePci pci {true, {}};
        bool wasEnabled = false;
        Requirements out;
        Discovery trace;
        const bool ok = discoverWithMemoryDecode(pci, wasEnabled, [&] {
            ImageSpace space(pci.decode ? bar : allOnes);
            return discover(space, out, trace);
        });
        assert(ok && out.valid && wasEnabled && pci.decode);
        assert((pci.calls == std::vector<bool>{true}));
    }
}

}  // namespace

int main() {
    discoveryFollowsPointerPastBar0();
    blocksFollowEnabledModesInPriorityOrder();
    shortEndpointIsUnreadableNotFatal();
    discoveryNamesWhereItStopped();
    reservedEntriesAreSkipped();
    localEndpointAddressing();
    priorityAndUnmetMasks();
    memoryDecodeRestoredWhenInitiallyDisabled();
    return 0;
}
