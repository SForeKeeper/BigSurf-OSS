// SPDX-License-Identifier: MIT
// BigSurfXe: the armed-idle IOService on IOResources (PLAN.md D2, §3; glue-plan.md §1.3, §2).
//
// probe() declines unless boot-arg bigsurfxe=1. start() allocates the core, the work loop + command gate, the
// watchdog thread_call, the log ring and the worker thread, reads the previous boot's NVRAM guard, registers
// the debug.bigsurfxe_* sysctls, publishes BigSurfXeVersion and the armed state, and calls registerService().
// Its optional PM registration uses the published GFX0 nub without touching PCI registers.
#ifndef BSXE_BIGSURFXE_HPP
#define BSXE_BIGSURFXE_HPP

#include <IOKit/IOCommandGate.h>
#include <IOKit/IONotifier.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread_call.h>

#include "BigSurfPowerStandbyABI.h"
#include "PmCore.hpp"
#include "ServiceInternal.hpp"
#include "UapiStats.hpp"
#if BSXE_UAPI
#include "UapiGate.hpp"
#endif

namespace bsxe {
// What the read-only sysctls report, taken under the gate in one piece.
struct Snapshot {
    int highest;
    int running;
    int progress;
    int32_t wdogOverride;
    int32_t results[kStageCount];
    int resultCount;  // entries of results the sysctl hands out (kStageCountD1 without U)
    bool uapiOpen;    // debug.bigsurfxe_uapi reads 1 while the window is open
    char state[64];
    char summary[128];
};
}  // namespace bsxe

class IOPCIDevice;

class BigSurfXe : public IOService {
    OSDeclareDefaultStructors(BigSurfXe)

public:
    IOService *probe(IOService *provider, SInt32 *score) APPLE_KEXT_OVERRIDE;
    bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
    void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4) override;
    // Enabled by bigsurf-s4=1 or bigsurf-s0ix=1 (pmJoin).
    IOReturn setPowerState(unsigned long whichState, IOService *device) APPLE_KEXT_OVERRIDE;

    // Sysctl inputs; each runs under the gate and returns 0 or an XNU errno.
    int requestStage(int n);
    int requestRc6(int v);
#if BSXE_UAPI
    int requestUapi(int v);
    // debug.bigsurfxe_uapi_stats / BigSurfXeUapi: the gate's counters plus the shim's (no lock taken).
    static void collectUapiStats(bsxe::UapiStats &out);
#endif
    int setWatchdogOverride(int seconds);
    int clearGuard(int v);
    int clearPowerGuard(int v);  // #109 D5: debug.bigsurfxe_gpu_power_clear_guard
    void gpuPowerText(char *buf, size_t cap, bool displayIdle = false);
    int envChanged();
    // The scalars always; state and summary (formatted text) only for the sysctls that return them (AUDIT-OV F-16).
    void snapshot(bsxe::Snapshot &out, bool text = false);

    // bsxe_service.hpp / bsxe_hooks.h backends (worker thread unless noted).
    int gate(int gateNumber);
    int recordNumber(const char *key, int64_t value);
    int recordString(const char *key, const char *value);
    void step(unsigned step);
    void publishNow();
    bsxe::WorkItem currentWork();
    bool stageOverrun();
    bool onWorker() const;

private:
    template <class F> void locked(F &&body);
    template <class F> static IOReturn gateTrampoline(OSObject *, void *body, void *, void *, void *);

    bool allocate();
    void release_resources();
    void perform(const bsxe::Actions &actions, bool fromWatchdog);
    void publish(int tailStage);
    void publishVersion();
    void powerArmed();
    void refreshCfg();
    void armTimer(uint64_t epoch, uint32_t seconds);
    void cancelTimer();
    [[noreturn]] void parkForever(int gateNumber);
    void wakeWorker();
    // Blocks until a request is queued; returns the next item, or Work::None when the service stops or, with
    // parkedAt = 2/3, when the session no longer has xe parked at that gate.
    bsxe::WorkItem waitForWork(int parkedAt = 0);
    void completeCurrent(int32_t rc, bsxe::EndKind kind, uint64_t replayEpoch = 0);
    int requestStageInternal(int n, bool automatic);
    int32_t runStage1(const bsxe::WorkItem &item);
    void runItem(const bsxe::WorkItem &item);
    void panicWithTail(int stage);

    static void workerMain(void *self, wait_result_t);
    static void watchdogFire(thread_call_param_t self, thread_call_param_t epoch);
