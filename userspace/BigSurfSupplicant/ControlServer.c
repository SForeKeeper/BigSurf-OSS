/* SPDX-License-Identifier: BSD-3-Clause */
#include "ControlServer.h"
#include "BrokerLog.h"
#include "SecretStore.h"
#include <CoreFoundation/CoreFoundation.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef BS_CONTROL_SERVER_TESTING
#include "tests/ControlServerFixture.h"
#endif

struct Peer;
struct Work;
struct BSControlServer {
    _Atomic unsigned references;
    _Atomic int stopped;
    _Atomic int pruneScheduled;
    struct BSControlServerConfig config;
    dispatch_queue_t admission, executor, consoleQueue;
    xpc_connection_t listener;
    SCDynamicStoreRef consoleStore;
    /* Cache lock protects memory only, NEVER a potentially blocking SC call. */
    pthread_mutex_t consoleLock;
    uid_t consoleUid;
    uint64_t consoleGeneration;
    int consoleAvailable, consoleExhausted;
    /* consoleQueue only: last self-healing sample; observer setup retries. */
    uint64_t lastHealNs;
    unsigned observeAttempts;
    dispatch_source_t healTimer;
    /* admission queue only: connections waiting for their typed refusal. */
    unsigned refusing;
    /* Diagnostic line budget (logLock). */
    pthread_mutex_t logLock;
    uint64_t logWindowNs;
    unsigned logLines, logSuppressed;
    int started;
    uint64_t nextPeer;
    unsigned peerCount, reads, mutations;
    struct Peer *peers[BS_CONTROL_SERVER_MAX_PEERS];
#ifdef BS_CONTROL_SERVER_TESTING
    int fixture, fixtureSuspended, fixtureSampler;
    struct BSControlServerFixture hooks;
#endif
};
struct Peer {
    _Atomic unsigned references;
    BSControlServer *server;
    uint64_t identifier, refillAt, closedAtNs;
    unsigned tokens;
    uid_t euid;
    int pid, active;
    xpc_connection_t connection;
    void *trustedPeer;
    struct BSControlAuthorization admission;
    struct Work *work; /* admission queue only */
};
enum WorkState { WORK_QUEUED, WORK_RUNNING, WORK_CANCELLED, WORK_DONE };
struct Work {
    _Atomic unsigned state;
    struct Peer *peer;
    xpc_object_t route; /* admission queue only; never retains inbound message */
    int mutation, releaseAuthorization;
    struct BSControlRequest request;
    struct BSControlAuthorization authorization;
    struct BSControlReply reply;
    uint32_t operation;
    uint64_t requestId;
};
static const char admissionKey;
static void stopOnQueue(BSControlServer *server);
static void prunePeers(BSControlServer *server);
static void schedulePeerPrune(BSControlServer *server) {
    if(atomic_load_explicit(&server->stopped,memory_order_acquire) ||
       atomic_exchange_explicit(&server->pruneScheduled,1,memory_order_acq_rel))return;
    BSControlServerRetain(server);
    dispatch_async(server->admission,^{
        atomic_store_explicit(&server->pruneScheduled,0,memory_order_release);
        prunePeers(server);BSControlServerRelease(server);
    });
}

void BSControlServerRetain(BSControlServer *s) {
    if(s)atomic_fetch_add_explicit(&s->references,1,memory_order_relaxed);
}
void BSControlServerRelease(BSControlServer *s) {
    if(!s || atomic_fetch_sub_explicit(&s->references,1,memory_order_acq_rel)!=1)return;
    /* Started native objects retain us until Stop disconnects their ownership. */
    if(s->config.releaseContext)s->config.releaseContext(s->config.executorContext);
    dispatch_release(s->consoleQueue);dispatch_release(s->executor);dispatch_release(s->admission);
    pthread_mutex_destroy(&s->consoleLock);pthread_mutex_destroy(&s->logLock);
    BSSecretClear(s,sizeof(*s));free(s);
}
static void releaseServerContext(void *context) { BSControlServerRelease(context); }
static const void *retainConsoleContext(const void *context) {
    BSControlServerRetain((BSControlServer *)context);return context;
}
static void releaseConsoleContext(const void *context) {
    BSControlServerRelease((BSControlServer *)context);
}
static void clearOwned(BSControlServer *s,void *bytes,size_t length) {
    BSSecretClear(bytes,length);
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture && s->hooks.cleared)s->hooks.cleared(s->hooks.context,bytes,length);
#else
    (void)s;
#endif
}
static struct Peer *retainPeer(struct Peer *p) {
    atomic_fetch_add_explicit(&p->references,1,memory_order_relaxed);return p;
}
static void releasePeer(void *context) {
    struct Peer *p=context;
    if(atomic_fetch_sub_explicit(&p->references,1,memory_order_acq_rel)!=1)return;
    BSControlServer *s=p->server;
    BSSecretClear(p,sizeof(*p));free(p);BSControlServerRelease(s);
}
static uint64_t nowNs(BSControlServer *s) {
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture)return s->hooks.clockNs(s->hooks.context);
#else
    (void)s;
#endif
    struct timespec t;
    if(clock_gettime(CLOCK_MONOTONIC,&t))return 0;
    return (uint64_t)t.tv_sec*1000000000ULL+(uint64_t)t.tv_nsec;
}
static int takeToken(struct Peer *p) {
    uint64_t now=nowNs(p->server);
    /* A backwards clock never grants tokens. Retain the fractional interval. */
    if(now>=p->refillAt) {
        uint64_t refill=(now-p->refillAt)/BS_CONTROL_SERVER_RATE_INTERVAL_NS;
        if(refill>=BS_CONTROL_SERVER_RATE_BURST) {
            p->tokens=BS_CONTROL_SERVER_RATE_BURST;p->refillAt=now;
        } else if(refill) {
            unsigned tokens=p->tokens+(unsigned)refill;
            p->tokens=tokens>BS_CONTROL_SERVER_RATE_BURST?BS_CONTROL_SERVER_RATE_BURST:tokens;
            p->refillAt+=refill*BS_CONTROL_SERVER_RATE_INTERVAL_NS;
        }
    }
    if(!p->tokens)return 0;
    --p->tokens;return 1;
}

