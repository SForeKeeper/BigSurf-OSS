// SPDX-License-Identifier: MIT
// debug.bigsurfxe_* sysctls (glue-plan.md §2.2; flat OIDs under _debug as WTL xg_kext.cpp:679-725). Writes
// need root (no CTLFLAG_ANYBODY). A write only enqueues work for the worker and returns.
#include <mach/mach_time.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "BigSurfXe.hpp"
#include "bsxe_service.hpp"
#include "bsxe_boost.h"
#include "bsxe_stage_xe.h"

namespace bsxe {
namespace {

BigSurfXe *volatile gSysctlService;
// debug.bigsurfxe_ggtt_scan_full (PLAN-ADDENDA A40 (2), A42): 0 = the default scan window, 1 = [wopcm, GGTT end).
// Read by the stage-2 body when stage 2 begins (serviceGgttScanFull); a write never affects a running scan.
volatile SInt32 gGgttScanFull;

int outString(struct sysctl_req *req, const char *s) {
    return SYSCTL_OUT(req, s, strLen(s, 4096) + 1);
}

// Read: `value`. Write: hands the new value to `apply`, whose errno is returned.
template <class F> int intHandler(struct sysctl_oid *oidp, struct sysctl_req *req, int value, F apply) {
    int v = value;
    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    return apply(v);
}

int stageHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    return intHandler(oidp, req, snap.highest, [s](int v) { return s->requestStage(v); });
}

int rc6Handler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    return intHandler(oidp, req, snap.results[kStageR], [s](int v) { return s->requestRc6(v); });
}

int wdogHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    return intHandler(oidp, req, snap.wdogOverride, [s](int v) { return s->setWatchdogOverride(v); });
}

int clearGuardHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    if (!req->newptr) return EPERM;  // write-only
    return intHandler(oidp, req, 0, [s](int v) { return s->clearGuard(v); });
}

int clearPowerGuardHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    if (!req->newptr) return EPERM;  // write-only
    return intHandler(oidp, req, 0, [s](int v) { return s->clearPowerGuard(v); });
}

int gpuPowerHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    char text[768];
    s->gpuPowerText(text, sizeof text);
    return outString(req, text);
}

// Boundary samples only. Existing clients poll gpu_power at 1 Hz, so the display
// locks and DMC counter belong to their own OID. Copyout runs outside the Xe gate.
int packageIdleHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    constexpr size_t capacity = 1536;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, capacity);
    auto *text = static_cast<char *>(IOMalloc(capacity));
    if (!text) return ENOMEM;
    s->gpuPowerText(text, capacity, true);
    const int err = outString(req, text);
    IOFree(text, capacity);
    return err;
}

int scanFullHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    return intHandler(oidp, req, static_cast<int>(__atomic_load_n(&gGgttScanFull, __ATOMIC_ACQUIRE)), [](int v) {
        if (v != 0 && v != 1) return EINVAL;
        __atomic_store_n(&gGgttScanFull, static_cast<SInt32>(v), __ATOMIC_RELEASE);
        return 0;
    });
}

int runningHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    int v = snap.running;
    return sysctl_handle_int(oidp, &v, 0, req);
}

int progressHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    int v = snap.progress;
    return sysctl_handle_int(oidp, &v, 0, req);
}

int stateHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap, true);
    return outString(req, snap.state);
}

int summaryHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap, true);
    return outString(req, snap.summary);
}

int resultsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    return SYSCTL_OUT(req, snap.results, static_cast<size_t>(snap.resultCount) * sizeof snap.results[0]);
}

#if BSXE_UAPI
// debug.bigsurfxe_uapi (D2): reads 1 while the window is open; 1 opens it (sub-stage U), 0 closes it.
int uapiHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    Snapshot snap;
    s->snapshot(snap);
    return intHandler(oidp, req, snap.uapiOpen ? 1 : 0, [s](int v) { return s->requestUapi(v); });
}

// debug.bigsurfxe_uapi_stats (D2): struct bsxe::UapiStats, version and size first (glue/core/UapiStats.hpp).
int uapiStatsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    UapiStats st;
    BigSurfXe::collectUapiStats(st);
    return SYSCTL_OUT(req, &st, sizeof st);
}

// debug.bigsurfxe_kill_queue (#624 stage 5): write-only; a pid. xe_exec_queue_kill on each of its render queues, as
// a TDR ban leaves them (glue/xnu/uapi/bsxe_kill_queue.c). Root: XNU's sysctl_root refuses a write to an OID without
// CTLFLAG_ANYBODY from a non-root caller before this runs, and bsxe_kill_queue refuses it again (EPERM).
int killQueueHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    if (!req->newptr) return EPERM;  // write-only
    return intHandler(oidp, req, 0, [](int pid) { return uapiKillQueue(pid); });
}

