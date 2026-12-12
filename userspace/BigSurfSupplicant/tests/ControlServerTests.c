/* SPDX-License-Identifier: BSD-3-Clause */
/* Host-only: real XPC dictionaries/data, trusted transport/console fixtures.
 * No Mach registration, root, launchd, network or production identity fields.
 * Example (from repository root, output directory must already exist):
 * xcrun clang -std=c11 -fblocks -Wall -Wextra -Werror -g \
 *   -fsanitize=address,undefined -fno-omit-frame-pointer \
 *   -DBS_CONTROL_SERVER_TESTING userspace/BigSurfSupplicant/ControlServer.c \
 *   userspace/BigSurfSupplicant/ControlPolicy.c \
 *   userspace/BigSurfSupplicant/ServiceConfig.c \
 *   userspace/BigSurfSupplicant/SecretStore.c \
 *   userspace/BigSurfSupplicant/tests/ControlServerTests.c \
 *   -framework CoreFoundation -framework SystemConfiguration \
 *   -o /tmp/BigSurf-ControlServerTests
 */
#include "ControlServerFixture.h"
#include <assert.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct Context {
    pthread_mutex_t consoleLock;
    uid_t consoleUid;
    uint64_t consoleGeneration;
    int consoleAvailable;
    _Atomic uint64_t now;
    _Atomic unsigned retains, releases, executions, commits, identityCalls;
    _Atomic unsigned clearedRequests, clearedReplies;
    _Atomic int hold, postCommitHold, stopInExecutor, lastValidation, invalidResult, omitResult, noRoute, holdRefresh;
    dispatch_semaphore_t entered, gate, committed, postCommitGate, completed, released, refreshEntered, refreshGate;
    /* sampleConsole mode: what SCDynamicStoreCopyConsoleUser would return. */
    int sampleRecord;
    uid_t sampleUid;
    char sampleName[32];
    _Atomic unsigned samples;
    _Atomic unsigned freshSamples;
};
struct TestPeer {
    uid_t uid;
    uint64_t identifier;
    pthread_mutex_t lock;
    struct BSControlReply reply;
    _Atomic unsigned replies;
    dispatch_semaphore_t replied;
};
static void waitFor(dispatch_semaphore_t semaphore) {
    assert(dispatch_semaphore_wait(semaphore,dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC))==0);
}
static int allZero(const void *bytes,size_t length) {
    const unsigned char *p=bytes;
    for(size_t i=0;i<length;++i)if(p[i])return 0;
    return 1;
}
static uint64_t clockNs(void *context) {
    struct Context *c=context;return atomic_load(&c->now);
}
static void retainContext(void *context) { struct Context *c=context;atomic_fetch_add(&c->retains,1); }
static void releaseContext(void *context) {
    struct Context *c=context;atomic_fetch_add(&c->releases,1);dispatch_semaphore_signal(c->released);
}
static uid_t trustedEuid(void *context,void *trustedPeer) {
    struct Context *c=context;struct TestPeer *p=trustedPeer;
    atomic_fetch_add(&c->identityCalls,1);return p->uid;
}
static int console(void *context,uid_t *uid,uint64_t *generation) {
    struct Context *c=context;
    pthread_mutex_lock(&c->consoleLock);
    *uid=c->consoleUid;*generation=c->consoleGeneration;int available=c->consoleAvailable;
    pthread_mutex_unlock(&c->consoleLock);return available?0:-1;
}
static void setConsole(struct Context *c,uid_t uid,uint64_t generation,int available) {
    pthread_mutex_lock(&c->consoleLock);
    c->consoleUid=uid;c->consoleGeneration=generation;c->consoleAvailable=available;
    pthread_mutex_unlock(&c->consoleLock);
}
static int sampler(void *context,uid_t *uid,char *name,size_t capacity) {
    struct Context *c=context;atomic_fetch_add(&c->samples,1);
    pthread_mutex_lock(&c->consoleLock);
    int record=c->sampleRecord;*uid=c->sampleUid;snprintf(name,capacity,"%s",c->sampleName);
    pthread_mutex_unlock(&c->consoleLock);
    return record?0:-1;
}
static void setSample(struct Context *c,int record,uid_t uid,const char *name) {
    pthread_mutex_lock(&c->consoleLock);
    c->sampleRecord=record;c->sampleUid=uid;snprintf(c->sampleName,sizeof(c->sampleName),"%s",name);
    pthread_mutex_unlock(&c->consoleLock);
}
static void freshConsole(void *context) {
    struct Context *c=context;atomic_fetch_add(&c->freshSamples,1);
    if(atomic_load(&c->holdRefresh)) {
        dispatch_semaphore_signal(c->refreshEntered);waitFor(c->refreshGate);
    }
}
static xpc_object_t makeReply(void *context,xpc_object_t inbound) {
    struct Context *c=context;assert(xpc_get_type(inbound)==XPC_TYPE_DICTIONARY);
    return atomic_load(&c->noRoute)?NULL:xpc_dictionary_create(NULL,NULL,0);
}
static void sendReply(void *context,void *trustedPeer,xpc_object_t route) {
    (void)context;struct TestPeer *p=trustedPeer;
    assert(xpc_get_type(route)==XPC_TYPE_DICTIONARY);
    assert(xpc_dictionary_get_count(route)==1);
    xpc_object_t data=xpc_dictionary_get_value(route,BS_CONTROL_REPLY_KEY);
    assert(data && xpc_get_type(data)==XPC_TYPE_DATA);
    assert(xpc_data_get_length(data)==sizeof(p->reply));
    pthread_mutex_lock(&p->lock);
    memcpy(&p->reply,xpc_data_get_bytes_ptr(data),sizeof(p->reply));
    pthread_mutex_unlock(&p->lock);
    atomic_fetch_add(&p->replies,1);dispatch_semaphore_signal(p->replied);
}
static void cleared(void *context,const void *bytes,size_t length) {
    struct Context *c=context;assert(allZero(bytes,length));
    if(length==sizeof(struct BSControlRequest))atomic_fetch_add(&c->clearedRequests,1);
    else if(length==sizeof(struct BSControlReply))atomic_fetch_add(&c->clearedReplies,1);
    else assert(!"unexpected cleanup size");
}
static void completed(void *context) {
    struct Context *c=context;dispatch_semaphore_signal(c->completed);
}
static void execute(void *context,BSControlServer *server,const struct BSControlRequest *request,
                    const struct BSControlAuthorization *a,struct BSControlReply *reply) {
    struct Context *c=context;
    assert(reply->result==UINT32_MAX && allZero(&reply->body,sizeof(reply->body)));
    assert(!reply->version && !reply->size && !reply->requestId && !reply->brokerEpoch);
    assert(a->valid && a->operation==request->operation);
    /* The worker received its own bounded request, not the inbound XPC object. */
    assert(BSControlValidateRequest(request,sizeof(*request))==0);
    atomic_fetch_add(&c->executions,1);dispatch_semaphore_signal(c->entered);
    if(atomic_load(&c->hold))waitFor(c->gate);
    if(atomic_load(&c->stopInExecutor))BSControlServerStop(server);
    int result=BSControlServerRevalidate(server,a);atomic_store(&c->lastValidation,result);
    if(!atomic_load(&c->omitResult))reply->result=(uint32_t)result;
    /* Intentionally wrong correlation header: transport must overwrite it. */
    reply->version=99;reply->size=1;reply->operation=99;reply->requestId=UINT64_MAX;
    reply->brokerEpoch=42;reply->storeGeneration=7;
    if(result==BS_CONTROL_OK) {
        if(BSControlOperationIsMutation(request->operation)) {
            /* Production executor must perform these under commit serialization
             * before handle resolution/commit. This fixture has no real handles. */
            assert(BSControlValidateContext(request,sizeof(*request),42,7)==BS_CONTROL_OK);
            atomic_fetch_add(&c->commits,1);
            reply->body.mutation.profileHandle=88;
            reply->body.mutation.disposition=BS_CONTROL_COMMITTED_APPLIED;
            dispatch_semaphore_signal(c->committed);
            if(atomic_load(&c->postCommitHold))waitFor(c->postCommitGate);
        } else if(request->operation==BS_CONTROL_STATUS) {
            assert(reply->body.status.radioState==BS_CONTROL_RADIO_UNKNOWN);
            reply->body.status.ssidLength=7;memcpy(reply->body.status.ssid,"private",7);
        } else if(request->operation==BS_CONTROL_LIST) {
            reply->body.list.count=1;reply->body.list.entries[0].profileHandle=88;
        } else {
            reply->body.scan.state=BS_CONTROL_SCAN_READY;
            reply->body.scan.nextOffset=BS_CONTROL_SCAN_END;
        }
    }
    if(atomic_load(&c->invalidResult))reply->result=UINT32_MAX;
}
static void initContext(struct Context *c) {
    memset(c,0,sizeof(*c));assert(pthread_mutex_init(&c->consoleLock,NULL)==0);
    c->consoleUid=501;c->consoleGeneration=10;c->consoleAvailable=1;
    atomic_init(&c->now,1000000000ULL);
    c->entered=dispatch_semaphore_create(0);c->gate=dispatch_semaphore_create(0);
    c->committed=dispatch_semaphore_create(0);c->postCommitGate=dispatch_semaphore_create(0);
    c->completed=dispatch_semaphore_create(0);c->released=dispatch_semaphore_create(0);
    c->refreshEntered=dispatch_semaphore_create(0);c->refreshGate=dispatch_semaphore_create(0);
}
static struct BSControlServerConfig config(struct Context *c) {
    return (struct BSControlServerConfig){execute,c,retainContext,releaseContext};
}
static BSControlServer *create(struct Context *c) {
    struct BSControlServerConfig conf=config(c);
    struct BSControlServerFixture fixture={c,trustedEuid,console,clockNs,makeReply,sendReply,cleared,completed,freshConsole,NULL};
    BSControlServer *s=BSControlServerFixtureCreate(&conf,&fixture);
    assert(s && atomic_load(&c->retains)==1);return s;
}
static BSControlServer *createSampled(struct Context *c) {
    struct BSControlServerConfig conf=config(c);
    struct BSControlServerFixture fixture={c,trustedEuid,NULL,clockNs,makeReply,sendReply,cleared,completed,NULL,sampler};
    BSControlServer *s=BSControlServerFixtureCreate(&conf,&fixture);
    assert(s && atomic_load(&c->retains)==1);return s;
}
static void destroyContext(struct Context *c) {
    assert(atomic_load(&c->releases)==1 && atomic_load(&c->retains)==1);
    dispatch_release(c->entered);dispatch_release(c->gate);
    dispatch_release(c->committed);dispatch_release(c->postCommitGate);
    dispatch_release(c->completed);dispatch_release(c->released);
    dispatch_release(c->refreshEntered);dispatch_release(c->refreshGate);
    assert(pthread_mutex_destroy(&c->consoleLock)==0);
}
static void finish(BSControlServer *s,struct Context *c) {
    BSControlServerStop(s);BSControlServerStop(s);BSControlServerRelease(s);
    waitFor(c->released);destroyContext(c);
}
static void initPeer(struct TestPeer *p,uid_t uid) {
    memset(p,0,sizeof(*p));p->uid=uid;assert(pthread_mutex_init(&p->lock,NULL)==0);
    p->replied=dispatch_semaphore_create(0);
}
static void openPeer(BSControlServer *s,struct TestPeer *p) {
    p->identifier=BSControlServerFixtureOpen(s,p);assert(p->identifier);
}
static void destroyPeer(struct TestPeer *p) {
    dispatch_release(p->replied);assert(pthread_mutex_destroy(&p->lock)==0);
}
static struct BSControlRequest request(uint32_t operation,uint64_t id) {
    struct BSControlRequest r={0};r.version=BS_CONTROL_VERSION;r.size=sizeof(r);
    r.operation=operation;r.requestId=id;
    if(operation!=BS_CONTROL_STATUS && operation!=BS_CONTROL_LIST)r.brokerEpoch=42;
    switch(operation) {
    case BS_CONTROL_CONNECT:case BS_CONTROL_FORGET:
        r.expectedStoreGeneration=7;r.body.profile.profileHandle=88;break;
    case BS_CONTROL_SET_PRIORITY:
        r.expectedStoreGeneration=7;r.body.priority.profileHandle=88;r.body.priority.priority=10;break;
    case BS_CONTROL_RADIO:r.body.radio.state=BS_CONTROL_RADIO_ON;break;
    case BS_CONTROL_SAVE:
        r.expectedStoreGeneration=7;r.body.save.mode=BS_CONTROL_MODE_WPA2;
        r.body.save.ssidLength=4;memcpy(r.body.save.ssid,"test",4);
        r.body.save.secretLength=8;memcpy(r.body.save.secret,"password",8);break;
    case BS_CONTROL_REPLACE_SECRET:
        r.expectedStoreGeneration=7;r.body.replaceSecret.profileHandle=88;
        r.body.replaceSecret.secretLength=8;memcpy(r.body.replaceSecret.secret,"password",8);break;
    default:break;
    }
    assert(BSControlValidateRequest(&r,sizeof(r))==0);return r;
}
static xpc_object_t envelope(const void *bytes,size_t size) {
    xpc_object_t message=xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,bytes,size);return message;
}
static void submit(BSControlServer *s,struct TestPeer *p,const struct BSControlRequest *r) {
    xpc_object_t message=envelope(r,sizeof(*r));
    BSControlServerFixtureSubmit(s,p->identifier,message);xpc_release(message);
}
static struct BSControlReply getReply(struct TestPeer *p,uint32_t result,uint32_t op,uint64_t id) {
    waitFor(p->replied);pthread_mutex_lock(&p->lock);
    struct BSControlReply r=p->reply;pthread_mutex_unlock(&p->lock);
    assert(r.version==BS_CONTROL_VERSION && r.size==sizeof(r));
    assert(r.result==result && r.operation==op && r.requestId==id);return r;
}
static void advanceTime(struct Context *c) { atomic_fetch_add(&c->now,1000000000ULL); }
static void assertCounts(BSControlServer *s,unsigned peers,unsigned reads,unsigned mutations) {
    struct BSControlServerFixtureCounts n=BSControlServerFixtureCounts(s);
    assert(n.peers==peers && n.reads==reads && n.mutations==mutations);
}
static void successAndTypedHeaders(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    assert(BSControlServerStart(s)==-1); /* fixture cannot register a native service */
    struct TestPeer p;initPeer(&p,501);openPeer(s,&p);
    uint32_t operations[]={BS_CONTROL_STATUS,BS_CONTROL_LIST,BS_CONTROL_SCAN_RESULTS,
        BS_CONTROL_SCAN,BS_CONTROL_CONNECT,BS_CONTROL_DISCONNECT,BS_CONTROL_RADIO,
        BS_CONTROL_SET_PRIORITY,BS_CONTROL_SAVE,BS_CONTROL_FORGET,BS_CONTROL_REPLACE_SECRET};
    for(unsigned i=0;i<sizeof(operations)/sizeof(operations[0]);++i) {
        struct BSControlRequest r=request(operations[i],i+1);submit(s,&p,&r);
        struct BSControlReply reply=getReply(&p,BS_CONTROL_OK,r.operation,r.requestId);
        assert(reply.brokerEpoch==42 && reply.storeGeneration==7);
        if(r.operation==BS_CONTROL_STATUS)assert(reply.body.status.radioState==BS_CONTROL_RADIO_UNKNOWN);
        if(BSControlOperationIsMutation(r.operation))assert(reply.body.mutation.disposition==BS_CONTROL_COMMITTED_APPLIED);
        waitFor(c.completed);assertCounts(s,1,0,0);advanceTime(&c);
        BSSecretClear(&r,sizeof(r));
    }
    assert(atomic_load(&c.executions)==11 && atomic_load(&c.commits)==8);
    assert(atomic_load(&c.clearedRequests)>=22 && atomic_load(&c.clearedReplies)>=11);
    /* Out-of-range executor result is not emitted as an arbitrary enum/payload. */
    atomic_store(&c.invalidResult,1);
    struct BSControlRequest r=request(BS_CONTROL_STATUS,100);submit(s,&p,&r);
    struct BSControlReply reply=getReply(&p,BS_CONTROL_FAILED,r.operation,r.requestId);
    assert(allZero(&reply.body,sizeof(reply.body)));waitFor(c.completed);
    /* Malformed post-entry mutation output cannot become a false rollback. */
    unsigned before=atomic_load(&p.replies);r=request(BS_CONTROL_SAVE,101);submit(s,&p,&r);
    waitFor(c.completed);assertCounts(s,0,0,0);
    assert(atomic_load(&p.replies)==before && atomic_load(&c.commits)==9);
    BSSecretClear(&r,sizeof(r));finish(s,&c);destroyPeer(&p);
}
static void deniedAndUnavailable(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    struct TestPeer p;initPeer(&p,502);
    /* Unauthorized idle peers cannot consume slots, even without requests. */
    for(unsigned i=0;i<64;++i)assert(!BSControlServerFixtureOpen(s,&p));
    assertCounts(s,0,0,0);
    p.uid=(uid_t)-1;assert(!BSControlServerFixtureOpen(s,&p));
    /* Every request rechecks transport identity, not only initial admission. */
    for(uint32_t op=BS_CONTROL_STATUS;op<=BS_CONTROL_SCAN_RESULTS;++op) {
        p.uid=501;openPeer(s,&p);p.uid=502;
        struct BSControlRequest r=request(op,op);submit(s,&p,&r);
        assertCounts(s,0,0,0);
        assert(!atomic_load(&p.replies) && !atomic_load(&c.executions));
        BSSecretClear(&r,sizeof(r));
    }
    p.uid=501;
    const struct { uid_t uid;uint64_t generation;int available; } states[]={
        {0,11,1},{(uid_t)-1,12,1},{501,13,0},{501,0,1}};
    for(unsigned i=0;i<sizeof(states)/sizeof(states[0]);++i) {
        setConsole(&c,states[i].uid,states[i].generation,states[i].available);
        assert(!BSControlServerFixtureOpen(s,&p));assertCounts(s,0,0,0);
    }
    /* Policy root administration exception remains available without console. */
    p.uid=0;setConsole(&c,0,14,0);openPeer(s,&p);
    uint32_t rootOperations[]={BS_CONTROL_STATUS,BS_CONTROL_SAVE};
    for(unsigned i=0;i<2;++i) {
        struct BSControlRequest r=request(rootOperations[i],40+i);submit(s,&p,&r);
        (void)getReply(&p,BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);advanceTime(&c);
        BSSecretClear(&r,sizeof(r));
    }
    assert(atomic_load(&c.executions)==2 && atomic_load(&c.commits)==1);
    finish(s,&c);destroyPeer(&p);
}
static void idleConsolePeers(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    struct TestPeer peers[BS_CONTROL_SERVER_MAX_PEERS+1];
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS+1;++i)initPeer(&peers[i],501);
    peers[0].uid=0;
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i)openPeer(s,&peers[i]);
    setConsole(&c,502,11,1);BSControlServerFixtureConsoleChanged(s);
    assertCounts(s,1,0,0); /* root remains; idle old-console clients were closed */
    peers[16].uid=502;openPeer(s,&peers[16]);assertCounts(s,2,0,0);
    setConsole(&c,501,12,1);setConsole(&c,502,13,1);
    BSControlServerFixtureConsoleChanged(s);assertCounts(s,1,0,0);
    openPeer(s,&peers[16]);
    /* Acceptance also prunes stale sessions if notification work is delayed. */
    setConsole(&c,501,14,1);openPeer(s,&peers[1]);assertCounts(s,2,0,0);
    setConsole(&c,0,15,0);BSControlServerFixtureConsoleChanged(s);assertCounts(s,1,0,0);
    assert(!atomic_load(&c.executions));
    finish(s,&c);
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS+1;++i)destroyPeer(&peers[i]);
}
static void malformedEnvelopes(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    struct TestPeer p;initPeer(&p,501);openPeer(s,&p);
    struct BSControlRequest r=request(BS_CONTROL_SAVE,70);
    unsigned char oversized[BS_CONTROL_MAX_PACKET+1]={0};
    for(unsigned i=0;i<18;++i) {
        xpc_object_t message=xpc_dictionary_create(NULL,NULL,0);
        uint32_t op=0;uint64_t id=0;
        switch(i) {
        case 0:break; /* missing */
        case 1:xpc_dictionary_set_string(message,BS_CONTROL_REQUEST_KEY,"not data");break;
        case 2:xpc_dictionary_set_uint64(message,BS_CONTROL_REQUEST_KEY,1128);break;
        case 3:xpc_dictionary_set_bool(message,BS_CONTROL_REQUEST_KEY,true);break;
        case 4:{ xpc_object_t a=xpc_array_create(NULL,0);
            xpc_dictionary_set_value(message,BS_CONTROL_REQUEST_KEY,a);xpc_release(a);break; }
        case 5:xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&r,sizeof(r)-1);break;
        case 6:xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,oversized,sizeof(oversized));break;
        case 7:xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&r,sizeof(r));
            xpc_dictionary_set_uint64(message,"uid",501);break; /* strict envelope, no packet identity */
        case 8:xpc_dictionary_set_data(message,"unknown",&r,sizeof(r));break;
        case 9:{ struct BSControlRequest q=r;q.flags=1;
            xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&q,sizeof(q));
            op=q.operation;id=q.requestId;BSSecretClear(&q,sizeof(q));break; }
        case 10:{ struct BSControlRequest q=r;q.body.save.reserved1=1;
            xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&q,sizeof(q));
            op=q.operation;id=q.requestId;BSSecretClear(&q,sizeof(q));break; }
        case 11:{ struct BSControlRequest q=request(BS_CONTROL_STATUS,71);q.body.read.reserved=1;
            xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&q,sizeof(q));op=q.operation;id=q.requestId;break; }
        case 12:{ struct BSControlRequest q=request(BS_CONTROL_RADIO,72);q.body.radio.state=BS_CONTROL_RADIO_UNKNOWN;
            xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&q,sizeof(q));op=q.operation;id=q.requestId;break; }
        default:{ struct BSControlRequest q=r;
            if(i==13)q.version=1;
            if(i==14)--q.size;
            if(i==15)q.requestId=0;
            if(i==16)q.operation=999;
            if(i==17)q.body.save.reserved0[2]=1;
            xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,&q,sizeof(q));
            op=q.operation;id=q.requestId;BSSecretClear(&q,sizeof(q));break; }
        }
        BSControlServerFixtureSubmit(s,p.identifier,message);xpc_release(message);
        struct BSControlReply reply=getReply(&p,BS_CONTROL_INVALID,op,id);
        assert(allZero(&reply.body,sizeof(reply.body)));advanceTime(&c);
    }
    /* Transport identity is now checked before allocating/using a peer slot,
     * but malformed application data still never reaches the executor. */
    assert(atomic_load(&c.identityCalls)>0 && atomic_load(&c.executions)==0);
    /* Non-dictionaries and an unavailable reply route close, never execute. */
    xpc_object_t nonDictionary=xpc_array_create(NULL,0);
    BSControlServerFixtureSubmit(s,p.identifier,nonDictionary);xpc_release(nonDictionary);
    assertCounts(s,0,0,0);openPeer(s,&p);atomic_store(&c.noRoute,1);submit(s,&p,&r);
    assertCounts(s,0,0,0);assert(atomic_load(&c.executions)==0);
    BSSecretClear(&r,sizeof(r));finish(s,&c);destroyPeer(&p);
}
static void consoleGenerationChanges(void) {
    /* Exercise read and mutating snapshots, including a committed result that
     * becomes stale before release. A lost mutation reply is outcome UNKNOWN. */
    for(unsigned mode=0;mode<5;++mode) {
        struct Context c;initContext(&c);BSControlServer *s=create(&c);
        struct TestPeer p;initPeer(&p,mode==4?0:501);openPeer(s,&p);
        uint32_t op=mode==0?BS_CONTROL_STATUS:BS_CONTROL_SAVE;
        if(mode==2)atomic_store(&c.postCommitHold,1);else atomic_store(&c.hold,1);
        struct BSControlRequest r=request(op,80+mode);submit(s,&p,&r);
        /* Destroy our request and inbound object before the callback continues. */
        BSSecretClear(&r,sizeof(r));waitFor(c.entered);
        if(mode==2)waitFor(c.committed);
        if(mode==3)setConsole(&c,502,11,1);
        else if(mode==4)setConsole(&c,0,11,0);
        else {
            setConsole(&c,502,11,1);setConsole(&c,501,12,1); /* same UID, new session */
        }
        if(mode==2)dispatch_semaphore_signal(c.postCommitGate);else dispatch_semaphore_signal(c.gate);
        waitFor(c.completed);assertCounts(s,0,0,0);
        assert(atomic_load(&p.replies)==0); /* no stale private payload or false rollback */
        if(mode==2)assert(atomic_load(&c.commits)==1);
        else {
            assert(atomic_load(&c.commits)==0);
            assert(atomic_load(&c.lastValidation)!=BS_CONTROL_OK);
        }
        assert(atomic_load(&c.clearedReplies)>=1);
        finish(s,&c);destroyPeer(&p);
    }
    /* A console change before executor entry never calls the executor. */
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    struct TestPeer p;initPeer(&p,501);openPeer(s,&p);BSControlServerFixturePauseExecutor(s,1);
    struct BSControlRequest r=request(BS_CONTROL_SAVE,89);submit(s,&p,&r);
    setConsole(&c,501,12,1);BSControlServerFixturePauseExecutor(s,0);waitFor(c.completed);
    assert(atomic_load(&c.executions)==0 && atomic_load(&p.replies)==0);assertCounts(s,0,0,0);
    BSSecretClear(&r,sizeof(r));finish(s,&c);destroyPeer(&p);
}
static void peerAndRateLimits(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    struct TestPeer peers[BS_CONTROL_SERVER_MAX_PEERS+1];
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS+1;++i)initPeer(&peers[i],501);
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS;++i)openPeer(s,&peers[i]);
    assert(BSControlServerFixtureOpen(s,&peers[BS_CONTROL_SERVER_MAX_PEERS])==0);
    assertCounts(s,BS_CONTROL_SERVER_MAX_PEERS,0,0);
    BSControlServerFixtureClose(s,peers[1].identifier);
    openPeer(s,&peers[BS_CONTROL_SERVER_MAX_PEERS]);assertCounts(s,BS_CONTROL_SERVER_MAX_PEERS,0,0);
    for(unsigned i=0;i<BS_CONTROL_SERVER_RATE_BURST;++i) {
        struct BSControlRequest r=request(BS_CONTROL_STATUS,100+i);submit(s,&peers[0],&r);
        (void)getReply(&peers[0],BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);
    }
    struct BSControlRequest r=request(BS_CONTROL_SAVE,120);submit(s,&peers[0],&r);
    assertCounts(s,BS_CONTROL_SERVER_MAX_PEERS-1,0,0);
    assert(atomic_load(&peers[0].replies)==BS_CONTROL_SERVER_RATE_BURST);
    assert(atomic_load(&c.executions)==BS_CONTROL_SERVER_RATE_BURST);
    /* No error amplification after exhaustion, even when more requests arrive. */
    for(unsigned i=0;i<32;++i)submit(s,&peers[0],&r);
    assert(atomic_load(&peers[0].replies)==BS_CONTROL_SERVER_RATE_BURST);
    /* Independent peer has its own budget. Use seven tokens, then the last
     * initial token just before refill, then exactly one newly refilled token. */
    for(unsigned i=0;i<BS_CONTROL_SERVER_RATE_BURST-1;++i) {
        submit(s,&peers[2],&r);(void)getReply(&peers[2],BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);
    }
    atomic_fetch_add(&c.now,BS_CONTROL_SERVER_RATE_INTERVAL_NS-1);submit(s,&peers[2],&r);
    (void)getReply(&peers[2],BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);
    atomic_fetch_add(&c.now,1);submit(s,&peers[2],&r);
    (void)getReply(&peers[2],BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);
    submit(s,&peers[2],&r);assertCounts(s,BS_CONTROL_SERVER_MAX_PEERS-2,0,0);
    assert(atomic_load(&peers[2].replies)==BS_CONTROL_SERVER_RATE_BURST+1);
    /* Malformed envelopes spend rate tokens too, then close with no extra
     * reply allocation instead of generating an unlimited INVALID stream. */
    advanceTime(&c);
    for(unsigned i=0;i<BS_CONTROL_SERVER_RATE_BURST;++i) {
        xpc_object_t message=xpc_dictionary_create(NULL,NULL,0);
        BSControlServerFixtureSubmit(s,peers[3].identifier,message);xpc_release(message);
        (void)getReply(&peers[3],BS_CONTROL_INVALID,0,0);
    }
    submit(s,&peers[3],&r);assertCounts(s,BS_CONTROL_SERVER_MAX_PEERS-3,0,0);
    assert(atomic_load(&peers[3].replies)==BS_CONTROL_SERVER_RATE_BURST);
    BSSecretClear(&r,sizeof(r));finish(s,&c);
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_PEERS+1;++i)destroyPeer(&peers[i]);
}
static uint64_t realNs(void) {
    struct timespec t;assert(clock_gettime(CLOCK_MONOTONIC,&t)==0);
    return (uint64_t)t.tv_sec*NSEC_PER_SEC+(uint64_t)t.tv_nsec;
}
static void stalledExecutorAndBacklogs(void) {
    struct Context c;initContext(&c);atomic_store(&c.hold,1);BSControlServer *s=create(&c);
    struct TestPeer peers[8];for(unsigned i=0;i<8;++i){initPeer(&peers[i],501);openPeer(s,&peers[i]);}
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_READS;++i) {
        struct BSControlRequest r=request(BS_CONTROL_STATUS,150+i);submit(s,&peers[i],&r);waitFor(c.entered);
    }
    assertCounts(s,8,4,0);
    struct BSControlRequest read=request(BS_CONTROL_LIST,160);submit(s,&peers[4],&read);
    (void)getReply(&peers[4],BS_CONTROL_BUSY,read.operation,read.requestId);
    /* A mutation need not wait behind reads, but a second mutation is BUSY,
     * never another queued credential-bearing callback. */
    struct BSControlRequest mutation=request(BS_CONTROL_SAVE,161);submit(s,&peers[4],&mutation);waitFor(c.entered);
    assertCounts(s,8,4,1);submit(s,&peers[5],&mutation);
    (void)getReply(&peers[5],BS_CONTROL_BUSY,mutation.operation,mutation.requestId);
    submit(s,&peers[4],&read);(void)getReply(&peers[4],BS_CONTROL_BUSY,read.operation,read.requestId);
    /* Disconnecting an executing peer does not free the global mutation gate. */
    BSControlServerFixtureClose(s,peers[4].identifier);assertCounts(s,7,4,1);
    submit(s,&peers[6],&mutation);(void)getReply(&peers[6],BS_CONTROL_BUSY,mutation.operation,mutation.requestId);
    openPeer(s,&peers[4]);assertCounts(s,8,4,1);
    assert(atomic_load(&c.executions)==5);
    unsigned repliesBefore=0;for(unsigned i=0;i<8;++i)repliesBefore+=atomic_load(&peers[i].replies);
    uint64_t start=realNs();BSControlServerStop(s);assert(realNs()-start<2*NSEC_PER_SEC);
    assertCounts(s,0,4,1);BSControlServerStop(s);
    assert(atomic_load(&c.releases)==0);BSControlServerRelease(s);
    assert(atomic_load(&c.releases)==0); /* stalled callbacks still own context */
    for(unsigned i=0;i<5;++i)dispatch_semaphore_signal(c.gate);
    waitFor(c.released);
    unsigned repliesAfter=0;for(unsigned i=0;i<8;++i)repliesAfter+=atomic_load(&peers[i].replies);
    assert(repliesBefore==repliesAfter && atomic_load(&c.commits)==0);
    assert(atomic_load(&c.clearedRequests)>=10 && atomic_load(&c.clearedReplies)>=5);
    BSSecretClear(&mutation,sizeof(mutation));destroyContext(&c);
    for(unsigned i=0;i<8;++i)destroyPeer(&peers[i]);
}
static void dispatchedBacklogLimits(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    BSControlServerFixturePauseExecutor(s,1);
    struct TestPeer peers[7];for(unsigned i=0;i<7;++i){initPeer(&peers[i],501);openPeer(s,&peers[i]);}
    struct BSControlRequest read=request(BS_CONTROL_STATUS,170);
    struct BSControlRequest mutation=request(BS_CONTROL_SAVE,171);
    for(unsigned i=0;i<BS_CONTROL_SERVER_MAX_READS;++i)submit(s,&peers[i],&read);
    submit(s,&peers[4],&read);(void)getReply(&peers[4],BS_CONTROL_BUSY,read.operation,read.requestId);
    submit(s,&peers[4],&mutation);
    submit(s,&peers[5],&mutation);(void)getReply(&peers[5],BS_CONTROL_BUSY,mutation.operation,mutation.requestId);
    submit(s,&peers[0],&mutation);(void)getReply(&peers[0],BS_CONTROL_BUSY,mutation.operation,mutation.requestId);
    assertCounts(s,7,4,1);assert(atomic_load(&c.executions)==0);
    /* Closing a queued peer clears its copy but holds its read budget until
     * its dispatched completion drains; no replacement backlog can accumulate. */
    unsigned before=atomic_load(&c.clearedRequests);
    BSControlServerFixtureClose(s,peers[0].identifier);
    assert(atomic_load(&c.clearedRequests)==before+1);
    submit(s,&peers[6],&read);(void)getReply(&peers[6],BS_CONTROL_BUSY,read.operation,read.requestId);
    assertCounts(s,6,4,1);BSControlServerStop(s);
    for(unsigned i=0;i<5;++i)waitFor(c.completed);
    assertCounts(s,0,0,0);assert(atomic_load(&c.executions)==0);
    BSSecretClear(&mutation,sizeof(mutation));finish(s,&c);
    for(unsigned i=0;i<7;++i)destroyPeer(&peers[i]);
}
static void queuedCancellationAndWorkerStop(void) {
    for(unsigned mode=0;mode<2;++mode) {
        struct Context c;initContext(&c);BSControlServer *s=create(&c);
        struct TestPeer p;initPeer(&p,501);openPeer(s,&p);
        struct BSControlRequest r=request(BS_CONTROL_REPLACE_SECRET,180+mode);
        if(mode==0)BSControlServerFixturePauseExecutor(s,1);
        else atomic_store(&c.stopInExecutor,1);
        submit(s,&p,&r);BSSecretClear(&r,sizeof(r));
        if(mode==0)BSControlServerStop(s);
        waitFor(c.completed);assertCounts(s,0,0,0);
        assert(atomic_load(&p.replies)==0 && atomic_load(&c.commits)==0);
        assert(atomic_load(&c.executions)==mode);
        assert(atomic_load(&c.clearedRequests)>=2);
        finish(s,&c);destroyPeer(&p);
    }
}
static void stalledFreshConsoleProvider(void) {
    struct Context c;initContext(&c);atomic_store(&c.holdRefresh,1);
    BSControlServer *s=create(&c);struct TestPeer peers[3];
    for(unsigned i=0;i<3;++i){initPeer(&peers[i],501);openPeer(s,&peers[i]);}
    /* The transport's admission/pre-execute checks use the cached console;
     * the first fresh sample is the executor's own commit-time revalidation. */
    struct BSControlRequest r=request(BS_CONTROL_STATUS,185);submit(s,&peers[0],&r);
    waitFor(c.refreshEntered); /* fresh console queue now blocked, not admission */
    r=request(BS_CONTROL_SAVE,186);submit(s,&peers[1],&r);
    assertCounts(s,3,1,1);
    {unsigned n=atomic_load(&c.executions);assert(n>=1 && n<=2);}
    xpc_object_t malformed=xpc_dictionary_create(NULL,NULL,0);
    BSControlServerFixtureSubmit(s,peers[2].identifier,malformed);xpc_release(malformed);
    (void)getReply(&peers[2],BS_CONTROL_INVALID,0,0); /* admission remains responsive */
    uint64_t start=realNs();BSControlServerStop(s);assert(realNs()-start<2*NSEC_PER_SEC);
    BSControlServerRelease(s);assert(atomic_load(&c.releases)==0);
    atomic_store(&c.holdRefresh,0);dispatch_semaphore_signal(c.refreshGate);
    waitFor(c.released);
    /* Executors blocked in the stalled fresh sample see Stop: nothing commits. */
    assert(atomic_load(&c.executions)<=2 && atomic_load(&c.commits)==0);
    assert(atomic_load(&peers[0].replies)==0 && atomic_load(&peers[1].replies)==0);
    BSSecretClear(&r,sizeof(r));destroyContext(&c);
    for(unsigned i=0;i<3;++i)destroyPeer(&peers[i]);
}
static void omittedExecutorOutcome(void) {
    struct Context c;initContext(&c);atomic_store(&c.omitResult,1);
    BSControlServer *s=create(&c);struct TestPeer p;initPeer(&p,501);openPeer(s,&p);
    struct BSControlRequest r=request(BS_CONTROL_STATUS,190);submit(s,&p,&r);
    struct BSControlReply reply=getReply(&p,BS_CONTROL_FAILED,r.operation,r.requestId);
    assert(allZero(&reply.body,sizeof(reply.body)));waitFor(c.completed);
    r=request(BS_CONTROL_SAVE,191);submit(s,&p,&r);waitFor(c.completed);
    assertCounts(s,0,0,0);assert(atomic_load(&p.replies)==1 && atomic_load(&c.commits)==1);
    BSSecretClear(&r,sizeof(r));finish(s,&c);destroyPeer(&p);
}
static void configurationAndNativeConstruction(void) {
    assert(!BSControlServerCreate(NULL));
    struct Context c;initContext(&c);struct BSControlServerConfig conf=config(&c);
    conf.execute=NULL;assert(!BSControlServerCreate(&conf));
    conf=config(&c);conf.retainContext=NULL;assert(!BSControlServerCreate(&conf));
    conf=config(&c);conf.releaseContext=NULL;assert(!BSControlServerCreate(&conf));
    conf=config(&c);conf.retainContext=NULL;conf.releaseContext=NULL;
    assert(!BSControlServerCreate(&conf));
    conf=config(&c);BSControlServer *s=BSControlServerCreate(&conf);assert(s);
    BSControlServerRetain(s);BSControlServerRelease(s);
    BSControlServerStop(s);assert(BSControlServerStart(s)==-1);
    BSControlServerRelease(s);waitFor(c.released);destroyContext(&c);
}
/* The broker starts at boot, before anyone logs in, and must serve the
 * console user from the first request after login, without a restart, even
 * when the console notification is lost or reports a transient state. */
