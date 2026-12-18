// Host tests for the stage-0 decision logic and RAPL energy readout the kext runs (Probe.hpp):
// boot-argument, profile check, layout, and domain energy MSR sampling.
#include "../Probe.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

using namespace bss;

static void arguments() {
    struct { const char *in; Mode mode; bool invalid; } cases[] = {
        {nullptr, Mode::Hook, false}, {"0", Mode::Off, false}, {"observe", Mode::Observe, false},
        {"1", Mode::Hook, false}, {"", Mode::Observe, true}, {"00", Mode::Observe, true},
        {"off", Mode::Observe, true}, {"observe1", Mode::Observe, true},
    };
    for (auto &c : cases) {
        Argument a = parseArgument(c.in);
        CHECK(a.mode == c.mode && a.invalid == c.invalid);
    }
}

// A running kernel: byte contents at slid addresses; counts the comparisons the check makes.
struct Kernel {
    std::map<uint64_t, std::vector<uint8_t>> regions;
    std::vector<uint64_t> compared;
    void put(uint64_t address, const void *bytes, size_t length) {
        auto p = static_cast<const uint8_t *>(bytes);
        regions[address] = std::vector<uint8_t>(p, p + length);
    }
    bool equal(uint64_t address, const uint8_t *expected, size_t length) {
        compared.push_back(address);
        for (auto &r : regions)
            if (r.first <= address && address + length <= r.first + r.second.size())
                return std::memcmp(r.second.data() + (address - r.first), expected, length) == 0;
        return false;
    }
};