// A root action producer writes 1 before the Mission Control or Spaces action. The sysctl thread waits for RP0 within the input budget.
// uAPI admission covers service startup, suspend and shutdown.
int animationHintHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    if (!req->newptr) return EPERM;
    return intHandler(oidp, req, 0, [](int v) { return v == 1 ? uapiAnimationHint() : EINVAL; });
}

// debug.bigsurfxe_clients (#428): xe's per-file run ticks per engine class with the engine timestamp as the total
// (glue/xnu/uapi/bsxe_clients.c); two reads give each process's share of the GPU. Nothing is counted for it: xe
// keeps these ticks anyway, and the walk runs only when the sysctl is read.
int clientsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    constexpr unsigned long kSize = 16384;
    char *s = static_cast<char *>(IOMalloc(kSize));
    if (!s) return ENOMEM;
    const int n = uapiClients(s, kSize);
    const int err = n < 0 ? -n : SYSCTL_OUT(req, s, static_cast<size_t>(n) + 1);
    IOFree(s, kSize);
    return err;
}

// debug.bigsurfxe_gt_freq (#1045): one sample of GT 0's frequency, for a poller that records the GT clock across an
// animation (tools/workload-run/gtfreq.py) without adding a read to the frame path. Read with sysctl -b; the record
// is GtFreqRecord, little-endian. tick is mach_absolute_time() right after the sample's reads. err is the sample's
// result (0, or -ETIMEDOUT with cur 0 when XE_FW_GT did not come up); the read itself fails with ENXIO while the uAPI
// window is closed and ENODEV or ERANGE without the device or GT. Each read wakes GT 0 out of RC6 for its forcewake.
struct GtFreqRecord {
    uint32_t version;  // kGtFreqVersion
    int32_t err;
    uint64_t tick;
    bsxe_sx_gt_sample sample;
};
static_assert(sizeof(GtFreqRecord) == 56, "tools/workload-run/gtfreq.py decodes 56 bytes");
constexpr uint32_t kGtFreqVersion = 1;

int gtFreqHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    GtFreqRecord r = {};
    int sampleErr = 0;
    const int err = uapiGtFreq(r.sample, sampleErr);
    if (err) return err;
    if (sampleErr == -kENODEV || sampleErr == -kERANGE) return -sampleErr;
    r.version = kGtFreqVersion;
    r.err = sampleErr;
    r.tick = mach_absolute_time();
    return SYSCTL_OUT(req, &r, sizeof r);
}
#endif

int envHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    BigSurfXe *s = gSysctlService;
    if (!s) return ENODEV;
    char buf[kEnvBytes];
    envGet(buf, sizeof buf);
    int err = sysctl_handle_string(oidp, buf, sizeof buf, req);
    if (err || !req->newptr) return err;
    buf[sizeof buf - 1] = 0;
    err = envSet(buf);
    if (err) return err;
    return s->envChanged();
}

int logHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (!gSysctlService) return ENODEV;
    if (!req->oldptr) return SYSCTL_OUT(req, nullptr, logLength());  // size probe
    char *buf = static_cast<char *>(IOMallocZero(kLogRingBytes + 1));
    if (!buf) return ENOMEM;
    size_t n = logCopy(buf, kLogRingBytes + 1);
    int err = SYSCTL_OUT(req, buf, n);
    IOFree(buf, kLogRingBytes + 1);
    return err;
}

}  // namespace
}  // namespace bsxe

using namespace bsxe;

SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_stage, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, stageHandler,
            "I", "highest passed BigSurfXe stage; write N (1-6) to run stages up to N, 99 to abort");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_rc6, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, rc6Handler,
            "I", "write 1 to run sub-stage R (after stage 5); reads its result");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_running, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            runningHandler, "I", "stage in progress (0 idle, 7 = R)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_progress, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            progressHandler, "I", "breadcrumb: stage * 1000 + step");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_state, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            stateHandler, "A", "armed-idle, running:<s>, gated:<s>, failed:<s>:<rc>, quarantined, guarded, released");
#if BSXE_UAPI
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_results, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            resultsHandler, "S", "int32[9]: per-stage result (0 not run, 1 pass, negative failure; 7 = R, 8 = U)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_uapi, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, uapiHandler,
            "I", "D2 window: write 1 to open it (after stage 5), 0 to close it; reads 1 while open");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_uapi_stats, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            uapiStatsHandler, "S", "D2 window counters: struct bsxe_uapi_stats v2 (792 bytes, little-endian)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_kill_queue, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            killQueueHandler, "I", "#624: write a pid to kill its render exec queues (as a TDR ban); test instrument");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_animation_hint, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            animationHintHandler, "I", "Write 1 before dispatching a Mission Control or Spaces animation");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_clients, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            clientsHandler, "A", "#428: per open xe file pid, comm and run ticks per engine class; total and hz first");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_gt_freq, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            gtFreqHandler, "S", "#1045: GT 0 frequency sample (act, cur, RPn/RPe/RP0, SLPC min/max, throttle, C state)");
