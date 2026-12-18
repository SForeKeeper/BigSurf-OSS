// SPDX-License-Identifier: MIT
// Scanout comparator and surface-range arithmetic.
#include "../../glue/core/ScanoutCheck.hpp"
#include "../../glue/core/Sha256.hpp"
#include "Check.hpp"

using namespace bsxe;

namespace {

ScanoutSample baseline() {
    ScanoutSample s{};
    PipeScanout &p = s.pipe[0];
    p.transconf = kTransconfEnable | 0x0;
    p.planeCtl = 0x84001400;
    p.planeStride = 100;  // 6400 bytes = 1600 * 4
    p.planeSize = ((1200 - 1) << 16) | (1600 - 1);
    p.planeSurf = 0x800000;
    const char pte[] = "pte-bytes";
    sha256(pte, sizeof pte, p.pteHash);
    p.firstPte = 0x2000800003ull;
    p.lastPte = 0x2000800003ull + 1874 * 4096;
    p.patIndex = 0;
    s.pipe[1].transconf = 0;  // pipe B off
    s.frame0[0] = 100;
    s.frame1[0] = 106;
    return s;
}

void surface() {
    uint64_t start = 0, end = 0;
    CHECK(surfaceRange(0x800000, 100, ((1200 - 1) << 16) | 1599, start, end));
    CHECK_EQ(start, 0x800000ull);
    CHECK_EQ(end - start, 1875ull * 4096);  // 6400 * 1200 = 7,680,000 bytes = 1875 pages exactly
    CHECK(surfaceRange(0x800abc, 1, 0, start, end));
    CHECK_EQ(start, 0x800000ull);
    CHECK_EQ(end, 0x801000ull);
    CHECK(!surfaceRange(0x800000, 0, 0, start, end));
    CHECK(surfaceRange(0x800000, 0x1000 | 100, ((1200 - 1) << 16), start, end));  // stride bit 12 ignored
    CHECK_EQ(end - start, 1875ull * 4096);
    CHECK(!surfaceRange(0xfff00000, 0xfff, 0xffff0000, start, end));  // runs past 4 GiB
}

void compare() {
    const ScanoutSample b = baseline();
    ScanoutSample n = b;
    ScanoutResult r = compareScanout(b, n);
    CHECK_EQ(r.rc, 0);
    CHECK_EQ(r.litPipes, 1u);
    CHECK(r.pipe[0] == PipeVerdict::Ok);
    CHECK(r.pipe[1] == PipeVerdict::SkippedPipeOff);

    n = b; n.pipe[0].pteHash[31] ^= 1;
    CHECK_EQ(compareScanout(b, n).rc, kRcPteHash);
    n = b; n.pipe[0].lastPte += 4096;
    CHECK_EQ(compareScanout(b, n).rc, kRcPteHash);
    n = b; n.pipe[0].firstPte = 0;
    CHECK_EQ(compareScanout(b, n).rc, kRcPteHash);
    n = b; n.pipe[0].patIndex = 3;
    CHECK_EQ(compareScanout(b, n).rc, kRcPteHash);
    uint32_t PipeScanout::*regs[] = {&PipeScanout::transconf, &PipeScanout::planeCtl, &PipeScanout::planeStride,
                                     &PipeScanout::planeSize, &PipeScanout::planeSurf};
    for (auto reg : regs) {
        n = b; n.pipe[0].*reg ^= 0x10;
        CHECK_EQ(compareScanout(b, n).rc, kRcPlaneRegs);
    }
    n = b; n.frame1[0] = n.frame0[0];
    CHECK_EQ(compareScanout(b, n).rc, kRcFrameStopped);
    n = b; n.frame0[0] = 0xffffffff; n.frame1[0] = 2;  // wrap is an advance
    CHECK_EQ(compareScanout(b, n).rc, 0);
    // Priority: PTE over registers over frame counter.
    n = b; n.pipe[0].planeCtl = 0; n.frame1[0] = n.frame0[0];
    CHECK_EQ(compareScanout(b, n).rc, kRcPlaneRegs);
    n.pipe[0].pteHash[0] ^= 1;
    CHECK_EQ(compareScanout(b, n).rc, kRcPteHash);
    // Pipe off at baseline: changes there are ignored; none lit gives rc 0 with litPipes 0.
    n = b; n.pipe[1].planeCtl = 0xdead; n.frame1[1] = n.frame0[1];
    CHECK_EQ(compareScanout(b, n).rc, 0);
    ScanoutSample dark{};
    r = compareScanout(dark, dark);
    CHECK_EQ(r.rc, 0);
    CHECK_EQ(r.litPipes, 0u);
    // Both lit: first failing class wins regardless of pipe order.
    ScanoutSample two = b;
    two.pipe[1] = b.pipe[0];
    two.frame0[1] = 1; two.frame1[1] = 2;
    n = two; n.frame1[0] = n.frame0[0]; n.pipe[1].planeSurf = 0;
    r = compareScanout(two, n);
    CHECK_EQ(r.rc, kRcPlaneRegs);
    CHECK(r.pipe[0] == PipeVerdict::FrameStopped && r.pipe[1] == PipeVerdict::RegsChanged);
    // Pipes C and D (xe2_lpd pipe_mask A-D) are checked too: an external display lit on pipe D.
    CHECK_EQ(kScanoutPipes, 4u);
    ScanoutSample d = b;
    d.pipe[3] = b.pipe[0];
    d.frame0[3] = 7; d.frame1[3] = 8;
    r = compareScanout(d, d);
    CHECK_EQ(r.rc, 0);
    CHECK_EQ(r.litPipes, 2u);
    CHECK(r.pipe[2] == PipeVerdict::SkippedPipeOff);
    n = d; n.pipe[3].planeSurf ^= 0x1000;
    r = compareScanout(d, n);
    CHECK_EQ(r.rc, kRcPlaneRegs);
    CHECK(r.pipe[3] == PipeVerdict::RegsChanged && r.pipe[0] == PipeVerdict::Ok);
    n = d; n.frame1[3] = n.frame0[3];
    CHECK_EQ(compareScanout(d, n).rc, kRcFrameStopped);
    CHECK_EQ(kRegTransconf + 3 * kPipeStride, 0x73008u);
    CHECK_EQ(kRegPlaneSurf + 2 * kPipeStride, 0x7219cu);
    CHECK_EQ(std::string(pipeVerdictName(PipeVerdict::SkippedPipeOff)), std::string("skipped-pipe-off"));
    CHECK_EQ(kRegTransconf + kPipeStride, 0x71008u);
    CHECK_EQ(kRegPlaneSurf, 0x7019cu);
}

}  // namespace

int main() {
    surface();
    compare();
    return finishSuite("scanout-check");
}
