// SPDX-License-Identifier: MIT
// Admission of every userspace entry into the DRM node transport, per-call in-flight accounting for the window
// monitor, and the gate-owned BigSurfXeUapi counters.
//
// Freestanding like the rest of glue/core: no locks, no allocation; every shared word is a __atomic builtin, so one
// gate serves every user thread at once. The transport (glue/xnu/uapi/bsxe_devfs.cpp) owns the only instance, in
// zeroed static storage (mode Closed, every slot free, every counter 0); init() returns it to that state.
//
// Admission (enter):
//   Open    every kind is admitted;
//   Closed  nothing but close (there is no open to close; a stray close is admitted so the caller can clean up);
//   Revoked only close (live opens may only close; new entries ENXIO);
//   Frozen  only close, and the ticket says recordOnly: the caller frees BigSurf records and never calls the driver
//           (quarantine or release: no hardware access, the drm_file is leaked on purpose).
//   Suspended only close; any other kind gets kGateWaitOpen and is not in flight: the transport waits
//           (enterWaiting) until the mode leaves Suspended and enters again. suspend() sets the mode and waits for the
//           entries already in flight to leave, so the device is suspended with no entry inside the driver; resume is
//           setMode(Open) plus the transport's wakeup of the waiters. A Wait entry in
//           flight is not waited out. suspend() marks it aborted and has the transport interrupt its wait, as Linux's
//           freezer does with its fake signal. The wait returns, the transport answers ERESTART, and the restarted
//           call waits for Open outside the driver.
// An admitted entry takes one of kSlots in-flight slots {thread, tid, kind, start, deadline, minor}; when every slot
// is taken a non-close entry is refused EAGAIN (libdrm's drmIoctl retries EAGAIN) and a close is admitted untracked
// (slot -1): it still counts as in flight for quiet(), but oldest() and noteSlowCloses() cannot see it.
//
// Times are milliseconds on one monotonic clock chosen by the caller (the kernel uses mach_absolute_time since boot,
// the clock of ktime_get and of userland's CLOCK_UPTIME_RAW deadlines). oldest() applies uapiEntryOverdue, which
// never holds for a close; noteSlowCloses() applies uapiCloseSlow to the closes.
#ifndef BSXE_UAPIGATE_HPP
#define BSXE_UAPIGATE_HPP

#if __has_include("../../drivers/Display/BootStartupOutcome.hpp")
#include "../../drivers/Display/BootStartupOutcome.hpp"
#else
#include "../../../../drivers/Display/BootStartupOutcome.hpp"
#endif
#include "Core.hpp"
#include "UapiStats.hpp"

namespace bsxe {

// XNU errno values the transport returns (bsd/sys/errno.h); kept here so Core.hpp, which profile d1 compiles, is
// unchanged. ERESTART is XNU's kernel-private (-1): the system call is restarted, the user never sees it.
constexpr int kENXIO = 6;
constexpr int kEBADF = 9;
constexpr int kEACCES = 13;
constexpr int kEFAULT = 14;
constexpr int kEEXIST = 17;
constexpr int kENFILE = 23;
constexpr int kENOTTY = 25;
constexpr int kEAGAIN = 35;
constexpr int kENOTSUP = 45;
constexpr int kETIMEDOUT = 60;
constexpr int kETIME = 101;       // what userland built for macOS compares a wait timeout with (NullMoth-Xe 0025)
constexpr int kEOPNOTSUPP = 102;
constexpr int kERESTART = -1;
constexpr int kEINTR = 4;
// enter() while Suspended for a non-close kind: wait for Open and enter again. Not an errno; never reaches a user.
constexpr int kGateWaitOpen = 0x10000;

// The transport's interruptible wait for the gate to leave Suspended: 0 once woken (the caller re-reads the mode),
// else an errno (kEINTR when the waiting thread was interrupted).
using UapiWaitOpen = int (*)(void *ctx);
// Close cannot fail and must remain outside the driver while the GuC is down, so its transport wait is
// uninterruptible. The callback returns immediately when the mode is not Suspended.
using UapiWaitClose = void (*)(void *ctx);

// One Wait entry in flight, as suspend() hands it to the transport's abort: its thread and the slot's generation
// (seq), so waitInFlight() can tell whether that same entry is still inside.
struct UapiWaitRef {
    uint64_t threadKey;
    uint64_t tid;
    uint32_t slot;
    uint32_t seq;
};
// The transport's abort of one Wait in flight: make its interruptible wait in the driver return. Called on every
// poll of the drain while the entry is still in flight, so a wakeup the waiter missed is sent again.
using UapiAbortWait = void (*)(void *ctx, const UapiWaitRef &w);

struct UapiTicket {
    int32_t slot;     // in-flight slot, -1 for an untracked close; meaningless when enter() refused
    UapiKind kind;
    bool recordOnly;  // close while Frozen: free BigSurf records only, never call the driver
};

class UapiGate {
public:
    static constexpr unsigned kSlots = 256;
    static constexpr unsigned kRefusedLogMax = 8;  // distinct refused command words logged per boot

    // Back to the zeroed state (mode Closed, no entry, every counter 0). Not safe against concurrent entries.
    void init();

    void setMode(UapiGateMode m);
    UapiGateMode mode() const;
    void bindBootOutcome(const BigSurfBoot::Outcome *outcome);