/* Rate-limited diagnostics: at most BS_CONTROL_SERVER_LOG_LINES lines per
 * minute, so a misbehaving client cannot flood the log; the next line after
 * a full window reports how many were dropped. Never log request bodies. */
#define BS_CONTROL_SERVER_LOG_LINES 40U
__attribute__((format(printf,2,3)))
static void serverLog(BSControlServer *s,const char *format,...) {
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    uint64_t now=(uint64_t)t.tv_sec*1000000000ULL+(uint64_t)t.tv_nsec;
    unsigned dropped=0;int emit;
    pthread_mutex_lock(&s->logLock);
    if(!s->logWindowNs || now-s->logWindowNs>=60ULL*1000000000ULL) {
        dropped=s->logSuppressed;s->logSuppressed=0;s->logLines=0;s->logWindowNs=now;
    }
    emit=s->logLines<BS_CONTROL_SERVER_LOG_LINES;
    if(emit)++s->logLines;else ++s->logSuppressed;
    pthread_mutex_unlock(&s->logLock);
    if(dropped)BSLog("control","%u diagnostic lines were suppressed in the previous minute",dropped);
    if(!emit)return;
    va_list arguments;va_start(arguments,format);BSLogV("control",format,arguments);va_end(arguments);
}
static const char *resultText(uint32_t result) {
    switch(result) {
    case BS_CONTROL_DENIED: return "denied: peer is not the console user";
    case BS_CONTROL_UNAVAILABLE: return "unavailable: no console user";
    case BS_CONTROL_BUSY: return "busy: all peer slots in use";
    case BS_CONTROL_INVALID: return "invalid";
    default: return "refused";
    }
}
/* Console sample: uid of a real console user, or available=0 with a reason
 * ("loginwindow", "no console user"). */
static int sampleConsole(BSControlServer *s,uid_t *uid,const char **reason) {
    char name[64]={0};int record=0;*uid=0;
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixtureSampler) {
        record=!s->hooks.sampleConsole(s->hooks.context,uid,name,sizeof(name));
    } else
#else
    (void)s;
#endif
    {
        gid_t gid=0;
        CFStringRef value=SCDynamicStoreCopyConsoleUser(NULL,uid,&gid);
        if(value) {
            record=1;
            if(!CFStringGetCString(value,name,sizeof(name),kCFStringEncodingUTF8))name[0]='?';
            CFRelease(value);
        }
    }
    int available=record && *uid!=0 && *uid!=(uid_t)-1 && name[0] && strcmp(name,"loginwindow");
    *reason=available?"console user":!record?"no console user":!strcmp(name,"loginwindow")?"loginwindow":
        "console record without a user";
    if(!available)*uid=0;
    BSSecretClear(name,sizeof(name));
    return available;
}
static void advanceConsoleGeneration(BSControlServer *s) {
    if(s->consoleGeneration==UINT64_MAX)s->consoleExhausted=1;
    else ++s->consoleGeneration;
}
static void refreshConsole(BSControlServer *s,int notification) {
    if(atomic_load_explicit(&s->stopped,memory_order_acquire))return;
    if(notification) {
        /* Invalidate BEFORE the OS lookup. A stalled lookup cannot leave the
         * old console authorized or stall admission/Stop via consoleLock. */
        pthread_mutex_lock(&s->consoleLock);
        advanceConsoleGeneration(s);s->consoleAvailable=0;s->consoleUid=0;
        pthread_mutex_unlock(&s->consoleLock);
        schedulePeerPrune(s);
    }
    uid_t uid=0;const char *reason="";
    int available=sampleConsole(s,&uid,&reason);
    pthread_mutex_lock(&s->consoleLock);
    int changed=!notification && (available!=s->consoleAvailable || uid!=s->consoleUid);
    if(changed)advanceConsoleGeneration(s);
    s->consoleAvailable=available;s->consoleUid=uid;
    uint64_t generation=s->consoleGeneration;
    pthread_mutex_unlock(&s->consoleLock);
    if(changed)schedulePeerPrune(s);
    if(notification || changed)
        serverLog(s,"console %s: %s uid=%u generation=%llu",notification?"notification":"changed",
                  reason,(unsigned)uid,(unsigned long long)generation);
}
/* consoleQueue: a fresh sample for admission self-healing, at most one per
 * 100 ms however many peers ask. */
static void healConsole(BSControlServer *s) {
    uint64_t now=nowNs(s);
    if(s->lastHealNs && now>=s->lastHealNs && now-s->lastHealNs<100000000ULL)return;
    s->lastHealNs=now;
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture && !s->fixtureSampler) {
        if(s->hooks.freshConsole)s->hooks.freshConsole(s->hooks.context);
        return;
    }
#endif
    refreshConsole(s,0);
}
static void consoleChanged(SCDynamicStoreRef store,CFArrayRef keys,void *context) {
    (void)store;(void)keys;
    /* Advance on notifications even if UID is unchanged: away/back, login,
     * logout and fast-user switching must not reuse an authorization snapshot. */
    refreshConsole(context,1);
}
static int consoleLookup(void *context,uid_t *uid,uint64_t *generation) {
    BSControlServer *s=context;
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture && !s->fixtureSampler)return s->hooks.console(s->hooks.context,uid,generation);
#endif
    pthread_mutex_lock(&s->consoleLock);
    *uid=s->consoleUid;*generation=s->consoleExhausted?0:s->consoleGeneration;
    int found=s->consoleAvailable && !s->consoleExhausted;
    pthread_mutex_unlock(&s->consoleLock);
    return found?0:-1;
}
static int revalidateSnapshot(BSControlServer *s,const struct BSControlAuthorization *a) {
    if(!s || atomic_load_explicit(&s->stopped,memory_order_acquire))return BS_CONTROL_UNAVAILABLE;
    if(!a || a->valid!=1 || a->reserved || a->consoleAvailable>1)return BS_CONTROL_INVALID;
    int result;
    /* BSControlRevalidateMutation already compares console UID, availability
     * and generation against the snapshot; re-authorizing would repeat it. */
    if(BSControlOperationIsMutation(a->operation))result=BSControlRevalidateMutation(a,consoleLookup,s);
    else {
        struct BSControlAuthorization current;
        result=BSControlAuthorize(a->peerUid,a->operation,consoleLookup,s,&current);
        if(result==BS_CONTROL_OK && (a->consoleUid!=current.consoleUid ||
           a->consoleAvailable!=current.consoleAvailable || a->consoleGeneration!=current.consoleGeneration))
            result=BS_CONTROL_STALE_CONSOLE;
        BSSecretClear(&current,sizeof(current));
    }
    if(atomic_load_explicit(&s->stopped,memory_order_acquire))return BS_CONTROL_UNAVAILABLE;
    return result;
}
int BSControlServerRevalidate(BSControlServer *s,const struct BSControlAuthorization *a) {
    if(!s || atomic_load_explicit(&s->stopped,memory_order_acquire))return BS_CONTROL_UNAVAILABLE;
    /* Mandatory commit check uses a fresh native sample, never admission's
     * potentially old cache. OS calls can block this worker, not Stop. All
     * refreshes serialize on consoleQueue so older samples cannot roll back a
     * newer cache silently. Injected trusted snapshots supply this boundary. */
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture && !s->fixtureSampler) {
        if(s->hooks.freshConsole)dispatch_sync(s->consoleQueue,^{s->hooks.freshConsole(s->hooks.context);});
    } else
