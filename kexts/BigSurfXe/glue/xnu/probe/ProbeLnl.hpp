// SPDX-License-Identifier: MIT
// ProbeHw over drivers/GPU (PLAN.md X12): LnlRegisters for GMD/forcewake qualification, the forcewake leases, the
// Wa_22019338487 media barrier and the GGTT posting read; the same Wa_15015404425 raw-read discipline for the
// accesses LnlRegisters does not expose. drivers/GPU is used read-only (no edit there).
//
// Why some accesses bypass LnlRegisters:
//   - readGgtt/writeGgtt refuse addresses below lnlGgttStart (8 MiB, GpuMemory.hpp:10), but xe's GGTT starts at
//     wopcm = 2 MiB (6.14 xe_wopcm.c:56) and its initial clear covers [2 MiB, size), so the scan and the scrub
//     must cover [2 MiB, 8 MiB) too; readGgtt also needs both forcewake leases, which the per-stage scanout
//     checks cannot take while xe owns the kernel forcewake bit (the same bit, xe_force_wake.c:39-40).
//   - rawRead is private; display/ack/interrupt registers need no forcewake.
//   - qualifyScanoutPat reports a mask of 0x3c entries, not the values the PAT baseline publishes.
// Each bypass repeats GpuRegisters.cpp's sequence (cited at the definition).
//
// drivers/GPU is not yet in the kext work tree (build-config.json pending_sources; X4 copies it). Until then the
// kernel build sees no GpuRegisters.hpp: that is a build error (A42); the -5 what=no-lnl-backend path stays for the
// freestanding core only.
#ifndef BSXE_PROBELNL_HPP
#define BSXE_PROBELNL_HPP

#include "ProbeCore.hpp"

#if __has_include("GpuRegisters.hpp")
#define BSXE_PROBE_HAVE_LNL 1
#include "GpuRegisters.hpp"

namespace bsxe {

class LnlProbeHw final : public ProbeHw {
public:
    // `io` is the probe's UC BAR0 transport (16 MiB). One object per API call: LnlRegisters qualifies once.
    explicit LnlProbeHw(BigSurfGpu::RegisterIo &io) : io_(io), regs_(io), awake_(false) {}
    LnlProbeHw(const LnlProbeHw &) = delete;
    LnlProbeHw &operator=(const LnlProbeHw &) = delete;

    int read32(uint32_t offset, uint32_t &value) override;
    int readPte(uint64_t index, uint64_t &pte) override;
    int writePte(uint64_t index, uint64_t pte) override;
    int qualify() override;
    int wake(bool on) override;
    int readPat(unsigned index, uint32_t &gt, uint32_t &media) override;
    int readAwake32(uint32_t offset, uint32_t &value) override;
    int mediaBarrier() override;
    int flushGgtt() override;
    uint64_t nowUs() override { return io_.nowUs(); }

private:
    int flushReads();

    BigSurfGpu::RegisterIo &io_;
    BigSurfGpu::LnlRegisters regs_;
    bool awake_;
};

}  // namespace bsxe

#else
#error "GpuRegisters.hpp not on the include path: the build must copy drivers/GPU (build-config.json repo_sources, A42)"
#endif

#endif
