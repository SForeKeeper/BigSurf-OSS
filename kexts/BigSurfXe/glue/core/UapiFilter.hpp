// SPDX-License-Identifier: MIT
// D2 (#98) uAPI filter: the ioctl allowlist of the DRM node transport in rule order, the wait-deadline extraction,
// the result mapping (ETIME/ERESTART) and the user-mapping page guard (issue #36 for the guard).
//
// The rule table is built by name from struct bsxe_uapi_commands (glue/include/bsxe_uapi_cmds.h), which the kernel
// fills from the vendored drm.h / xe_drm.h / nmx_drm_uapi.h; nothing here knows a command number. Command words are
// BSD _IOC encoded (IOC_IN 0x80000000, IOC_OUT 0x40000000, IOC_VOID 0x20000000, 13-bit length at bit 16), which is
// the encoding XNU's ioctl(2) checks and which drm-kmod's and Darwin libdrm's headers both produce (section 5.2.6).
//
// Rules, first match wins:
//   1  IOCPARM_LEN(cmd) > 4096, or a known group/number whose word differs in direction, or in size
//      for a row drm_ioctl does not dispatch (GET_PCIINFO, the 'N' group)                          ENOTTY
//      Rows drm_ioctl dispatches take any user size up to 4096 under their own direction, as Linux does
//      (drm_ioctl.c: a shorter struct is zero-extended to the driver's size, a longer one truncated on
//      copy-out); the driver-port copy (drm-kmod drm_ioctl) applies that rule, the filter only admits it.
//      The direction stays exact: XNU's ioctl(2) copies by the user word's direction, and no client sends
//      another direction.
//   2  VERSION, GET_CAP, SET_CLIENT_CAP, GEM_CLOSE, GET_PCIINFO,
//      BSXE_TDR_CRUMB (#731: names the process's job-timeout breadcrumb),
//      BSXE_BOOT_ARGS (read-only copy of the boot-args, for processes denied kern.bootargs)         allow
//   3  SYNCOBJ_CREATE/DESTROY/RESET/SIGNAL/QUERY/TRANSFER/TIMELINE_SIGNAL,
//      BSXE_SURFACE_WRITE_FENCE (D4a #100: records a syncobj's fence for an IOSurface)              allow
//   4  SYNCOBJ_WAIT, SYNCOBJ_TIMELINE_WAIT, XE_WAIT_USER_FENCE                                     allow, kind wait
//   5  PRIME_*, SYNCOBJ_HANDLE_TO_FD/FD_TO_HANDLE, SYNCOBJ_EVENTFD                                EOPNOTSUPP
//   6  XE_DEVICE_QUERY, GEM_CREATE, GEM_MMAP_OFFSET (flags 0, else EINVAL), VM_CREATE/DESTROY/BIND,
//      EXEC_QUEUE_CREATE/DESTROY/GET_PROPERTY, EXEC                                                allow
//   7  XE_OBSERVATION                                                                              EACCES
//   8  NMX_DRM_IOCTL_MMAP/MUNMAP                                                                   allow, kind mmap
//   9  NMX_DRM_IOCTL_SYSFS_GET/PUT                                                                 ENOTSUP (OD5)
//  10  NMX_DRM_IOCTL_DEBUG_DUMP                                                                    root, else EPERM
//  11  anything else                                                                               ENOTTY
// SYSFS_GET/PUT carry a 4168-byte argument, so rule 1 answers them (ENOTTY) before rule 9 (addendum A-T1-1).
#ifndef BSXE_UAPIFILTER_HPP
#define BSXE_UAPIFILTER_HPP

#include "../include/bsxe_uapi_cmds.h"
#include "Core.hpp"
#include "UapiGate.hpp"

namespace bsxe {

constexpr uint32_t kUapiArgMax = 4096;  // the largest argument the transport admits (rule 1)

inline uint32_t uapiIocLen(uint32_t cmd) { return (cmd >> 16) & 0x1fff; }   // BSD IOCPARM_LEN
inline uint32_t uapiIocGroup(uint32_t cmd) { return (cmd >> 8) & 0xff; }
inline uint32_t uapiIocNumber(uint32_t cmd) { return cmd & 0xff; }

enum class UapiRule : uint8_t {
    None = 0, Size = 1, Basic = 2, Syncobj = 3, Wait = 4, FdTransfer = 5, Xe = 6, Observation = 7, Mmap = 8,
    Sysfs = 9, DebugDump = 10, Unknown = 11,
};

struct UapiDecision {
    int err;          // 0 = pass the call to the driver
    UapiKind kind;    // Ioctl, Wait or Mmap (the gate's entry kind)
    UapiRule rule;    // the rule that decided
    bool logRefusal;  // refused as an unknown or garbled command (rules 1 and 11): log the word once
};

class UapiFilter {
public:
    static constexpr unsigned kMaxCommands = 48;

