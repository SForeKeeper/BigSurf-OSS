// SPDX-License-Identifier: MIT
// Internals shared by the BigSurfXe kernel service units (PLAN.md §2 X6, §3, §4.3; glue-plan.md §1.3, §2.2-2.7
// with PLAN.md D20, D21). Nothing outside glue/xnu/service includes this file; other glue reaches the service
// through bsxe_hooks.h (C) and bsxe_service.hpp (C++).
//
// Locking (outermost first):
//   1. the command gate of the service's IOWorkLoop: every StageMachine input and every Action it returns
//      runs under it (sysctl handlers, the worker between stage bodies, the watchdog after it won the arbiter);
//   2. gEnvLock (debug.bigsurfxe_env text) and gLogLock (log ring + the shared line buffer); neither is held
//      while taking the gate, and neither is held while taking the other.
// Stage bodies run on the worker thread with no lock held. bsxe_log_v1 and bsxe_tunable may sleep (mutexes):
// callers must not hold a spin lock or run with preemption disabled.
#ifndef BSXE_SERVICE_INTERNAL_HPP
#define BSXE_SERVICE_INTERNAL_HPP

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <stddef.h>
#include <stdint.h>

#include "CfgStats.hpp"
#include "LogLine.hpp"
#include "StageMachine.hpp"

// Placement new for the caller-owned core objects (D27: the core itself never allocates). The SDK's libkern
// declares only OSObject's class-specific operator new.
inline void *operator new(size_t, void *where) noexcept { return where; }

class BigSurfXe;

namespace bsxe {

// D0 refuses stages above 1 (EINVAL, ev=refused) until X12/X13 land; the D1 build defines BSXE_MAX_STAGE 6.
#ifndef BSXE_MAX_STAGE
#define BSXE_MAX_STAGE 1
#endif
static_assert(BSXE_MAX_STAGE >= 1 && BSXE_MAX_STAGE <= 6, "BSXE_MAX_STAGE is a stage number 1-6");
// D2 (profile d2): sub-stage U, its sysctls, the uAPI gate seams and the
// 1 Hz monitor. Profiles d0/d1 leave it 0 and compile none of it.
#ifndef BSXE_UAPI
#define BSXE_UAPI 0
#endif

constexpr size_t kLogRingBytes = 256 * 1024;  // debug.bigsurfxe_log (glue-plan.md §2.2)
constexpr size_t kLogTailBytes = 2048;        // log-tail of a quarantined stage (glue-plan.md §2.3 step 3)
constexpr size_t kEnvBytes = 512;             // debug.bigsurfxe_env
// Stage 1 watchdog when the owner set none (F9): the self-test's failure paths sum to more than the core's
// 10 s default; stage 1 touches no device, so a generous budget costs nothing.
constexpr uint32_t kStage1WatchdogSeconds = 120;
constexpr const char kGuardKey[] = "bigsurfxe-guard";

// The core objects, allocated once in start() (IOMallocZero + placement new) and freed in stop().
struct Glue {
    LogSequencer seq;
    CfgStats cfg;  // shadow of the funnel statistics (bsxe_pci.cpp), refreshed before each machine input
    StageMachine machine;
    Glue() : seq(), cfg(), machine(seq, &cfg) {}
};

// ---- log ring and v1 lines (ServiceLog.cpp) -------------------------------------------------------------

bool logInit();
void logFini();
// Milliseconds since logInit (t_ms of v1 lines).
uint64_t logNowMs();
// Writes one finished line to the console (IOLog, newline added) and appends it to the ring. With
// mayBlock false (watchdog path) the ring append is skipped when the ring lock is contended.
void logEmit(const char *line, bool mayBlock);
// A v1 line outside the StageMachine (bsxe_log_v1 and the service's own step/refused lines). `seq` is the
// shared sequencer (null before start: seq 0).
void logV1(LogSequencer *seq, int stage, Event ev, int64_t rc, const char *pairs, const char *badEvent);
// A Linux kernel message at notice level or above (fork edit E-LKPI-KMSG via bsxe_log_kmsg): ring only, as
// `BigSurfXe: kmsg` lines (LogLine.hpp); the LinuxKPI caller already printed it to the message buffer. Skipped
// (and counted) where preemption is off, since the ring lock may block; budgeted per second (KmsgBudget).
void logKmsg(int level, const char *who, const char *text);
// Bytes currently held; copy the oldest-first contents (at most cap bytes, newest kept when cap is short).
size_t logLength();
size_t logCopy(char *dst, size_t cap);

// ---- tunables (ServiceEnv.cpp) ---------------------------------------------------------------------------

bool envInit();
void envFini();
// Copies the current text (NUL-terminated, at most cap - 1 bytes).
void envGet(char *dst, size_t cap);
// Replaces the text. Returns 0, or kEINVAL for a character outside [A-Za-z0-9_.,:/=+ -] or a pair that is not
// key=value.
int envSet(const char *text);
// Integer value of `key` (decimal, -decimal or 0x hex); dflt when absent or malformed.
int envInt(const char *key, int dflt);
// StageConfig for arm(): maxStage = BSXE_MAX_STAGE, xe.guard (default 1), xe.wdog_panic (default 0).
StageConfig envStageConfig();

// ---- NVRAM guard (ServiceNvram.cpp; D20: the machine decides when, 2 writes per session) ----------------

// The guard left by a previous boot, if any (NUL-terminated); false when absent or NVRAM is unavailable.
bool nvramReadGuard(char *out, size_t cap);
bool nvramWriteGuard(const char *value);
bool nvramClearGuard();

// ---- sysctls (ServiceSysctl.cpp) -------------------------------------------------------------------------

void sysctlRegister(BigSurfXe *service);
// Returns after no handler is running (sysctl_unregister_oid takes the sysctl geometry lock exclusively).
void sysctlUnregister();

// ---- C hook state (ServiceHooks.cpp) ---------------------------------------------------------------------

// The service that serves bsxe_gate / bsxe_current_stage / bsxe_log_v1 (null outside start..stop).
void hooksAttach(BigSurfXe *service, Glue *glue);
void hooksDetach();
// Mirror of StageMachine::running() for lock-free bsxe_current_stage().
void hooksSetStage(int stage);

// kmod stop refuses while a service instance kept its resources (PLAN.md §3, glue-plan.md §1.3).
void serviceRefuseUnload();
bool serviceUnloadAllowed();

// ---- #109 GPU power (PLAN-gpu-power.md D1, D5); appended so the older declarations keep their lines -------

constexpr const char kPowerGuardKey[] = "bigsurf-gpu-power-guard";
// The level for StageMachine::setPower before every arm(): boot-arg bigsurf-gpu-power, env xe.power, the power
// guard found at start (envSetPowerGuardFound) and BSXE_GPU_POWER_DEFAULT (ServiceEnv.cpp).
StageMachine::PowerConfig envPowerConfig();
void envSetPowerGuardFound(bool found);
// bigsurf-gpu-power-guard, the same forced-sync writes as the guard (ServiceNvram.cpp). The value written is the
// crashed session's guard value.
bool nvramPowerGuardFound();
bool nvramWritePowerGuard(const char *value);
bool nvramClearPowerGuard();
// Mirror of StageMachine::powerLevel() for lock-free bsxe_gpu_power_level() (ServiceHooks.cpp); set after arm().
void hooksSetPowerLevel(int level);

}  // namespace bsxe

#endif
