/* SPDX-License-Identifier: BSD-3-Clause */
#include "BrokerDaemon.h"
#include "BrokerLog.h"
#include "ServiceSupervisor.h"
#include "SecretStore.h"
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHILD_GRACE_MS 5000U
#define CHILD_REAP_MS 2000U
#define DRAIN_WAIT_NS (1000ULL*1000ULL*1000ULL)
#define MONITOR_RETRY_NS (1000ULL*1000ULL*1000ULL)

struct Daemon {
    struct BSServiceRuntime *runtime;
    char interfaceName[16];
    const struct BSBrokerDaemonHooks *hooks;
    dispatch_queue_t lifecycle, control;
    /* lifecycle queue */
    struct BSServiceSupervisor supervisor;
    dispatch_source_t proc, timer;
    int replaceAfterExit; /* lease loss: spawn one replacement after this reap */
    /* lease queue: BSBrokerExecutorCheckLease, never on control/lifecycle */
    dispatch_queue_t lease;
    _Atomic int leaseCheckQueued;
    /* written on lifecycle, read anywhere */
    _Atomic unsigned childState;
    _Atomic int stopping;
    /* control queue */
    struct BSSupplicantControl *supplicant;
    dispatch_source_t monitor;
    /* main queue */
    dispatch_source_t terminate;
    BSBrokerExecutor *executor; /* daemon's own reference */
    BSControlServer *server;
    dispatch_semaphore_t drained;
};