#endif
        dispatch_sync(s->consoleQueue,^{ refreshConsole(s,0); });
    return revalidateSnapshot(s,a);
}
/* Admission queue. Returns 0 with a notifying store, or -1 having released
 * any partial store; failure is not fatal (see scheduleObserve). */
static int observeConsole(BSControlServer *s,const char **step) {
    SCDynamicStoreContext context={0,s,retainConsoleContext,releaseConsoleContext,NULL};
    SCDynamicStoreRef store=SCDynamicStoreCreate(NULL,CFSTR(BS_CONTROL_MACH_SERVICE),consoleChanged,&context);
    *step="SCDynamicStoreCreate";
    if(!store)return -1;
    CFStringRef key=SCDynamicStoreKeyCreateConsoleUser(NULL);
    CFArrayRef array=NULL;
    if(key) {
        const void *keys[]={key};
        array=CFArrayCreate(NULL,keys,1,&kCFTypeArrayCallBacks);
        CFRelease(key);
    }
    *step="console key";
    int ok=array!=NULL;
    if(ok){*step="SCDynamicStoreSetNotificationKeys";ok=SCDynamicStoreSetNotificationKeys(store,array,NULL);}
    if(array)CFRelease(array);
    if(ok){*step="SCDynamicStoreSetDispatchQueue";ok=SCDynamicStoreSetDispatchQueue(store,s->consoleQueue);}
    if(!ok){CFRelease(store);return -1;}
    s->consoleStore=store;
    return 0;
}
/* Sample on the console queue (after the observer, when there is one), so a
 * notification can never be ordered before the initial sample. */
static void sampleSoon(BSControlServer *s) {
    BSControlServerRetain(s);
    dispatch_async(s->consoleQueue,^{ refreshConsole(s,0);BSControlServerRelease(s); });
}
/* A console observer that could not be set up at boot (configd not ready) is
 * retried with backoff, 5 s doubling to 60 s, without stopping the service:
 * admission meanwhile re-samples the console for every refused peer. */
static void scheduleObserve(BSControlServer *s) {
    if(atomic_load_explicit(&s->stopped,memory_order_acquire))return;
    unsigned attempt=s->observeAttempts<4?s->observeAttempts:4;
    uint64_t delay=(5ULL<<attempt)>60?60:(5ULL<<attempt);
    BSControlServerRetain(s);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(delay*NSEC_PER_SEC)),s->admission,^{
        if(!atomic_load_explicit(&s->stopped,memory_order_acquire) && !s->consoleStore) {
            const char *step="";++s->observeAttempts;
            if(!observeConsole(s,&step)) {
                serverLog(s,"console observer ready after %u retries",s->observeAttempts);sampleSoon(s);
            } else {
                serverLog(s,"console observer retry %u failed at %s",s->observeAttempts,step);scheduleObserve(s);
            }
        }
        BSControlServerRelease(s);
    });
}
/* While no console user is cached, re-sample every 30 s: a lost or
 * misordered notification must not leave the console unavailable until the
 * next login. A successful sample advances the generation and is logged. */
static void startHealTimer(BSControlServer *s) {
    dispatch_source_t timer=dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,s->consoleQueue);
    if(!timer)return;
    dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,(int64_t)(30*NSEC_PER_SEC)),
                              30*NSEC_PER_SEC,NSEC_PER_SEC);
    BSControlServerRetain(s);
    dispatch_source_set_event_handler(timer,^{
        pthread_mutex_lock(&s->consoleLock);int missing=!s->consoleAvailable;pthread_mutex_unlock(&s->consoleLock);
        if(missing)refreshConsole(s,0);
    });
    dispatch_source_set_cancel_handler(timer,^{ BSControlServerRelease(s); });
    s->healTimer=timer;dispatch_resume(timer);
}
static uid_t transportEuid(BSControlServer *s,void *trustedPeer) {
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture)return s->hooks.euid(s->hooks.context,trustedPeer);
#else
    (void)s;
#endif
    return xpc_connection_get_euid((xpc_connection_t)trustedPeer);
}
static uid_t peerEuid(struct Peer *p) {return transportEuid(p->server,p->trustedPeer);}
static int peerSessionValid(struct Peer *p) {
    if(peerEuid(p)!=p->admission.peerUid)return 0;
    /* Root administration connections survive console switches; each request
     * still gets its own console snapshot and commit/release checks. */
    return !p->admission.peerUid || revalidateSnapshot(p->server,&p->admission)==BS_CONTROL_OK;
}
static xpc_object_t makeRoute(BSControlServer *s,xpc_object_t message) {
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture)return s->hooks.makeReply(s->hooks.context,message);
#else
    (void)s;
