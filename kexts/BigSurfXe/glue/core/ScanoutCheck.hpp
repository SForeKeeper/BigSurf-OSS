// SPDX-License-Identifier: MIT
// Scanout-intact comparator (glue-plan.md §2.6, PLAN.md D23): registers + GGTT PTE hash + frame counter.
// The kernel side reads the values through its UC BAR0 mapping; nothing here touches hardware.
#ifndef BSXE_SCANOUTCHECK_HPP
#define BSXE_SCANOUTCHECK_HPP

#include "Core.hpp"

namespace bsxe {

// Pipes A-D: xe2_lpd's default pipe_mask (drm-kmod intel_display_device.c:1336-1337). The fused mask is not
// known here; a pipe that is off at baseline is skipped, so checking all four costs nothing.
constexpr unsigned kScanoutPipes = 4;

// Register offsets for pipe A; pipe p adds p * kPipeStride (B 0x71xxx, C 0x72xxx, D 0x73xxx). Plane 1: 6.14 skl_universal_plane_regs.h:31,102,124,153.
constexpr uint32_t kRegTransconf = 0x70008;
constexpr uint32_t kRegPipeFrameCount = 0x70040;
constexpr uint32_t kRegPlaneCtl = 0x70180;
constexpr uint32_t kRegPlaneStride = 0x70188;
constexpr uint32_t kRegPlaneSize = 0x70190;
constexpr uint32_t kRegPlaneSurf = 0x7019c;
constexpr uint32_t kPipeStride = 0x1000;
constexpr uint32_t kTransconfEnable = 1u << 31;

struct PipeScanout {
    uint32_t transconf;
    uint32_t planeCtl, planeStride, planeSize, planeSurf;
    uint8_t pteHash[32];  // SHA-256 over the little-endian PTEs of surfaceRange()
    uint64_t firstPte, lastPte;
    uint32_t patIndex;    // PAT index of the first PTE
};

struct ScanoutSample {
    PipeScanout pipe[kScanoutPipes];
    uint32_t frame0[kScanoutPipes];  // frame counter, then again 100 ms later
    uint32_t frame1[kScanoutPipes];
};

enum class PipeVerdict : uint8_t { Ok, SkippedPipeOff, PteChanged, RegsChanged, FrameStopped };

struct ScanoutResult {
    int32_t rc;            // 0, kRcPteHash, kRcPlaneRegs or kRcFrameStopped (first failing pipe, in that order)
    unsigned litPipes;     // pipes lit at baseline
    PipeVerdict pipe[kScanoutPipes];
};

inline bool pipeLit(const PipeScanout &p) { return (p.transconf & kTransconfEnable) != 0; }

// GGTT byte range of the plane's surface: [SURF & ~0xfff, + stride * 64 * (height + 1)) rounded up to 4 KiB,
// with stride = PLANE_STRIDE[11:0] (64-byte units) and height = PLANE_SIZE[31:16] (lines minus one).
// Returns false on overflow or a zero stride.
bool surfaceRange(uint32_t surf, uint32_t strideReg, uint32_t sizeReg, uint64_t &start, uint64_t &end);
// Compares a sample with the stage-2 baseline. A pipe off at baseline is skipped. For a lit pipe, a changed
// PTE hash/first/last/PAT index is -1001, otherwise changed TRANSCONF or plane registers -1003 (they also
// explain a stopped counter), otherwise a frame counter that did not advance -1002. No lit pipe at all gives
// rc 0 with litPipes 0; the caller records `skipped-pipe-off`.
ScanoutResult compareScanout(const ScanoutSample &baseline, const ScanoutSample &now);

const char *pipeVerdictName(PipeVerdict v);

}  // namespace bsxe

#endif