static uint64_t monotonicNs(void *context) { (void)context;return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

/* ---------------- control queue ---------------- */

static int ensureSupplicant(struct Daemon *d) {
    if(d->supplicant)return 0;
    return BSSupplicantControlOpen(d->runtime->root,d->interfaceName,&d->supplicant);
}
static void closeSupplicant(struct Daemon *d) {
    struct BSSupplicantControl *control=d->supplicant;d->supplicant=NULL;
    if(d->monitor) {
        /* The read source watches our own CLOEXEC duplicate, closed only in its
         * cancel handler; the adapter's descriptor closes with the object. */
        dispatch_source_t source=d->monitor;d->monitor=NULL;dispatch_source_cancel(source);
    }
    BSSupplicantControlClose(control);
}
static void drainEvents(struct Daemon *d) {
    struct BSControlEvent *event=malloc(sizeof(*event));
    if(!event)return;
    for(unsigned i=0;i<64 && d->supplicant;++i) {
        enum BSControlOutcome o=BSSupplicantControlReceiveEvent(d->supplicant,event);
        if(o==BS_WPA_ACCEPTED)BSBrokerExecutorNoteEvent(d->executor,event);
        else if(o==BS_WPA_MALFORMED)continue;
        else {
            if(o!=BS_WPA_NO_EVENT && d->monitor) {
                dispatch_source_t source=d->monitor;d->monitor=NULL;dispatch_source_cancel(source);
            }
            break;
        }
    }
    BSSecretClear(event,sizeof(*event));free(event);
}
static void attachMonitor(struct Daemon *d) {
    if(atomic_load(&d->stopping) || atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING || d->monitor)return;
    if(ensureSupplicant(d))return;
    if(BSSupplicantControlMonitorDescriptor(d->supplicant)<0 &&
       BSSupplicantControlAttach(d->supplicant)!=BS_WPA_ACCEPTED)return;
    int fd=fcntl(BSSupplicantControlMonitorDescriptor(d->supplicant),F_DUPFD_CLOEXEC,3);
    if(fd<0){(void)BSSupplicantControlDetach(d->supplicant);return;}
    dispatch_source_t source=dispatch_source_create(DISPATCH_SOURCE_TYPE_READ,(uintptr_t)fd,0,d->control);
    if(!source){close(fd);(void)BSSupplicantControlDetach(d->supplicant);return;}
    dispatch_source_set_event_handler(source,^{ drainEvents(d); });
    dispatch_source_set_cancel_handler(source,^{ close(fd);dispatch_release(source); });
    d->monitor=source;dispatch_resume(source);
    drainEvents(d);
}

static enum BSControlOutcome backendMutate(void *context,enum BSControlMutation op,uint32_t id) {
    struct Daemon *d=context;__block enum BSControlOutcome o=BS_WPA_UNAVAILABLE;
    if(atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING)return o;
    dispatch_sync(d->control,^{ if(!ensureSupplicant(d))o=BSSupplicantControlMutate(d->supplicant,op,id); });
    return o;
}
static enum BSControlOutcome backendStatus(void *context,struct BSControlStatus *status) {
    struct Daemon *d=context;__block enum BSControlOutcome o=BS_WPA_UNAVAILABLE;
    memset(status,0,sizeof(*status));
    if(atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING)return o;
    dispatch_sync(d->control,^{ if(!ensureSupplicant(d))o=BSSupplicantControlStatus(d->supplicant,status); });
    return o;
}
static enum BSControlOutcome backendMap(void *context,struct BSControlNetworkMap *map) {
    struct Daemon *d=context;__block enum BSControlOutcome o=BS_WPA_UNAVAILABLE;
    memset(map,0,sizeof(*map));
    if(atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING)return o;
    dispatch_sync(d->control,^{ if(!ensureSupplicant(d))o=BSSupplicantControlNetworkMap(d->supplicant,map); });
    return o;
}
static enum BSControlOutcome backendBss(void *context,int first,uint32_t previous,struct BSControlBss *bss) {
    struct Daemon *d=context;__block enum BSControlOutcome o=BS_WPA_UNAVAILABLE;
    memset(bss,0,sizeof(*bss));
    if(atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING)return o;
    dispatch_sync(d->control,^{ if(!ensureSupplicant(d))o=BSSupplicantControlBss(d->supplicant,first,previous,bss); });
    return o;
}
static int backendObserve(void *context,struct BSBrokerDriverObservation *observation) {
    struct Daemon *d=context;memset(observation,0,sizeof(*observation));
    return d->hooks->observe(d->hooks->context,observation);
}
static enum BSBrokerChildState backendChild(void *context) {
    struct Daemon *d=context;return (enum BSBrokerChildState)atomic_load(&d->childState);
}
static int backendWrite(void *context,const char *text) {
    struct Daemon *d=context;return BSServiceWriteConfig(d->runtime,text);
}
static void backendRelease(void *context) {
    struct Daemon *d=context;dispatch_semaphore_signal(d->drained);
}

/* ---------------- lifecycle queue ---------------- */

static void armTimer(struct Daemon *d,uint64_t delayNs) {
    dispatch_source_set_timer(d->timer,dispatch_time(DISPATCH_TIME_NOW,(int64_t)delayNs),
                              MONITOR_RETRY_NS,MONITOR_RETRY_NS/10);
}
static void reportExit(const struct BSServiceChildResult *r) {
    /* Diagnostics only: numbers, never configuration or credential text. */
    if(r->outcome==BS_SERVICE_CHILD_EXITED)BSLog("broker","supplicant exited status=%d",r->value);
    else if(r->outcome==BS_SERVICE_CHILD_SIGNALED)BSLog("broker","supplicant terminated signal=%d",r->value);
    else BSLog("broker","supplicant lost (reaped elsewhere)");
}
static int startChild(struct Daemon *d);
static void pollChild(struct Daemon *d) {
    int state=BSServiceSupervisorPoll(&d->supervisor);
    if(state==BS_SERVICE_SUPERVISOR_EXITED) {
        if(d->proc){dispatch_source_cancel(d->proc);dispatch_release(d->proc);d->proc=NULL;}
        if(atomic_load(&d->childState)!=BS_BROKER_CHILD_EXITED) {
            struct BSServiceChildResult result;
            if(!BSServiceSupervisorResult(&d->supervisor,&result))reportExit(&result);
            /* Old control connections name the reaped child's socket. */
            dispatch_async(d->control,^{ closeSupplicant(d); });
            const int replace=d->replaceAfterExit;d->replaceAfterExit=0;
            if(replace && !atomic_load(&d->stopping)) {
                /* Lease-loss replacement: the old child is reaped, so this is
                 * still exactly one child. STOPPING goes straight to RUNNING. */
                if(!startChild(d)){BSLog("broker","%s","supplicant replaced after driver lease loss");return;}
                BSLog("broker","supplicant replacement could not start (errno %d)",errno);
            }
            atomic_store(&d->childState,BS_BROKER_CHILD_EXITED);
            BSBrokerExecutorNoteChildExit(d->executor);
        }
    } else if(state==BS_SERVICE_SUPERVISOR_STOPPING) {
        atomic_store(&d->childState,BS_BROKER_CHILD_STOPPING);
        int64_t due=BSServiceSupervisorNextDeadline(&d->supervisor);
        if(due>=0)armTimer(d,(uint64_t)due*1000000ULL);
    }
}
static int startChild(struct Daemon *d) {
    if(atomic_load(&d->stopping))return -1;
    if(BSServiceSupervisorStart(&d->supervisor,d->runtime,d->interfaceName))return -1;
    pid_t pid=BSServiceSupervisorPid(&d->supervisor);
    d->proc=dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,(uintptr_t)pid,DISPATCH_PROC_EXIT,d->lifecycle);
    if(d->proc) {
        dispatch_source_set_event_handler(d->proc,^{ pollChild(d); });
        dispatch_resume(d->proc);
    }
    atomic_store(&d->childState,BS_BROKER_CHILD_RUNNING);
    armTimer(d,MONITOR_RETRY_NS/4);
    pollChild(d); /* the child may already have exited */
    return 0;
}
static int backendRespawn(void *context) {
    struct Daemon *d=context;__block int result=-1;
    dispatch_sync(d->lifecycle,^{
        if(atomic_load(&d->childState)==BS_BROKER_CHILD_EXITED || atomic_load(&d->childState)==BS_BROKER_CHILD_NONE)
            result=startChild(d);
    });
    return result;
}
/* Executor lease policy calls back into replaceChild (lifecycle) and the
 * supplicant (control), so it runs on its own queue, one check at a time. */
