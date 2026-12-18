// SPDX-License-Identifier: MIT
// Config funnel accounting (buckets, slow ring, per-stage view) and the COMMAND guard decision.
#include "../../glue/core/CfgStats.hpp"
#include "../../glue/core/BalloonPlan.hpp"
#include "Check.hpp"

#include <cstddef>
#include <string>

// The core mirrors two C ABI structs of bsxe_hooks.h (X5) so it needs no XNU or xe header; keep them equal.
#if __has_include("../../glue/include/bsxe_hooks.h")
#include "../../glue/include/bsxe_hooks.h"
static_assert(sizeof(bsxe::CfgCounters) == sizeof(struct bsxe_cfg_stats), "CfgCounters layout");
static_assert(offsetof(bsxe::CfgCounters, max_ns) == offsetof(struct bsxe_cfg_stats, max_ns), "CfgCounters layout");
static_assert(offsetof(bsxe::CfgCounters, buckets) == offsetof(struct bsxe_cfg_stats, buckets), "CfgCounters layout");
static_assert(sizeof(bsxe::GgttRange) == sizeof(struct bsxe_range), "GgttRange layout");
static_assert(offsetof(bsxe::GgttRange, end) == offsetof(struct bsxe_range, end), "GgttRange layout");
#define BSXE_HOOKS_LAYOUT_CHECKED 1
#else
#define BSXE_HOOKS_LAYOUT_CHECKED 0
#endif

using namespace bsxe;