#endif
    return xpc_dictionary_create_reply(message);
}
static void sendReply(struct Peer *p,xpc_object_t route,struct BSControlReply *reply,
                      uint32_t operation,uint64_t requestId) {
    BSControlServer *s=p->server;
    if(!route || !p->active || atomic_load_explicit(&s->stopped,memory_order_acquire))return;
    reply->version=BS_CONTROL_VERSION;reply->size=sizeof(*reply);
    reply->operation=operation;reply->requestId=requestId;
    xpc_dictionary_set_data(route,BS_CONTROL_REPLY_KEY,reply,sizeof(*reply));
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture) { s->hooks.sendReply(s->hooks.context,p->trustedPeer,route);return; }
#endif
    xpc_connection_send_message(p->connection,route);
}
static void sendError(struct Peer *p,xpc_object_t route,uint32_t result,
                      uint32_t operation,uint64_t requestId) {
    struct BSControlReply reply={0};reply.result=result;
    sendReply(p,route,&reply,operation,requestId);
    clearOwned(p->server,&reply,sizeof(reply));
}
static void cancelWork(struct Work *w) {
    if(w->route) { xpc_release(w->route);w->route=NULL; }
    unsigned expected=WORK_QUEUED;
    if(atomic_compare_exchange_strong_explicit(&w->state,&expected,WORK_CANCELLED,
                                              memory_order_acq_rel,memory_order_acquire))
        clearOwned(w->peer->server,&w->request,sizeof(w->request));
}
static void removePeerSlot(struct Peer *p) {
    BSControlServer *s=p->server;
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i)if(s->peers[i]==p) {
        s->peers[i]=NULL;--s->peerCount;releasePeer(p);return;
    }
}
static void finalizeNativePeer(void *context) {
    struct Peer *p=context;
    /* Keep a closing native peer's slot until libxpc finalizes its connection.
     * Otherwise rapid connect/disconnect could accumulate unbounded finalizer
     * contexts beyond the 16-slot cap. Transfer the finalizer's reference into
     * this block; it also keeps the server/admission queue alive. */
    dispatch_async(p->server->admission,^{ removePeerSlot(p);releasePeer(p); });
}
static void closePeer(struct Peer *p) {
    if(!p->active)return;
    p->active=0;p->closedAtNs=nowNs(p->server);
    if(!p->closedAtNs)p->closedAtNs=1;
    if(p->work)cancelWork(p->work);
    if(p->connection) {
        xpc_connection_t connection=p->connection;p->connection=NULL;
        xpc_connection_cancel(connection);xpc_release(connection);
        /* Native finalizer removes/releases the slot asynchronously. */
    } else removePeerSlot(p);
}
static void prunePeers(BSControlServer *s) {
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i) {
        struct Peer *p=s->peers[i];
        if(p && p->active && !peerSessionValid(p))closePeer(p);
    }
}
/* A closed native peer whose libxpc finalizer has not run after this long is
 * treated as leaked: its slot is reclaimed (and logged) instead of letting
 * leaked slots refuse every later peer. Reclaiming bounds churn to 16 per 30 s. */
#define BS_CONTROL_SERVER_RECLAIM_NS (30ULL*1000000000ULL)
static void reclaimClosedSlots(BSControlServer *s) {
    uint64_t now=nowNs(s);
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i) {
        struct Peer *p=s->peers[i];
        if(p && !p->active && p->closedAtNs && now-p->closedAtNs>=BS_CONTROL_SERVER_RECLAIM_NS) {
            serverLog(s,"reclaimed peer slot %llu (euid=%u pid=%d): closed %llu s ago, never finalized",
                      (unsigned long long)p->identifier,(unsigned)p->euid,p->pid,
                      (unsigned long long)((now-p->closedAtNs)/1000000000ULL));
            removePeerSlot(p); /* the finalizer's later removal finds no slot */
        }
    }
}
static int peerPid(BSControlServer *s,void *trustedPeer) {
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture)return 0;
#else
    (void)s;
#endif
    return (int)xpc_connection_get_pid((xpc_connection_t)trustedPeer);
}
/* *refusal: 0 (stopped/allocation: closed silently), DENIED/UNAVAILABLE
 * (console policy) or BUSY (no slot). */
static struct Peer *openPeer(BSControlServer *s,void *trustedPeer,uint32_t *refusal) {
    *refusal=0;
    if(atomic_load_explicit(&s->stopped,memory_order_acquire))return NULL;
    /* Idle unauthorized clients must never reserve a slot. Reap old console
     * sessions without waiting for them to send a request. Native slots remain
     * occupied until libxpc finalization, so churn cannot exceed the cap. */
    prunePeers(s);
    struct BSControlAuthorization admission;
    int result=BSControlAuthorize(transportEuid(s,trustedPeer),BS_CONTROL_STATUS,consoleLookup,s,&admission);
    if(result!=BS_CONTROL_OK){*refusal=(uint32_t)result;return NULL;}
    if(s->peerCount==BS_CONTROL_SERVER_MAX_PEERS)reclaimClosedSlots(s);
    if(s->peerCount==BS_CONTROL_SERVER_MAX_PEERS || s->nextPeer==UINT64_MAX){*refusal=BS_CONTROL_BUSY;return NULL;}
    struct Peer *p=calloc(1,sizeof(*p));if(!p)return NULL;
    p->admission=admission;
    atomic_init(&p->references,1);p->server=s;BSControlServerRetain(s);
    p->identifier=++s->nextPeer;p->active=1;p->trustedPeer=trustedPeer;
    p->euid=admission.peerUid;p->pid=peerPid(s,trustedPeer);
    p->tokens=BS_CONTROL_SERVER_RATE_BURST;p->refillAt=nowNs(s);
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i)if(!s->peers[i]) {
        s->peers[i]=p;++s->peerCount;return p;
    }
    releasePeer(p);return NULL;
}
static void logRefusal(BSControlServer *s,void *trustedPeer,uint32_t refusal,const char *stage) {
    uid_t uid=0;uint64_t generation=0;
    int found=!consoleLookup(s,&uid,&generation);
    serverLog(s,"refused peer euid=%u pid=%d %s: %s (cached console %s uid=%u generation=%llu; peers %u/%u)",
              (unsigned)transportEuid(s,trustedPeer),peerPid(s,trustedPeer),stage,resultText(refusal),
              found?"user":"none",(unsigned)uid,(unsigned long long)generation,s->peerCount,
              BS_CONTROL_SERVER_MAX_PEERS);
}
/* Typed refusal for a connection that holds no slot: epoch 0, empty body, the
 * request's operation and ID (the header only; the body is never copied).
 * NULL for a malformed first message, which gets no reply. */