static void bootBeforeLogin(void) {
    struct Context c;initContext(&c);setSample(&c,1,0,"loginwindow");
    BSControlServer *s=createSampled(&c);
    struct BSControlServerFixture both={&c,trustedEuid,console,clockNs,makeReply,sendReply,NULL,NULL,NULL,sampler};
    struct BSControlServerConfig conf=config(&c);
    assert(!BSControlServerFixtureCreate(&conf,&both)); /* exactly one console source */
    struct TestPeer p;initPeer(&p,501);
    struct BSControlRequest status=request(BS_CONTROL_STATUS,1);
    xpc_object_t message=envelope(&status,sizeof(status));
    /* 1. Login window: a typed UNAVAILABLE refusal (epoch 0, empty body), no slot. */
    assert(!BSControlServerFixtureAccept(s,&p,message));
    struct BSControlReply r=getReply(&p,BS_CONTROL_UNAVAILABLE,BS_CONTROL_STATUS,1);
    assert(!r.brokerEpoch && !r.storeGeneration && allZero(&r.body,sizeof(r.body)));
    assertCounts(s,0,0,0);
    /* 2. Login, but the notification never arrives: the next connection
     * re-samples and is admitted; its first request succeeds. */
    setSample(&c,1,501,"alice");advanceTime(&c);
    unsigned before=atomic_load(&c.samples);
    p.identifier=BSControlServerFixtureAccept(s,&p,message);
    assert(p.identifier && atomic_load(&c.samples)==before+1);
    BSControlServerFixtureSubmit(s,p.identifier,message);
    getReply(&p,BS_CONTROL_OK,BS_CONTROL_STATUS,1);waitFor(c.completed);
    assertCounts(s,1,0,0);
    /* 3. Another user (fast user switching): typed DENIED, no slot. */
    struct TestPeer q;initPeer(&q,502);advanceTime(&c);
    assert(!BSControlServerFixtureAccept(s,&q,message));
    getReply(&q,BS_CONTROL_DENIED,BS_CONTROL_STATUS,1);assertCounts(s,1,0,0);
    /* 4. Logout notification: the admitted peer is pruned; the console record
     * disappears entirely; a login notification restores service. */
    setSample(&c,0,0,"");BSControlServerFixtureConsoleNotify(s);assertCounts(s,0,0,0);
    advanceTime(&c);
    struct TestPeer again;initPeer(&again,501);
    assert(!BSControlServerFixtureAccept(s,&again,message));
    getReply(&again,BS_CONTROL_UNAVAILABLE,BS_CONTROL_STATUS,1);
    setSample(&c,1,501,"alice");BSControlServerFixtureConsoleNotify(s);
    before=atomic_load(&c.samples);
    again.identifier=BSControlServerFixtureAccept(s,&again,message);
    assert(again.identifier && atomic_load(&c.samples)==before); /* cache already current */
    BSControlServerFixtureSubmit(s,again.identifier,message);
    getReply(&again,BS_CONTROL_OK,BS_CONTROL_STATUS,1);waitFor(c.completed);
    /* 5. A notification sampled during a transient state (loginwindow while
     * the screen locks, say) leaves no console cached; a later connection
     * heals it without any further notification. */
    setSample(&c,1,0,"loginwindow");BSControlServerFixtureConsoleNotify(s);
    setSample(&c,1,501,"alice");advanceTime(&c);
    struct TestPeer late;initPeer(&late,501);
    late.identifier=BSControlServerFixtureAccept(s,&late,message);assert(late.identifier);
    BSControlServerFixtureSubmit(s,late.identifier,message);
    getReply(&late,BS_CONTROL_OK,BS_CONTROL_STATUS,1);waitFor(c.completed);
    /* 6. Root needs no console; a malformed first message gets no reply. */
    setSample(&c,0,0,"");BSControlServerFixtureConsoleNotify(s);
    struct TestPeer root;initPeer(&root,0);
    assert(BSControlServerFixtureAccept(s,&root,message));
    struct TestPeer odd;initPeer(&odd,501);advanceTime(&c);
    xpc_object_t truncated=envelope(&status,sizeof(status)-1);
    assert(!BSControlServerFixtureAccept(s,&odd,truncated) && !atomic_load(&odd.replies));
    xpc_release(truncated);xpc_release(message);
    finish(s,&c);
    destroyPeer(&p);destroyPeer(&q);destroyPeer(&again);destroyPeer(&late);destroyPeer(&root);destroyPeer(&odd);
}
/* Exactly one fresh console sample per request: a mutation's comes from the
 * executor's commit-time revalidation (this fixture executor also samples
 * for reads), a read's from the transport before payload release. */
