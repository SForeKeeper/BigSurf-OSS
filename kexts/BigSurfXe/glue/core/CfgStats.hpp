// SPDX-License-Identifier: MIT
// Accounting for the timed config-space funnel and the COMMAND guard decision (PLAN.md §6.3, §6.5).
//
// The platform layer (bsxe_pci.cpp) times every config cycle to 00:02.0 and every IOPCIDevice call it wraps
// with BSXE_TIMED_PCI, and reports it here. Callers serialise access (the funnel holds its own lock); this
// class has no locking of its own.
#ifndef BSXE_CFGSTATS_HPP
#define BSXE_CFGSTATS_HPP

#include "Core.hpp"

namespace bsxe {

// Same field order and types as `struct bsxe_cfg_stats` in bsxe_hooks.h (PLAN.md §4.1).
struct CfgCounters {
    uint64_t reads, writes, cached, refused, over_1ms, max_ns, buckets[6];
};

enum class CfgRw : uint8_t { Read, Write };

constexpr unsigned kCfgBuckets = 6;  // <10us, <100us, <1ms, <10ms, <100ms, >=100ms
constexpr unsigned kCfgSlowRing = 32;
constexpr uint64_t kCfgSlowNs = 1000000;  // "over 1 ms": ns >= 1 ms, i.e. buckets 3-5
constexpr size_t kCfgTagMax = 24;
constexpr uint16_t kCfgRegCall = 0xffff;  // reg value for a wrapped IOPCIDevice call (width 0)

struct CfgSlowEntry {
    uint16_t reg;
    uint8_t width;  // 1, 2, 4, or 0 for a wrapped call
    CfgRw rw;
    uint8_t stage;
    uint64_t ns;
    char tag[kCfgTagMax];
};

unsigned cfgBucket(uint64_t ns);

class CfgStats {
public:
    CfgStats() { reset(); }
    void reset();

    // A timed access that reached the hardware. Returns true when it was slow (>= 1 ms): the caller then logs
    // `ev=cfg-slow` with the same values. The entry also goes into the 32-entry slow ring (oldest replaced).
    bool recordAccess(uint16_t reg, uint8_t width, CfgRw rw, uint64_t ns, const char *tag);
    void recordCached() { ++c_.cached; }
    void recordRefused() { ++c_.refused; }

    // Per-stage view: setStage() marks the start of a stage (reads counted and max taken from here on).
    void setStage(int stage);
    int stage() const { return stage_; }
    uint64_t stageReads() const { return c_.reads - stageReadsBase_; }
    uint64_t stageMaxNs() const { return stageMaxNs_; }

    const CfgCounters &counters() const { return c_; }
    // Number of retained slow entries (<= 32), oldest first through slow(i); slowTotal() counts all ever seen.
    unsigned slowCount() const { return slowTotal_ < kCfgSlowRing ? static_cast<unsigned>(slowTotal_) : kCfgSlowRing; }
    const CfgSlowEntry &slow(unsigned i) const;
    uint64_t slowTotal() const { return slowTotal_; }

private:
    CfgCounters c_;
    CfgSlowEntry ring_[kCfgSlowRing];
    uint64_t slowTotal_;
    uint64_t stageReadsBase_;
    uint64_t stageMaxNs_;
    int stage_;
};

// PCI COMMAND (0x04) bits the guard protects on 00:02.0.
constexpr uint16_t kPciCommandIo = 1u << 0;
constexpr uint16_t kPciCommandMemory = 1u << 1;
constexpr uint16_t kPciCommandMaster = 1u << 2;

enum class CommandWrite : uint8_t {
    Drop,    // value equals the cached COMMAND: no config cycle
    Refuse,  // would clear I/O, Memory or Bus Master that is currently set: log ev=cfg-refused
    Pass,    // any other change: timed write, cache updated to `value`
};

CommandWrite commandWriteDecision(uint16_t cached, uint16_t value);

// I/O decoding only for a device that has an I/O BAR, as Linux's pci_enable_device does (pci_enable_resources sets
// PCI_COMMAND_IO only for an IORESOURCE_IO resource). FreeBSD's LinuxKPI pci_enable_device sets PCIM_CMD_PORTEN
// unconditionally (linux/pci.h pci_enable_device -> pci_enable_io(SYS_RES_IOPORT); NullMoth nmx_bus.c pci_enable_io),
// so xe's pcim_enable_device would turn on legacy I/O decode of 00:02.0 under WindowServer. Returns `value` without
// the I/O bit when the write would newly set it and IOKit assigned no I/O BAR; otherwise `value` unchanged (a clear is
// left to commandWriteDecision, which refuses it).
uint16_t commandWithoutUnbackedIo(uint16_t cached, uint16_t value, bool ioBarAssigned);

// #683 H2.2: COMMAND after an S4 resume, as Linux's xe_pci_resume leaves it: pci_enable_device turns on decoding for
// the BARs the device has (Memory; I/O only with an I/O BAR, commandWithoutUnbackedIo's rule) and pci_set_master Bus
// Master. `readBack` is COMMAND as IOPCIFamily restored it; the other bits stay.
uint16_t commandAfterResume(uint16_t readBack, bool ioBarAssigned);

// #749: COMMAND after an S4 suspend, as Linux's xe_pci_suspend leaves it: pci_disable_device clears Bus Master only
// (Memory and I/O decode stay, so WindowServer's BAR2 mapping keeps decoding). `readBack` is COMMAND as read.
uint16_t commandAfterSuspend(uint16_t readBack);

}  // namespace bsxe

#endif