#else
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_results, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            resultsHandler, "S", "int32[8]: per-stage result (0 not run, 1 pass, negative failure; 7 = R)");
#endif
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_summary, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            summaryHandler, "A", "s1=.. s2=.. ... r=..");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_wdog, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, wdogHandler,
            "I", "watchdog seconds for the next stage (0 default; clamped to 5-600)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_env, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0, envHandler,
            "A", "tunables: xe.pg xe.guard xe.wdog_panic xe.engines xe.dma (k=v pairs)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_clear_guard, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            clearGuardHandler, "I", "write 1 to clear the NVRAM guard and leave `guarded`");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_gpu_power, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            gpuPowerHandler, "A", "#109 GPU power: level, reason, power guard; per GT SLPC state, limits, act, RC6");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_package_idle, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            packageIdleHandler, "A", "GT mirror residency and display constraints on package idle");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_gpu_power_clear_guard, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            clearPowerGuardHandler, "I", "write 1 to delete bigsurf-gpu-power-guard (the next boot uses its level again)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_ggtt_scan_full, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, nullptr, 0,
            scanFullHandler, "I", "1: stage 2 scans the whole GGTT [wopcm, end); 0 (default): the A40 window");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, logHandler,
            "S", "last 256 KiB of BigSurfXe glue output");