    // Admits one entry (rules in the header comment). threadKey identifies the calling thread (the kernel passes
    // its thread_t, so minorOfThread can find this entry), tid is its label (thread_tid), minor the open it is
    // for (-1 when there is none yet), deadlineMs the wait's deadline (kUapiNoDeadline for non-wait kinds and
    // waits without one). Returns 0 and fills t, kENXIO (mode refuses this kind) or kEAGAIN (no slot).
    int enter(UapiKind kind, uint64_t threadKey, uint64_t tid, int32_t minor, uint64_t nowMs, uint64_t deadlineMs,
              UapiTicket &t);
    // enter(), waiting through Suspended: each kGateWaitOpen calls wait(ctx) and enters again with a fresh nowMs().
    // Returns enter()'s result, or wait's errno.
    int enterWaiting(UapiKind kind, uint64_t threadKey, uint64_t tid, int32_t minor, uint64_t (*nowMs)(),
                     uint64_t deadlineMs, UapiTicket &t, UapiWaitOpen wait, void *ctx);
    // A close waits outside the driver while Suspended. wait(ctx) first observes the current mode; after it returns,
    // the mode is checked again through an admitted ticket, closing the race where suspend starts between the wait
    // and enter(). The returned close ticket is admitted exactly once and must be left by the caller.
    void enterCloseWaiting(uint64_t threadKey, uint64_t tid, int32_t minor, uint64_t (*nowMs)(), UapiTicket &t,
                           UapiWaitClose wait, void *ctx);
    // Ends an admitted entry. Each ticket is left exactly once.
    void leave(const UapiTicket &t);
    // Sets mode Suspended, then waits up to timeoutMs (sleep1ms(ctx) per poll) for entries in flight to leave.
    // Returns the number still in flight (0: drained). Admitted closes count; entries waiting for Open do not. With
    // abortWait, before each poll every Wait entry in flight is marked aborted and handed to abortWait(ctx, ...).
    uint64_t suspend(unsigned timeoutMs, void (*sleep1ms)(void *ctx), void *ctx, UapiAbortWait abortWait = nullptr);
    // The entry w names is still in flight (same slot generation, still a Wait).
    bool waitInFlight(const UapiWaitRef &w) const;
    // A suspend aborted this admitted entry (read before leave()).
    bool aborted(const UapiTicket &t) const;
    // A close's ticket at the moment it would call the driver (after waiting for the open's other entries): record
    // only if admitted while Frozen or frozen since (a quarantine or release during the wait). Frozen is final.
    bool recordOnly(const UapiTicket &t) const { return t.recordOnly || mode() == UapiGateMode::Frozen; }

    // The worst entry in flight that overran its rule at nowMs: the largest excess over its limit (10 s for an
    // open, ioctl or mmap entry, deadline + 5 s for a wait). False when nothing overran. A close is never reported.
    bool oldest(uint64_t nowMs, UapiOverdue &out) const;
    // The closes in flight that are slow at nowMs (uapiCloseSlow). Returns how many became slow since the previous
    // call: each entry is counted once, however long it stays and whoever asks. Fills `longest` with the one in
    // flight longest (any false when no close is slow). The window monitor calls it once per period.
    unsigned noteSlowCloses(uint64_t nowMs, UapiSlowClose &longest) { return slowCloses(nowMs, longest, true); }
    // The same scan without counting, for a readout between monitor periods. True when a close is slow.
    bool longestSlowClose(uint64_t nowMs, UapiSlowClose &longest) {
        slowCloses(nowMs, longest, false);
        return longest.any;
    }
    // No open, no user mapping and no entry in flight (UapiGate::quiet, the 6/99/R handback rule).
    bool quiet() const;
    // The open (minor) the calling thread's in-flight entry is for, or -1 (the mmap ioctl's mapping finds its
    // record this way: nmx_xnu_map_user gets no open id).
    int32_t minorOfThread(uint64_t threadKey) const;

    // Gate-owned counters (kGateCounters); other indices are ignored by count() and read 0.
    void count(UapiCounter c, int64_t delta = 1);
    uint64_t value(UapiCounter c) const;
    // Copies the gate-owned counters into out (the rest of out is left alone).
    void fill(UapiStats &out) const;

    // A command refused by the filter: its ordinal 1..kRefusedLogMax the first time this word is seen while fewer
    // than kRefusedLogMax distinct words were noted (log it as `ev=uapi-refused cmd=<word> n=<ordinal>`), else 0.
    unsigned noteRefused(uint32_t cmd);

    static bool gateOwned(UapiCounter c);

private:
    struct Slot {
        uint32_t state;  // 0 free, 1 being written, 2 in flight
        uint32_t seq;    // odd while being written (readers skip or retry)
        uint64_t threadKey;
        uint64_t tid;
        uint64_t startMs;
        uint64_t deadlineMs;
        int32_t minor;
        uint8_t kind;
        uint32_t abortMark;  // seq + 1 of the entry a suspend aborted (odd: never a stable seq)
        uint32_t slowMark;   // seq of the close noteSlowCloses already counted (0: none; a stable seq is >= 2)
    };
    unsigned slowCloses(uint64_t nowMs, UapiSlowClose &longest, bool count);
    const BigSurfBoot::Outcome *bootOutcome_;
    uint32_t mode_;
    uint32_t hint_;
    Slot slots_[kSlots];
    uint64_t counters_[kUapiCounterCount];
    uint32_t refused_[kRefusedLogMax];
};

}  // namespace bsxe

#endif
