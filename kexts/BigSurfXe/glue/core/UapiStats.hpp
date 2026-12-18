// SPDX-License-Identifier: MIT
// Userspace-window accounting behind BigSurfXeUapi and debug.bigsurfxe_uapi_stats. The service combines gate/open
// state, shim records, critical-section counters, and xe object/reset counters; ResultSink publishes the dictionary
// while the sysctl returns these exact bytes. The x86_64 little-endian layout is version and size, counters in
// kUapiCounterNames order, then NullMoth malloc types. A layout change bumps kUapiStatsVersion; test-gpu-xe.py checks
// both the version and byte size. Header-only and freestanding like the rest of glue/core.
#ifndef BSXE_UAPISTATS_HPP
#define BSXE_UAPISTATS_HPP

#include "Core.hpp"

namespace bsxe {

// ---- overrun rule (section 1 "Overrun") ---------------------------------------------------------------------

enum class UapiKind : uint8_t { Open, Ioctl, Wait, Mmap, Close };

// An open, ioctl or mmap entry in flight longer than this overran; a close in flight longer than this is slow
// (uapiCloseSlow: recorded, never an overrun).
constexpr uint64_t kUapiEntryMaxMs = 10000;
constexpr uint64_t kUapiWaitGraceMs = 5000;   // a wait overran when it is still in flight this long past its deadline
constexpr uint64_t kUapiNoDeadline = UINT64_MAX;  // a wait without a deadline (INT64_MAX timeout) never overruns
constexpr uint32_t kUapiMonitorMs = 1000;     // the service's monitor period while the window is open

inline const char *uapiKindName(UapiKind k) {
    switch (k) {
    case UapiKind::Open: return "open";
    case UapiKind::Ioctl: return "ioctl";
    case UapiKind::Wait: return "wait";
    case UapiKind::Mmap: return "mmap";
    case UapiKind::Close: return "close";
    }
    return "unknown";
}

// True when an entry of `kind` that began at startMs (with deadlineMs for a wait) has overrun at nowMs. A clock
// that went backwards (nowMs < startMs) is no overrun.
//
// An overrun quarantines the window: the gate freezes, every later call of every process fails, and nothing short
// of a reboot reopens it. That reaction treats an entry stuck in the driver as a hung driver, which holds for an
// ioctl, an open or a map: each is bounded work, and its caller waits for the answer. It does not hold for a close.
// A close has no bound: it releases everything the file owns and waits for the jobs the file still has on the
// engines (xe_file_close, xe_vm_close_and_put, the userptr release). Linux puts no limit on drm_release
// (drm_file.c): it runs as long as it takes and delays only the exiting process. So a Close never overruns,
// whatever its age: a quarantine for one takes the GPU from WindowServer and every other client because one
// application spends more than 10 s closing its file (#1044). The monitor records a slow close instead
// (uapiCloseSlow, UapiGate::noteSlowCloses).
inline bool uapiEntryOverdue(UapiKind kind, uint64_t startMs, uint64_t deadlineMs, uint64_t nowMs) {
    if (kind == UapiKind::Close) return false;
    if (kind == UapiKind::Wait) {
        if (deadlineMs == kUapiNoDeadline || deadlineMs > UINT64_MAX - kUapiWaitGraceMs) return false;
        return nowMs > deadlineMs + kUapiWaitGraceMs;
    }
    return nowMs > startMs && nowMs - startMs > kUapiEntryMaxMs;
}

// True when a close that began at startMs is slow at nowMs: in flight longer than kUapiEntryMaxMs. A readout
// threshold only (debug.bigsurfxe_slow_close); nothing is refused or stopped for it.
inline bool uapiCloseSlow(uint64_t startMs, uint64_t nowMs) {
    return nowMs > startMs && nowMs - startMs > kUapiEntryMaxMs;
}

// The worst offender the monitor found (UapiGate::oldest in K2): the entry the session is quarantined for.
struct UapiOverdue {
    bool any;
    UapiKind kind;
    uint64_t startMs;
    uint64_t deadlineMs;  // kUapiNoDeadline for non-wait entries
    uint64_t tid;         // xnu thread id of the caller (label only)
};

// A close in flight longer than kUapiEntryMaxMs, as UapiGate reports the longest-running one.
struct UapiSlowClose {
    bool any;
    uint64_t startMs;  // on the gate's clock
    uint64_t tid;      // xnu thread id of the closing thread (label only)
    int32_t minor;     // the open being closed
};

// What the uAPI gate admits (StageMachine Uapi* actions; UapiGate in K2, section 5.2.1). Closed: before the
// window and after nothing opened it. Open: entries admitted. Revoked: new entries ENXIO, live opens may only
// close. Frozen: quarantine or release; close frees BigSurf records only and never touches hardware.
// Suspended (#610 H2.1): S4 suspend; non-close entries wait for Open (UapiGate.hpp). Appended, so the other
// values keep their numbers.
enum class UapiGateMode : uint8_t { Closed, Open, Revoked, Frozen, Suspended };

// ---- accounting record (section 5.5) -------------------------------------------------------------------------

// v3 appends reset outcome counters after the v2 suballocator counters. Appending keeps every installed v1/v2
// counter index stable while GuC notifications and GT reset failure gain passive acceptance readouts. v4 appends
// syncobjs-created (every drm_syncobj_create) and boot-args-queries (BSXE_DRM_IOCTL_BOOT_ARGS answers,
// bsxe_boot_args.h): a sandboxed GPU process that read its options through the node shows as a non-zero query count.
// v5 appends umap-runs-live: the physically contiguous runs of all live user mappings (one IOMemoryDescriptor each,
// nmx_xnu_map_user); over umaps-live it reads how contiguous mapped BO backing is.
constexpr uint32_t kUapiStatsVersion = 5;

// BigSurfXeUapi keys in record order (malloc-inuse, a dictionary, is kept apart).
constexpr const char *kUapiCounterNames[] = {
    "opens-live",     "opens-total",      "opens-refused",       "inflight",           "ioctls",
    "ioctl-refused",  "ioctl-etime",      "ioctl-restart",       "umaps-live",         "umap-bytes-live",
    "umaps-total",    "umap-refused-bar2", "umap-refused-foreign", "xe-files-live",    "bo-live",
    "bo-bytes-live",  "vm-live",          "execq-live",          "syncobj-live",       "jobs-submitted",
    "jobs-done",      "job-timeouts",     "wedged",              "gt-resets",          "ttm-pages-live",
    "page-pool-live", "lkpi-thread-records", "lkpi-proc-records", "crit-max-us",       "crit-over-1ms",
    "irq-leaks",      "suballocs",        "suballoc-fences",     "engine-resets",     "engine-reset-failures",
    "gt-reset-failures", "syncobjs-created", "boot-args-queries", "umap-runs-live",
};
constexpr unsigned kUapiCounterCount = sizeof(kUapiCounterNames) / sizeof(kUapiCounterNames[0]);

// Indices into UapiStats::values (same order as kUapiCounterNames).
enum class UapiCounter : unsigned {
    OpensLive, OpensTotal, OpensRefused, Inflight, Ioctls,
    IoctlRefused, IoctlEtime, IoctlRestart, UmapsLive, UmapBytesLive,
    UmapsTotal, UmapRefusedBar2, UmapRefusedForeign, XeFilesLive, BoLive,
    BoBytesLive, VmLive, ExecqLive, SyncobjLive, JobsSubmitted,
    JobsDone, JobTimeouts, Wedged, GtResets, TtmPagesLive,
    PagePoolLive, LkpiThreadRecords, LkpiProcRecords, CritMaxUs, CritOver1ms,
    IrqLeaks, Suballocs, SuballocFences, EngineResets, EngineResetFailures,
    GtResetFailures, SyncobjsCreated, BootArgsQueries, UmapRunsLive, Count
};
static_assert(static_cast<unsigned>(UapiCounter::Count) == kUapiCounterCount, "counter enum out of sync");

constexpr unsigned kUapiMallocMax = 16;
constexpr unsigned kUapiMallocName = 24;  // NUL-terminated, log-safe ([a-z0-9_.-]); longer names are cut

struct UapiMallocType {
    char name[kUapiMallocName];
    uint64_t inuse;  // bytes
};

struct UapiStats {
    uint32_t version;  // kUapiStatsVersion
    uint32_t size;     // sizeof(UapiStats)
    uint64_t values[kUapiCounterCount];
    uint32_t mallocTypes;  // entries of mallocInuse[] in use (<= kUapiMallocMax)
    uint32_t reserved;
    UapiMallocType mallocInuse[kUapiMallocMax];

    void reset() {
        byteZero(this, sizeof *this);
        version = kUapiStatsVersion;
        size = static_cast<uint32_t>(sizeof *this);
    }
    uint64_t get(UapiCounter c) const { return values[static_cast<unsigned>(c)]; }
    void set(UapiCounter c, uint64_t v) { values[static_cast<unsigned>(c)] = v; }
    // Appends one malloc type; false when the table is full or the name is empty.
    bool addMalloc(const char *name, uint64_t inuse) {
        if (mallocTypes >= kUapiMallocMax || !name || !name[0]) return false;
        UapiMallocType &m = mallocInuse[mallocTypes++];
        copyStr(m.name, sizeof m.name, name);
        m.inuse = inuse;
        return true;
    }
};
// 8 + 39 * 8 + 8 + 16 * 32: v5 appends one counter to v4's 832-byte record.
static_assert(sizeof(UapiStats) == 840, "debug.bigsurfxe_uapi_stats v5 layout");

}  // namespace bsxe

#endif
