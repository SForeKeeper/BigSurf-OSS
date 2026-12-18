// SPDX-License-Identifier: MIT
// C++ interface of the BigSurfXe kernel service (X6) for the other XNU glue: the stage-2a probe (X12), the
// stage bodies (X13) and the platform layer (X7). The C ABI used by xe units is bsxe_hooks.h.
//
// Seams the service calls but other chunks implement. Each has a weak D0 default in ServiceDefaults.cpp that
// the owning chunk's strong definition replaces at link time (hidden symbols; resolved by `ld -r`):
//   bsxe::stageRun          X13  every work item except Stage1
//   bsxe::stageGateCheck    X13  stage-2/3 pass checks evaluated at G2/G3
//   bsxe::stageQuiesce      X13  quiesce xe before sleep / power-off / restart
// and one with no default: bsxe_irq_disable_all (X7, bsxe_pci.cpp).
//
// Gate and abort contract (review C3, C9, C10, F8):
//   - bsxe_gate(G) on the worker: stageGateCheck(current, G) runs first, then StageMachine::gate() (A37) ends
//     the stage at the gate with that rc. Park (pass or negative check rc): xe stays parked in bsxe_gate.
//     Unwind (wrong gate, gate outside 2/3, positive rc: kRcGateProtocol): -BSXE_ECANCELED at once.
//   - ParkForever (watchdog won before the gate, or a stale epoch): bsxe_gate never returns and xe is not
//     unwound (glue-plan §2.3 step 5); the core records late-gate and keeps canStop() false.
//   - Abort (99) while parked: bsxe_gate returns -BSXE_ECANCELED and xe unwinds through its error labels back
//     into stageRun(ProbeStart). Work::AbortAtGate is never passed to stageRun: after xe_pci_probe returns,
//     stageRun must check serviceCurrentWork(); work == AbortAtGate (stage 6) means "run handback steps 4-8 now
//     and return the handback rc", which the worker records as the stage-6 result. Work::None means the session
//     ended without a handback (sleep/power release, protocol failure): return without touching the device.
//   - Shim bus lock ordering: while parked, the worker holds the shim's exclusive bus topology lock across
//     offer/attach/xe_pci_probe (nmx_bus.c:666-679; not SX_RECURSE). Every path that ends a parked session
//     wakes the gate and lets xe unwind on the worker before anything touches the shim bus: abort (the
//     handback runs on the same worker after the unwind), sleep/power-off (powerMessage waits until the worker
//     is idle), stop() (refused while a gate is parked; port stop only after the worker exited). Nothing else
//     may call nmx_port_detach/nmx_bus_* while workerParkedAt_ != 0.
#ifndef BSXE_SERVICE_HPP
#define BSXE_SERVICE_HPP

#include <stdint.h>

#include "StageMachine.hpp"
#include "PmCore.hpp"
#include "UapiStats.hpp"

namespace BigSurfBoot { struct Outcome; }
struct bsxe_sx_gt_sample;  // bsxe_stage_xe.h

