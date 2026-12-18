// SPDX-License-Identifier: MIT
// Stage bodies 2 (orchestration), 3 (G3 checks), 4, 5, R and 6 of the D1 sequence, hardware-independent
// (PLAN.md section 7.2 X13; glue-plan.md section 2.1 stages 3-5, R (section 6.3) and 6 (section 7.3), shutdown
// quiesce (section 7.4); issue #97 stage list; PLAN-ADDENDA A26, A37, A38, A40, A41, A42).
//
// Freestanding C++17 like glue/core (PLAN.md D27): no IOKit, no allocation, caller-owned state. Three seams:
//   StageXe     the xe-side calls (bsxe_stage_xe.h; bsxe_stage_xe.c in the kernel, a fake on the host)
//   StageHost   the stage-2a probe API (bsxe_probe.hpp), the shim attach/detach of GFX0, the service's current
//               work item and scan-full sysctl, the platform's MSI counters, sleeping and a clock
//   ProbeSink   stage-record keys (serviceRecord*), v1 log lines (bsxe_log_v1), breadcrumbs (serviceStep);
//               the same sink type the probe uses (ProbeCore.hpp)
// The kernel adapters and the bsxe::stageRun / stageGateCheck / stageQuiesce definitions are StageXnu.cpp.
//
// Sequence (bsxe_service.hpp gate/abort contract; bsxe_probe.hpp call order):
//   stage 2 (Work::ProbeStart): probeStage2a(scanFull) -> shim attach of pciBound(). xe_pci_probe runs on this
//     thread; stage 2 ends at G2 inside it (stageGateCheck(item, 2) = gateCheck2 below), stage 3 ends at G3
//     (stageGateCheck(item, 3)), and the attach returns at the end of probe (stage 4 current: the stage-4 tail
//     runs here), after a failure (the stage it failed in is current) or after an abort's unwind
//     (Work::AbortAtGate current: the handback runs here and its rc is the stage-6 result).
//   stage 5 (Work::Stage5), R (Work::Rc6), stage 6 (Work::Handback, Work::AbortRelease): separate items.
//   sub-stage U (D2, profile d2): Work::UapiOpen registers the DRM device
//     (drm_dev_register: minors, their device nodes), runs the scanout check and last puts the nodes in /dev (a
//     node that cannot be published fails the open); Work::UapiClose unregisters it and ends with the scanout
//     check. The service opens, revokes and freezes the uAPI gate around them (StageMachine Uapi* actions), so these
//     bodies never see a user entry.
// A watchdog quarantine calls none of this again (glue-plan section 2.3).
//
// Forcewake hold (glue-plan section 2.1 "glue now holds GT0 XE_FORCEWAKE_ALL"): taken on every GT at the start
// of the stage-4 tail, after xe_pci_probe returned, and released at stage-6 step 2 (and around R). It is not
// taken at G3: an abort (99) while parked at G3 unwinds xe inside bsxe_gate without calling any stage code, so a
// hold taken there could not be released before xe frees the GT (proposed plan change, X13 report).
#ifndef BSXE_STAGECORE_HPP
#define BSXE_STAGECORE_HPP

#include "Core.hpp"
#include "ProbeCore.hpp"
#include "StageMachine.hpp"
#include "bsxe_stage_xe.h"

