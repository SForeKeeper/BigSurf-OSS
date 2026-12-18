// SPDX-License-Identifier: MIT
// Where the time of a DRM file close goes, behind debug.bigsurfxe_slow_close.
//
// A close is the one userspace entry with no time limit (uapiEntryOverdue in UapiStats.hpp), so a slow one is not
// stopped; it is measured. The transport's close (bsxeClose, glue/xnu/uapi/bsxe_devfs.cpp) times the whole call and
// its wait for the open's other entries. The driver's phases are timed where they run, in fork-edited C that knows
// nothing of the open: it reports a span through bsxe_close_t0 / bsxe_close_span (glue/include/bsxe_hooks.h), and
// ClosePhases files the span under the calling thread, which is the closing thread for everything xe_file_close
// does synchronously. When the close returns, the transport hands the finished sample to CloseLog, which keeps the
// longest close of the boot.
//
// Header-only and freestanding like the rest of glue/core. Times are nanoseconds on the caller's monotonic clock.
#ifndef BSXE_UAPICLOSE_HPP
#define BSXE_UAPICLOSE_HPP

#include "Core.hpp"

namespace bsxe {

// The phases a close is split into. The numbers are the BSXE_CLOSE_* values of bsxe_hooks.h, which the fork edits
// pass (bsxe_devfs.cpp asserts they match).
//   InflightWait    waiting for the open's other entries to return: bsxeClose's wait on the open record's
//                   references and nmx_cdev_close's on the shim record's (E-D2-CDEV-REF);
//   UserptrQuiesce  the closing thread's waits in userptr_quiesce for the VM's submitted jobs
//                   (E-NMX-USERPTR-QUIESCE, nmx_xe_hmm.c); these run inside VmClose and are part of its time;
//   VmClose         xe_file_close's xe_vm_close_and_put over every VM of the file;
//   GemRelease      drm_gem_release, the file's remaining buffer handles.
enum class ClosePhase : uint8_t { InflightWait, UserptrQuiesce, VmClose, GemRelease };
constexpr unsigned kClosePhases = 4;

// One finished close.
struct CloseSample {
    uint64_t totalNs;                // the whole close, from its admission by the gate to its return
    uint64_t phaseNs[kClosePhases];  // by ClosePhase; the driver's time is totalNs - phaseNs[InflightWait]
    uint64_t pid;                    // the opener's pid (label)
    uint64_t tid;                    // xnu thread id of the closing thread (label)
};

// Phase time of the closes in flight, filed by closing thread.
//
// A closing thread takes a slot with begin(), spans are added under its thread key from anywhere below it on the
// same thread, and end() hands the sums back and frees the slot. Lock-free: the owner field is the only shared
// word (a CAS claims it); the sums are written only by the thread that owns the slot. Zeroed storage is an empty
// table. kSlots closes can be timed at once; one more runs untimed (begin() returns -1) and its phases read 0.
class ClosePhases {
public:
    static constexpr unsigned kSlots = 8;

    // Claims a slot for threadKey (non-zero; the kernel passes its thread_t). The slot index, or -1 when all are
    // taken.
    int begin(uint64_t threadKey) {
        for (unsigned i = 0; i < kSlots; ++i) {
            uint64_t expected = 0;
            if (!__atomic_compare_exchange_n(&slots_[i].owner, &expected, threadKey, false, __ATOMIC_ACQUIRE,
                                             __ATOMIC_RELAXED))
                continue;
            for (uint64_t &ns : slots_[i].phaseNs) ns = 0;
            return static_cast<int>(i);
        }
        return -1;
    }

    // True when threadKey is inside a timed close. The hooks ask this before reading the clock, so the driver's
    // other callers of the same code (an unbind, a VM destroy ioctl, a worker) pay eight loads and no clock read.
    bool timing(uint64_t threadKey) const { return find(threadKey) != nullptr; }

    // Adds ns to phase p of threadKey's close; nothing when the thread is not in a timed close or p is out of range.
    void add(uint64_t threadKey, unsigned p, uint64_t ns) {
        if (p >= kClosePhases) return;
        if (Slot *s = const_cast<Slot *>(find(threadKey))) s->phaseNs[p] += ns;
    }

    // Copies the slot's sums into out and frees it. slot is begin()'s result; -1 gives zeros.
    void end(int slot, uint64_t out[kClosePhases]) {
        for (unsigned p = 0; p < kClosePhases; ++p) out[p] = 0;
        if (slot < 0 || static_cast<unsigned>(slot) >= kSlots) return;
        for (unsigned p = 0; p < kClosePhases; ++p) out[p] = slots_[slot].phaseNs[p];
        __atomic_store_n(&slots_[slot].owner, 0, __ATOMIC_RELEASE);
    }

private:
    struct Slot {
        uint64_t owner;  // thread key of the close that holds the slot, 0 when free
        uint64_t phaseNs[kClosePhases];
    };
    const Slot *find(uint64_t threadKey) const {
        if (threadKey == 0) return nullptr;  // 0 marks a free slot
        for (const Slot &s : slots_)
            if (__atomic_load_n(&s.owner, __ATOMIC_ACQUIRE) == threadKey) return &s;
        return nullptr;
    }
    Slot slots_[kSlots];
};

// The closes of this boot: how many finished, how many the monitor saw slow, and the longest finished one.
// Not thread-safe: the transport holds its table lock around every call. Zeroed storage is an empty log.
struct CloseLog {
    uint64_t finished;    // closes that returned
    uint64_t slow;        // closes seen in flight longer than kUapiEntryMaxMs, each counted once (a close that
                          // never returns is counted here and never reaches `longest`)
    CloseSample longest;  // the finished close with the largest totalNs; all zero until one finished

    void finish(const CloseSample &s) {
        ++finished;
        if (s.totalNs > longest.totalNs) longest = s;
    }
};

}  // namespace bsxe

#endif
