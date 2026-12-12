// Portable SSH transmit window and request admission shared by the driver and
// host tests. The driver owns the frames, their timers and the wire; this file
// decides which frame may go on the wire and when a request may start.
#ifndef BIGSURF_SAM_TRANSMIT_HPP
#define BIGSURF_SAM_TRANSMIT_HPP
#include <stddef.h>
#include <stdint.h>
#include "SamFraming.hpp"

namespace BigSurfSAM {
// Linux ssh_packet_layer.c SSH_PTL_MAX_PENDING: one sequenced data frame on the
// wire without an ACK. ssh.rst (Documentation/driver-api/surface_aggregator):
// the EC drops frames beyond that, and its duplicate detection knows only the
// last sequence ID.
static const unsigned MaxUnackedFrames = 1;
// Linux ssh_request_layer.c SSH_RTL_MAX_PENDING: requests transmitted and not
// yet completed (waiting for their ACK or their response).
static const unsigned MaxPendingRequests = 3;

// Linux ssh_rtl_timeout_start: the 3 s response timeout starts at the ACK. Until
// then the packet layer ends the request (its ACK give-up completes it at once,
// ssh_rtl_packet_callback). The backstop covers a frame queued behind the other
// pending requests' frames: each holds the window for at most its ACK budget.
static inline uint64_t unackedBackstopMs(uint64_t ackBudgetMs, uint64_t ackPeriodMs) {
    return MaxPendingRequests * (ackBudgetMs + ackPeriodMs);
}

// One host data frame. ACK and NAK frames never enter the queue: Linux gives
// control packets no BLOCKING bit (ssh_ptl_tx_can_process), and the hub writes
// them to the UART directly.
struct TxFrame {
    TxFrame *next {nullptr};
    TxFrame *prev {nullptr};
    bool sequenced {false};
    bool released {false}; // handed to the wire (transmit timer armed or fired)
    uint8_t seq {0};
    uint16_t request_id {0};
    RetryBudget retry;
};

enum class TimerAction { TransmitOnce, Transmit, GiveUp };

template <typename Frame>
class TxQueue {
    Frame *head {nullptr};
    Frame *tail {nullptr};
    unsigned count {0};
    unsigned unacked {0};
    unsigned unacked_high {0};
public:
    Frame *first() const { return head; }
    static Frame *next(Frame *frame) { return static_cast<Frame *>(frame->next); }
    unsigned size() const { return count; }
    bool empty() const { return !head; }
    // Released sequenced frames waiting for their ACK.
    unsigned inFlight() const { return unacked; }
    unsigned inFlightHigh() const { return unacked_high; }
    bool seqInUse(uint8_t seq) const {
        for (Frame *f = head; f; f = next(f)) if (f->seq == seq) return true;
        return false;
    }
    Frame *byRequest(uint16_t request_id) const {
        for (Frame *f = head; f; f = next(f)) if (f->request_id == request_id) return f;
        return nullptr;
    }
    void push(Frame *frame) {
        frame->next = nullptr;
        frame->prev = tail;
        frame->released = false;
        if (tail) tail->next = frame; else head = frame;
        tail = frame;
        ++count;
    }
    // The caller frees the frame; a released sequenced frame frees the window.
    void remove(Frame *frame) {
        if (frame->prev) frame->prev->next = frame->next; else head = next(frame);
        if (frame->next) frame->next->prev = frame->prev; else tail = static_cast<Frame *>(frame->prev);
        frame->next = frame->prev = nullptr;
        --count;
        if (frame->released && frame->sequenced) --unacked;
        frame->released = false;
    }
    // Linux ssh_ptl_tx_pop/ssh_ptl_tx_can_process: frames leave in submission
    // order. Every data frame is BLOCKING (ssh_request_init), so none is
    // released while a sequenced frame waits for its ACK; an unsequenced frame
    // does not occupy the window once released. arm(frame) starts its transmit.
    template <typename Arm> unsigned pump(Arm arm) {
        unsigned released = 0;
        for (Frame *f = head; f; f = next(f)) {
            if (f->released) continue;
            if (unacked >= MaxUnackedFrames) break;
            f->released = true;
            if (f->sequenced && ++unacked > unacked_high) unacked_high = unacked;
            ++released;
            arm(f);
        }
        return released;
    }
    // Linux ssh_ptl_ack_pop: only a released sequenced frame takes an ACK.
    Frame *acknowledged(uint8_t seq) const {
        for (Frame *f = head; f; f = next(f))
            if (f->released && f->sequenced && f->seq == seq) return f;
        return nullptr;
    }
    // Linux ssh_ptl_resubmit_pending/__ssh_ptl_resubmit: a NAK resends the
    // released sequenced frames that have a try left; a frame on its last try
    // keeps its timer and gives up when it fires.
    template <typename Resend> unsigned nak(Resend resend) {
        unsigned resent = 0;
        for (Frame *f = head; f; f = next(f))
            if (f->released && f->sequenced && f->retry.left()) { resend(f); ++resent; }
        return resent;
    }
    // The frame's transmit timer fired (Linux ssh_ptl_tx_threadfn and
    // ssh_ptl_timeout_reap: SSH_PTL_MAX_PACKET_TRIES transmissions).
    static TimerAction fire(Frame *frame) {
        if (!frame->sequenced) return TimerAction::TransmitOnce;
        return frame->retry.take() ? TimerAction::Transmit : TimerAction::GiveUp;
    }
};

// Linux ssh_rtl_tx_can_process: at most MaxPendingRequests requests started.
class RequestSlots {
    unsigned active_ {0};
    unsigned high_ {0};
public:
    bool take() {
        if (active_ >= MaxPendingRequests) return false;
        if (++active_ > high_) high_ = active_;
        return true;
    }
    void release() { if (active_) --active_; }
    unsigned active() const { return active_; }
    unsigned high() const { return high_; }
};

// A request's deadline: the backstop from submission until the ACK, then the
// response timeout counted from the ACK.
struct RequestClock {
    uint64_t submitted {0};
    uint64_t ackedAt {0};
    bool acked {false};
    void begin(uint64_t now) { submitted = now; ackedAt = 0; acked = false; }
    void ack(uint64_t now) { if (!acked) { acked = true; ackedAt = now; } }
    uint64_t deadline(uint64_t responseNs, uint64_t backstopNs) const {
        return acked ? ackedAt + responseNs : submitted + backstopNs;
    }
};
// Request outcomes (#863): the longest request from slot wait to completion,
// requests that took 100 ms or more, and runs of consecutive failed requests
// (timeout or I/O error; any success ends a run) with the uptime the longest
// run started and ended. A run as long as a telemetry hold means the link was
// dead, not slow. Other results (refused, aborted by a flush) leave a run alone.
struct RequestStats {
    static const uint64_t lateNs = 100000000ULL;
    uint64_t max_ns = 0, late = 0, failures = 0, streak = 0, streak_start_ns = 0;
    uint64_t streak_high = 0, streak_high_start_ns = 0, streak_high_end_ns = 0, last_failure_ns = 0;
    enum Outcome { Succeeded, Failed, Other };
    void note(uint64_t start_ns, uint64_t end_ns, Outcome outcome) {
        const uint64_t took = end_ns > start_ns ? end_ns - start_ns : 0;
        if (took > max_ns) max_ns = took;
        if (took >= lateNs) ++late;
        if (outcome == Succeeded) { streak = 0; return; }
        if (outcome != Failed) return;
        ++failures; last_failure_ns = end_ns;
        if (!streak++) streak_start_ns = start_ns;
        if (streak > streak_high) { streak_high = streak; streak_high_start_ns = streak_start_ns; }
        if (streak == streak_high) streak_high_end_ns = end_ns;
    }
};
}
#endif