static xpc_object_t refusalRoute(BSControlServer *s,xpc_object_t message,uint32_t result) {
    if(xpc_get_type(message)!=XPC_TYPE_DICTIONARY || xpc_dictionary_get_count(message)!=1)return NULL;
    xpc_object_t data=xpc_dictionary_get_value(message,BS_CONTROL_REQUEST_KEY);
    if(!data || xpc_get_type(data)!=XPC_TYPE_DATA || xpc_data_get_length(data)!=sizeof(struct BSControlRequest))return NULL;
    struct BSControlRequest header;
    memcpy(&header,xpc_data_get_bytes_ptr(data),offsetof(struct BSControlRequest,body));
    if(header.version!=BS_CONTROL_VERSION || header.size!=sizeof(struct BSControlRequest) || !header.requestId)return NULL;
    xpc_object_t route=makeRoute(s,message);
    if(!route)return NULL;
    struct BSControlReply reply;memset(&reply,0,sizeof(reply));
    reply.version=BS_CONTROL_VERSION;reply.size=sizeof(reply);reply.result=result;
    reply.operation=header.operation;reply.requestId=header.requestId;
    xpc_dictionary_set_data(route,BS_CONTROL_REPLY_KEY,&reply,sizeof(reply));
    return route;
}
static void finishWork(struct Work *w) {
    struct Peer *p=w->peer;BSControlServer *s=p->server;
    /* Never send any executor payload when authorization has changed. */
    int result=w->releaseAuthorization;
    if(result==BS_CONTROL_OK)result=revalidateSnapshot(s,&w->authorization);
    if(result!=BS_CONTROL_OK) {
        /* A mutation may have committed before this console change. Closing
         * the route reports transport loss, NOT a false NOT_COMMITTED reply.
         * Clients must refresh under fresh authorization; outcome is unknown.
         * Use the same conservative behavior for stale read-only results. */
        clearOwned(s,&w->reply,sizeof(w->reply));closePeer(p);
    } else if(w->reply.result>BS_CONTROL_OUTCOME_UNKNOWN) {
        clearOwned(s,&w->reply,sizeof(w->reply));
        if(w->mutation)closePeer(p); /* malformed post-entry outcome is unknown */
        else w->reply.result=BS_CONTROL_FAILED;
    }
    if(w->route) {
        sendReply(p,w->route,&w->reply,w->operation,w->requestId);
        xpc_release(w->route);w->route=NULL;
    }
    if(w->mutation)--s->mutations;else --s->reads;
    p->work=NULL;
    clearOwned(s,&w->request,sizeof(w->request));
    clearOwned(s,&w->reply,sizeof(w->reply));
    BSSecretClear(&w->authorization,sizeof(w->authorization));
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixture && s->hooks.completed)s->hooks.completed(s->hooks.context);
#endif
    free(w);releasePeer(p);
}
/* One line per user mutation, so a run can be judged from the log: peer,
 * operation, its target (profile handle, radio state or priority), result,
 * disposition and the store generation after it. Never the SSID or secret.
 * SCAN is left out: the app's background scans would fill the rate window. */