// #101 readout: memory given back while something still names it. userptr-unpin-bound counts userptr VMAs released
// with their PTEs present in a VM still open (a VM close releases them so by design: E-VM-OWN retires its tables
// first), userptr-unpin-busy those whose VM still had unfinished jobs (the release
// then waits for them; first = pid, address, size); page-release-referenced counts pool pages freed while pinned or
// referenced (first = physical address, backing kind << 32 | pinned << 31 | references). Counters only: no hot path.
extern "C" void nmx_userptr_stale(unsigned long long out[5]);
// #676 classes, each counted where it would begin (fork edits E-NMX-STALE-CLASS/-VMAP/-PHYS, E-NMX-KMEM-FOREIGN,
// E-TLB-TIMEOUT-COUNT): kmem-free-foreign = kmem_free of an address that is not pool memory (refused; first = address,
// size); fict-kva = kernel addresses remembered on fictitious page records; umap-run / vmap-returnable = user and
// kernel mappings made over pages that can go back to xnu (first = physical address); phys-map = physical ranges
// mapped by address outside a BAR resource (first and last address+size); tlb-inval-timeout = GPU TLB invalidations
// signalled without the GuC's acknowledgement.
extern "C" uint64_t nmx_stale_release[3];
extern "C" uint64_t nmx_stale_class[7];
extern "C" uint64_t nmx_phys_maps[5];
extern "C" unsigned long long bsxe_tlb_inval_timeouts;
// userptr-ro-wired = read-only userptr wirings (read-only VMAs), userptr-ro-bound-writable = a writable bind holding
// pages wired only for reading (must stay 0; the GPU would write them by physical address), userptr-write-refused =
// writable binds refused because the task may only read the range (E-NMX-USERPTR-RO); first = pid, address, size.
extern "C" uint64_t nmx_userptr_ro[12];
// userptr-unpin-closed = userptr VMAs unbound before their VM closed and released after it (an unbind still queued
// when the close killed the bind queue never cleared its PTEs), userptr-unpin-closed-busy = those whose VM still
// had unfinished jobs, so the release waited (E-NMX-USERPTR-QUIESCE).
extern "C" unsigned long long nmx_userptr_closed[2];
// #676 ownership instruments (fork edits E-NMX-OWN, E-PT-OWN, E-VM-OWN, E-GGTT-OWN, E-TTM-OWN; glue/xe/bsxe_own.c),
// nmx_own_stats in nmx_page.c's order. pte-foreign = entries about to name a page the driver does not own, written
// to a quarantine page instead (first = address:class:where@caller; class 1 no record, 2 freed/held/leaked, 3 a
// record nobody owns, 4 device memory; where 1 PPGTT write, 2 PPGTT encode, 3 GGTT write); page-leave-mapped =
// pages released while a PPGTT entry names them, held until the last entry is gone (first =
// address:kind:entries@caller; kind 1 pool, 2 run, 3 userptr, 4 scanout/KMS
// memory no userptr pin wires any more, not held); page-leave-ggtt = pages
// released while only GGTT entries name them, 6.14's order for a GGTT-bound BO (ttm_bo_release frees the pages before
// xe_ttm_bo_destroy removes the node), held the same way; page-leave-before-tlb = pages released before the TLB invalidation of their last
// unmapping was acknowledged, held until it is (first = address:kind@caller); page-leave-vm-closed = the same for
// unmappings by a VM close, which sends no invalidation (counted, not held); pool-poison = free pool pages found
// written (first = pfn+offset:16 bytes); gpu-ref-underflow = an entry removed that was never counted (must be 0);
// own-held / own-leaked = pages held now / kept for good (no memory for the hold, or pool-poison).
// #676 vmap-foreign = kernel vmaps refused because a page is not the driver's (E-NMX-VMAP-CHECK; first =
// address:class@caller, class as nmx_own_kind); kmsnub-foreign = KMS physical-address imports with a page that had
// no ownership record, counted only (bsxe_kms_nub.cpp; first = address:class).
extern "C" uint64_t nmx_own_stats[24];
extern "C" uint64_t nmx_vmap_foreign[4];
// Page registry rates (fork edit E-NMX-REGTABLE, nmx_page.c nmx_reg_counts), totals since load: reg-lookups = pages
// looked up by physical address, reg-steps = hash entries those lookups and removals walked (pages above the table's
// bound and shadowed records only), pages-bound = pages GPU entries newly named (nmx_own_swap), pages-pinned /
// pages-unpinned = userptr pages pinned and released.
extern "C" void nmx_reg_counts(uint64_t out[5]);
// Page pool blocks (fork edit E-NMX-BUDDY, nmx_page.c nmx_pool_counts): pool-free = free blocks of order 0..9 (4 KiB to
// 2 MiB) now; pool-refills / pool-fallbacks = contiguous chunks the refill worker took / plain chunks it took when xnu
// refused a contiguous one; pool-grows = plain chunks an allocating thread took on an empty pool; pool-chunks = chunks
// in the pool now; pool-released = wholly free chunks given back to xnu; pool-release-busy = wholly free chunks kept
// because a page was still referenced when released (a free page something still names); lowmem-calls = vm_lowmem
// calls from the pool worker's tick. ttm-pool-pages / ttm-pool-trimmed = pages TTM's pool holds for reuse now / gave
// back since load (fork edit E-TTM-POOL-BOUND, ttm_pool.c bsxe_ttm_pool_counts).
// pte-4k / pte-64k / pte-2m = GPU leaf entries written by size (glue/xe/bsxe_own.c), lower bounds.
extern "C" void nmx_pool_counts(uint64_t out[17]);
extern "C" void bsxe_ttm_pool_counts(unsigned long long out[2]);
extern "C" unsigned long long bsxe_pte_writes[3];
#if BSXE_UAPI
extern "C" uint64_t bsxe_kmsnub_foreign[3];
#else
// d0/d1 build no KMS nub (glue/xnu/uapi is excluded), so nothing imports physical addresses: the counter reads 0.
static const uint64_t bsxe_kmsnub_foreign[3] = {};
#endif
static int staleRefsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    unsigned long long u[5] = {};
    nmx_userptr_stale(u);
    const auto v = [](uint64_t x) { return static_cast<unsigned long long>(x); };
    char s[2560];
    int n = snprintf(s, sizeof s,
             "userptr-unpin-bound=%llu userptr-unpin-busy=%llu first=%llu:0x%llx+0x%llx "
             "page-release-referenced=%llu first=0x%llx:0x%llx "
             "kmem-free-foreign=%llu first=0x%llx+0x%llx fict-kva=%llu umap-run=%llu vmap-returnable=%llu first=0x%llx "
             "phys-map=%llu first=0x%llx+0x%llx last=0x%llx+0x%llx tlb-inval-timeout=%llu "
             "userptr-ro-wired=%llu first=%llu:0x%llx+0x%llx userptr-ro-bound-writable=%llu first=%llu:0x%llx+0x%llx "
             "userptr-write-refused=%llu first=%llu:0x%llx+0x%llx "
             "userptr-unpin-closed=%llu userptr-unpin-closed-busy=%llu",
             u[0], u[1], u[2], u[3], u[4], v(nmx_stale_release[0]), v(nmx_stale_release[1]), v(nmx_stale_release[2]),
             v(nmx_stale_class[0]), v(nmx_stale_class[1]), v(nmx_stale_class[2]), v(nmx_stale_class[3]),
             v(nmx_stale_class[4]), v(nmx_stale_class[5]), v(nmx_stale_class[6]),
             v(nmx_phys_maps[0]), v(nmx_phys_maps[1]), v(nmx_phys_maps[2]), v(nmx_phys_maps[3]), v(nmx_phys_maps[4]),
             bsxe_tlb_inval_timeouts, v(nmx_userptr_ro[0]), v(nmx_userptr_ro[1]), v(nmx_userptr_ro[2]),
             v(nmx_userptr_ro[3]), v(nmx_userptr_ro[4]), v(nmx_userptr_ro[5]), v(nmx_userptr_ro[6]),
             v(nmx_userptr_ro[7]), v(nmx_userptr_ro[8]), v(nmx_userptr_ro[9]), v(nmx_userptr_ro[10]),
             v(nmx_userptr_ro[11]), nmx_userptr_closed[0], nmx_userptr_closed[1]);
    const uint64_t *o = nmx_own_stats;
    const auto *b = reinterpret_cast<const uint8_t *>(&o[17]);
    if (n > 0 && static_cast<size_t>(n) < sizeof s)
        snprintf(s + n, sizeof s - static_cast<size_t>(n),
                 " pte-foreign=%llu first=0x%llx:%llu:%llu@0x%llx page-leave-mapped=%llu first=0x%llx:%llu:%llu@0x%llx "
                 "page-leave-before-tlb=%llu first=0x%llx:%llu@0x%llx page-leave-vm-closed=%llu first=0x%llx "
                 "pool-poison=%llu first=0x%llx+0x%llx:%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x%02x "
                 "gpu-ref-underflow=%llu first=0x%llx own-held=%llu own-leaked=%llu page-leave-ggtt=%llu",
                 v(o[0]), v(o[1]), v(o[2] >> 8), v(o[2] & 0xff), v(o[3]), v(o[4]), v(o[5]), v(o[6] >> 32),
                 v(o[6] & 0xffffffffu), v(o[7]), v(o[8]), v(o[9]), v(o[10]), v(o[11]), v(o[12]), v(o[13]), v(o[14]),
                 v(o[15]), v(o[16]), b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12],
                 b[13], b[14], b[15], v(o[19]), v(o[20]), v(o[21]), v(o[22]), v(o[23]));
    n = static_cast<int>(strlen(s));
    if (static_cast<size_t>(n) < sizeof s)
        snprintf(s + n, sizeof s - static_cast<size_t>(n),
                 " vmap-foreign=%llu first=0x%llx:%lld@0x%llx kmsnub-foreign=%llu first=0x%llx:%lld",
                 v(nmx_vmap_foreign[0]), v(nmx_vmap_foreign[1]), static_cast<long long>(nmx_vmap_foreign[2]),
                 v(nmx_vmap_foreign[3]), v(bsxe_kmsnub_foreign[0]), v(bsxe_kmsnub_foreign[1]),
                 static_cast<long long>(bsxe_kmsnub_foreign[2]));
    uint64_t reg[5];
    nmx_reg_counts(reg);
    n = static_cast<int>(strlen(s));
    if (static_cast<size_t>(n) < sizeof s)
        snprintf(s + n, sizeof s - static_cast<size_t>(n),
                 " reg-lookups=%llu reg-steps=%llu pages-bound=%llu pages-pinned=%llu pages-unpinned=%llu", v(reg[0]),
                 v(reg[1]), v(reg[2]), v(reg[3]), v(reg[4]));
    uint64_t pool[17];
    nmx_pool_counts(pool);
    unsigned long long ttm[2];
    bsxe_ttm_pool_counts(ttm);
    n = static_cast<int>(strlen(s));
    if (static_cast<size_t>(n) < sizeof s)
        snprintf(s + n, sizeof s - static_cast<size_t>(n),
                 " pool-free=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu pool-refills=%llu pool-fallbacks=%llu "
                 "pool-grows=%llu pool-chunks=%llu pool-released=%llu pool-release-busy=%llu lowmem-calls=%llu "
                 "ttm-pool-pages=%llu ttm-pool-trimmed=%llu pte-4k=%llu pte-64k=%llu pte-2m=%llu",
                 v(pool[0]), v(pool[1]), v(pool[2]), v(pool[3]), v(pool[4]), v(pool[5]), v(pool[6]), v(pool[7]),
                 v(pool[8]), v(pool[9]), v(pool[10]), v(pool[11]), v(pool[12]), v(pool[13]), v(pool[14]),
                 v(pool[15]), v(pool[16]), ttm[0], ttm[1], bsxe_pte_writes[0], bsxe_pte_writes[1], bsxe_pte_writes[2]);
    return SYSCTL_OUT(req, s, strlen(s) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_stale_refs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            staleRefsHandler, "A", "#101: userptr VMAs released while bound/busy, pool pages released while referenced");

