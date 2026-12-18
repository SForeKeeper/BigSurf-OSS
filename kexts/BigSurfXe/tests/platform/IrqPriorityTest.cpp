// SPDX-License-Identifier: MIT
// Host suite platform/irq-priority (#1045). Runs irqThreadRaise (glue/xnu/platform/bsxe_irq_priority.hpp), the code
// nmx_xnu_pci_irq_setup in bsxe_pci.cpp raises a vector's work-loop thread with, against a model of a kernel
// thread under THREAD_PRECEDENCE_POLICY from xnu-12377.121.6 osfmk/kern/thread_policy.c: thread_policy_set stores
// the importance, and thread_recompute_priority adds the kernel task's priority (BASEPRI_KERNEL, 81) and clamps the
// sum to the task's maximum (MAXPRI_KERNEL, 95). A thread that is no longer active answers KERN_TERMINATED and keeps
// its priority (thread_policy_set_internal).
// Prints the suite JSON ({"PASS", "FAIL"}).
#include <stdio.h>

#include "bsxe_irq_priority.hpp"

namespace {

unsigned checks = 0, failures = 0;
#define CHECK(c)                                                                                  \
    do {                                                                                          \
        ++checks;                                                                                 \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; }     \
    } while (0)

constexpr int kKernTerminated = 37;   // <mach/kern_return.h> KERN_TERMINATED

// One kernel thread as thread_policy_set and thread_recompute_priority see it.
struct KernelThread {
    bool active = true;
    int importance = 0;
    unsigned requests = 0;
    int priority() const {
        const int sum = 81 + importance;
        return sum > 95 ? 95 : sum;
    }
    int setPrecedence(int value) {
        ++requests;
        if (!active)
            return kKernTerminated;
        importance = value;
        return 0;
    }
};

int raise(KernelThread &thread, bsxe::IrqThreadStats &stats) {
    return bsxe::irqThreadRaise([&thread](int importance) { return thread.setPrecedence(importance); }, stats);
}

}  // namespace

int main() {
    // 1. A vector's thread ends one level above a thread raised by LinuxKPI's sched_set_fifo (importance 12 in
    //    nmx_kernel.c rtp_to_pri) and below the real-time band, after one request.
    {
        bsxe::IrqThreadStats stats = {};
        KernelThread irq, vblankWorker;
        vblankWorker.setPrecedence(12);
        CHECK(raise(irq, stats) == 0);
        CHECK(irq.requests == 1);
        CHECK(irq.priority() == 94);
        CHECK(irq.priority() == vblankWorker.priority() + 1);
        CHECK(irq.priority() < 96);   // BASEPRI_REALTIME
        CHECK(stats.raised == 1 && stats.refused == 0 && stats.lastKr == 0 && stats.lastPriority == 94);
    }
    // 2. xnu refuses the request (the thread is no longer active): the thread stays at 81, the refusal and its
    //    kern_return_t are recorded, and the caller gets the result without a second request.
    {
        bsxe::IrqThreadStats stats = {};
        KernelThread irq;
        irq.active = false;
        CHECK(raise(irq, stats) == kKernTerminated);
        CHECK(irq.requests == 1);
        CHECK(irq.priority() == 81);
        CHECK(stats.raised == 0 && stats.refused == 1 && stats.lastKr == kKernTerminated);
        CHECK(stats.lastPriority == 81);
    }
    // 3. The totals cover every vector; the priority and result are the latest vector's.
    {
        bsxe::IrqThreadStats stats = {};
        KernelThread first, second, third;
        second.active = false;
        raise(first, stats);
        raise(second, stats);
        CHECK(stats.raised == 1 && stats.refused == 1 && stats.lastPriority == 81);
        raise(third, stats);
        CHECK(stats.raised == 2 && stats.refused == 1 && stats.lastKr == 0 && stats.lastPriority == 94);
        CHECK(first.priority() == 94 && third.priority() == 94);
    }
    printf("{\"suite\":\"irq-priority\",\"PASS\":%u,\"FAIL\":%u,\"cases\":3}\n", checks - failures, failures);
    return failures ? 1 : 0;
}
