// SPDX-License-Identifier: MIT
// Profile-d2 uAPI glue on XNU: strong service gate seams over ServiceDefaults.cpp and relaxed atomic counters fed by
// the xe/drm fork hooks. uapiStatsFill publishes one coherent record to IORegistry and debug.bigsurfxe_uapi_stats.
// Also the node's boot-args answer (bsxe_boot_args.h): the service's copy of PE_boot_args() and its query counter.
#include <kern/clock.h>
#include <mach/mach_time.h>

#include "BigSurfXeAccel.hpp"
#include "BigSurfXeDrmNub.hpp"
#include "UapiStats.hpp"
#include "bsxe_boot_args.h"
#include "bsxe_hooks.h"
#include "bsxe_service.hpp"
#include "bsxe_uapi.hpp"

namespace bsxe {

namespace {

// Live counters move by +-1 and are read as signed so an unbalanced decrement shows as a huge value rather than
// wrapping silently into a plausible one. Reset outcome, syncobj creation and boot-args query counters are
// cumulative for the loaded module's lifetime.
enum XeCounter : unsigned {
    kBoLive, kBoBytes, kVmLive, kExecqLive, kSyncobjLive, kXeFilesLive, kJobsSubmitted, kJobsDone, kJobTimeouts,
    kWedged, kGtResets, kSuballocs, kSuballocFences, kEngineResets, kEngineResetFailures, kGtResetFailures,
    kSyncobjsCreated, kBootArgsQueries, kXeCounterCount
};
uint64_t gXe[kXeCounterCount];

// Written once by bsxe_boot_args_capture at service start, before the gate first opens; every query runs after an
// admitted open, so it reads a finished copy without a lock.
char gBootArgs[BSXE_BOOT_ARGS_MAX];

void add(XeCounter c, int64_t delta) { __atomic_fetch_add(&gXe[c], static_cast<uint64_t>(delta), __ATOMIC_RELAXED); }
uint64_t get(XeCounter c) { return __atomic_load_n(&gXe[c], __ATOMIC_RELAXED); }

}  // namespace

uint64_t uapiBootNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

// ---- service seams (bsxe_service.hpp) ------------------------------------------------------------------------------

// Under the command gate (BigSurfXe::perform). Revoke and freeze stop admitting at once; the nodes and the IOKit
// provider go after, and nothing here waits for an entry in flight.
bool uapiGateSet(UapiGateMode mode) {
    gUapiGate.setMode(mode);
    uapiGateWake();  // #610 H2.1: an entry waiting through Suspended sees the new mode (ENXIO unless Open)
    if (mode != UapiGateMode::Open) uapiNodesRemove();  // U's open body published them
    const bool nub = uapiDrmNubApply(mode);
    const bool accel = uapiAccelApply(mode);  // K3: BigSurfXeAccel registered while Open, terminated otherwise
    return nub && accel;
}

void uapiBindBootOutcome(const BigSurfBoot::Outcome *outcome) { gUapiGate.bindBootOutcome(outcome); }

bool uapiGateQuiet() { return gUapiGate.quiet(); }

// The monitor passes nowMs on the service's log clock (logNowMs: since the service started); the gate keeps boot-clock
// times, so the answer is shifted onto the caller's clock (startMs, deadlineMs) for its age arithmetic.
bool uapiOldest(uint64_t nowMs, UapiOverdue &out) {
    const uint64_t bootNow = uapiBootMs();
    if (!gUapiGate.oldest(bootNow, out)) return false;
    const uint64_t shift = bootNow > nowMs ? bootNow - nowMs : 0;
    out.startMs = out.startMs > shift ? out.startMs - shift : 0;
    if (out.deadlineMs != kUapiNoDeadline) out.deadlineMs = out.deadlineMs > shift ? out.deadlineMs - shift : 0;
    return true;
}

void uapiStatsFill(UapiStats &out) {
    gUapiGate.fill(out);
    out.set(UapiCounter::XeFilesLive, get(kXeFilesLive));
    out.set(UapiCounter::BoLive, get(kBoLive));
    out.set(UapiCounter::BoBytesLive, get(kBoBytes));
    out.set(UapiCounter::VmLive, get(kVmLive));
    out.set(UapiCounter::ExecqLive, get(kExecqLive));
    out.set(UapiCounter::SyncobjLive, get(kSyncobjLive));
    out.set(UapiCounter::JobsSubmitted, get(kJobsSubmitted));
    out.set(UapiCounter::JobsDone, get(kJobsDone));
    out.set(UapiCounter::JobTimeouts, get(kJobTimeouts));
    out.set(UapiCounter::Wedged, get(kWedged));
    out.set(UapiCounter::GtResets, get(kGtResets));
    out.set(UapiCounter::Suballocs, get(kSuballocs));
    out.set(UapiCounter::SuballocFences, get(kSuballocFences));
    out.set(UapiCounter::EngineResets, get(kEngineResets));
    out.set(UapiCounter::EngineResetFailures, get(kEngineResetFailures));
    out.set(UapiCounter::GtResetFailures, get(kGtResetFailures));
    out.set(UapiCounter::SyncobjsCreated, get(kSyncobjsCreated));
    out.set(UapiCounter::BootArgsQueries, get(kBootArgsQueries));
    const long ttm = bsxe_ttm_pages_live();
    out.set(UapiCounter::TtmPagesLive, ttm > 0 ? static_cast<uint64_t>(ttm) : 0);
    out.set(UapiCounter::PagePoolLive, nmx_pages_live());
    const char *names[kUapiMallocMax];
    unsigned long long inuse[kUapiMallocMax];
    const int n = bsxe_uapi_malloc_types(names, inuse, static_cast<int>(kUapiMallocMax));
    for (int i = 0; i < n; ++i) {
        // log-safe names only ([a-z0-9_.-], UapiStats.hpp); NullMoth's short descriptions already are
        char name[kUapiMallocName];
        size_t k = 0;
        for (const char *p = names[i]; p && *p && k + 1 < sizeof name; ++p) {
            const char c = *p;
            const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
            name[k++] = ok ? c : '_';
        }
        name[k] = 0;
        out.addMalloc(name, inuse[i]);
    }
}

void uapiJobCounts(uint64_t &submitted, uint64_t &done) {
    submitted = get(kJobsSubmitted);
    done = get(kJobsDone);
}

}  // namespace bsxe

