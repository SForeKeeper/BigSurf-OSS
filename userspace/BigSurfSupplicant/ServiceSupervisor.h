/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef BIGSURF_SERVICE_SUPERVISOR_H
#define BIGSURF_SERVICE_SUPERVISOR_H
#include "ServiceRuntime.h"
#include <sys/types.h>
#include <stdint.h>

/* Single-child supervisor for the foreground supplicant started by
 * BSServiceSpawn.
 *
 * Model: caller-driven and nonblocking. The supervisor installs no signal
 * handlers, creates no threads and never calls wait()/waitpid(-1). Poll reaps
 * only its own child with waitpid(pid, WNOHANG) and performs the SIGTERM to
 * SIGKILL escalation once the deadline passes. Drive it with any of:
 *   - a DISPATCH_SOURCE_TYPE_PROC/DISPATCH_PROC_EXIT source on
 *     BSServiceSupervisorPid() plus a timer armed from
 *     BSServiceSupervisorNextDeadline(), both on one dedicated serial queue
 *     whose handlers call Poll (call Poll once after arming, since a child may
 *     already have exited); a proc source observes, it never reaps;
 *   - a periodic Poll from an existing run loop;
 *   - BSServiceSupervisorShutdown for a bounded, blocking final stop.
 * Lifecycle depends only on the child and the clock: it never talks to the
 * supplicant control socket, so a stalled control worker cannot delay stop.
 *
 * Exactly one child: Start fails with EBUSY while a child is RUNNING or
 * STOPPING. A child leaves those states only after it has been reaped (or was
 * reaped by someone else, reported as LOST). Nothing restarts automatically;
 * after EXITED the caller reads the result and may Start again explicitly.
 *
 * PID safety: the child is signalled only while it is unreaped by us, so its
 * PID (possibly a zombie) cannot have been reused. This requires that no
 * other code in the process reaps it: SIGCHLD must not be SIG_IGN or
 * SA_NOCLDWAIT (Start checks and fails with ENOTSUP) and nothing else may call
 * wait(), wait3/4(), waitpid(-1, ...) or waitpid on this PID. If that contract
 * is broken, Poll detects ECHILD before signalling and reports LOST, after
 * which the PID is never signalled again.
 *
 * Thread-safety: a supervisor is not internally synchronized. All calls for
 * one supervisor must be serialized by the caller (one thread or one serial
 * dispatch queue); it may move between threads when the caller provides the
 * ordering (dispatch_sync, pthread_join, a mutex). Distinct supervisors are
 * independent. Use a queue other than the control worker's. */

enum BSServiceSupervisorState {
    BS_SERVICE_SUPERVISOR_IDLE=0,   /* never started */
    BS_SERVICE_SUPERVISOR_RUNNING,  /* child unreaped, no stop requested */
    BS_SERVICE_SUPERVISOR_STOPPING, /* SIGTERM sent; SIGKILL at deadline */
    BS_SERVICE_SUPERVISOR_EXITED    /* child gone; result valid */
};
enum BSServiceChildOutcome {
    BS_SERVICE_CHILD_NONE=0,
    BS_SERVICE_CHILD_EXITED,   /* value = exit status */
    BS_SERVICE_CHILD_SIGNALED, /* value = terminating signal */
    BS_SERVICE_CHILD_LOST      /* reaped elsewhere; status unknown */
};
struct BSServiceChildResult {
    enum BSServiceChildOutcome outcome;
    int value;
    pid_t pid;          /* former child, for logging only; never signal it */
    int stopRequested;  /* Stop/Shutdown was called before the exit was seen */
    int killed;         /* the escalation SIGKILL was sent */
};
struct BSServiceSupervisor {
    /* Private; use the functions below. */
    pid_t child;
    enum BSServiceSupervisorState state;
    uint64_t killAt;
    int stopRequested,killSent;
    struct BSServiceChildResult result;
};

/* Initialize unused storage. Never call on a RUNNING/STOPPING supervisor. */
void BSServiceSupervisorInit(struct BSServiceSupervisor *supervisor);
/* Spawn the one child (BSServiceSpawn). Allowed from IDLE or EXITED; clears a
 * previous result. Returns 0, or -1 with errno: EBUSY (child outstanding),
 * ENOTSUP (process auto-reaps children), or BSServiceSpawn's error. */
int BSServiceSupervisorStart(struct BSServiceSupervisor *supervisor,
                             struct BSServiceRuntime *runtime,const char *interfaceName);
/* Nonblocking: reap if exited, escalate if due. Returns the state, or -1 with
 * errno on an unexpected waitpid/kill error (state unchanged; retry later). */
int BSServiceSupervisorPoll(struct BSServiceSupervisor *supervisor);
/* Request a graceful stop: SIGTERM now, SIGKILL once graceMilliseconds have
 * passed (at a later Poll). Repeated calls never re-signal and can only bring
 * the deadline forward. Harmless in IDLE/EXITED. Returns as Poll. */
int BSServiceSupervisorStop(struct BSServiceSupervisor *supervisor,uint32_t graceMilliseconds);
/* Blocking bounded stop: Stop(grace), then Poll until reaped. Returns 0 once
 * the supervisor is IDLE/EXITED. Returns -1/ETIMEDOUT if the child was not
 * reaped within reapMilliseconds after the SIGKILL deadline (for example, a
 * process stuck in the kernel); the child stays owned and unreaped, so later
 * Polls remain PID-safe. Worst-case blocking: grace+reap plus ~1 ms. */
int BSServiceSupervisorShutdown(struct BSServiceSupervisor *supervisor,
                                uint32_t graceMilliseconds,uint32_t reapMilliseconds);
/* Child PID while RUNNING/STOPPING, else 0. Valid for observing (e.g. a proc
 * source) only until the next Poll/Stop/Shutdown that may reap it. */
pid_t BSServiceSupervisorPid(const struct BSServiceSupervisor *supervisor);
/* Milliseconds until the SIGKILL escalation is due (0 if overdue), or -1 when
 * no timer is needed (not STOPPING, or SIGKILL already sent). */
int64_t BSServiceSupervisorNextDeadline(const struct BSServiceSupervisor *supervisor);
/* Copy the result. Returns 0 in EXITED, -1/EAGAIN otherwise. */
int BSServiceSupervisorResult(const struct BSServiceSupervisor *supervisor,struct BSServiceChildResult *result);
#endif