#if BSXE_UAPI
    // The 1 Hz window monitor (UapiMonitorArm/Cancel): overrun check, then BigSurfXeUapi when a counter changed.
    static void uapiMonitorFire(thread_call_param_t self, thread_call_param_t epoch);
    void uapiMonitorTick(uint64_t epoch);
    void armMonitor(uint64_t epoch);
    void cancelMonitor();
    void syncUapiQuiet();
    int requestUapiInternal(int v, bool automatic);
    void bootSchedule();
    void bootRun();
    bool bootStop();
    static void bootCall(thread_call_param_t, thread_call_param_t);
    static bool bootMatched(void *, void *, IOService *, IONotifier *);
    static IOReturn bootChanged(void *, void *, UInt32, IOService *, void *, vm_size_t);
#endif
    static IOReturn powerMessage(void *target, void *refCon, UInt32 messageType, IOService *provider,
                                 void *messageArgument, vm_size_t argSize);
    static void powerRelease(BigSurfXe *self, UInt32 messageType);  // the will-sleep/off/restart release
    // #683 H2.2: the power-plane child of GFX0 and its power thread.
    void pmWatchGfx();
    static bool pmMatched(void *, void *, IOService *, IONotifier *);
    void pmJoin(IOPCIDevice *gfx);
    void pmJoinResult(const char *state, IOReturn rc);
    void pmLeave();
    static uint32_t systemSleepType();
    void waitForStandby();
    static void pmCallFire(thread_call_param_t self, thread_call_param_t target);
    void pmRun(int target);
    int32_t standbyBegin();
    void standbyEnd(bool reached, bool held);

    bsxe::Glue *glue_;
    IOWorkLoop *workLoop_;
    IOCommandGate *gate_;
    thread_call_t timer_;
#if BSXE_UAPI
    thread_call_t monitor_;
    volatile SInt32 monitorInFlight_;  // as timerInFlight_, for the monitor call
    bool monitorArmed_;                // under the gate: the monitor may re-arm itself for monitorEpoch_
    uint64_t monitorEpoch_;
    thread_call_t bootTask_;
    IONotifier *bootMatch_, *bootInterest_;
    IOService *bootCandidate_, *bootFramebuffer_;
    BigSurfBoot::Outcome *bootOutcome_;
    bool bootPending_, bootQueued_, bootStopping_, bootBound_, bootProviderReady_;
    thread_t bootThread_;
    volatile SInt32 bootInFlight_;
    bsxe::UapiStats lastStats_;        // what the monitor last published (under the gate)
#endif
    IOLock *workLock_;
    IONotifier *powerNotifier_, *pmMatch_;
    bool pmGfxSeen_;
    thread_call_t pmCall_;            // runs suspend or resume, then acknowledges the power change
    volatile SInt32 pmInFlight_;      // pmCall_ pending or running
    volatile bool pmJoined_;          // in the power plane under GFX0
    volatile bool pmStopping_;        // stop(): every later setPowerState is acknowledged at once
    bool pmS4_, pmS0ix_;               // boot opt-ins, immutable after pmWatchGfx
    bsxe::PmTarget pmTarget_;         // pmCall_ owns the target from suspend through resume
    bool standbyInFlight_;            // a standby platform call is between standbyBegin and standbyEnd (the gate)
    bool standbyHeld_;                // the bridge holds a head off for the standby, or owes its relight (the gate)
    thread_t worker_;            // identity only (the reference is dropped after kernel_thread_start)
    bsxe::WorkItem current_;     // worker-owned; read under the gate by serviceCurrentWork
    volatile SInt32 timerInFlight_;   // watchdog call pending or running (armTimer/cancelTimer/callback)
    volatile int workerParkedAt_;     // 2/3 while the worker is parked in gate() (holding the shim topo lock)
    volatile bool workerIdle_;        // the worker waits in its top-level loop (not inside a stage body)
    bool userWdogPending_;            // debug.bigsurfxe_wdog set a non-zero override for the next stage
    volatile bool workPending_;
    volatile bool exiting_;
    volatile bool workerAlive_;
    bool portStarted_;
    bool sysctlsRegistered_;
    bool hooksAttached_;
    int32_t wdogOverride_;
    char lineBuf_[bsxe::kLogLineMax + 1];  // gate-owned buffer for machine Log actions
};

#include "bsxe_display_seam.h"  // #47 I3: display seams (empty outside profile disp)

#endif