    // Builds the rule table; false (table unusable, every call refused) when a word is 0, has no length bits that
    // fit rule 1, or two fields share a word or a group/number.
    bool init(const bsxe_uapi_commands &c);
    bool ready() const { return ready_; }

    UapiDecision classify(uint32_t cmd, bool isRoot) const;
    // Rule 6's argument check on the kernel copy of the argument (GEM_MMAP_OFFSET flags must be 0): 0 or kEINVAL.
    int checkArgs(uint32_t cmd, const void *arg, size_t len) const;
    // The deadline of a wait in ms on the boot clock (nowNs is ktime_get, the clock xe's absolute timeouts use):
    // SYNCOBJ_WAIT/TIMELINE_WAIT timeout_nsec is absolute (INT64_MAX: none; negative: 0, already expired);
    // XE_WAIT_USER_FENCE is relative unless DRM_XE_UFENCE_WAIT_FLAG_ABSTIME (negative or INT64_MAX: none).
    // A shorter argument reads as zero past its end, as the driver sees it. Non-wait commands: kUapiNoDeadline.
    // A deadline not after nowNs (a poll) becomes nowMs + 5000: such a wait overruns 10 s after entry, as a
    // non-wait entry does (#677). checkArgs, isWait and waitDeadlineMs take a size variant of a row as the row.
    uint64_t waitDeadlineMs(uint32_t cmd, const void *arg, size_t len, uint64_t nowNs) const;
    bool isWait(uint32_t cmd) const;
    const bsxe_uapi_commands &commands() const { return cmds_; }

private:
    struct Entry {
        uint32_t cmd;
        UapiRule rule;
        bool drmSized;  // dispatched by drm_ioctl: any user size under the same direction
    };
    const Entry *lookup(uint32_t cmd) const;    // exact word
    const Entry *sameNumber(uint32_t cmd) const;  // same group and number, any word
    const Entry *match(uint32_t cmd) const;       // the exact word, or a size variant of a drm_ioctl row
    uint32_t canonical(uint32_t cmd) const;       // the row's word for a match, else cmd
    static constexpr uint32_t kIocDirMask = 0xe0000000u;  // IOC_VOID | IOC_OUT | IOC_IN
    bsxe_uapi_commands cmds_;
    Entry entries_[kMaxCommands];
    unsigned count_;
    bool ready_;
};

// What a finished ioctl reports, and the counters it moves: a wait's ETIMEDOUT is ETIME (the shim translates it
// already, NullMoth-Xe 0025; repeating it is idempotent), every other ETIMEDOUT stays 60; ERESTART passes through.
// #948: a wait the S4 suspend aborted (UapiGate::aborted) that ended interrupted (EINTR or ERESTART) is ERESTART:
// the call restarts and waits for the resume outside the driver, as Linux restarts a wait the freezer interrupted.
struct UapiResult {
    int err;
    bool etime;
    bool restart;
};
UapiResult uapiMapResult(bool isWait, int err, bool aborted = false);

// ---- user-mapping page guard (section 5.2.2, #36) ---------------------------------------------------------------

// bar2Check: 0 when the page is outside GFX0's BAR2 and the bounds are known (bsxe_map_phys_check: unknown bounds
// refuse); owned: the page is one the NullMoth page pool handed out (TTM's pages come from it), not a fictitious
// record of foreign memory.
struct UapiPageOps {
    int (*bar2Check)(void *ctx, uint64_t pa);
    bool (*owned)(void *ctx, uint64_t pa);
    void *ctx;
};

enum class UapiPageVerdict : uint8_t { Ok, RefusedBar2, RefusedForeign, Invalid };

// Every page must pass both checks, BAR2 first; the first failing page decides (badIndex). An empty list, a null
// list or a missing check is Invalid.
UapiPageVerdict uapiPageGuard(const uint64_t *pages, size_t n, const UapiPageOps &ops, size_t *badIndex);

}  // namespace bsxe

#endif