static void logMutation(BSControlServer *s,const struct Work *w) {
    static const char *const names[]={"","status","list","scan","connect","disconnect","radio",
        "priority","save","forget","replace-secret","scan-results"};
    static const char *const results[]={"ok","invalid","denied","unavailable","stale-console","not-found",
        "failed","unsupported","busy","conflict","stale-epoch","timeout","outcome-unknown"};
    static const char *const dispositions[]={"not-committed","accepted","committed-applied",
        "committed-not-applied","indeterminate"};
    const struct BSControlRequest *q=&w->request;const struct BSControlReply *r=&w->reply;
    uint32_t op=w->operation;
    if(!w->mutation || op==BS_CONTROL_SCAN || op>=sizeof(names)/sizeof(names[0]))return;
    char target[64];
    switch(op) {
    case BS_CONTROL_RADIO:
        snprintf(target,sizeof(target),"state=%s",q->body.radio.state==BS_CONTROL_RADIO_OFF?"off":
                 q->body.radio.state==BS_CONTROL_RADIO_ON?"on":"invalid");break;
    case BS_CONTROL_SET_PRIORITY:
        snprintf(target,sizeof(target),"handle=%016llx priority=%d",
                 (unsigned long long)q->body.priority.profileHandle,(int)q->body.priority.priority);break;
    case BS_CONTROL_SAVE:
        snprintf(target,sizeof(target),"handle=%016llx",(unsigned long long)q->body.save.profileHandle);break;
    case BS_CONTROL_REPLACE_SECRET:
        snprintf(target,sizeof(target),"handle=%016llx",(unsigned long long)q->body.replaceSecret.profileHandle);break;
    case BS_CONTROL_DISCONNECT: target[0]=0;break;
    default:
        snprintf(target,sizeof(target),"handle=%016llx",(unsigned long long)q->body.profile.profileHandle);break;
    }
    char result[24];
    if(r->result<sizeof(results)/sizeof(results[0]))snprintf(result,sizeof(result),"%s",results[r->result]);
    else snprintf(result,sizeof(result),"%u",r->result);
    uint32_t d=r->body.mutation.disposition;
    serverLog(s,"peer %llu euid=%u pid=%d %s%s%s: result=%s disposition=%s resolved=%016llx store generation=%llu",
              (unsigned long long)w->peer->identifier,(unsigned)w->peer->euid,w->peer->pid,names[op],
              target[0]?" ":"",target,result,d<sizeof(dispositions)/sizeof(dispositions[0])?dispositions[d]:"?",
              (unsigned long long)r->body.mutation.profileHandle,(unsigned long long)r->storeGeneration);
}
static void runWork(struct Work *w) {
    BSControlServer *s=w->peer->server;
    unsigned expected=WORK_QUEUED;
    if(atomic_compare_exchange_strong_explicit(&w->state,&expected,WORK_RUNNING,
                                              memory_order_acq_rel,memory_order_acquire)) {
        /* Cached check only: notifications advance the console generation
         * before any OS lookup, so a stale snapshot is refused here without
         * blocking on the console queue. Mutations take their one fresh
         * sample inside the executor, immediately before commit. */
        int result=revalidateSnapshot(s,&w->authorization);
        if(result==BS_CONTROL_OK) {
            /* The callback must explicitly report an outcome. Omission must
             * never masquerade as OK/NOT_COMMITTED from zero initialization. */
            w->reply.result=UINT32_MAX;
            s->config.execute(s->config.executorContext,s,&w->request,&w->authorization,&w->reply);
        } else w->reply.result=(uint32_t)result;
        logMutation(s,w);
        clearOwned(s,&w->request,sizeof(w->request));
        /* Reads have had no fresh sample yet: take it before releasing the
         * payload, off admission/lifecycle. A mutation's executor already
         * sampled before commit; completion re-checks the cached generation
         * and stop state at actual reply release for both. */
        w->releaseAuthorization=w->mutation?BS_CONTROL_OK:BSControlServerRevalidate(s,&w->authorization);
        atomic_store_explicit(&w->state,WORK_DONE,memory_order_release);
    }
    /* Work's peer reference owns the server through this queued completion. */
    dispatch_async(s->admission,^{ finishWork(w); });
}
static void admit(struct Peer *p,xpc_object_t message) {
    BSControlServer *s=p->server;
    if(!p->active || atomic_load_explicit(&s->stopped,memory_order_acquire))return;
    if(xpc_get_type(message)!=XPC_TYPE_DICTIONARY) { closePeer(p);return; }
    if(!peerSessionValid(p)) {
        serverLog(s,"closed peer %llu euid=%u pid=%d: console session changed since admission",
                  (unsigned long long)p->identifier,(unsigned)p->euid,p->pid);
        closePeer(p);return;
    }
    /* Exhaustion closes before route creation: abusive peers cannot force an
     * unbounded stream of error replies, including with malformed envelopes. */
    if(!takeToken(p)) {
        serverLog(s,"closed peer %llu euid=%u pid=%d: request rate limit exhausted",
                  (unsigned long long)p->identifier,(unsigned)p->euid,p->pid);
        closePeer(p);return;
    }
    /* A reply route contains no borrowed application message. Do not retain the
     * inbound dictionary or any of its values across this admission callback. */
    xpc_object_t route=makeRoute(s,message);
    if(!route) { closePeer(p);return; }
    uint32_t error=BS_CONTROL_INVALID,operation=0;uint64_t requestId=0;
    struct BSControlRequest request={0};
    struct BSControlAuthorization authorization={0};
    if(xpc_dictionary_get_count(message)!=1)goto reject;
    xpc_object_t data=xpc_dictionary_get_value(message,BS_CONTROL_REQUEST_KEY);
    if(!data || xpc_get_type(data)!=XPC_TYPE_DATA || xpc_data_get_length(data)!=sizeof(request))goto reject;
    /* Correlate BUSY without copying any credential body. Headers are untrusted
     * correlation only, never identity or an authorization decision. */
    memcpy(&request,xpc_data_get_bytes_ptr(data),offsetof(struct BSControlRequest,body));
    operation=request.operation;requestId=request.requestId;
    if(p->work) { error=BS_CONTROL_BUSY;goto reject; }
    /* Exact-size data only. libxpc has already deserialized the envelope; this
     * does not bound its allocations and clearing our copies cannot wipe it. */
    memcpy(&request,xpc_data_get_bytes_ptr(data),sizeof(request));
    if(BSControlValidateRequest(&request,sizeof(request)))goto reject;
    operation=request.operation;requestId=request.requestId;
    error=(uint32_t)BSControlAuthorize(peerEuid(p),operation,consoleLookup,s,&authorization);
    if(error!=BS_CONTROL_OK)goto reject;
    int mutation=BSControlOperationIsMutation(operation);
    if((mutation && s->mutations) || (!mutation && s->reads>=BS_CONTROL_SERVER_MAX_READS)) {
        error=BS_CONTROL_BUSY;goto reject;
    }
    struct Work *w=calloc(1,sizeof(*w));
    if(!w) { error=BS_CONTROL_UNAVAILABLE;goto reject; }
    atomic_init(&w->state,WORK_QUEUED);
    w->peer=retainPeer(p);w->route=route;w->mutation=mutation;
    memcpy(&w->request,&request,sizeof(request));w->authorization=authorization;
    w->operation=operation;w->requestId=requestId;p->work=w;
    if(mutation)++s->mutations;else ++s->reads;
    clearOwned(s,&request,sizeof(request));BSSecretClear(&authorization,sizeof(authorization));
    dispatch_async(s->executor,^{ runWork(w); });return;
reject:
    clearOwned(s,&request,sizeof(request));BSSecretClear(&authorization,sizeof(authorization));
    sendError(p,route,error,operation,requestId);xpc_release(route);
}
/* Refused native connections hold no slot. At most this many wait at once
 * for their first message (then get a typed refusal and are cancelled after
 * the reply is sent, or after 5 s idle); beyond it they are cancelled. */