#if BSXE_UAPI
// debug.bigsurfxe_slow_close (#1044): the closes of DRM files this boot and where the longest one spent its time.
// A close has no time limit (uapiEntryOverdue, glue/core/UapiStats.hpp), so this is how a slow one is seen; a
// sysctl because the kext's IOLog lines do not reach the unified log. Text built by the transport
// (uapiSlowCloseText, glue/xnu/uapi/bsxe_devfs.cpp), times in ms:
//   closes             closes that returned;
//   slow               closes seen in flight longer than 10 s (kUapiEntryMaxMs), each counted once by the 1 s
//                      window monitor, whether or not they returned since;
//   longest-ms         the longest close that returned, from its admission by the gate to its return, then its
//                      split: wait-ms waiting for the open's other calls to return, driver-ms the rest (the driver's
//                      release), and inside driver-ms: vm-close-ms (xe_vm_close_and_put over the file's VMs),
//                      userptr-quiesce-ms (the part of vm-close-ms spent waiting for the VMs' submitted jobs before
//                      userptr pages are unpinned) and gem-release-ms (drm_gem_release). pid is the opener's,
//                      tid the closing thread's;
//   running-age-ms     the age of the slow close in flight longest at this read, with its pid and tid; 0 when none
//                      is in flight. A close that never returns shows only here and in `slow`.
// The userptr waits by count are debug.bigsurfxe_stale_refs userptr-unpin-busy and userptr-unpin-closed-busy.
static int slowCloseHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    char s[512];
    const int n = uapiSlowCloseText(s, sizeof s);
    if (n < 0) return EOVERFLOW;
    return SYSCTL_OUT(req, s, static_cast<size_t>(n) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_slow_close, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            slowCloseHandler, "A", "#1044: DRM file closes, the slow ones, and the longest one's time by phase");