static const char UUID[] = "1291D44A-C0CD-3AC7-A9E4-CA2749B33959";
static const Target Targets[] = {
    {"_kernel_uuid_string", 0xffffff8001375000}, {"_choose_processor_smt", 0xffffff80003926d0},
    {"_processor_init", 0xffffff8000384b90}, {nullptr, 0xffffff800038aba0},
};
static const uint8_t Bytes[] = {0x55, 0x48, 0x89, 0xe5, 0x4d, 0x09, 0x6f, 0x28, 0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
static const Check Checks[] = {{1, 4, 0, 0}, {2, 4, 0x4fa, 4}, {3, 6, 0, 8}};
static constexpr uint64_t Slide = 0x1a400000;

static Kernel healthy(uint64_t resolved[4]) {
    Kernel k;
    k.put(Targets[0].address + Slide, UUID, sizeof(UUID));
    k.put(Targets[1].address + Slide, Bytes, 4);
    k.put(Targets[2].address + Slide + 0x4fa, Bytes + 4, 4);
    k.put(Targets[3].address + Slide, Bytes + 8, 6);
    for (unsigned i = 0; i < 4; ++i) resolved[i] = Targets[i].name ? Targets[i].address + Slide : 0;
    return k;
}

static ProfileVerdict run(Kernel &k, const uint64_t resolved[4]) {
    return verifyProfile(UUID, 0, Targets, 4, resolved, Checks, 3, Bytes, k);
}

static void profile() {
    uint64_t resolved[4];
    {
        Kernel k = healthy(resolved);
        ProfileVerdict v = run(k, resolved);
        CHECK(v.result == ProfileResult::Ok && v.slide == Slide);
        // The unnamed target is compared at its profile address plus the slide.
        CHECK(k.compared.size() == 4 && k.compared[3] == Targets[3].address + Slide);
    }
    {   // Another kernel build: only the UUID string is compared, nothing located by slide is touched.
        Kernel k = healthy(resolved);
        char other[sizeof(UUID)];
        std::memcpy(other, UUID, sizeof(UUID));
        other[0] = '2';
        k.put(Targets[0].address + Slide, other, sizeof(other));
        ProfileVerdict v = run(k, resolved);
        CHECK(v.result == ProfileResult::UUIDMismatch && k.compared.size() == 1);
    }
    {   // Lilu could not solve a symbol.
        Kernel k = healthy(resolved);
        resolved[2] = 0;
        ProfileVerdict v = run(k, resolved);
        CHECK(v.result == ProfileResult::MissingSymbol && v.target == 2 && k.compared.empty());
    }
    {   // A symbol moved relative to the others (a rebuilt kernel with the same UUID string would not, a wrong
        // profile address would): no code byte is compared.
        Kernel k = healthy(resolved);
        resolved[2] += 0x10;
        ProfileVerdict v = run(k, resolved);
        CHECK(v.result == ProfileResult::SlideMismatch && v.target == 2 && k.compared.size() == 1);
    }
    {   // An instruction carrying an offset differs: reported with its target and offset, later checks skipped.
        Kernel k = healthy(resolved);
        const uint8_t patched[] = {0x4d, 0x09, 0x6f, 0x30};
        k.put(Targets[2].address + Slide + 0x4fa, patched, 4);
        ProfileVerdict v = run(k, resolved);
        CHECK(v.result == ProfileResult::BytesMismatch && v.target == 2 && v.offset == 0x4fa && k.compared.size() == 3);
    }
    {   // The unnamed function is not where the profile says (prologue bytes absent).
        Kernel k = healthy(resolved);
        k.regions.erase(Targets[3].address + Slide);
        ProfileVerdict v = run(k, resolved);
        CHECK(v.result == ProfileResult::BytesMismatch && v.target == 3);
    }
}

struct Machine {
    PsetView psets[MaxPsets] = {};
    CpuView cpus[MaxCPUs] = {};
    unsigned psetCount = 0, numPsets = 0, cpuCount = 8;
    // CPUs 0-3 are P cores, 4-7 E cores (APIC 0-24 and 64-70 on the Surface). The populated pset_array slots
    // are 0 and 2, as cpu_topology_start leaves them on x86 (second pset created with id 2).
    Machine(unsigned count, const unsigned *psetOf) {
        psetCount = numPsets = count;
        for (unsigned p = 0; p < count; ++p) {
            psets[p].address = 0xffffff9000000000 + p * 0x1000;
            psets[p].slot = psets[p].id = uint8_t(p ? p + 1 : 0);
        }
        for (unsigned c = 0; c < 8; ++c) {
            cpus[c] = {true, psets[psetOf[c]].address, int32_t(c), true, true, uint8_t(c < 4 ? CoreTypeCore : CoreTypeAtom)};
            psets[psetOf[c]].cpuMask |= 1ull << c;
        }
    }
    LayoutVerdict classify() { return classifyLayout(psets, psetCount, numPsets, cpus, cpuCount); }
};

static void layout() {
    const unsigned one[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    const unsigned split[8] = {0, 0, 0, 0, 1, 1, 1, 1};
    const unsigned swapped[8] = {1, 1, 1, 1, 0, 0, 0, 0};
    const unsigned mixed[8] = {0, 0, 0, 1, 1, 1, 1, 0};
    {
        LayoutVerdict v = Machine(1, one).classify();
        CHECK(v.layout == Layout::A && v.pMask == 0x0f && v.eMask == 0xf0);
    }
    {   // The Surface (stage 0): pset_array[0] = P, pset_array[2] = E, sched_num_psets = 2.
        LayoutVerdict v = Machine(2, split).classify();
        CHECK(v.layout == Layout::B && v.pMask == 0x0f && v.eMask == 0xf0);
    }
    CHECK(Machine(2, swapped).classify().layout == Layout::B);  // E cores in pset 0
    CHECK(Machine(2, mixed).classify().layout == Layout::Other);
    {   // Booted with cpus=6: not the machine the masks are laid out for.
        Machine m(1, one);
        m.cpuCount = 6;
        CHECK(m.classify().layout == Layout::Other);
    }
    {   // A CPU that did not answer the CPUID rendezvous: no verdict.
        Machine m(2, split);
        m.cpus[5].coreType = 0;
        CHECK(m.classify().layout == Layout::Incomplete);
    }
    {   // processor_array entry not yet published.
        Machine m(2, split);
        m.cpus[7].present = false;
        CHECK(m.classify().layout == Layout::Incomplete);
    }
    {   // A processor names a pset no populated slot holds: the masks are still complete (stage 0 read 0x10).
        Machine m(1, split);
        m.numPsets = 2;
        LayoutVerdict v = m.classify();
        CHECK(v.layout == Layout::Other && v.pMask == 0x0f && v.eMask == 0xf0);
    }
    {   // sched_num_psets counts more psets than the slots hold.
        Machine m(2, split);
        m.numPsets = 3;
        CHECK(m.classify().layout == Layout::Other);
    }
    {   // A pset whose pset_id is not its slot.
        Machine m(2, split);
        m.psets[1].id = 1;
        CHECK(m.classify().layout == Layout::Other);
    }
    {   // The pset's own cpu_bitmask disagrees with the processors' back pointers.
        Machine m(2, split);
        m.psets[1].cpuMask = 0x70;
        CHECK(m.classify().layout == Layout::Other);
    }
    {   // A third, empty pset.
        Machine m(2, split);
        m.psetCount = m.numPsets = 3;
        m.psets[2].address = 0xffffff9000002000;
        m.psets[2].slot = m.psets[2].id = 3;
        CHECK(m.classify().layout == Layout::Other);
    }
    {   // cpu_id not equal to the processor_array index: captures (keyed by cpu_number) would not line up.
        Machine m(1, one);
        m.cpus[2].cpuId = 3;
        CHECK(m.classify().layout == Layout::Other);
    }
}

// Fault-injecting MSR double for bss::readEnergy (energySysctl): absent entries raise #GP (rdmsr_carefully != 0).
struct MsrDouble {
    std::map<uint32_t, uint64_t> values;
    std::vector<uint32_t> reads;
    bool read(uint32_t msr, uint64_t &out) {
        reads.push_back(msr);
        auto it = values.find(msr);
        if (it == values.end()) return false;
        out = it->second;
        return true;
    }
};

static void energy() {
    {   // Lunar Lake with PP0, PP1 and PSys counting; PSys carries an upper 32-bit timestamp (SDM vol. 4 64DH).
        MsrDouble m {{{0x606, 0xa0e03}, {0x611, 0x1000}, {0x639, 0x600}, {0x641, 0x200},
                      {0x64d, 0x1234567800001800ull}}, {}};
        EnergySample s = readEnergy(m);
        CHECK(s.ok && m.reads.size() == 5);
        CHECK(s.unit == 0xa0e03 && s.pkg == 0x1000 && s.domainMask == 0x7);
        CHECK(s.domain[0] == 0x600 && s.domain[1] == 0x200 && s.domain[2] == 0x1800);
    }
    {   // Unwired PSys: bits 31:0 are 0 even when bits 63:32 are non-zero (rapl_check_domain ENERGY_STATUS_MASK).
        MsrDouble m {{{0x606, 0xa0e03}, {0x611, 0x1000}, {0x639, 0x600}, {0x641, 0x200},
                      {0x64d, 0xdeadbeef00000000ull}}, {}};
        EnergySample s = readEnergy(m);
        CHECK(s.ok && s.domainMask == 0x3 && s.domain[2] == 0);
    }
    {   // Optional domain raises #GP (PP1 unimplemented): package, PP0 and PSys still read.
        MsrDouble m {{{0x606, 0xa0e03}, {0x611, 0x1000}, {0x639, 0x600}, {0x64d, 0x1800}}, {}};
        EnergySample s = readEnergy(m);
        CHECK(s.ok && m.reads.size() == 5 && s.domainMask == 0x5 && s.domain[0] == 0x600 && s.domain[1] == 0 &&
              s.domain[2] == 0x1800);
    }
    {   // MSR_RAPL_POWER_UNIT raises #GP: fails immediately without reading energy counters.
        MsrDouble m {{{0x611, 0x1000}, {0x639, 0x600}}, {}};
        EnergySample s = readEnergy(m);
        CHECK(!s.ok && m.reads.size() == 1 && s.domainMask == 0);
    }
    {   // MSR_PKG_ENERGY_STATUS raises #GP: fails after reading 0x606 and 0x611 without probing optional domains.
        MsrDouble m {{{0x606, 0xa0e03}, {0x639, 0x600}}, {}};
        EnergySample s = readEnergy(m);
        CHECK(!s.ok && m.reads.size() == 2 && s.domainMask == 0);
    }
}

int main() {
    arguments();
    profile();
    layout();
    energy();
    std::printf("ProbeTests: %u checks passed\n", checks);
    return 0;
}