#define BS_CONTROL_SERVER_MAX_REFUSALS 8U
struct Refusal { BSControlServer *server; uint32_t result; int answered; };
static void finalizeRefusal(void *context) {
    struct Refusal *r=context;BSControlServer *s=r->server;
    dispatch_async(s->admission,^{ --s->refusing;BSControlServerRelease(s); });
    free(r);
}
static void refuseNative(BSControlServer *s,xpc_connection_t connection,uint32_t result) {
    if(!result || s->refusing>=BS_CONTROL_SERVER_MAX_REFUSALS) {
        if(result)serverLog(s,"refusal backlog full; closing without a reply");
        xpc_connection_cancel(connection);return;
    }
    struct Refusal *r=calloc(1,sizeof(*r));
    if(!r){xpc_connection_cancel(connection);return;}
    r->server=s;r->result=result;BSControlServerRetain(s);++s->refusing;
    xpc_connection_set_context(connection,r);
    xpc_connection_set_finalizer_f(connection,finalizeRefusal);
    xpc_connection_set_target_queue(connection,s->admission);
    xpc_connection_set_event_handler(connection,^(xpc_object_t event) {
        if(xpc_get_type(event)!=XPC_TYPE_DICTIONARY || r->answered) {
            if(xpc_get_type(event)!=XPC_TYPE_ERROR)xpc_connection_cancel(connection);
            return;
        }
        r->answered=1;
        xpc_object_t route=atomic_load_explicit(&s->stopped,memory_order_acquire)?NULL:refusalRoute(s,event,r->result);
        if(route){xpc_connection_send_message(connection,route);xpc_release(route);}
        /* The barrier runs once the reply has been handed to the transport. */
        xpc_connection_send_barrier(connection,^{ xpc_connection_cancel(connection); });
    });
    xpc_connection_resume(connection);
    xpc_retain(connection);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(5*NSEC_PER_SEC)),s->admission,^{
        xpc_connection_cancel(connection);xpc_release(connection);
    });
}
static void acceptNative(BSControlServer *s,xpc_connection_t connection,int healed);
/* Self-healing: a refused non-root peer triggers one fresh console sample
 * (consoleQueue, never admission) and a retry, so a stale or missed console
 * notification cannot lock the console user out until the next login. */
static void healAndRetry(BSControlServer *s,xpc_connection_t connection) {
    xpc_retain(connection);BSControlServerRetain(s);
    dispatch_async(s->consoleQueue,^{
        healConsole(s);
        dispatch_async(s->admission,^{
            acceptNative(s,connection,1);xpc_release(connection);BSControlServerRelease(s);
        });
    });
}
static void acceptNative(BSControlServer *s,xpc_connection_t connection,int healed) {
    uint32_t refusal=0;
    struct Peer *p=openPeer(s,connection,&refusal);
    if(!p) {
        if((refusal==BS_CONTROL_DENIED || refusal==BS_CONTROL_UNAVAILABLE) && !healed &&
           transportEuid(s,connection)!=0) { healAndRetry(s,connection);return; }
        if(refusal)logRefusal(s,connection,refusal,healed?"after a fresh console sample":"at admission");
        refuseNative(s,connection,refusal);return;
    }
    serverLog(s,"admitted peer %llu euid=%u pid=%d%s (peers %u/%u)",(unsigned long long)p->identifier,
              (unsigned)p->euid,p->pid,healed?" after a fresh console sample":"",s->peerCount,
              BS_CONTROL_SERVER_MAX_PEERS);
    p->connection=xpc_retain(connection);
    xpc_connection_set_context(connection,retainPeer(p));
    xpc_connection_set_finalizer_f(connection,finalizeNativePeer);
    xpc_connection_set_target_queue(connection,s->admission);
    xpc_connection_set_event_handler(connection,^(xpc_object_t event) {
        if(xpc_get_type(event)==XPC_TYPE_ERROR)closePeer(p);
        else admit(p,event);
    });
    xpc_connection_resume(connection);
}
static void stopOnQueue(BSControlServer *s) {
    if(atomic_exchange_explicit(&s->stopped,1,memory_order_acq_rel))return;
    if(s->listener) {
        xpc_connection_t listener=s->listener;s->listener=NULL;
        xpc_connection_cancel(listener);xpc_release(listener);
    }
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i)if(s->peers[i])closePeer(s->peers[i]);
#ifdef BS_CONTROL_SERVER_TESTING
    if(s->fixtureSuspended) { s->fixtureSuspended=0;dispatch_resume(s->executor); }
#endif
    if(s->healTimer) {
        dispatch_source_t timer=s->healTimer;s->healTimer=NULL;
        dispatch_source_cancel(timer);dispatch_release(timer);
    }
    if(s->consoleStore) {
        SCDynamicStoreRef store=s->consoleStore;s->consoleStore=NULL;
        /* Do not make Stop wait for native SC teardown or a provider-stalled
         * observer. One retained cleanup operation owns store/context to drain. */
        BSControlServerRetain(s);
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY,0),^{
            SCDynamicStoreSetDispatchQueue(store,NULL);CFRelease(store);BSControlServerRelease(s);
        });
    }
}
void BSControlServerStop(BSControlServer *s) {
    if(!s)return;
    if(dispatch_get_specific(&admissionKey)==s)stopOnQueue(s);
    else dispatch_sync(s->admission,^{ stopOnQueue(s); });
}
BSControlServer *BSControlServerCreate(const struct BSControlServerConfig *config) {
    if(!config || !config->execute || (!!config->retainContext!=!!config->releaseContext) ||
       (config->executorContext && !config->retainContext))return NULL;
    BSControlServer *s=calloc(1,sizeof(*s));if(!s)return NULL;
    atomic_init(&s->references,1);atomic_init(&s->stopped,0);
    atomic_init(&s->pruneScheduled,0);s->config=*config;
    if(pthread_mutex_init(&s->consoleLock,NULL)) { free(s);return NULL; }
    if(pthread_mutex_init(&s->logLock,NULL)) { pthread_mutex_destroy(&s->consoleLock);free(s);return NULL; }
    s->consoleGeneration=1;
    s->admission=dispatch_queue_create("org.bigsurf.wifi.control.admission",DISPATCH_QUEUE_SERIAL);
    s->executor=dispatch_queue_create("org.bigsurf.wifi.control.executor",DISPATCH_QUEUE_CONCURRENT);
    s->consoleQueue=dispatch_queue_create("org.bigsurf.wifi.control.console",DISPATCH_QUEUE_SERIAL);
    if(!s->admission || !s->executor || !s->consoleQueue) {
        if(s->admission)dispatch_release(s->admission);
        if(s->executor)dispatch_release(s->executor);
        if(s->consoleQueue)dispatch_release(s->consoleQueue);
        pthread_mutex_destroy(&s->consoleLock);pthread_mutex_destroy(&s->logLock);free(s);return NULL;
    }
    dispatch_queue_set_specific(s->admission,&admissionKey,s,NULL);
    if(config->retainContext)config->retainContext(config->executorContext);
    return s;
}
int BSControlServerStart(BSControlServer *s) {
    if(!s)return -1;
    __block int result=-1;
    dispatch_sync(s->admission,^{
        if(s->started || atomic_load_explicit(&s->stopped,memory_order_acquire))return;
        s->started=1;
        const char *step="";
        if(observeConsole(s,&step)) {
            serverLog(s,"console observer setup failed at %s; retrying, admission re-samples meanwhile",step);
            scheduleObserve(s);
        } else serverLog(s,"console observer ready");
        sampleSoon(s);startHealTimer(s);
        s->listener=xpc_connection_create_mach_service(BS_CONTROL_MACH_SERVICE,s->admission,
                                                      XPC_CONNECTION_MACH_SERVICE_LISTENER);
        if(!s->listener) { serverLog(s,"could not create the %s listener",BS_CONTROL_MACH_SERVICE);stopOnQueue(s);return; }
        BSControlServerRetain(s);xpc_connection_set_context(s->listener,s);
        xpc_connection_set_finalizer_f(s->listener,releaseServerContext);
        xpc_connection_set_event_handler(s->listener,^(xpc_object_t event) {
            if(xpc_get_type(event)==XPC_TYPE_CONNECTION)acceptNative(s,event,0);
            else if(xpc_get_type(event)==XPC_TYPE_ERROR) {
                serverLog(s,"listener error: %s",xpc_dictionary_get_string(event,XPC_ERROR_KEY_DESCRIPTION)?:"unknown");
                stopOnQueue(s);
            }
        });
        xpc_connection_resume(s->listener);result=0;
        serverLog(s,"listening on %s (protocol %u, %u peer slots)",BS_CONTROL_MACH_SERVICE,BS_CONTROL_VERSION,
                  BS_CONTROL_SERVER_MAX_PEERS);
    });
    return result;
}