#endif

// #676 debug.bigsurfxe_owned_ranges: the pages the driver holds now by kind, each as pages:lowest-highest page
// frame number (address >> 12), so a panic's page address can be placed: pool (handed out), run, userptr
// (pinned), ext (scanout/KMS), free (the pool's free list), held, leaked, mapped (named by a GPU entry). One walk of
// the page registry, one bucket per lock hold.
extern "C" void nmx_own_ranges(uint64_t out[8][3]);
static int ownedRangesHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    static const char *const kKinds[8] = {"pool", "run", "userptr", "ext", "free", "held", "leaked", "mapped"};
    uint64_t r[8][3] = {};
    if (bsxe_port_ready()) nmx_own_ranges(r);  // the registry's locks are allocated at stage 1 (nmx_page_init)
    char s[640];
    size_t n = 0;
    for (int k = 0; k < 8 && n < sizeof s; ++k) {
        int w = snprintf(s + n, sizeof s - n, "%s%s=%llu:0x%llx-0x%llx", k ? " " : "", kKinds[k],
                         static_cast<unsigned long long>(r[k][0]), static_cast<unsigned long long>(r[k][1]),
                         static_cast<unsigned long long>(r[k][2]));
        if (w < 0) break;
        n += static_cast<size_t>(w);
    }
    return SYSCTL_OUT(req, s, strlen(s) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_owned_ranges, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            ownedRangesHandler, "A", "#676: pages the driver owns by kind, count and lowest-highest pfn");

// #416 debug.bigsurfxe_exec_phases: xe_exec_ioctl's phase table (glue/xe/bsxe_exec_phase.c, fork edit
// E-EXEC-PHASE) and the one-page malloc cache counters (E-NMX-PAGECACHE). debug.bigsurfxe_exec_phases_reset=1
// zeroes the table.
extern "C" int bsxe_ep_format(char *buf, unsigned long size, const unsigned long long *cache, int ncache);
extern "C" void bsxe_ep_reset(void);
extern "C" unsigned long long nmx_page_cache_stats[3];
static int execPhasesHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr unsigned long kSize = 4096;
    char *s = static_cast<char *>(IOMalloc(kSize));
    if (!s) return ENOMEM;
    unsigned long long cache[3];
    for (int i = 0; i < 3; ++i) cache[i] = __atomic_load_n(&nmx_page_cache_stats[i], __ATOMIC_RELAXED);
    const int n = bsxe_ep_format(s, kSize, cache, 3);
    const int err = n < 0 ? EOVERFLOW : SYSCTL_OUT(req, s, static_cast<size_t>(n) + 1);
    IOFree(s, kSize);
    return err;
}
static int execPhasesResetHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!req->newptr) return EPERM;  // write-only
    return intHandler(oidp, req, 0, [](int v) {
        if (v != 1) return EINVAL;
        bsxe_ep_reset();
        return 0;
    });
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_exec_phases, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            execPhasesHandler, "A", "#416: xe_exec_ioctl phase table (count, total, max, moved, over-1ms, log2 ns)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_exec_phases_reset, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            execPhasesResetHandler, "I", "#416: 1 zeroes debug.bigsurfxe_exec_phases");