namespace bsxe {

// ---- result codes (proposed additions to Core.hpp; X13 report) --------------------------------------------
// Stage rc codes -1017..-1025 live in Core.hpp (A43).
// Reused: kRcNoMsi -1013 (G3: no MSI vector or the delivered count did not rise), kRcHandbackLive -1016 (stage
// 6: MSI still delivered after detach, jobs still pending or xe wedged; the gpu-busy line's why= says which),
// kRcGateProtocol -1010, -kEIO (a call failed).

// ---- parameters (glue-plan section 2.1, section 6.3; issue #97) ---------------------------------------------
constexpr uint32_t kStoreMagic = 0xB5E00000u;  // stage 5 value: magic | uabi class << 8 | uabi instance
constexpr uint32_t kClearBytes = 2u << 20;     // stage 4: one 2 MiB system BO
constexpr uint32_t kFenceDeadlineMs = 2000;    // stages 4, 5, R: every fence
// R: one store-dword every 8 s, 8 times. xe_gt_idle_enable_c6 programs RC_IDLE_HYSTERSIS 0x3B9ACA x 1280 ns = 5.0 s
// (xe_gt_idle.c:366-367): a GT busy at least every 5 s never enters RC6, so the gap must exceed it (X13R3-s56 F1).
// Worst case 8 x (8 s + 2 s fence) = 80 s, under the 150 s R watchdog.
constexpr unsigned kRc6Pings = 8;
constexpr unsigned kRc6PingMs = 8000;
static_assert(kRc6PingMs > 5000 + 2000, "the idle gap must exceed the 5 s RC6 idle hysteresis");
constexpr unsigned kIrqQuietMs = 500;          // stage 6 step 5.4: deliveries unchanged for 500 ms
constexpr unsigned kDrainMs = 2000;            // stage 6 step 1: wait for parked work, 2 s
constexpr unsigned kStoreTimeoutsMax = 2;      // stage 5: stop submitting after this many fence timeouts (F6)
// A55 (hardware b9): after a stage-5 store timeout, one wait of this long on every parked fence shows what xe's
// own 5 s job timeout did with it (ban -ETIME at ~15 s if never started, GT reset at ~5 s if hung). The 2 s store
// deadline stays below xe's 5 s timeout, which would otherwise race it.
constexpr uint32_t kLateWaitMs = 16000;
static_assert(kFenceDeadlineMs < 5000, "a store deadline at or above xe's 5 s job timeout races xe's TDR");
// Stage-5 worst case (stage-5 watchdog 60 s, Watchdog.cpp): two stores on each engine at their full deadline (LNL
// has 5 uabi engines; the host fake 6), the late wait and the render retry. Engines past the second timeout get
// no store, so timeouts never add to it.
constexpr unsigned kStage5BudgetEngines = 6;
constexpr uint32_t kStage5WorstMs = 2 * kStage5BudgetEngines * kFenceDeadlineMs + kLateWaitMs + kFenceDeadlineMs;
static_assert(kStage5WorstMs < 60000, "stage 5's worst case must fit its 60 s watchdog");
constexpr int kUcRunning = 10;                 // XE_UC_FIRMWARE_RUNNING (6.14 xe_uc_fw_types.h:53)
constexpr unsigned kStageEnginesMax = BSXE_SX_ENGINES_MAX;

// ---- seams --------------------------------------------------------------------------------------------------

class StageXe {
public:
    virtual bool present() = 0;
    virtual int info(bsxe_sx_info &out) = 0;
    virtual int uc(unsigned gt, bsxe_sx_uc &out) = 0;
    virtual int pat(unsigned gt, bsxe_sx_pat &out) = 0;
    virtual unsigned patFailures() = 0;  // bsxe_pat_failures (bsxe_hooks.h, A53)
    virtual int engines(bsxe_sx_engine *out, unsigned cap, unsigned &count) = 0;
    virtual int hold(bool on) = 0;
    virtual int migrateClear(uint32_t bytes, uint32_t timeoutMs, bsxe_sx_clear &out) = 0;
    virtual int tlbGgtt(unsigned gt) = 0;
    virtual int store(unsigned engine, bool wc, uint32_t value, uint32_t timeoutMs, bsxe_sx_store &out) = 0;
    virtual int c6(bool enable) = 0;
    virtual int residency(unsigned gt, uint64_t &out) = 0;
    // bsxe_sx_drain: frees what signalled within timeoutMs; out gets each drained fence's error and wedged.
    virtual unsigned drain(uint32_t timeoutMs, bsxe_sx_drain_report &out) = 0;
    // bsxe_sx_late_wait (A55): one wait on every parked fence, observing only; out[i] = park slot i.
    virtual unsigned lateWait(uint32_t timeoutMs, bsxe_sx_late *out, unsigned cap, unsigned &count, int &wedged) = 0;
    virtual int quiesce() = 0;
    // D2 sub-stage U (bsxe_sx_uapi_register / _unregister; -ENODEV stubs outside profile d2): drm_dev_register of
    // the xe device and the number of DRM minors that got a device node; drm_dev_unregister.
    virtual int uapiRegister(unsigned &nodes) = 0;
    virtual int uapiUnregister() = 0;
    // The recorded DRM nodes into /dev (bsxe_devfs.cpp uapiNodesPublish; the gate refuses them ENXIO until it opens,
    // revoke and freeze remove them): 0, or a negative errno with none of them left in /dev.
    virtual int uapiPublish() = 0;
    // #109 (PLAN-gpu-power.md 3.3): the session's GPU power level (bsxe_gpu_power_level) and GT gt's E-PC-3
    // fallback (bsxe_guc_pc_fallback: 0 none, 1 SLPC never RUNNING, else the negative errno).
    virtual int powerLevel() = 0;
    virtual int pcFallback(unsigned gt) = 0;

protected:
    ~StageXe() = default;
};

class StageHost {
public:
    // bsxe_probe.hpp
    virtual int32_t probeStage2a(bool scanFull) = 0;
    virtual int32_t probeGateCheck2(const XeInfoObserved &xe) = 0;
    virtual int32_t probeScanoutCheck(int afterStage) = 0;
    virtual int32_t probeHandback(const HandbackOptions &opt, HandbackReport &out) = 0;
    virtual int32_t probeRelease() = 0;
    virtual bool probeActive() = 0;
    // debug.bigsurfxe_ggtt_scan_full (serviceGgttScanFull)
    virtual bool scanFullRequested() = 0;
    // nmx_port_attach(pciBound()): runs xe_pci_probe (through G2 and G3 on this thread). True when a driver
    // attached; the device record is kept by the adapter for detach().
    virtual bool attach() = 0;
    // nmx_port_detach of that record (xe_pci_remove, devres unwind; glue-plan section 7.3 step 3).
    virtual void detach() = 0;
    // serviceCurrentWork()
    virtual WorkItem currentWork() = 0;
    // serviceStageOverrun(): the current stage's watchdog already fired (quarantine)
    virtual bool stageOverrun() = 0;
    // Platform MSI counters: total deliveries since boot (monotonic, retired vectors included) and live vectors.
    // False when the platform layer has no counters (then every MSI check fails closed).
    virtual bool irqCounters(uint64_t &delivered, unsigned &vectors) = 0;
    virtual void sleepMs(unsigned ms) = 0;

protected:
    ~StageHost() = default;
};

#if BSXE_UAPI
// K3, kernel profile d2 only (glue/xnu/uapi/BigSurfXeAccel.cpp; host builds never define BSXE_UAPI): attaches the
// BigSurfXeAccel provider of the IOKit route under the service; 1, or a negative errno (not a U failure: the
// device file still serves the window). The uAPI gate registers it when it opens.
int32_t uapiAccelPrepare();
// glue/xnu/uapi/bsxe_devfs.cpp: StageXe::uapiPublish in the kernel.
int uapiNodesPublish();
#endif

// ---- session state (one per boot; plain data) -----------------------------------------------------------------

struct StageSession {
    bool attached;        // the shim attach returned a device record (xe_pci_probe passed)
    bool reachedG3;       // the G3 check ran: xe_gt_init(GT0) and with it xe_ggtt_init's initial clear ran
    bool stage3Began;     // xe got past G2 (resumed for stage 3): xe's GGTT nodes and initial clear exist
    bool irqBaseline;     // irqAtG2 is valid
    uint64_t irqAtG2;
    unsigned engineCount;