#ifdef BS_CONTROL_SERVER_TESTING
BSControlServer *BSControlServerFixtureCreate(const struct BSControlServerConfig *config,
                                             const struct BSControlServerFixture *hooks) {
    if(!hooks || !hooks->euid || (!hooks->console==!hooks->sampleConsole) || !hooks->clockNs ||
       !hooks->makeReply || !hooks->sendReply)return NULL;
    BSControlServer *s=BSControlServerCreate(config);if(!s)return NULL;
    s->fixture=1;s->hooks=*hooks;s->started=1;s->fixtureSampler=!hooks->console;
    /* Sampler mode starts like the native service: one initial sample. */
    if(s->fixtureSampler)dispatch_sync(s->consoleQueue,^{ refreshConsole(s,0); });
    return s;
}
uint64_t BSControlServerFixtureOpen(BSControlServer *s,void *trustedPeer) {
    if(!s || !s->fixture)return 0;
    __block uint64_t result=0;
    dispatch_sync(s->admission,^{uint32_t refusal;struct Peer *p=openPeer(s,trustedPeer,&refusal);if(p)result=p->identifier;});
    return result;
}
uint64_t BSControlServerFixtureAccept(BSControlServer *s,void *trustedPeer,xpc_object_t first) {
    if(!s || !s->fixture || !first)return 0;
    __block uint64_t result=0;__block uint32_t refusal=0;
    for(int healed=0;healed<2;++healed) {
        dispatch_sync(s->admission,^{
            struct Peer *p=openPeer(s,trustedPeer,&refusal);
            if(p)result=p->identifier;
        });
        if(result || !(refusal==BS_CONTROL_DENIED || refusal==BS_CONTROL_UNAVAILABLE) ||
           !s->hooks.euid(s->hooks.context,trustedPeer) || healed)break;
        dispatch_sync(s->consoleQueue,^{ healConsole(s); });
    }
    if(!result && refusal)dispatch_sync(s->admission,^{
        logRefusal(s,trustedPeer,refusal,"after a fresh console sample");
        xpc_object_t route=refusalRoute(s,first,refusal);
        if(route){s->hooks.sendReply(s->hooks.context,trustedPeer,route);xpc_release(route);}
    });
    return result;
}
void BSControlServerFixtureConsoleNotify(BSControlServer *s) {
    if(!s || !s->fixture || !s->fixtureSampler)return;
    dispatch_sync(s->consoleQueue,^{ refreshConsole(s,1); });
    dispatch_sync(s->admission,^{});
}
static struct Peer *findPeer(BSControlServer *s,uint64_t identifier) {
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i)
        if(s->peers[i] && s->peers[i]->identifier==identifier)return s->peers[i];
    return NULL;
}
void BSControlServerFixtureSubmit(BSControlServer *s,uint64_t identifier,xpc_object_t message) {
    if(!s || !s->fixture || !message)return;
    dispatch_sync(s->admission,^{struct Peer *p=findPeer(s,identifier);if(p)admit(p,message);});
}
void BSControlServerFixtureConsoleChanged(BSControlServer *s) {
    if(!s || !s->fixture)return;
    dispatch_sync(s->admission,^{ prunePeers(s); });
}
void BSControlServerFixtureClose(BSControlServer *s,uint64_t identifier) {
    if(!s || !s->fixture)return;
    dispatch_sync(s->admission,^{struct Peer *p=findPeer(s,identifier);if(p)closePeer(p);});
}
void BSControlServerFixturePauseExecutor(BSControlServer *s,int paused) {
    if(!s || !s->fixture)return;
    dispatch_sync(s->admission,^{
        if(atomic_load_explicit(&s->stopped,memory_order_acquire))return;
        if(paused && !s->fixtureSuspended) { s->fixtureSuspended=1;dispatch_suspend(s->executor); }
        if(!paused && s->fixtureSuspended) { s->fixtureSuspended=0;dispatch_resume(s->executor); }
    });
}
struct BSControlServerFixtureCounts BSControlServerFixtureCounts(BSControlServer *s) {
    __block struct BSControlServerFixtureCounts counts={0};
    if(s && s->fixture)dispatch_sync(s->admission,^{
        counts.peers=s->peerCount;counts.reads=s->reads;counts.mutations=s->mutations;
    });
    return counts;
}
#endif
