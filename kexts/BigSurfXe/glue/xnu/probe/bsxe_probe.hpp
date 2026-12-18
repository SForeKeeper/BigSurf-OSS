// SPDX-License-Identifier: MIT
// Stage-2a probe, scanout checks and stage-6 verify/scrub: the C++ API stage bodies (X13) call (PLAN.md X12).
// Behaviour lives in ProbeCore.hpp/.cpp (host-tested in tests/probe); this file is the kernel entry points.
//
// Threading: every call runs on the glue worker inside an active stage (records go to that stage's dictionary
// through serviceRecord*). Calls are not reentrant; one probe session per boot.
//
// Sequence for X13
//   stage 2 (Work::ProbeStart):  rc = probeStage2a({scanFull = <debug.bigsurfxe_ggtt_scan_full>});
//                                if (rc) return rc;            // nothing published, GFX0 closed, unbound
//                                shim attach of pciBound() ... xe_pci_probe ... parks at G2
//   stageGateCheck(item, 2):     return probeGateCheck2(xeInfo);  // xe->info read by X13 from the xe_device
//   stageGateCheck(item, 3) and the end of stages 4, 5, R: rc = probeScanoutCheck(stage);
//   stage 6 (after nmx_port_detach or the failed attach returned; glue-plan §7.3):
//                                X13 step 1-4 (quiesce, forcewake holds, detach, balloons removed by xe's drmm)
//                                rc = probeHandback({xeTouchedGgtt = <stage 3 began>}, report);  // steps 5.1-5.3, 6, 7
//                                X13 step 5.4 (MSI deliveries stop; platform counters)
//                                probeRelease();                // step 8: unmap, refuse DMA, pciUnbind, close GFX0
//   A watchdog quarantine calls none of these (glue-plan §2.3).
//
// Result codes (0 = pass; negative = stage failure; ProbeCore.hpp for the constants):
//   probeStage2a     kRcProbeIdentity -1014 (no GFX0 by registry identity, BAR0 not 16 MiB, GMD_ID not 20.04/
//                    20.00), kRcOwner -1006 (a BigSurfFramebuffer other than the #44 adopted-early-ram one
//                    present, or GFX0 open failed; ev=gfx0-busy),
//                    kRcDmaRefused -1005, kRcForcewakeBusy -1004 (a kernel forcewake ack set), -5 (pciBind,
//                    GGC unread / no GSM, BAR0 map, no LnlRegisters backend, MMIO fault, GGTT scan or plan
//                    failure, PAT read, publication), -16 (a session already exists), kRcRamScanout -1030 (#102:
//                    no RAM-scanout facts and no tlbto_us=0; DisplayEarly armed but not redirected; contract,
//                    plane, PTE, window, physical or PAT cross-check failed; ProviderOpen=held yet the open
//                    succeeded). ProviderOpen=held with the open refused stays -1006.
//   probeGateCheck2  kRcProbeXeInfo -1015 (xe->info: graphics 2004, media 2000, 46 DMA bits, 1 tile, 2 GTs,
//                    GGTT bytes = probe's), else the scanout rc.
//   probeScanoutCheck kRcPteHash -1001 > kRcPlaneRegs -1003 > kRcFrameStopped -1002 (A16 order); -5 MMIO fault;
//                    -22 without a session. No lit pipe at baseline: 0 with scanout=skipped-pipe-off.
//   probeHandback    -5 MMIO fault > kRcForcewakeBusy -1004 > kRcHandbackLive -1016 (master IRQ on or GuC
//                    running) > kRcPteHash -1001 (balloon PTEs differ from stage 2) > scanout rc > kRcPatMismatch
//                    -1018 (#102: RAM-scanout session and pat-hold not ok). 0 without a session (report.ran = false).
//   probeRelease     0.
//   -1014..-1016 live in core Core.hpp (PLAN-ADDENDA A42).
//
// Registry keys (stage dictionaries):
//   S2 (probeStage2a; at most 34 of the record's 64 values, 39 with RAM-scanout facts, so G2 and X13 keep room):
//     device-id subsystem (subvendor << 16 | subdevice) revision bar0-base bar2-base bar2-bytes
//     [gfx0-holders on -1006] pci-open=self ggc ggtt-bytes dma-mode dma-reason dmar-gfx-base
//     irq-types ("M/L/..." per getInterruptType index, M = messaged) irq-msi gmd-gt gmd-media fw-ack-gt
//     fw-ack-media scanout-lit (pipe mask) scanout-pte-hash [bootarg-start bootarg-bytes]
//     pat-gt pat-media ("0x../0x../0x../0x.." indices 0-3) pat-index (-1: no lit pipe, published=0) pat-xe-match
//     (1/0/-1) scan-end scan-full scan-nonzero scan-max-us scan-slow-blocks balloons balloon-merges
//     balloon-hash (first 16 hex of the SHA-256) [probe-fail on any failure]
//     #102, only when DisplayEarly published facts past its boot-arg refusals or tlbto_us=0 is missing (a D1 boot
//     records none of these): ram-scanout (redirected | absent | refused:<state>) [ram-gpu ram-bytes
//     ram-pat-index when redirected] tlbto-guard (ram once admitted on the RAM facts | none). Derivable values (gsm-bytes,
//     COMMAND, scan start = wopcm, balloon bytes, per-pipe registers) are in the log lines only.
//   S2 at G2 (probeGateCheck2): xe-graphics-verx100 xe-media-verx100 xe-dma-bits xe-tiles xe-gts xe-ggtt-bytes
//     scanout scanout-rc
//   S3/S4/S5/R (probeScanoutCheck): scanout (ok | skipped-pipe-off | pte-changed | regs-changed | frame-stopped |
//     error | xe-display: xe display owns the head, balloons kept) scanout-rc
//   S6 (probeHandback, probeRelease): forcewake-idle master-irq-off guc-status guc-running scrub (done |
//     skipped-forcewake | skipped-guc-running | skipped-no-xe | skipped-mmio-fault | failed) ggtt-scrubbed-entries
//     scrub-max-us scrub-slow-blocks balloon-hash-ok pat-hold (ok | changed | unread | skipped-no-pipe) scanout
//     scanout-rc pci-closed
//
// Log events (BigSurfXe: v1 lines through bsxe_log_v1; values per core LogLine):
//   ev=step what=<failure> rc=<rc> [details]      every stage-2a failure (what = probe-fail value)
//   ev=gfx0-busy rc=-1006 what=framebuffer-owner|open-failed holders=<A/B/..>   (A40 (1); see note below)
//   ev=step what=irq-inventory types= msi=          ev=step what=pat-baseline gt= media= index= xe-match=
//   ev=scanout what=baseline pipe= transconf= ctl= stride= size= surf= pte-first= pat= pte-hash=
//   ev=step what=ggtt-scan gsm-bytes= command= start= end= full= requested-full=
//   ev=step what=balloon i= start= end=     ev=step what=surface-range pipe= surf= stride= size=
//   ev=step what=ggtt-scan-fault index= read-rc=     ev=step what=mmio-slow loop= block= accesses= worst-us=
//   ev=step what=ram-scanout state= step= open= contract= idle= gpu= phys= bytes= window-base= window-bytes=
//     inherited= pat-index= tlbto-zero=    (#102; probe-fail what= tlbto-guard | ram-scanout-state | ram-contract |
//     ram-provider-held | ram-planes | ram-surface | ram-range | ram-window | ram-pte | ram-physical |
//     ram-pat-xe-match, all rc=-1030)
//   ev=step what=probe-ready ggtt-bytes= balloons= balloon-bytes= balloon-hash= lit= dma=
//   ev=step what=xe-info field= got= want= rc=-1015
//   ev=scanout rc= after=<stage> lit= lit-now= pipe<N>=<verdict>
//   ev=handback what=verify ack-gt= ack-render= ack-media= ack-vdbox0= ack-vebox0= ack-gsc= forcewake-idle=
//     master-irq-off= guc-status= scrub= scrubbed= balloon-hash-ok= scanout-rc= pat-hold= [pat-gt= pat-media=]
//   ev=handback what=released pci-closed=        ev=handback what=verify ran=0 (no session)
//   Event::Gfx0Busy is core LogLine's "gfx0-busy" (PLAN-ADDENDA A42).
#ifndef BSXE_PROBE_HPP
#define BSXE_PROBE_HPP

#include "ProbeCore.hpp"

class IOService;

namespace bsxe {

// Stage 2a. `client` is the IOService that opens GFX0 (null: the registered BigSurfXe instance).
int32_t probeStage2a(const ProbeOptions &opt, IOService *client = nullptr);
int32_t probeGateCheck2(const XeInfoObserved &xe);
int32_t probeScanoutCheck(int afterStage);
int32_t probeHandback(const HandbackOptions &opt, HandbackReport &out);
int32_t probeRelease();
// True between a passing probeStage2a and probeRelease.
bool probeActive();
// The stage-2a GGTT size and plan, for X13's checks (null/0 without a session).
uint64_t probeGgttBytes();
unsigned probeBalloons(const GgttRange **ranges);

}  // namespace bsxe

#endif