// ---- E-D2-CNT-* hooks (bsxe_hooks.h) -------------------------------------------------------------------------------

using namespace bsxe;

extern "C" void bsxe_cnt_bo(int delta, unsigned long long bytes) {
    add(kBoLive, delta);
    add(kBoBytes, delta < 0 ? -static_cast<int64_t>(bytes) : static_cast<int64_t>(bytes));
}
extern "C" void bsxe_cnt_vm(int delta) { add(kVmLive, delta); }
extern "C" void bsxe_cnt_execq(int delta) { add(kExecqLive, delta); }
// drm_syncobj_create passes +1, drm_syncobj_free -1. Creations over jobs-submitted read whether clients reuse their
// fences: the Metal plugin without its #123 fence reuse creates a syncobj per submit.
extern "C" void bsxe_cnt_syncobj(int delta) {
    add(kSyncobjLive, delta);
    if (delta > 0) add(kSyncobjsCreated, delta);
}
extern "C" void bsxe_cnt_xe_file(int delta) { add(kXeFilesLive, delta); }
extern "C" void bsxe_cnt_job_submitted(void) { add(kJobsSubmitted, 1); }
extern "C" void bsxe_cnt_job_done(void) { add(kJobsDone, 1); }
extern "C" void bsxe_cnt_job_timeout(void) { add(kJobTimeouts, 1); }
extern "C" void bsxe_cnt_wedged(void) { add(kWedged, 1); }
extern "C" void bsxe_cnt_gt_reset(void) { add(kGtResets, 1); }
extern "C" void bsxe_cnt_engine_reset(void) { add(kEngineResets, 1); }
extern "C" void bsxe_cnt_engine_reset_failure(void) { add(kEngineResetFailures, 1); }
extern "C" void bsxe_cnt_gt_reset_failure(void) { add(kGtResetFailures, 1); }
extern "C" void bsxe_cnt_suballoc(int entries, int fences) {
    if (entries) add(kSuballocs, entries);
    if (fences) add(kSuballocFences, fences);
}

// ---- boot-args for processes the sandbox denies kern.bootargs (bsxe_boot_args.h) -----------------------------------

extern "C" void bsxe_boot_args_capture(const char *args) {
    size_t n = 0;
    while (args && args[n] && n + 1 < sizeof gBootArgs) {
        gBootArgs[n] = args[n];
        ++n;
    }
    gBootArgs[n] = '\0';
}

extern "C" int bsxe_boot_args_query(struct bsxe_boot_args *arg) {
    const int err = bsxe_boot_args_answer(gBootArgs, arg);
    if (!err) add(kBootArgsQueries, 1);
    return err;
}