namespace {

void buckets() {
    struct { uint64_t ns; unsigned bucket; } cases[] = {
        {0, 0}, {9999, 0}, {10000, 1}, {99999, 1}, {100000, 2}, {999999, 2}, {1000000, 3},
        {9999999, 3}, {10000000, 4}, {99999999, 4}, {100000000, 5}, {600000000, 5}, {UINT64_MAX, 5}};
    for (auto c : cases) CHECK_EQ(cfgBucket(c.ns), c.bucket);
}

void accounting() {
    CfgStats s;
    s.setStage(2);
    CHECK(!s.recordAccess(0x50, 2, CfgRw::Read, 4000, "gmch"));
    CHECK(!s.recordAccess(0x04, 2, CfgRw::Write, 999999, "command"));
    CHECK(s.recordAccess(0x04, 2, CfgRw::Read, 1000000, "command"));  // exactly 1 ms counts as slow
    CHECK(s.recordAccess(kCfgRegCall, 0, CfgRw::Write, 600000000, "configureInterrupts"));
    s.recordCached();
    s.recordCached();
    s.recordRefused();
    const CfgCounters &c = s.counters();
    CHECK_EQ(c.reads, 2u);
    CHECK_EQ(c.writes, 2u);
    CHECK_EQ(c.cached, 2u);
    CHECK_EQ(c.refused, 1u);
    CHECK_EQ(c.over_1ms, 2u);
    CHECK_EQ(c.max_ns, 600000000u);
    CHECK_EQ(c.buckets[0], 1u);
    CHECK_EQ(c.buckets[2], 1u);
    CHECK_EQ(c.buckets[3], 1u);
    CHECK_EQ(c.buckets[5], 1u);
    CHECK_EQ(c.over_1ms, c.buckets[3] + c.buckets[4] + c.buckets[5]);
    CHECK_EQ(s.slowCount(), 2u);
    CHECK_EQ(s.slow(0).reg, 0x04);
    CHECK_EQ(s.slow(0).stage, 2);
    CHECK_EQ(std::string(s.slow(1).tag), std::string("configureInterrupts"));
    CHECK_EQ(s.slow(1).width, 0);
    CHECK_EQ(s.stageReads(), 2u);
    CHECK_EQ(s.stageMaxNs(), 600000000u);
    s.setStage(3);
    CHECK_EQ(s.stageReads(), 0u);
    CHECK_EQ(s.stageMaxNs(), 0u);
    s.recordAccess(0x10, 4, CfgRw::Read, 20, "bar0");
    CHECK_EQ(s.stageReads(), 1u);
    CHECK_EQ(s.stageMaxNs(), 20u);
    CHECK_EQ(s.counters().max_ns, 600000000u);
    // Ring keeps the newest 32 in order.
    for (unsigned i = 0; i < 40; ++i) s.recordAccess(static_cast<uint16_t>(i), 4, CfgRw::Read, 2000000 + i, nullptr);
    CHECK_EQ(s.slowTotal(), 42u);
    CHECK_EQ(s.slowCount(), 32u);
    CHECK_EQ(s.slow(0).reg, 8);
    CHECK_EQ(s.slow(31).reg, 39);
    CHECK_EQ(s.slow(99).reg, 39);  // out of range clamps to the newest
    CHECK_EQ(std::string(s.slow(0).tag), std::string(""));
    // Long tags are truncated and terminated.
    std::string tag(100, 't');
    s.recordAccess(1, 1, CfgRw::Read, 5000000, tag.c_str());
    CHECK_EQ(std::string(s.slow(31).tag).size(), kCfgTagMax - 1);
    s.reset();
    CHECK_EQ(s.counters().reads, 0u);
    CHECK_EQ(s.slowCount(), 0u);
}

void commandGuard() {
    const uint16_t on = kPciCommandIo | kPciCommandMemory | kPciCommandMaster;  // 0x7
    // pci_enable_io / pci_enable_busmaster RMW with bits already set: dropped.
    CHECK(commandWriteDecision(on, on) == CommandWrite::Drop);
    CHECK(commandWriteDecision(0x0406, 0x0406) == CommandWrite::Drop);
    // pci_disable_io (Memory clear) at teardown, Bus Master clear, I/O clear: refused.
    CHECK(commandWriteDecision(on, on & ~kPciCommandMemory) == CommandWrite::Refuse);
    CHECK(commandWriteDecision(on, on & ~kPciCommandMaster) == CommandWrite::Refuse);
    CHECK(commandWriteDecision(on, on & ~kPciCommandIo) == CommandWrite::Refuse);
    // #683: after S4 Memory and Bus Master come back on, I/O only with an I/O BAR, other bits kept
    CHECK_EQ(commandAfterResume(0x0000, false), static_cast<uint16_t>(kPciCommandMemory | kPciCommandMaster));
    CHECK_EQ(commandAfterResume(0x0400, false), static_cast<uint16_t>(0x0400 | kPciCommandMemory | kPciCommandMaster));
    CHECK_EQ(commandAfterResume(0x0000, true), static_cast<uint16_t>(kPciCommandIo | kPciCommandMemory | kPciCommandMaster));
    CHECK(commandWriteDecision(0x0406, commandAfterResume(0x0406, false)) == CommandWrite::Drop);  // restored: no write
    // #749: the S4 suspend clears Bus Master only; the resume after it sets it again
    CHECK_EQ(commandAfterSuspend(0x0406), static_cast<uint16_t>(0x0402));
    CHECK_EQ(commandAfterSuspend(0x0402), static_cast<uint16_t>(0x0402));
    CHECK_EQ(commandAfterResume(commandAfterSuspend(0x0406), false), static_cast<uint16_t>(0x0406));
    CHECK(commandWriteDecision(on, 0) == CommandWrite::Refuse);
    CHECK(commandWriteDecision(0x0406, 0x0404 | 0x400) == CommandWrite::Refuse);
    // Setting a new bit, or changing an unguarded bit (INTx disable 0x400): passes.
    CHECK(commandWriteDecision(0x0002, 0x0006) == CommandWrite::Pass);
    CHECK(commandWriteDecision(on, on | 0x400) == CommandWrite::Pass);
    CHECK(commandWriteDecision(on | 0x400, on) == CommandWrite::Pass);
    // Clearing a guarded bit that was already clear is not a clear.
    CHECK(commandWriteDecision(0x0006, 0x0006) == CommandWrite::Drop);
    CHECK(commandWriteDecision(0x0006, 0x0406) == CommandWrite::Pass);
    // Exhaustive over the low 3 bits plus one unguarded bit.
    for (unsigned c = 0; c < 16; ++c)
        for (unsigned v = 0; v < 16; ++v) {
            uint16_t cached = static_cast<uint16_t>((c & 7) | ((c & 8) << 7));
            uint16_t value = static_cast<uint16_t>((v & 7) | ((v & 8) << 7));
            CommandWrite want = (cached & 7 & ~value) ? CommandWrite::Refuse
                                : value == cached     ? CommandWrite::Drop
                                                      : CommandWrite::Pass;
            CHECK(commandWriteDecision(cached, value) == want);
        }
    // LinuxKPI pci_enable_device sets I/O decode unconditionally; without an assigned I/O BAR it is not set (Linux
    // pci_enable_resources), so pci_enable_io(SYS_RES_IOPORT) on Memory|Bus Master becomes a dropped write.
    const uint16_t memMaster = kPciCommandMemory | kPciCommandMaster;
    CHECK_EQ(commandWithoutUnbackedIo(memMaster, memMaster | kPciCommandIo, false), memMaster);
    CHECK(commandWriteDecision(memMaster, commandWithoutUnbackedIo(memMaster, memMaster | kPciCommandIo, false)) ==
          CommandWrite::Drop);
    CHECK_EQ(commandWithoutUnbackedIo(memMaster, memMaster | kPciCommandIo, true), memMaster | kPciCommandIo);
    // Already on (firmware set it): left as asked; a clear is not touched here (the guard refuses it).
    CHECK_EQ(commandWithoutUnbackedIo(on, on, false), on);
    CHECK_EQ(commandWithoutUnbackedIo(on, memMaster, false), memMaster);
    CHECK(commandWriteDecision(on, commandWithoutUnbackedIo(on, memMaster, false)) == CommandWrite::Refuse);
    // Other bits pass through unchanged; only the I/O bit is ever removed.
    CHECK_EQ(commandWithoutUnbackedIo(0x0002, 0x0407, false), 0x0406);
    CHECK_EQ(commandWithoutUnbackedIo(0x0002, 0x0006, false), 0x0006);
    for (unsigned c = 0; c < 8; ++c)
        for (unsigned v = 0; v < 8; ++v)
            for (int io = 0; io < 2; ++io) {
                const uint16_t got = commandWithoutUnbackedIo(static_cast<uint16_t>(c), static_cast<uint16_t>(v), io);
                const bool strip = !io && !(c & 1) && (v & 1);
                CHECK_EQ(got, static_cast<uint16_t>(strip ? v & ~1u : v));
            }
}

}  // namespace

int main() {
    buckets();
    accounting();
    commandGuard();
    return finishSuite("cfg-stats", BSXE_HOOKS_LAYOUT_CHECKED ? "\"hooks_layout\":true" : "\"hooks_layout\":false");
}
