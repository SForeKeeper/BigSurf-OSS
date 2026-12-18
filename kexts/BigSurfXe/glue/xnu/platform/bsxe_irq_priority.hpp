// SPDX-License-Identifier: MIT
// The scheduling priority of a vector's interrupt thread (#1045). Freestanding and header-only: nmx_xnu_pci_irq_setup
// in bsxe_pci.cpp applies it to the vector's work-loop thread, and tests/platform/IrqPriorityTest.cpp runs the same
// code against a double of thread_policy_set.
//
// Linux calls xe's handler (dg1_irq_handler, registered by xe_irq_msi_request_irqs with request_irq and no thread
// function) in hard interrupt context, which preempts every thread, the DRM vblank worker included. The port runs
// the handler on an IOWorkLoop thread instead, and IOKit creates that thread at BASEPRI_KERNEL (81) like every other
// kernel thread. The vblank worker this handler wakes runs at 93 (LinuxKPI sched_set_fifo; nmx_kernel.c rtp_to_pri
// maps Linux's SCHED_FIFO priority 50 to BASEPRI_PREEMPT_HIGH), so at 81 the handler, and the fence signalling and
// vblank wake-ups it does, queued behind every kernel thread and behind the worker it feeds.
//
// The thread is raised to 94, one level above the worker:
//   - above 93, because a hard interrupt handler outranks every thread. Linux with forced interrupt threading
//     (threadirqs, PREEMPT_RT) runs it on a thread at the worker's own SCHED_FIFO 50 (kernel/irq/manage.c
//     irq_thread). FreeBSD, whose LinuxKPI this port uses, runs it on an interrupt thread (lkpi_request_irq in
//     linuxkpi linux_interrupt.c gives bus_setup_intr no filter), and that priority class lies wholly above the
//     real-time class its sched_set_fifo uses (sys/priority.h PRI_MAX_ITHD). In none of them is it below the worker;
//   - 94, not 95: MAXPRI_KERNEL is where xnu runs its scheduler maintenance and jetsam threads
//     (osfmk/kern/sched_prim.c sched_startup, bsd/kern/kern_memorystatus.c) and is the ceiling of mutex priority
//     promotion. xnu keeps the same one-level order between its thread-call daemon (BASEPRI_PREEMPT_HIGH + 1) and
//     the high-priority call threads at 93 (osfmk/kern/thread_call.c thread_call_initialize);
//   - not a time-constraint thread (96 and up): that band is ordered by deadline against a declared computation
//     time, and the audio I/O threads and WindowServer's real-time threads live there. They still preempt this one.
// Like every priority from BASEPRI_PREEMPT (92) up, 94 preempts the running thread at once when the thread wakes.
// Priority values and bands: xnu-12377.121.6 osfmk/kern/sched.h.
//
// While xe's handler runs, threads at 93 and below wait for a CPU the handler holds; Linux's hard interrupt handler
// holds its CPU against every thread in the same way.
#ifndef BSXE_IRQ_PRIORITY_HPP
#define BSXE_IRQ_PRIORITY_HPP

namespace bsxe {

constexpr int kKernelThreadPriority = 81;   // BASEPRI_KERNEL: a kernel thread's priority at importance 0
constexpr int kFifoWorkerPriority = 93;     // BASEPRI_PREEMPT_HIGH: nmx_kernel.c rtp_to_pri's sched_set_fifo threads
constexpr int kKernelMaxPriority = 95;      // MAXPRI_KERNEL: the last level below the real-time band

// THREAD_PRECEDENCE_POLICY's one integer. xnu adds it to the task's priority, 81 for the kernel task, and clamps the
// sum to the task's maximum, 95 (osfmk/kern/thread_policy.c thread_recompute_priority).
constexpr int kIrqThreadImportance = 13;
constexpr int kIrqThreadPriority = kKernelThreadPriority + kIrqThreadImportance;
static_assert(kIrqThreadPriority > kFifoWorkerPriority, "the interrupt thread must outrank the worker it wakes");
static_assert(kIrqThreadPriority < kKernelMaxPriority, "MAXPRI_KERNEL stays xnu's own");

// Results of irqThreadRaise across all vectors since load, read by debug.bigsurfxe_wake_path. Written with relaxed
// atomics by the thread that sets a vector up and read without a lock; the fields are independent totals.
struct IrqThreadStats {
    unsigned long long raised;    // threads thread_policy_set accepted
    unsigned long long refused;   // threads it refused; they stay at kKernelThreadPriority
    int lastKr;                   // its last kern_return_t
    int lastPriority;             // what the latest thread was left at: 94, 81 after a refusal, 0 before any vector
};

// Raises one interrupt thread. `setImportance(int)` applies THREAD_PRECEDENCE_POLICY to that thread and returns the
// kern_return_t. Called once per vector, by the thread that created the work loop and before the interrupt source is
// added, so no handler has run at the old priority. A refusal is counted and the vector is still set up: the handler
// then runs at 81, and Linux's sched_set_fifo likewise only warns when it fails. Returns the kern_return_t.
template <typename SetImportance>
inline int irqThreadRaise(SetImportance setImportance, IrqThreadStats &stats)
{
    const int kr = setImportance(kIrqThreadImportance);
    __atomic_store_n(&stats.lastKr, kr, __ATOMIC_RELAXED);
    __atomic_store_n(&stats.lastPriority, kr == 0 ? kIrqThreadPriority : kKernelThreadPriority, __ATOMIC_RELAXED);
    __atomic_fetch_add(kr == 0 ? &stats.raised : &stats.refused, 1ULL, __ATOMIC_RELAXED);
    return kr;
}

}  // namespace bsxe

#endif