// #880 debug.bigsurfxe_waits: the time of the BO calls a frame can reach, by cause (glue/xe/bsxe_wait.c, fork
// edits E-BO-WAIT). debug.bigsurfxe_waits_reset=1 zeroes the table.
extern "C" unsigned long bsxe_wt_snapshot_size(void);
extern "C" int bsxe_wt_format(char *buf, unsigned long size, void *snapshot);
extern "C" void bsxe_wt_reset(void);
static int waitsHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr unsigned long kSize = 8192 + 16 * (256 + 256);  // held-fence and PT producer rows for each slot
    const unsigned long allocSize = kSize + bsxe_wt_snapshot_size();
    char *s = static_cast<char *>(IOMalloc(allocSize));
    if (!s) return ENOMEM;
    const int n = bsxe_wt_format(s, kSize, s + kSize);
    const int err = n < 0 ? EOVERFLOW : SYSCTL_OUT(req, s, static_cast<size_t>(n) + 1);
    IOFree(s, allocSize);
    return err;
}
static int waitsResetHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!req->newptr) return EPERM;  // write-only
    return intHandler(oidp, req, 0, [](int v) {
        if (v != 1) return EINVAL;
        bsxe_wt_reset();
        return 0;
    });
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_waits, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            waitsHandler, "A", "#880: BO create, map, bind and free times by cause (count, ns, over 1 and 8 ms)");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_waits_reset, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            waitsResetHandler, "I", "#880: 1 zeroes debug.bigsurfxe_waits");

// #677 debug.bigsurfxe_first_tdr: the boot's first what=job-timeout pairs with its t-ms (glue/xe/bsxe_tdr.c), kept
// outside the log ring; "" until a TDR runs.
extern "C" int bsxe_tdr_first_copy(char *buf, unsigned long size);
static int firstTdrHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr unsigned long kSize = 768;
    char *s = static_cast<char *>(IOMalloc(kSize));
    if (!s) return ENOMEM;
    const int n = bsxe_tdr_first_copy(s, kSize);
    const int err = n < 0 ? EOVERFLOW : SYSCTL_OUT(req, s, static_cast<size_t>(n) + 1);
    IOFree(s, kSize);
    return err;
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_first_tdr, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            firstTdrHandler, "A", "#677: the first job-timeout line of the boot, empty when none");

// #1045 debug.bigsurfxe_wake_path: which thread wakes a GPU job's waiter, and the priorities of the vblank worker and
// of the interrupt thread that wakes it. Counters since load, no reset. irq-work-here = irq_works run on an interrupt thread after its handler returned
// (glue/xe/bsxe_irq_work.c; xe's hardware fence work and the fence array and chain works it leads to);
// irq-work-queued = irq_works handed to the taskqueue because they were queued outside a handler call;
// irq-work-no-slot = handler calls whose works went to the taskqueue for want of a slot (0 with up to 8 vectors).
// fifo-raised = threads raised to xnu priority 93 (92 for the lowest FIFO priority) for a LinuxKPI sched_set_fifo
// (fork edit E-NMX-FIFO-PRI; the DRM vblank worker of each CRTC asks once); fifo-refused = requests
// thread_policy_set refused; fifo-kr = its last kern_return_t.
// irq-thread-pri = the xnu priority the latest vector's interrupt thread was left at: 94 when thread_policy_set
// accepted the request, 81 when it refused, 0 before any vector is set up (glue/xnu/platform/bsxe_irq_priority.hpp).
// It is the priority requested and accepted: the kernel exports no call a kext can read a thread's scheduled
// priority with (thread_policy_get and thread_info are in none of xnu-12377.121.6's config/*.exports lists).
// irq-thread-raised and irq-thread-refused count the vectors' threads either way; irq-thread-kr = the last
// kern_return_t.
extern "C" void bsxe_irq_work_counts(unsigned long long out[3]);     // glue/xe/bsxe_irq_work.c
extern "C" void nmx_fifo_counts(unsigned long long out[3]);          // nmx_kernel.c, E-NMX-FIFO-PRI
extern "C" void bsxe_irq_thread_counts(unsigned long long out[4]);   // glue/xnu/platform/bsxe_pci.cpp
static int wakePathHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    unsigned long long works[3] = {}, fifo[3] = {}, irq[4] = {};
    bsxe_irq_work_counts(works);
    nmx_fifo_counts(fifo);
    bsxe_irq_thread_counts(irq);
    char s[384];   // ten 64-bit decimals (20 characters each) and 160 characters of keys
    snprintf(s, sizeof s, "irq-work-here=%llu irq-work-queued=%llu irq-work-no-slot=%llu fifo-raised=%llu "
             "fifo-refused=%llu fifo-kr=%llu irq-thread-pri=%llu irq-thread-raised=%llu irq-thread-refused=%llu "
             "irq-thread-kr=%llu", works[0], works[1], works[2], fifo[0], fifo[1], fifo[2], irq[3], irq[0], irq[1],
             irq[2]);
    return SYSCTL_OUT(req, s, strlen(s) + 1);
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_wake_path, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            wakePathHandler, "A", "#1045: irq_works run on the interrupt thread, FIFO and interrupt threads raised");

