// SPDX-License-Identifier: MIT
#include "ProbeLnl.hpp"

#if BSXE_PROBE_HAVE_LNL

namespace bsxe {

namespace {
using BigSurfGpu::Gt;
using BigSurfGpu::Result;

constexpr uint32_t kReadFlush = 0x130030;  // GpuRegisters.cpp:10 (Wa_15015404425)
constexpr uint32_t kGsm = 0x800000;        // GpuRegisters.cpp:11
constexpr uint32_t kMcrSemaphore = 0xfd0;  // GpuRegisters.cpp:89
constexpr uint32_t kMcrSelector = 0xfd4;
constexpr uint32_t kMcrGroup0Instance0 = 0x80000000u;  // GpuRegisters.cpp:105 (multicast stays enabled for reads)
constexpr uint32_t kPat = 0x4800;

int mapResult(Result r) {
    switch (r) {
    case Result::Ok: return 0;
    case Result::Busy: return -kEBUSY;
    case Result::Invalid: return -kEINVAL;
    default: return -kEIO;
    }
}
}  // namespace

// GpuRegisters.cpp:17-23: four tile-relative dummy writes before every MMIO read.
int LnlProbeHw::flushReads() {
    for (unsigned i = 0; i < 4; ++i)
        if (io_.write32(kReadFlush, 0) != Result::Ok) return -kEIO;
    return 0;
}

int LnlProbeHw::read32(uint32_t offset, uint32_t &value) {
    if ((offset & 3) || offset >= 0x400000) return -kEINVAL;  // GpuRegisters.cpp:18 (tile-relative registers only)
    if (flushReads()) return -kEIO;
    if (io_.read32(offset, value) != Result::Ok || value == UINT32_MAX) return -kEIO;
    return 0;
}

// GpuRegisters.cpp:135-144 (readGgtt) without its [8 MiB, GUC_GGTT_TOP) window and lease requirement.
int LnlProbeHw::readPte(uint64_t index, uint64_t &pte) {
    if (index >= kGsmEntries) return -kEINVAL;
    if (flushReads()) return -kEIO;
    if (io_.read64(kGsm + static_cast<uint32_t>(index * 8), pte) != Result::Ok || pte == UINT64_MAX) return -kEIO;
    return 0;
}

// GpuRegisters.cpp:121-134 (writeGgtt) for the zero PTE only, without the 8 MiB floor. Leases are required.
int LnlProbeHw::writePte(uint64_t index, uint64_t pte) {
    if (index >= kGsmEntries || pte != 0) return -kEINVAL;
    if (!awake_) return -kEINVAL;
    return io_.write64(kGsm + static_cast<uint32_t>(index * 8), pte) == Result::Ok ? 0 : -kEIO;
}

int LnlProbeHw::qualify() {
    switch (regs_.qualify()) {
    case Result::Ok: return 0;
    case Result::Conflict: return kRcForcewakeBusy;
    case Result::Invalid: return kRcProbeIdentity;
    case Result::Busy: return -kEBUSY;
    default: return -kEIO;
    }
}

int LnlProbeHw::wake(bool on) {
    if (on) {
        if (awake_) return 0;
        if (regs_.acquire(Gt::Primary) != Result::Ok) return -kEIO;
        if (regs_.acquire(Gt::Media) != Result::Ok) {
            (void)regs_.release(Gt::Primary);
            return -kEIO;
        }
        awake_ = true;
        return 0;
    }
    if (!awake_) return 0;
    awake_ = false;
    const Result media = regs_.release(Gt::Media);
    const Result primary = regs_.release(Gt::Primary);
    return media == Result::Ok && primary == Result::Ok ? 0 : -kEIO;
}

// The steering sequence of LnlRegisters::qualifyScanoutPat (GpuRegisters.cpp:86-120), returning the raw values:
// take the MCR hardware semaphore (bounded: 10 tries / 10 us), select group 0 / instance 0, read the primary
// GT's PAT entry, read the media GT's (not MCR), release the semaphore. Never touches the selector or releases the
// semaphore when it was not acquired.
int LnlProbeHw::readPat(unsigned index, uint32_t &gt, uint32_t &media) {
    if (index >= kPatEntries || !awake_) return -kEINVAL;
    const uint64_t start = io_.nowUs();
    bool acquired = false;
    for (unsigned tries = 0; tries <= 10; ++tries) {
        uint32_t value = 0;
        if (read32(kMcrSemaphore, value)) return -kEIO;
        if (value & 1) { acquired = true; break; }
        const uint64_t now = io_.nowUs();
        if (now < start || now - start >= 10) break;
        io_.delayUs(1);
    }
    if (!acquired) return -kEBUSY;
    int rc = 0;
    if (io_.write32(kMcrSelector, kMcrGroup0Instance0) != Result::Ok) rc = -kEIO;
    if (!rc && (read32(kPat + 4 * index, gt) || read32(kMediaBase + kPat + 4 * index, media))) rc = -kEIO;
    if (io_.write32(kMcrSemaphore, 1) != Result::Ok) rc = -kEIO;
    return rc;
}

int LnlProbeHw::readAwake32(uint32_t offset, uint32_t &value) { return mapResult(regs_.read32(offset, value)); }
int LnlProbeHw::mediaBarrier() { return mapResult(regs_.mediaWriteBarrier()); }
int LnlProbeHw::flushGgtt() { return mapResult(regs_.flushGgttWrites()); }

}  // namespace bsxe

#endif
