// SPDX-License-Identifier: GPL-2.0-or-later AND GPL-2.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>

// Lunar Lake's SOCM PMT endpoint supplies the per-mode masks that make the PMC live-status words actionable. This
// parser follows Linux 7.3 intel_pmc_core (drivers/platform/x86/intel/pmc/core.c): pmc_core_pmt_get_lpm_req for
// the sample addresses and pmc_core_get_low_power_modes for the mode order. The address space discover() walks is
// deliberately a seam: kernel code maps physical memory and supplies volatile MMIO reads, while host tests supply
// a byte image and therefore execute this same discovery and decoding path.
//
// The endpoint is a 2-sample header followed by blocks of 29 samples (LPM_REG_COUNT 28 plus LPM_MODE_OFFSET 1).
// Linux does not address a block by mode number: it walks the enabled modes in priority order and gives the k-th
// of them block k. The mode order comes from the PMC's LPM_EN and LPM_PRI registers, which this file's caller reads
// at each standby boundary, so discover() keeps the blocks in endpoint order and interval() assigns them to modes.
namespace bsp { namespace pmt {

constexpr unsigned Modes = 8;
constexpr unsigned Maps = 14;
constexpr unsigned RequirementWords = Modes * Maps;
constexpr unsigned HeaderSamples = 2;  // LPM_HEADER_OFFSET + LPM_MODE_OFFSET
constexpr unsigned BlockSamples = 29;  // LPM_REG_COUNT + LPM_MODE_OFFSET
constexpr unsigned MaxDiscoveryEntries = 255;
constexpr unsigned DiscoveryReadBudget = 4 + 3 * MaxDiscoveryEntries;
constexpr unsigned RequirementReadBudget = RequirementWords;
constexpr unsigned TotalReadBudget = DiscoveryReadBudget + RequirementReadBudget;
constexpr uint32_t RequirementGuid = 0x15099748;
constexpr uint16_t TelemetryDvsecId = 2;       // Linux VSEC_ID_TELEMETRY
constexpr uint8_t AccessBar = 2, AccessLocal = 3, AccessReserved = 0xf;
constexpr uint32_t SsramHeaderBytes = 0x100;   // Linux SSRAM_HDR_SIZE
constexpr uint32_t SsramDvsecOffset = 0x1c;    // Linux SSRAM_DVSEC_OFFSET
constexpr uint32_t DvsecBytes = 0x10;          // Linux SSRAM_DVSEC_SIZE
// RegisterIndex and DefaultPriority retain Linux GPL-2.0 terms. See PMT-NOTICE.md.
constexpr uint8_t RegisterIndex[Maps] = {0, 4, 5, 6, 8, 9, 10, 11, 12, 13, 14, 15, 16, 20};
constexpr uint8_t DefaultPriority[Modes] = {7, 6, 2, 5, 4, 1, 3, 0};

// What discover() read from the endpoint. block[k][m] is sample HeaderSamples + k * BlockSamples + RegisterIndex[m].
// blocks counts the leading blocks whose samples all lie inside the endpoint's size, the bound Linux's
// pmt_telem_read32 applies to each sample; valid means the endpoint was found and holds at least one such block.
// endpointOffset is relative to the base of the SOCM function's BAR0 and may lie past the BAR's end.
struct Requirements {
    uint32_t block[Modes][Maps] {};
    uint64_t endpointOffset {};
    uint32_t endpointBytes {};
    uint16_t discoveryEntries {};
    uint16_t reads {};
    uint8_t blocks {};
    bool valid {};
};

struct ModeState {
    uint32_t enable {}, priority {};
    uint8_t order[Modes] {};
    uint8_t count {};
    bool priorityValid {};
};

// One standby boundary. mask and unmet are indexed by mode number, as Linux's lpm_req_regs is; a mode that is not
// enabled keeps zeros. maskValid is false when the endpoint was unreadable or is shorter than the enabled modes
// need, where Linux's pmc_core_pmt_get_lpm_req fails as a whole; the PMC readings stay usable without it.
struct IntervalState {
    Requirements requirements {};
    ModeState modes {};
    uint32_t mask[Modes][Maps] {};
    uint32_t live[Maps] {};
    uint32_t unmet[Modes][Maps] {};
    bool maskValid {};
    bool liveValid {};
};

// Where discover() stopped. The Map* values name a window the address space refused; the others name what the
// hardware supplied that ended the walk.
enum class Failure : uint8_t {
    None,
    Bar0Absent,     // set by discover()'s caller: the PCI function has no BAR0 to take the base address from
    MapHeader,      // the SSRAM header at the base
    MapDvsec,       // the DVSEC the header points to
    DvsecHeader,    // the DVSEC is not a telemetry DVSEC with at least one discovery entry of three DWORDs
    MapTable,       // the discovery table
    GuidAbsent,     // no discovery entry with a data buffer carries RequirementGuid
    AccessType,     // the entry's access type is neither BARID nor LOCAL, or its LOCAL base names a BAR
    EndpointShort,  // the endpoint's size field does not cover one block
    MapEndpoint,    // the endpoint
};

inline const char *failureName(Failure failure) {
    switch (failure) {
    case Failure::None: return "none";
    case Failure::Bar0Absent: return "bar0_absent";
    case Failure::MapHeader: return "map_header";
    case Failure::MapDvsec: return "map_dvsec";
    case Failure::DvsecHeader: return "dvsec_header";
    case Failure::MapTable: return "map_table";
    case Failure::GuidAbsent: return "guid_absent";
    case Failure::AccessType: return "access_type";
    case Failure::EndpointShort: return "endpoint_short";
    case Failure::MapEndpoint: return "map_endpoint";
    }
    return "unknown";
}

// Enables PCI memory decode on `pci` across `runDiscover()` and restores decode to false afterwards when firmware
// left it disabled (!memoryWasEnabled), once the caller's MMIO windows inside `runDiscover()` have unmapped.
template <class Pci, class DiscoverFn>
inline bool discoverWithMemoryDecode(Pci &pci, bool &memoryWasEnabled, DiscoverFn &&runDiscover) {
    memoryWasEnabled = pci.setMemoryEnable(true);
    const bool decoded = runDiscover();
    if (!memoryWasEnabled) pci.setMemoryEnable(false);
    return decoded;
}

// What the hardware supplied on the way to the endpoint and where discover() stopped. BigSurfPmtRequirements
// publishes it, so one registry read explains an endpoint that could not be decoded. Offsets are relative to the
// base of the SOCM function's BAR0. windowOffset and windowBytes are the last window discover() asked the address
// space for, which for a Map* failure is the refused one. A field the walk did not reach keeps zero.
struct Discovery {
    Failure failure {Failure::None};
    uint32_t dvsecPointer {};                                    // SSRAM header DWORD at SsramDvsecOffset
    uint32_t dvsecHeader1 {}, dvsecHeader2 {}, dvsecTable {};    // DVSEC DWORDs at +4, +8 and +12
    uint32_t entryDescriptor {}, entryBase {};                   // DWORDs 0 and 2 of the RequirementGuid entry
    uint64_t windowOffset {}, windowBytes {};
};

// Walks from the SSRAM header to the requirement endpoint as Linux 7.3 does and copies the endpoint's blocks:
//   1. SSRAM header. pmc_ssram_telemetry_get_pmc_pci (drivers/platform/x86/intel/pmc/ssram_telemetry.c) maps
//      SSRAM_HDR_SIZE at BAR0's base; pmc_ssram_telemetry_add_pmt reads the DVSEC pointer from it.
//   2. DVSEC. add_pmt maps SSRAM_DVSEC_SIZE at base + pointer and reads the id, the entry count, the entry size
//      and the table offset.
//   3. Discovery table. add_pmt passes the base in info.base_addr, so intel_vsec_add_dev (intel/vsec.c) places
//      entry i at base + table offset + i * entry size; pmt_telem_header_decode (intel/pmt/telemetry.c) reads
//      its size, GUID and base.
//   4. Endpoint. pmt_resolve_access_pci (intel/pmt/class.c) resolves its address and intel_pmt_dev_register maps
//      it; pmc_core_pmt_get_lpm_req reads the samples.
//
// Space is the physical address space from BAR0's base upward:
//   bool map(uint64_t offset, uint64_t bytes)   makes [offset, offset + bytes) readable and drops the window
//                                               mapped before; false when it cannot be mapped.
//   uint32_t read32(uint64_t offset)            one little-endian DWORD inside the current window.
// discover() reads only inside the window it mapped last. No offset is compared with BAR0's length: Linux maps
// each window by physical address and bounds none of them by the BAR, so a DVSEC pointer past the BAR's end is
// followed. The widths of the hardware's fields bound the windows instead: the table is at most 255 entries of
// 255 DWORDs and the endpoint's size field is 16 bits of DWORDs.
template <typename Space>
bool discover(Space &space, Requirements &out, Discovery &trace) {
    out = {};
    trace = {};
    const auto window = [&](uint64_t offset, uint64_t bytes, Failure failure) {
        trace.windowOffset = offset;
        trace.windowBytes = bytes;
        if (space.map(offset, bytes)) return true;
        trace.failure = failure;
        return false;
    };
    const auto stop = [&](Failure failure) {
        trace.failure = failure;
        return false;
    };

    // 1. SSRAM header.
    if (!window(0, SsramHeaderBytes, Failure::MapHeader)) return false;
    trace.dvsecPointer = space.read32(SsramDvsecOffset);
    ++out.reads;

    // 2. DVSEC. Header2 holds the id in bits 15:0, the entry count in 23:16 and the entry size in DWORDs in 31:24,
    //    which Linux reads as a word and two bytes.
    const uint64_t dvsec = trace.dvsecPointer;
    if (!window(dvsec, DvsecBytes, Failure::MapDvsec)) return false;
    trace.dvsecHeader1 = space.read32(dvsec + 4);
    trace.dvsecHeader2 = space.read32(dvsec + 8);
    trace.dvsecTable = space.read32(dvsec + 12);
    out.reads += 3;
    const uint16_t id = uint16_t(trace.dvsecHeader2);
    const uint8_t entries = uint8_t(trace.dvsecHeader2 >> 16), entryDwords = uint8_t(trace.dvsecHeader2 >> 24);
    // intel_vsec_add_dev accepts a supported id with a non-zero entry count and entry size. Header1's vendor and
    // revision are not compared: Linux compares them only for a DVSEC it finds in PCI configuration space
    // (intel_vsec_walk_dvsec), not for this one. An entry shorter than three DWORDs has no base field; Linux reads
    // the missing DWORDs as zero, here the table is refused.
    if (id != TelemetryDvsecId || !entries || entryDwords < 3) return stop(Failure::DvsecHeader);

    // 3. Discovery table, as one window where Linux maps each entry by itself. The table offset's BAR index bits
    //    are ignored, as intel_vsec_walk_header ignores them when the base address is given.
    const uint64_t tableOffset = trace.dvsecTable & ~7U;
    const uint32_t entryBytes = uint32_t(entryDwords) * 4;
    if (!window(tableOffset, uint64_t(entries) * entryBytes, Failure::MapTable)) return false;
    out.discoveryEntries = entries;
    for (unsigned i = 0; i < entries; ++i) {
        const uint64_t offset = tableOffset + uint64_t(i) * entryBytes;
        const uint32_t descriptor = space.read32(offset);
        const uint32_t guid = space.read32(offset + 4);
        const uint32_t base = space.read32(offset + 8);
        out.reads += 3;
        if (guid != RequirementGuid) continue;
        const uint8_t access = uint8_t(descriptor & 0xf);
        const uint32_t endpointBytes = (descriptor & 0x0ffff000U) >> 10;
        // pmt_telem_post_decode: an entry without a data buffer or with the reserved access type is no endpoint.
        if (!endpointBytes || access == AccessReserved) continue;
        trace.entryDescriptor = descriptor;
        trace.entryBase = base;

        // 4. Endpoint. BARID with a given base address is base + GET_ADDRESS(base offset), whatever BAR the low
        //    bits name; LOCAL starts where this discovery entry ends and must name no BAR.
        uint64_t endpoint = 0;
        if (access == AccessBar) endpoint = base & ~7U;
        else if (access == AccessLocal && !(base & 7U)) endpoint = offset + entryBytes + base;
        else return stop(Failure::AccessType);
        out.endpointOffset = endpoint;
        out.endpointBytes = endpointBytes;
        // Linux bounds each sample by the endpoint's size and reads only the enabled modes' blocks. How many modes
        // are enabled is not known here, so every block the size covers is read: at most Modes * Maps reads.
        unsigned blocks = 0;
        while (blocks < Modes &&
               (HeaderSamples + blocks * BlockSamples + RegisterIndex[Maps - 1] + 1) * 4 <= endpointBytes)
            ++blocks;
        if (!blocks) {
            trace.windowOffset = endpoint;
            trace.windowBytes = endpointBytes;
            return stop(Failure::EndpointShort);
        }
        if (!window(endpoint, endpointBytes, Failure::MapEndpoint)) return false;
        for (unsigned index = 0; index < blocks; ++index) {
            const unsigned blockOffset = HeaderSamples + index * BlockSamples;
            for (unsigned map = 0; map < Maps; ++map) {
                out.block[index][map] = space.read32(endpoint + (blockOffset + RegisterIndex[map]) * 4);
                ++out.reads;
            }
        }
        out.blocks = uint8_t(blocks);
        out.valid = true;
        return true;
    }
    return stop(Failure::GuidAbsent);
}

// Linux pmc_core_pri_verify: LPM_PRI holds one 4-bit priority level per mode. byPriority is written only when the
// register passes, so a rejected value leaves the caller's default order whole.
inline bool priorityOrder(uint32_t priority, uint8_t (&byPriority)[Modes]) {
    if (!priority) return false;
    bool seen[Modes] {};
    uint8_t verified[Modes] {};
    for (unsigned mode = 0; mode < Modes; ++mode) {
        const uint8_t level = uint8_t((priority >> (mode * 4)) & 0xf);
        if (level >= Modes || seen[level]) return false;
        seen[level] = true;
        verified[level] = uint8_t(mode);
    }
    for (unsigned level = 0; level < Modes; ++level) byPriority[level] = verified[level];
    return true;
}

// Linux walks priorities 7 down to 0 and emits only enabled modes. Bit 31 of LPM_EN is a global enable, not a mode.
inline ModeState modes(uint32_t enable, uint32_t priority) {
    ModeState out;
    out.enable = enable;
    out.priority = priority;
    uint8_t byPriority[Modes];
    for (unsigned i = 0; i < Modes; ++i) byPriority[i] = DefaultPriority[i];
    out.priorityValid = priorityOrder(priority, byPriority);
    for (int level = Modes - 1; level >= 0; --level) {
        const uint8_t mode = byPriority[level];
        if (enable & (uint32_t(1) << mode)) out.order[out.count++] = mode;
    }
    return out;
}

// Completes `out` from out.requirements, which the caller has set; every other field must still hold its initial
// value. `live` is not part of `out`. The standby sample uses this form to build the state inside its snapshot:
// an IntervalState is about 1.4 KiB, too much to pass through a temporary on the kernel stack that sample runs on.
inline void completeInterval(IntervalState &out, uint32_t enable, uint32_t priority,
                             const uint32_t (&live)[Maps], bool liveValid) {
    const Requirements &requirements = out.requirements;
    out.modes = modes(enable, priority);
    out.liveValid = liveValid;
    for (unsigned map = 0; map < Maps; ++map) out.live[map] = live[map];
    out.maskValid = requirements.valid && out.modes.count <= requirements.blocks;
    if (!out.maskValid) return;
    // Linux pmc_core_pmt_get_lpm_req: the i-th enabled mode in priority order owns block i.
    for (unsigned i = 0; i < out.modes.count; ++i) {
        const unsigned mode = out.modes.order[i];
        for (unsigned map = 0; map < Maps; ++map) {
            out.mask[mode][map] = requirements.block[i][map];
            if (liveValid) out.unmet[mode][map] = out.mask[mode][map] & ~live[map];
        }
    }
}

inline IntervalState interval(const Requirements &requirements, uint32_t enable, uint32_t priority,
                              const uint32_t (&live)[Maps], bool liveValid) {
    IntervalState out;
    out.requirements = requirements;
    completeInterval(out, enable, priority, live, liveValid);
    return out;
}

// A consistent copy of what BigSurfPmtRequirements published at boot (PmtRequirements.cpp); any thread, no lock, no
// hardware access. False with out.valid false when the endpoint could not be read; the caller reports the
// requirement masks as unreadable and carries on.
bool copyRequirements(Requirements &out);

} }