namespace bsxe {

// ---- for stage bodies (worker thread, inside a stage; no lock held by the caller) -------------------------

// Adds a key to the active stage's registry dictionary (StageRecord rules: 0, kEINVAL for a bad, duplicate or
// reserved key, kERANGE when full). kEINVAL when no stage is active.
int serviceRecordNumber(const char *key, int64_t value);
int serviceRecordString(const char *key, const char *value);
// Breadcrumb: debug.bigsurfxe_progress = stage * 1000 + step.
void serviceStep(unsigned step);
// Rewrites the registry now (the machine also publishes at every begin/gate/end).
void servicePublish();
// The work item the worker is executing (stage, epoch). Work::None outside a stage.
WorkItem serviceCurrentWork();
// True when the current item's stage watchdog has already fired (the session is quarantined): the worker came
// back from a blocking call too late, and the stage body must not start new device work (glue-plan §2.3).
bool serviceStageOverrun();
// debug.bigsurfxe_ggtt_scan_full (PLAN-ADDENDA A40 (2), A42): true requests the full GGTT scan in stage 2a.
bool serviceGgttScanFull();

// ---- implemented elsewhere (weak defaults in ServiceDefaults.cpp) ----------------------------------------

// X13: runs `item` (any Work except None and Stage1) on the worker thread and returns its rc: 0 pass,
// negative failure. Stages 2 and 3 end inside xe at bsxe_gate(); the call returns only when xe_pci_probe
// returns (end of stage 4, a failure, or the unwind after an abort) or when the handback finishes, and the
// worker then completes whichever item is current (serviceCurrentWork()); see the abort contract above. D0
// default: AbortRelease with nothing live returns 0; everything else logs `what=no-stage-body` and returns
// kRcGateProtocol.
int32_t stageRun(const WorkItem &item);
// X12/X13: the pass checks of `item`'s stage at gate G (2 or 3), run on the worker inside bsxe_gate before
// StageMachine::gate(): 0 pass, negative rc fails the stage at the gate (xe stays parked until 99), positive
// rc is a protocol failure. Keys go to the stage record through serviceRecord*. D0 default: 0.
int32_t stageGateCheck(const WorkItem &item, int gate);
// X13: quiesce xe before system sleep (sleep = true) or power-off/restart, glue-plan.md §6.3 and §7.4. Called
// only when StageMachine::shutdownQuiesceNeeded(). D0 default: nothing is live, nothing to do.
void stageQuiesce(bool sleep);
// System PM sequence of the live device (glue/stages/PmCore.hpp: the uAPI gate drained and held,
// bsxe_sx_suspend; on resume the PCI cache dropped, bsxe_sx_resume, the gate open). Run on the service's power thread
// between StageMachine::suspendBegin/suspendEnd and resumeBegin/resumeEnd. 0 or a negative errno.
int32_t stagePmSuspend(PmTarget target);
int32_t stagePmResume(PmTarget target);

#if BSXE_UAPI
// ---- D2 uAPI gate seams (profile d2; K2's glue/xnu/uapi implements them; weak defaults in ServiceDefaults.cpp) --
//
// The core decides when the gate changes (StageMachine Uapi* actions) and the service applies the change with
// uapiGateSet under the command gate, before it performs the next action. The defaults describe a gate that
// nothing can enter: always quiet, never overdue, no counters.

// Applies a gate mode. Must not block on a user entry (revoke and freeze only stop admitting).
bool uapiGateSet(UapiGateMode mode);
void uapiBindBootOutcome(const BigSurfBoot::Outcome *outcome);
// UapiGate::quiet(): no open, no user mapping, no entry in flight.
bool uapiGateQuiet();
// #610 H2.1 (S4 suspend): Suspended, then up to timeoutMs for the entries in flight to leave; returns how many are
// still in flight (0: drained). Non-close entries arriving meanwhile wait for uapiGateResume. Not via uapiGateSet:
// the nodes, the DRM nub and BigSurfXeAccel stay as they are across the suspend.
uint64_t uapiGateSuspend(unsigned timeoutMs);
// Open again and wake the waiting entries.
void uapiGateResume();
void uapiJobCounts(uint64_t &submitted, uint64_t &done);
// UapiGate::oldest(nowMs): the worst entry that overran the section 1 rule (uapiEntryOverdue); false when none.
// Called by the monitor without the command gate.
bool uapiOldest(uint64_t nowMs, UapiOverdue &out);
// The monitor's period for closes, which never overrun: each close in flight longer than kUapiEntryMaxMs is counted
// once in the close log (UapiGate::noteSlowCloses). Called by the monitor without the command gate. May sleep
// (the transport's table lock).
void uapiNoteSlowCloses();
// debug.bigsurfxe_slow_close's text into buf (keys in ServiceSysctl.cpp). Returns its length without the
// terminator, or -1 when it does not fit. May sleep (the transport's table lock).
int uapiSlowCloseText(char *buf, size_t size);
// Fills the gate's, the open table's and xe's counters into `out` (already reset); the service adds the shim's.
void uapiStatsFill(UapiStats &out);
// #624 stage 5 (bsxe_devfs.cpp; no weak default, only the d2 sysctl debug.bigsurfxe_kill_queue calls it):
// bsxe_kill_queue(pid) inside a uAPI gate entry; 0 or an errno (ENXIO while the window is not open).
int uapiKillQueue(int pid);
// Admits a pre-animation hint only while the render window is open. A suspended device misses the action.
int uapiAnimationHint();
// #428 (bsxe_devfs.cpp; only the sysctl debug.bigsurfxe_clients calls it): bsxe_clients_copy inside a uAPI gate
// entry; the text's length, or a negative errno (-ENXIO while the window is not open).
int uapiClients(char *buf, unsigned long size);
// #1045 (bsxe_devfs.cpp; only the sysctl debug.bigsurfxe_gt_freq calls it): bsxe_sx_gt_read of GT 0 inside a uAPI
// gate entry. Returns 0 with the sample's own result in sampleErr (bsxe_stage_xe.h), or ENXIO while the window is
// not open. May sleep (forcewake inside the sample, and the gate while suspended).
int uapiGtFreq(::bsxe_sx_gt_sample &out, int &sampleErr);
#endif

}  // namespace bsxe

#if BSXE_UAPI
class IOService;

namespace bsxe {
// K3: the BigSurfXe service object, the provider BigSurfXeAccel attaches to (null before start / after stop).
IOService *serviceProvider();
}  // namespace bsxe
#endif

namespace bsxe {

// #109 (PLAN-gpu-power.md 3.4; glue/stages/StageXnu.cpp): appends one line per GT of bsxe_sx_power (no forcewake,
// no H2G, no sleep) and the forcewake hold to `t`. The service calls it under its gate with no stage running and
// the device held.
void stagePowerText(Text &t);

// The runtime standby's GT step (glue/stages/StandbyGt.hpp; StageXnu.cpp): enter lets the GT into RC6 after the
// heads went off, exit puts it back as the session runs it. Thread context; takes forcewake and may sleep. The
// service calls it between standbyBegin and standbyEnd, with no stage running and the device held, so one call runs
// at a time. Returns 0 or a negative errno. stageStandbyGtState reads, for the standby's snapshot, whether the
// session's forcewake reference is held and whether an exit still owes the session its state.
int32_t stageStandbyGt(bool enter);
void stageStandbyGtState(uint32_t &hold, uint32_t &released);

}  // namespace bsxe

extern "C" {
// X7 (glue/xnu/platform/bsxe_pci.cpp): disable every IOInterruptEventSource the platform layer created, from
// the watchdog thread_call (glue-plan.md §2.3 step 2). Must not block on the vector work loops.
void bsxe_irq_disable_all(void);
}

#include "bsxe_display_seam.h"  // #47 I3: display seams (empty outside profile disp)

#endif
