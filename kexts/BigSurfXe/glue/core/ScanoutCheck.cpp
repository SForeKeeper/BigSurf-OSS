// SPDX-License-Identifier: MIT
#include "ScanoutCheck.hpp"

namespace bsxe {

bool surfaceRange(uint32_t surf, uint32_t strideReg, uint32_t sizeReg, uint64_t &start, uint64_t &end) {
    const uint64_t stride = strideReg & 0xfffu;
    const uint64_t rows = ((sizeReg >> 16) & 0xffffu) + 1;
    if (!stride) return false;
    start = surf & ~0xfffull;
    const uint64_t bytes = stride * 64 * rows;  // < 2^12 * 2^6 * 2^17, no overflow
    end = (start + bytes + 0xfff) & ~0xfffull;
    return end <= 0x100000000ull;  // inside the 4 GiB GGTT
}

ScanoutResult compareScanout(const ScanoutSample &b, const ScanoutSample &n) {
    ScanoutResult r{};
    for (unsigned i = 0; i < kScanoutPipes; ++i) {
        const PipeScanout &x = b.pipe[i];
        const PipeScanout &y = n.pipe[i];
        if (!pipeLit(x)) { r.pipe[i] = PipeVerdict::SkippedPipeOff; continue; }
        ++r.litPipes;
        if (!byteEq(x.pteHash, y.pteHash, sizeof x.pteHash) || x.firstPte != y.firstPte ||
            x.lastPte != y.lastPte || x.patIndex != y.patIndex)
            r.pipe[i] = PipeVerdict::PteChanged;
        else if (x.transconf != y.transconf || x.planeCtl != y.planeCtl || x.planeStride != y.planeStride ||
                 x.planeSize != y.planeSize || x.planeSurf != y.planeSurf)
            r.pipe[i] = PipeVerdict::RegsChanged;
        else if (n.frame0[i] == n.frame1[i])
            r.pipe[i] = PipeVerdict::FrameStopped;
        else
            r.pipe[i] = PipeVerdict::Ok;
    }
    static constexpr PipeVerdict order[] = {PipeVerdict::PteChanged, PipeVerdict::RegsChanged,
                                            PipeVerdict::FrameStopped};
    static constexpr int32_t codes[] = {kRcPteHash, kRcPlaneRegs, kRcFrameStopped};
    for (unsigned k = 0; k < 3 && !r.rc; ++k)
        for (unsigned i = 0; i < kScanoutPipes; ++i)
            if (r.pipe[i] == order[k]) { r.rc = codes[k]; break; }
    return r;
}

const char *pipeVerdictName(PipeVerdict v) {
    switch (v) {
    case PipeVerdict::Ok: return "ok";
    case PipeVerdict::SkippedPipeOff: return "skipped-pipe-off";
    case PipeVerdict::PteChanged: return "pte-changed";
    case PipeVerdict::RegsChanged: return "regs-changed";
    case PipeVerdict::FrameStopped: return "frame-stopped";
    }
    return "unknown";
}

}  // namespace bsxe