static void tick(struct Daemon *d) {
    pollChild(d);
    if(atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING)return;
    dispatch_async(d->control,^{ attachMonitor(d); });
    if(atomic_load(&d->stopping) || atomic_exchange(&d->leaseCheckQueued,1))return;
    BSBrokerExecutor *executor=d->executor;BSBrokerExecutorRetain(executor);
    dispatch_async(d->lease,^{
        BSBrokerExecutorCheckLease(executor);
        atomic_store(&d->leaseCheckQueued,0);BSBrokerExecutorRelease(executor);
    });
}
static int backendReplace(void *context,int respawn,uint32_t error,const struct BSBrokerDriverObservation *k) {
    struct Daemon *d=context;__block int result=-1;
    dispatch_sync(d->lifecycle,^{
        if(atomic_load(&d->stopping) || atomic_load(&d->childState)!=BS_BROKER_CHILD_RUNNING)return;
        /* Diagnostics: numbers only. */
        BSLog("broker","supplicant lost its driver lease (error %u; kernel RuntimeFailure %u, "
                "RecoveryBudgetExhausted %u, recovery failed %u); %s\n",error,k->runtimeFailure,k->recoveryExhausted,
                k->recoveryFailed,respawn?"replacing it once (automatic restarts at most every 10 minutes)":
                "stopping it; an authorized CONNECT or RADIO ON starts it again");
        d->replaceAfterExit=respawn;
        if(BSServiceSupervisorStop(&d->supervisor,CHILD_GRACE_MS)<0){d->replaceAfterExit=0;return;}
        result=0;pollChild(d);
    });
    return result;
}

/* ---------------- shutdown (main queue) ---------------- */

static void terminate(struct Daemon *d,int exitCode) {
    if(atomic_exchange(&d->stopping,1))return;
    BSLog("broker","stopping (exit %d requested)",exitCode);
    BSBrokerExecutorShutdown(d->executor);
    if(d->server)BSControlServerStop(d->server);
    __block int stopped=0;
    dispatch_sync(d->lifecycle,^{
        if(d->timer)dispatch_source_cancel(d->timer);
        if(d->proc){dispatch_source_cancel(d->proc);dispatch_release(d->proc);d->proc=NULL;}
        stopped=!BSServiceSupervisorShutdown(&d->supervisor,CHILD_GRACE_MS,CHILD_REAP_MS);
        atomic_store(&d->childState,BS_BROKER_CHILD_EXITED);
    });
    if(!stopped)BSLog("broker","%s","supplicant did not exit within the shutdown bound");
    /* Control work may still be inside a bounded upstream request; never wait
     * for it longer than the drain bound. */
    dispatch_semaphore_t closed=dispatch_semaphore_create(0);
    dispatch_async(d->control,^{ closeSupplicant(d);dispatch_semaphore_signal(closed); });
    if(d->server)BSControlServerRelease(d->server);
    d->server=NULL;
    /* Only after the control queue has stopped delivering events may the
     * daemon drop its executor reference; the server's workers hold their own
     * until they return, and the final release signals drained. */
    if(!dispatch_semaphore_wait(closed,dispatch_time(DISPATCH_TIME_NOW,(int64_t)DRAIN_WAIT_NS))) {
        BSBrokerExecutorRelease(d->executor);
        (void)dispatch_semaphore_wait(d->drained,dispatch_time(DISPATCH_TIME_NOW,(int64_t)DRAIN_WAIT_NS));
    }
    fflush(stderr);
    _exit(stopped?exitCode:70);
}

