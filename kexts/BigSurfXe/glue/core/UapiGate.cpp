// SPDX-License-Identifier: MIT
#include "UapiGate.hpp"

namespace bsxe {

namespace {

constexpr UapiCounter kGateCounters[] = {
    UapiCounter::OpensLive,    UapiCounter::OpensTotal,      UapiCounter::OpensRefused,      UapiCounter::Inflight,
    UapiCounter::Ioctls,       UapiCounter::IoctlRefused,    UapiCounter::IoctlEtime,        UapiCounter::IoctlRestart,
    UapiCounter::UmapsLive,    UapiCounter::UmapBytesLive,   UapiCounter::UmapsTotal,        UapiCounter::UmapRefusedBar2,
    UapiCounter::UmapRefusedForeign, UapiCounter::IrqLeaks, UapiCounter::UmapRunsLive,
};

constexpr unsigned idx(UapiCounter c) { return static_cast<unsigned>(c); }

inline uint32_t load32(const uint32_t &w) { return __atomic_load_n(&w, __ATOMIC_ACQUIRE); }
inline uint64_t load64(const uint64_t &w) { return __atomic_load_n(&w, __ATOMIC_RELAXED); }
inline void store64(uint64_t &w, uint64_t v) { __atomic_store_n(&w, v, __ATOMIC_RELAXED); }

// How far past its limit an entry is at nowMs (callers checked uapiEntryOverdue first).
uint64_t excess(UapiKind kind, uint64_t startMs, uint64_t deadlineMs, uint64_t nowMs) {
    if (kind == UapiKind::Wait) return nowMs - (deadlineMs + kUapiWaitGraceMs);
    return nowMs - startMs - kUapiEntryMaxMs;
}

}  // namespace

bool UapiGate::gateOwned(UapiCounter c) {
    for (UapiCounter g : kGateCounters)
        if (g == c) return true;
    return false;
}

void UapiGate::init() { byteZero(this, sizeof *this); }

void UapiGate::setMode(UapiGateMode m) { __atomic_store_n(&mode_, static_cast<uint32_t>(m), __ATOMIC_SEQ_CST); }

void UapiGate::bindBootOutcome(const BigSurfBoot::Outcome *outcome) {
    __atomic_store_n(&bootOutcome_, outcome, __ATOMIC_SEQ_CST);
}
UapiGateMode UapiGate::mode() const {
    const UapiGateMode raw = static_cast<UapiGateMode>(__atomic_load_n(&mode_, __ATOMIC_SEQ_CST));
    const auto *outcome = __atomic_load_n(&bootOutcome_, __ATOMIC_SEQ_CST);
    if (raw != UapiGateMode::Open || !outcome) return raw;
    const BigSurfBoot::State state = BigSurfBoot::load(outcome);
    return state == BigSurfBoot::State::Ready ? raw :
           state == BigSurfBoot::State::Pending ? UapiGateMode::Closed : UapiGateMode::Revoked;
}

int UapiGate::enter(UapiKind kind, uint64_t threadKey, uint64_t tid, int32_t minor, uint64_t nowMs,
                    uint64_t deadlineMs, UapiTicket &t) {
    t.slot = -1;
    t.kind = kind;
    t.recordOnly = false;
    const uint32_t start = __atomic_fetch_add(&hint_, 1, __ATOMIC_RELAXED);
    for (unsigned i = 0; i < kSlots; ++i) {
        Slot &s = slots_[(start + i) % kSlots];
        uint32_t expected = 0;
        if (!__atomic_compare_exchange_n(&s.state, &expected, 1, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
        __atomic_fetch_add(&s.seq, 1, __ATOMIC_RELEASE);  // odd: being written
        store64(s.threadKey, threadKey);
        store64(s.tid, tid);
        store64(s.startMs, nowMs);
        store64(s.deadlineMs, kind == UapiKind::Wait ? deadlineMs : kUapiNoDeadline);
        __atomic_store_n(&s.minor, minor, __ATOMIC_RELAXED);
        __atomic_store_n(&s.kind, static_cast<uint8_t>(kind), __ATOMIC_RELAXED);
        __atomic_fetch_add(&s.seq, 1, __ATOMIC_RELEASE);  // even again
        __atomic_store_n(&s.state, 2, __ATOMIC_RELEASE);
        t.slot = static_cast<int32_t>((start + i) % kSlots);
        __atomic_fetch_add(&counters_[idx(UapiCounter::Inflight)], 1, __ATOMIC_SEQ_CST);
        const UapiGateMode m = mode();
        if (kind == UapiKind::Close) t.recordOnly = m == UapiGateMode::Frozen;
        else if (m != UapiGateMode::Open) {
            leave(t);
            t.slot = -1;
            return m == UapiGateMode::Suspended ? kGateWaitOpen : kENXIO;
        }
        return 0;
    }
    if (kind != UapiKind::Close) {
        const UapiGateMode m = mode();
        return m == UapiGateMode::Open ? kEAGAIN : m == UapiGateMode::Suspended ? kGateWaitOpen : kENXIO;
    }
    __atomic_fetch_add(&counters_[idx(UapiCounter::Inflight)], 1, __ATOMIC_SEQ_CST);  // untracked close
    t.recordOnly = mode() == UapiGateMode::Frozen;
    return 0;
}

int UapiGate::enterWaiting(UapiKind kind, uint64_t threadKey, uint64_t tid, int32_t minor, uint64_t (*nowMs)(),
                           uint64_t deadlineMs, UapiTicket &t, UapiWaitOpen wait, void *ctx) {
    for (;;) {
        const int rc = enter(kind, threadKey, tid, minor, nowMs(), deadlineMs, t);
        if (rc != kGateWaitOpen) return rc;
        if (const int err = wait(ctx)) return err;
    }
}

void UapiGate::enterCloseWaiting(uint64_t threadKey, uint64_t tid, int32_t minor, uint64_t (*nowMs)(), UapiTicket &t,
                                 UapiWaitClose wait, void *ctx) {
    for (;;) {
        wait(ctx);
        enter(UapiKind::Close, threadKey, tid, minor, nowMs(), kUapiNoDeadline, t);  // close is never refused
        if (mode() != UapiGateMode::Suspended) return;
        // Suspend won the race after wait() observed a live device. Leave this ticket so the completed drain remains
        // true, then wait for resume before admitting the close that can call xe_file_close.
        leave(t);
    }
}

// The mode is stored before the in-flight count is read, and enter() counts itself before it reads the mode (both
// sequentially consistent): an entry either is counted here or sees Suspended and stays out.
// Wait entries are aborted on every poll, not once: a waiter between its signal check and its sleep
// misses the first wakeup (wait_woken), and the next poll's wakes it.
uint64_t UapiGate::suspend(unsigned timeoutMs, void (*sleep1ms)(void *ctx), void *ctx, UapiAbortWait abortWait) {
    setMode(UapiGateMode::Suspended);
    for (unsigned waited = 0;; ++waited) {
        const uint64_t n = __atomic_load_n(&counters_[idx(UapiCounter::Inflight)], __ATOMIC_SEQ_CST);
        if (n == 0 || waited >= timeoutMs) return n;
        if (abortWait)
            for (unsigned i = 0; i < kSlots; ++i) {
                Slot &s = slots_[i];
                if (__atomic_load_n(&s.state, __ATOMIC_SEQ_CST) != 2) continue;
                const uint32_t seq = load32(s.seq);
                if (seq & 1) continue;
                if (static_cast<UapiKind>(__atomic_load_n(&s.kind, __ATOMIC_RELAXED)) != UapiKind::Wait) continue;
                const UapiWaitRef w{load64(s.threadKey), load64(s.tid), i, seq};
                if (!waitInFlight(w)) continue;  // left (or reused) while read
                __atomic_store_n(&s.abortMark, seq + 1, __ATOMIC_SEQ_CST);
                abortWait(ctx, w);
            }
        sleep1ms(ctx);
    }
}

bool UapiGate::waitInFlight(const UapiWaitRef &w) const {
    if (w.slot >= kSlots) return false;
    const Slot &s = slots_[w.slot];
    return __atomic_load_n(&s.state, __ATOMIC_SEQ_CST) == 2 && __atomic_load_n(&s.seq, __ATOMIC_SEQ_CST) == w.seq &&
           static_cast<UapiKind>(__atomic_load_n(&s.kind, __ATOMIC_RELAXED)) == UapiKind::Wait;
}

bool UapiGate::aborted(const UapiTicket &t) const {
    if (t.slot < 0 || static_cast<unsigned>(t.slot) >= kSlots) return false;
    const Slot &s = slots_[t.slot];
    return __atomic_load_n(&s.abortMark, __ATOMIC_SEQ_CST) == __atomic_load_n(&s.seq, __ATOMIC_SEQ_CST) + 1;
}

void UapiGate::leave(const UapiTicket &t) {
    if (t.slot >= 0 && static_cast<unsigned>(t.slot) < kSlots) __atomic_store_n(&slots_[t.slot].state, 0, __ATOMIC_RELEASE);
    __atomic_fetch_sub(&counters_[idx(UapiCounter::Inflight)], 1, __ATOMIC_SEQ_CST);
}

bool UapiGate::oldest(uint64_t nowMs, UapiOverdue &out) const {
    out = UapiOverdue{};
    uint64_t worst = 0;
    for (unsigned i = 0; i < kSlots; ++i) {
        const Slot &s = slots_[i];
        if (load32(s.state) != 2) continue;
        const uint32_t seq0 = load32(s.seq);
        if (seq0 & 1) continue;
        const UapiKind kind = static_cast<UapiKind>(__atomic_load_n(&s.kind, __ATOMIC_RELAXED));
        const uint64_t start = load64(s.startMs), deadline = load64(s.deadlineMs), tid = load64(s.tid);
        // Reused while read (left and taken again): its fields may mix two entries; skip it this period.
        if (load32(s.seq) != seq0 || load32(s.state) != 2) continue;
        if (!uapiEntryOverdue(kind, start, deadline, nowMs)) continue;
        const uint64_t e = excess(kind, start, deadline, nowMs);
        if (out.any && e <= worst) continue;
        worst = e;
        out.any = true;
        out.kind = kind;
        out.startMs = start;
        out.deadlineMs = deadline;
        out.tid = tid;
    }
    return out.any;
}

// A slot's seq changes when the slot is taken again, so slowMark == seq names exactly the entry already counted.
// The mark is set by compare-and-swap, so two scans that overlap count an entry once between them.
unsigned UapiGate::slowCloses(uint64_t nowMs, UapiSlowClose &longest, bool count) {
    longest = UapiSlowClose{};
    unsigned fresh = 0;
    for (unsigned i = 0; i < kSlots; ++i) {
        Slot &s = slots_[i];
        if (load32(s.state) != 2) continue;
        const uint32_t seq0 = load32(s.seq);
        if (seq0 & 1) continue;
        const UapiKind kind = static_cast<UapiKind>(__atomic_load_n(&s.kind, __ATOMIC_RELAXED));
        const uint64_t start = load64(s.startMs), tid = load64(s.tid);
        const int32_t minor = __atomic_load_n(&s.minor, __ATOMIC_RELAXED);
        // Reused while read, as in oldest(): skip it this period.
        if (load32(s.seq) != seq0 || load32(s.state) != 2) continue;
        if (kind != UapiKind::Close || !uapiCloseSlow(start, nowMs)) continue;
        if (count) {
            uint32_t marked = __atomic_load_n(&s.slowMark, __ATOMIC_RELAXED);
            if (marked != seq0 && __atomic_compare_exchange_n(&s.slowMark, &marked, seq0, false, __ATOMIC_RELAXED,
                                                              __ATOMIC_RELAXED))
                ++fresh;
        }
        if (longest.any && start >= longest.startMs) continue;
        longest.any = true;
        longest.startMs = start;
        longest.tid = tid;
        longest.minor = minor;
    }
    return fresh;
}

bool UapiGate::quiet() const {
    return __atomic_load_n(&counters_[idx(UapiCounter::OpensLive)], __ATOMIC_SEQ_CST) == 0 &&
           __atomic_load_n(&counters_[idx(UapiCounter::UmapsLive)], __ATOMIC_SEQ_CST) == 0 &&
           __atomic_load_n(&counters_[idx(UapiCounter::Inflight)], __ATOMIC_SEQ_CST) == 0;
}

int32_t UapiGate::minorOfThread(uint64_t threadKey) const {
    for (unsigned i = 0; i < kSlots; ++i) {
        const Slot &s = slots_[i];
        if (load32(s.state) != 2) continue;
        // Only the thread itself asks, and its own entry cannot be left meanwhile; other slots may change under
        // us, so a match is re-checked against the sequence.
        const uint32_t seq0 = load32(s.seq);
        if ((seq0 & 1) || load64(s.threadKey) != threadKey) continue;
        const int32_t minor = __atomic_load_n(&s.minor, __ATOMIC_RELAXED);
        if (load32(s.seq) == seq0 && load32(s.state) == 2) return minor;
    }
    return -1;
}

void UapiGate::count(UapiCounter c, int64_t delta) {
    if (!gateOwned(c) || c == UapiCounter::Inflight) return;  // in-flight belongs to enter/leave
    __atomic_fetch_add(&counters_[idx(c)], static_cast<uint64_t>(delta), __ATOMIC_SEQ_CST);
}

uint64_t UapiGate::value(UapiCounter c) const {
    if (!gateOwned(c)) return 0;
    return __atomic_load_n(&counters_[idx(c)], __ATOMIC_SEQ_CST);
}

void UapiGate::fill(UapiStats &out) const {
    for (UapiCounter c : kGateCounters) out.set(c, value(c));
}

unsigned UapiGate::noteRefused(uint32_t cmd) {
    if (cmd == 0) return 0;  // 0 marks a free entry
    for (unsigned i = 0; i < kRefusedLogMax; ++i) {
        uint32_t seen = __atomic_load_n(&refused_[i], __ATOMIC_ACQUIRE);
        if (seen == cmd) return 0;
        if (seen != 0) continue;
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&refused_[i], &expected, cmd, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return i + 1;
        if (expected == cmd) return 0;  // another thread noted the same word in this entry
    }
    return 0;
}

}  // namespace bsxe