static void oneFreshSamplePerRequest(void) {
    struct Context c;initContext(&c);BSControlServer *s=create(&c);
    struct TestPeer p;initPeer(&p,501);openPeer(s,&p);
    struct BSControlRequest r=request(BS_CONTROL_SAVE,190);submit(s,&p,&r);
    (void)getReply(&p,BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);advanceTime(&c);
    assert(atomic_load(&c.freshSamples)==1 && atomic_load(&c.commits)==1);
    r=request(BS_CONTROL_STATUS,191);submit(s,&p,&r);
    (void)getReply(&p,BS_CONTROL_OK,r.operation,r.requestId);waitFor(c.completed);
    assert(atomic_load(&c.freshSamples)==3);
    BSSecretClear(&r,sizeof(r));finish(s,&c);destroyPeer(&p);
}
int main(void) {
    configurationAndNativeConstruction();successAndTypedHeaders();deniedAndUnavailable();
    malformedEnvelopes();consoleGenerationChanges();idleConsolePeers();peerAndRateLimits();
    stalledExecutorAndBacklogs();dispatchedBacklogLimits();
    queuedCancellationAndWorkerStop();stalledFreshConsoleProvider();omittedExecutorOutcome();
    bootBeforeLogin();oneFreshSamplePerRequest();
    puts("ControlServerTests: ok (host XPC fixtures; native registration/identity/console untested)");
    return 0;
}