/* ---------------- entry ---------------- */

int BSBrokerRunWithHooks(struct BSServiceRuntime *runtime,const char *interfaceName,
                         const struct BSBrokerDaemonHooks *hooks) {
    if(!runtime || runtime->lock<0 || !BSServiceInterfaceValid(interfaceName) || !hooks ||
       !hooks->startServer || !hooks->observe)return 78;
    umask(0077);
    /* The supervisor relies on default SIGCHLD; SIGPIPE must not kill us. */
    signal(SIGCHLD,SIG_DFL);signal(SIGPIPE,SIG_IGN);signal(SIGTERM,SIG_IGN);
    struct Daemon *d=calloc(1,sizeof(*d));
    if(!d)return 71;
    d->runtime=runtime;d->hooks=hooks;snprintf(d->interfaceName,sizeof(d->interfaceName),"%s",interfaceName);
    atomic_init(&d->childState,BS_BROKER_CHILD_NONE);atomic_init(&d->stopping,0);
    BSServiceSupervisorInit(&d->supervisor);
    d->drained=dispatch_semaphore_create(0);
    d->lifecycle=dispatch_queue_create("org.bigsurf.wifi.lifecycle",DISPATCH_QUEUE_SERIAL);
    d->control=dispatch_queue_create("org.bigsurf.wifi.supplicant-control",DISPATCH_QUEUE_SERIAL);
    d->lease=dispatch_queue_create("org.bigsurf.wifi.lease",DISPATCH_QUEUE_SERIAL);
    atomic_init(&d->leaseCheckQueued,0);

    struct BSProfileStore store;struct BSProfileDocument *document=malloc(sizeof(*document));
    if(!document || BSProfileStoreOpen(runtime->root,&store)!=BS_PROFILE_OK) {
        free(document);BSLog("broker","%s","profile store unavailable");return 78;
    }
    if(BSProfileStoreLoad(&store,document)!=BS_PROFILE_OK) {
        BSProfileStoreClose(&store);free(document);BSLog("broker","%s","profile store rejected");return 78;
    }
    unsigned char handleKey[BS_PROFILE_HANDLE_KEY_BYTES];
    if(BSProfileStoreHandleKey(&store,handleKey)!=BS_PROFILE_OK) {
        BSProfileStoreClose(&store);BSSecretClear(document,sizeof(*document));free(document);
        BSLog("broker","%s","profile handle key rejected");return 78;
    }
    struct BSBrokerBackend backend={d,backendMutate,backendStatus,backendMap,backendBss,backendObserve,
        backendChild,backendRespawn,backendWrite,monotonicNs,backendRelease,backendReplace};
    d->executor=BSBrokerExecutorCreate(runtime->root,&store,document,handleKey,&backend);
    BSSecretClear(handleKey,sizeof(handleKey));
    BSSecretClear(document,sizeof(*document));free(document);
    if(!d->executor){BSProfileStoreClose(&store);BSLog("broker","%s","broker could not start");return 71;}

    d->timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,d->lifecycle);
    dispatch_source_set_event_handler(d->timer,^{ tick(d); });
    armTimer(d,MONITOR_RETRY_NS);dispatch_resume(d->timer);
    __block int started=-1,error=0;
    dispatch_sync(d->lifecycle,^{ started=startChild(d);error=errno; });
    if(started) {
        BSLog("broker","supplicant could not start (errno %d)",error);
        atomic_store(&d->stopping,1);
        dispatch_sync(d->lifecycle,^{ dispatch_source_cancel(d->timer); });
        BSBrokerExecutorRelease(d->executor);return 71;
    }
    struct BSControlServerConfig config={BSBrokerExecute,d->executor,BSBrokerExecutorRetain,BSBrokerExecutorRelease};
    d->server=hooks->startServer(hooks->context,&config);
    if(!d->server) {
        BSLog("broker","%s","control service could not start");
        terminate(d,69); /* exits */
        return 69;
    }
    d->terminate=dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL,SIGTERM,0,dispatch_get_main_queue());
    dispatch_source_set_event_handler(d->terminate,^{ terminate(d,0); });
    dispatch_resume(d->terminate);
    BSLog("broker","serving interface %s",d->interfaceName);
    if(hooks->ready) {
        BSControlServer *server=d->server;BSBrokerExecutor *executor=d->executor;
        dispatch_async(dispatch_get_main_queue(),^{ hooks->ready(hooks->context,server,executor); });
    }
    dispatch_main();
}
