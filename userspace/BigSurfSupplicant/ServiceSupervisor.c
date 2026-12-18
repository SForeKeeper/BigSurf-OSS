/* SPDX-License-Identifier: BSD-3-Clause */
#include "ServiceSupervisor.h"
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <errno.h>
#include <string.h>

static uint64_t nowNanoseconds(void) {return clock_gettime_nsec_np(CLOCK_MONOTONIC);}
static int outstanding(const struct BSServiceSupervisor *s) {
    return s->state==BS_SERVICE_SUPERVISOR_RUNNING || s->state==BS_SERVICE_SUPERVISOR_STOPPING;
}
static int failed(int error) {errno=error;return -1;}
static void finish(struct BSServiceSupervisor *s,enum BSServiceChildOutcome outcome,int value) {
    s->result.outcome=outcome;s->result.value=value;s->result.pid=s->child;
    s->result.stopRequested=s->stopRequested;s->result.killed=s->killSent;
    /* The PID is forgotten in the same step that observes the reap, so no later
     * call can signal it. */
    s->child=0;s->state=BS_SERVICE_SUPERVISOR_EXITED;
}
void BSServiceSupervisorInit(struct BSServiceSupervisor *supervisor) {
    if(supervisor)memset(supervisor,0,sizeof(*supervisor));
}
int BSServiceSupervisorStart(struct BSServiceSupervisor *supervisor,
                             struct BSServiceRuntime *runtime,const char *interfaceName) {
    if(!supervisor || !runtime)return failed(EINVAL);
    if(outstanding(supervisor) || supervisor->child)return failed(EBUSY);
    /* With SIG_IGN or SA_NOCLDWAIT the kernel reaps children itself, which would
     * make the PID reusable while still recorded here. */
    struct sigaction action;
    if(sigaction(SIGCHLD,NULL,&action))return -1;
    if(action.sa_handler==SIG_IGN || (action.sa_flags&SA_NOCLDWAIT))return failed(ENOTSUP);
    pid_t child=0;if(BSServiceSpawn(runtime,interfaceName,&child))return -1;
    memset(supervisor,0,sizeof(*supervisor));
    supervisor->child=child;supervisor->state=BS_SERVICE_SUPERVISOR_RUNNING;
    return 0;
}
int BSServiceSupervisorPoll(struct BSServiceSupervisor *supervisor) {
    if(!supervisor)return failed(EINVAL);
    if(!outstanding(supervisor))return supervisor->state;
    int status=0;pid_t result;
    do result=waitpid(supervisor->child,&status,WNOHANG);while(result<0 && errno==EINTR);
    if(result==supervisor->child) {
        if(WIFEXITED(status))finish(supervisor,BS_SERVICE_CHILD_EXITED,WEXITSTATUS(status));
        else finish(supervisor,BS_SERVICE_CHILD_SIGNALED,WIFSIGNALED(status)?WTERMSIG(status):0);
        return supervisor->state;
    }
    if(result<0) {
        if(errno!=ECHILD)return -1;
        finish(supervisor,BS_SERVICE_CHILD_LOST,0);return supervisor->state;
    }
    /* result==0: still unreaped by us, so the PID still names our child. */
    if(supervisor->state==BS_SERVICE_SUPERVISOR_STOPPING && !supervisor->killSent &&
       nowNanoseconds()>=supervisor->killAt) {
        if(kill(supervisor->child,SIGKILL) && errno!=ESRCH)return -1;
        supervisor->killSent=1;
    }
    return supervisor->state;
}
int BSServiceSupervisorStop(struct BSServiceSupervisor *supervisor,uint32_t graceMilliseconds) {
    /* Poll first: an already-exited child is reaped instead of signalled, and a
     * PID reaped elsewhere is detected (LOST) before any kill. */
    int state=BSServiceSupervisorPoll(supervisor);
    if(state!=BS_SERVICE_SUPERVISOR_RUNNING && state!=BS_SERVICE_SUPERVISOR_STOPPING)return state;
    uint64_t deadline=nowNanoseconds()+(uint64_t)graceMilliseconds*1000000U;
    if(state==BS_SERVICE_SUPERVISOR_RUNNING) {
        supervisor->stopRequested=1;supervisor->killAt=deadline;
        supervisor->state=BS_SERVICE_SUPERVISOR_STOPPING;
        if(kill(supervisor->child,SIGTERM) && errno!=ESRCH)return -1;
    } else if(deadline<supervisor->killAt)supervisor->killAt=deadline;
    return BSServiceSupervisorPoll(supervisor);
}
int BSServiceSupervisorShutdown(struct BSServiceSupervisor *supervisor,
                                uint32_t graceMilliseconds,uint32_t reapMilliseconds) {
    int state=BSServiceSupervisorStop(supervisor,graceMilliseconds);
    const struct timespec interval={0,1000000};
    for(;;) {
        if(state<0)return -1;
        if(!outstanding(supervisor))return 0;
        if(supervisor->killSent &&
           nowNanoseconds()>=supervisor->killAt+(uint64_t)reapMilliseconds*1000000U)return failed(ETIMEDOUT);
        nanosleep(&interval,NULL);
        state=BSServiceSupervisorPoll(supervisor);
    }
}
pid_t BSServiceSupervisorPid(const struct BSServiceSupervisor *supervisor) {
    return supervisor && outstanding(supervisor)?supervisor->child:0;
}
int64_t BSServiceSupervisorNextDeadline(const struct BSServiceSupervisor *supervisor) {
    if(!supervisor || supervisor->state!=BS_SERVICE_SUPERVISOR_STOPPING || supervisor->killSent)return -1;
    uint64_t now=nowNanoseconds();
    if(now>=supervisor->killAt)return 0;
    return (int64_t)((supervisor->killAt-now+999999U)/1000000U);
}
int BSServiceSupervisorResult(const struct BSServiceSupervisor *supervisor,struct BSServiceChildResult *result) {
    if(!supervisor || !result)return failed(EINVAL);
    if(supervisor->state!=BS_SERVICE_SUPERVISOR_EXITED)return failed(EAGAIN);
    *result=supervisor->result;return 0;
}