// #625/#728 debug.bigsurfxe_tdr_capture: the kept job-timeout capture (glue/xe/bsxe_tdr_capture.c, Linux's
// devcoredump set), "" when none; debug.bigsurfxe_tdr_capture_clear=1 frees it for the next timeout.
extern "C" int bsxe_tdr_capture_copy(char *buf, unsigned long size);
extern "C" int bsxe_tdr_capture_clear(void);
static int tdrCaptureHandler(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    constexpr unsigned long kSize = 8192;
    char *s = static_cast<char *>(IOMalloc(kSize));
    if (!s) return ENOMEM;
    const int n = bsxe_tdr_capture_copy(s, kSize);
    const int err = n < 0 ? EOVERFLOW : SYSCTL_OUT(req, s, static_cast<size_t>(n) + 1);
    IOFree(s, kSize);
    return err;
}
static int tdrCaptureClearHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!req->newptr) return EPERM;  // write-only
    return intHandler(oidp, req, 0, [](int v) {
        if (v != 1) return EINVAL;
        return bsxe_tdr_capture_clear() == 0 ? 0 : ENOENT;
    });
}
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_tdr_capture, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
            tdrCaptureHandler, "A", "#728: the kept job-timeout capture, empty when none");
SYSCTL_PROC(_debug, OID_AUTO, bigsurfxe_tdr_capture_clear, CTLTYPE_INT | CTLFLAG_WR | CTLFLAG_LOCKED, nullptr, 0,
            tdrCaptureClearHandler, "I", "#728: 1 frees the kept capture (ENOENT when none is complete)");

namespace bsxe {
namespace {
struct sysctl_oid *const gOids[] = {
    &sysctl__debug_bigsurfxe_first_tdr,      &sysctl__debug_bigsurfxe_tdr_capture,
    &sysctl__debug_bigsurfxe_wake_path,
    &sysctl__debug_bigsurfxe_tdr_capture_clear,
    &sysctl__debug_bigsurfxe_exec_phases,    &sysctl__debug_bigsurfxe_exec_phases_reset,
    &sysctl__debug_bigsurfxe_waits,          &sysctl__debug_bigsurfxe_waits_reset,
    &sysctl__debug_bigsurfxe_stale_refs,     &sysctl__debug_bigsurfxe_owned_ranges,
    &sysctl__debug_bigsurfxe_stage,   &sysctl__debug_bigsurfxe_rc6,     &sysctl__debug_bigsurfxe_running,
    &sysctl__debug_bigsurfxe_progress, &sysctl__debug_bigsurfxe_state,  &sysctl__debug_bigsurfxe_results,
    &sysctl__debug_bigsurfxe_summary, &sysctl__debug_bigsurfxe_wdog,    &sysctl__debug_bigsurfxe_env,
    &sysctl__debug_bigsurfxe_clear_guard, &sysctl__debug_bigsurfxe_log, &sysctl__debug_bigsurfxe_ggtt_scan_full,
    &sysctl__debug_bigsurfxe_gpu_power_clear_guard, &sysctl__debug_bigsurfxe_gpu_power, &sysctl__debug_bigsurfxe_package_idle,
#if BSXE_UAPI
    &sysctl__debug_bigsurfxe_uapi, &sysctl__debug_bigsurfxe_uapi_stats, &sysctl__debug_bigsurfxe_kill_queue,
    &sysctl__debug_bigsurfxe_clients, &sysctl__debug_bigsurfxe_slow_close, &sysctl__debug_bigsurfxe_gt_freq,
    &sysctl__debug_bigsurfxe_animation_hint,
#endif
};
}  // namespace

bool serviceGgttScanFull() { return __atomic_load_n(&gGgttScanFull, __ATOMIC_ACQUIRE) != 0; }

void sysctlRegister(BigSurfXe *service) {
    gSysctlService = service;
    for (struct sysctl_oid *o : gOids) sysctl_register_oid(o); BSXE_DISPLAY_START(service)
}

void sysctlUnregister() {
    for (struct sysctl_oid *o : gOids) sysctl_unregister_oid(o); BSXE_DISPLAY_STOP()
    gSysctlService = nullptr;
}

}  // namespace bsxe