    void reset() { byteZero(this, sizeof *this); }
};

class StageRunner {
public:
    StageRunner(StageSession &session, StageXe &xe, StageHost &host, ProbeSink &sink)
        : s_(session), x_(xe), h_(host), k_(sink) {}

    // bsxe::stageRun: every work item except Stage1 (bsxe_service.hpp).
    int32_t run(const WorkItem &item);
    // bsxe::stageGateCheck: the stage-2 (G2) and stage-3 (G3) pass checks.
    int32_t gateCheck(const WorkItem &item, int gate);
    // bsxe::stageQuiesce: glue-plan section 7.4 (off the worker: log lines only, no record keys).
    void quiesce(bool sleep);

private:
    int32_t probeStart(const WorkItem &item);
    int32_t stage4Tail();
    void hucReport();
    bool tailOverrun(const char *where);
    int32_t stage5();
    int32_t rc6();
    int32_t handback(const char *why);
    int32_t uapiOpen();
    int32_t uapiClose();
    int32_t gate2(const WorkItem &item);
    int32_t gate3(const WorkItem &item);
    int32_t patCheck();
    int32_t storeOne(const bsxe_sx_engine &e, unsigned index, bool wc, const char *mode, bsxe_sx_store &r,
                     bool keys);
    void storeDiag(const bsxe_sx_engine &e, const char *mode, const bsxe_sx_store &r, int64_t irqDelta, bool keys);
    unsigned listEngines(bsxe_sx_engine *out, unsigned cap, int32_t &rc);
    void record(const char *key, int64_t value);
    void recordStr(const char *key, const char *value);
    void log(const char *ev, int32_t rc, const char *pairs);

    StageSession &s_;
    StageXe &x_;
    StageHost &h_;
    ProbeSink &k_;
};

// Stable name of a Work value for log lines ("probe-start", "resume-g2", ...).
const char *workName(Work w);
// The highest-priority failure of a list of rcs: the first non-zero entry (0 when all are 0).
int32_t firstFailure(const int32_t *rcs, unsigned n);

}  // namespace bsxe

#endif
