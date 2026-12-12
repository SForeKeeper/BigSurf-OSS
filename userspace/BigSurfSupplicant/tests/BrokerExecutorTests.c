/* SPDX-License-Identifier: BSD-3-Clause */
/* Host-only executor tests: real ControlServer host fixture (real XPC
 * objects, trusted console/EUID callbacks), real ProfileStore on an owned
 * temporary directory, and an injected supplicant-control/driver/lifecycle
 * backend. No root, launchd, Mach registration, supplicant or radio.
 * Usage: BrokerExecutorTests <owned-private-fixture-directory> */
#include "../BrokerExecutor.h"
#include "SupplicantABI.h"
#include "ControlServerFixture.h"
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static _Atomic unsigned checks;
#define CHECK(x) do { atomic_fetch_add(&checks,1); if(!(x)) { \
    fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#x); abort(); } } while(0)

static const char *fixtureBase;
static const char secretA[]="correct-horse-battery";
static const char secretB[]="second-secret-value-9";
static const char secretC[]="third-secret-value-77";

/* ---------------- fake backend ---------------- */

#define MAX_CALLS 256
#define MAX_BSS 140
struct Fake {
    pthread_mutex_t lock;
    char written[BS_SERVICE_CONFIG_MAX], applied[BS_SERVICE_CONFIG_MAX];
    unsigned writes, writeFail;
    enum BSControlMutation calls[MAX_CALLS]; uint32_t ids[MAX_CALLS]; unsigned callCount;
    enum BSControlOutcome next[16]; /* per mutation op, one-shot; 0 = ACCEPTED */
    struct BSControlStatus status; enum BSControlOutcome statusOutcome;
    unsigned observeFail; struct BSBrokerDriverObservation kernel;
    /* radio simulation: kernel result of RADIO_DISABLE/ENABLE */
    uint32_t radioAfterState; int radioIgnore;
    enum BSBrokerChildState child; unsigned respawns, respawnFail;
    /* lease-loss replacement: calls by kind, one-shot failure */
    unsigned replaced, stopped, replaceFail; uint32_t replaceError;
    unsigned bssCount; enum BSControlOutcome bssFailAt; unsigned bssFailIndex;
    uint64_t clock;
    /* blocking hooks */
    dispatch_semaphore_t entered, gate; _Atomic int holdReconfigure;
    void (*inMap)(void *); void *inMapContext;
    _Atomic unsigned concurrentReads, maxConcurrentReads;
};
static struct Fake fake;

static void fakeLock(void) { CHECK(!pthread_mutex_lock(&fake.lock)); }
static void fakeUnlock(void) { CHECK(!pthread_mutex_unlock(&fake.lock)); }
static unsigned countOf(enum BSControlMutation op) {
    fakeLock();unsigned n=0;for(unsigned i=0;i<fake.callCount;++i)if(fake.calls[i]==op)++n;fakeUnlock();return n;
}
static enum BSControlOutcome fMutate(void *c,enum BSControlMutation op,uint32_t id) {
    (void)c;
    if(op==BS_WPA_RECONFIGURE && atomic_load(&fake.holdReconfigure)) {
        dispatch_semaphore_signal(fake.entered);
        CHECK(!dispatch_semaphore_wait(fake.gate,dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC)));
    }
    fakeLock();
    CHECK(fake.callCount<MAX_CALLS);
    fake.calls[fake.callCount]=op;fake.ids[fake.callCount++]=id;
    enum BSControlOutcome o=fake.next[op]?fake.next[op]:BS_WPA_ACCEPTED;fake.next[op]=0;
    if(op==BS_WPA_RECONFIGURE && o==BS_WPA_ACCEPTED)memcpy(fake.applied,fake.written,sizeof(fake.applied));
    if((op==BS_WPA_RADIO_DISABLE || op==BS_WPA_RADIO_ENABLE) && !fake.radioIgnore) {
        fake.kernel.radioIntent=op==BS_WPA_RADIO_DISABLE?BS_SUPPLICANT_RADIO_INTENT_OFF:BS_SUPPLICANT_RADIO_INTENT_ON;
        fake.kernel.radioState=fake.radioAfterState?fake.radioAfterState:
            (op==BS_WPA_RADIO_DISABLE?BS_SUPPLICANT_RADIO_STATE_OFF:BS_SUPPLICANT_RADIO_STATE_ON);
    }
    fakeUnlock();
    return o;
}
static enum BSControlOutcome fStatus(void *c,struct BSControlStatus *s) {
    (void)c;
    unsigned now=atomic_fetch_add(&fake.concurrentReads,1)+1,max=atomic_load(&fake.maxConcurrentReads);
    while(now>max && !atomic_compare_exchange_weak(&fake.maxConcurrentReads,&max,now)){}
    usleep(2000);
    fakeLock();*s=fake.status;enum BSControlOutcome o=fake.statusOutcome?fake.statusOutcome:BS_WPA_ACCEPTED;fakeUnlock();
    atomic_fetch_sub(&fake.concurrentReads,1);
    if(o!=BS_WPA_ACCEPTED)memset(s,0,sizeof(*s));
    return o;
}
/* Network IDs follow id_str order in the last configuration RECONFIGURE (or
 * the initial load) accepted, as upstream numbers networks on reload. */
static enum BSControlOutcome fMap(void *c,struct BSControlNetworkMap *m) {
    (void)c;memset(m,0,sizeof(*m));
    if(fake.inMap)fake.inMap(fake.inMapContext);
    fakeLock();
    const char *p=fake.applied;
    while((p=strstr(p,"id_str=\""))) {
        p+=8;const char *end=strchr(p,'"');CHECK(end && end-p<=64);
        struct BSControlNetworkMapEntry *e=m->entries+m->count;
        e->id=m->count;e->hasIdString=1;memcpy(e->idString,p,(size_t)(end-p));++m->count;p=end;
    }
    fakeUnlock();
    return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome fBss(void *c,int first,uint32_t previous,struct BSControlBss *b) {
    (void)c;memset(b,0,sizeof(*b));
    fakeLock();
    unsigned index=first?0:previous+1-100;
    enum BSControlOutcome o=BS_WPA_ACCEPTED;
    if(fake.bssFailAt && index==fake.bssFailIndex)o=fake.bssFailAt;
    else if(index>=fake.bssCount)o=BS_WPA_END;
    else {
        b->id=100+index;b->bssid[0]=2;b->bssid[5]=(uint8_t)index;b->hasFrequency=1;b->frequency=5180;
        b->hasLevel=1;b->level=-40-(int32_t)index;b->hasSsid=1;b->ssidLength=4;memcpy(b->ssid,"ap\0x",4);
        snprintf(b->flags,sizeof(b->flags),index%2?"[WPA2-PSK-CCMP][ESS]":"[ESS]");
    }
    fakeUnlock();return o;
}
static int fObserve(void *c,struct BSBrokerDriverObservation *o) {
    (void)c;fakeLock();int fail=fake.observeFail;*o=fake.kernel;fakeUnlock();
    if(fail)memset(o,0,sizeof(*o));
    return fail?-1:0;
}
static enum BSBrokerChildState fChild(void *c) { (void)c;fakeLock();enum BSBrokerChildState s=fake.child;fakeUnlock();return s; }
static int fRespawn(void *c) {
    (void)c;fakeLock();int fail=fake.respawnFail;
    if(!fail){++fake.respawns;fake.child=BS_BROKER_CHILD_RUNNING;memcpy(fake.applied,fake.written,sizeof(fake.applied));}
    fakeUnlock();return fail?-1:0;
}
static int fWrite(void *c,const char *text) {
    (void)c;
    CHECK(!strstr(text,secretA) && !strstr(text,secretB) && !strstr(text,secretC));
    fakeLock();int fail=fake.writeFail;
    if(!fail){CHECK(strlen(text)<sizeof(fake.written));strcpy(fake.written,text);++fake.writes;}
    fakeUnlock();return fail?-1:0;
}
static int fReplace(void *c,int respawn,uint32_t error,const struct BSBrokerDriverObservation *k) {
    (void)c;CHECK(k && (error==BS_CONTROL_ERROR_DRIVER_LEASE_LOST || error==BS_CONTROL_ERROR_DRIVER_FAILED));
    fakeLock();int fail=fake.replaceFail;fake.replaceFail=0;
    CHECK(fake.child==BS_BROKER_CHILD_RUNNING);
    if(!fail) {
        fake.replaceError=error;
        /* The daemon's replacement: stop, reap, one fresh child (re-reads the
         * written configuration). A stop leaves it reaped. */
        if(respawn){++fake.replaced;memcpy(fake.applied,fake.written,sizeof(fake.applied));}
        else {++fake.stopped;fake.child=BS_BROKER_CHILD_EXITED;}
    }
    fakeUnlock();return fail?-1:0;
}
static uint64_t fClock(void *c) { (void)c;fakeLock();uint64_t v=fake.clock+=1000000ULL;fakeUnlock();return v; }
static _Atomic unsigned backendReleased;
static void fRelease(void *c) { (void)c;atomic_fetch_add(&backendReleased,1); }

static void resetFake(void) {
    if(fake.entered){dispatch_release(fake.entered);dispatch_release(fake.gate);pthread_mutex_destroy(&fake.lock);}
    memset(&fake,0,sizeof(fake));CHECK(!pthread_mutex_init(&fake.lock,NULL));
    fake.entered=dispatch_semaphore_create(0);fake.gate=dispatch_semaphore_create(0);
    fake.child=BS_BROKER_CHILD_RUNNING;fake.clock=5000000000ULL;
    fake.kernel.capabilities=BS_SUPPLICANT_CAP_SCAN_REQUEST;fake.kernel.generation=7;
    fake.status.state=BS_CONTROL_STATE_DISCONNECTED;
}

/* ---------------- console / server fixture ---------------- */

struct Console { pthread_mutex_t lock; uid_t uid; uint64_t generation; int available; };
static struct Console console={PTHREAD_MUTEX_INITIALIZER,501,10,1};
static int consoleLookup(void *c,uid_t *uid,uint64_t *generation) {
    (void)c;pthread_mutex_lock(&console.lock);*uid=console.uid;*generation=console.generation;
    int a=console.available;pthread_mutex_unlock(&console.lock);return a?0:-1;
}
static void bumpConsole(void *c) { (void)c;pthread_mutex_lock(&console.lock);++console.generation;pthread_mutex_unlock(&console.lock); }
static _Atomic uint64_t serverClock=1000000000ULL;
struct Peer { uid_t uid; uint64_t id; pthread_mutex_t lock; struct BSControlReply reply; _Atomic unsigned replies; dispatch_semaphore_t replied; };
static uid_t fxEuid(void *c,void *peer) { (void)c;return ((struct Peer *)peer)->uid; }
static uint64_t fxClock(void *c) { (void)c;return atomic_load(&serverClock); }
static xpc_object_t fxMakeReply(void *c,xpc_object_t inbound) { (void)c;(void)inbound;return xpc_dictionary_create(NULL,NULL,0); }
static void fxSend(void *c,void *peer,xpc_object_t route) {
    (void)c;struct Peer *p=peer;
    xpc_object_t data=xpc_dictionary_get_value(route,BS_CONTROL_REPLY_KEY);
    CHECK(data && xpc_data_get_length(data)==sizeof(p->reply));
    pthread_mutex_lock(&p->lock);memcpy(&p->reply,xpc_data_get_bytes_ptr(data),sizeof(p->reply));pthread_mutex_unlock(&p->lock);
    atomic_fetch_add(&p->replies,1);dispatch_semaphore_signal(p->replied);
}
static dispatch_semaphore_t completedSemaphore;
static void fxCompleted(void *c) { (void)c;dispatch_semaphore_signal(completedSemaphore); }
static void fxCleared(void *c,const void *bytes,size_t length) {
    (void)c;const unsigned char *b=bytes;unsigned nonzero=0;for(size_t i=0;i<length;++i)nonzero|=b[i];
    CHECK(!nonzero);
}

/* ---------------- broker instance ---------------- */

struct Broker {
    char root[128];
    BSBrokerExecutor *executor;
    BSControlServer *server;
    int credentials;
};
static _Atomic int faultMode; /* BSProfileBoundary to fail, or negative: bump console at -mode */
static int storeFault(void *c,enum BSProfileBoundary point) {
    (void)c;int mode=atomic_load(&faultMode);
    if(mode<0 && (int)point==-mode){bumpConsole(NULL);return 0;}
    return mode>0 && (int)point==mode;
}
static unsigned credentialFiles(const struct Broker *b) {
    int fd=openat(b->credentials,".",O_RDONLY|O_DIRECTORY|O_CLOEXEC);CHECK(fd>=0);
    DIR *d=fdopendir(fd);CHECK(d);unsigned n=0;struct dirent *e;
    while((e=readdir(d)))if(e->d_name[0]!='.')++n;
    closedir(d);return n;
}
/* A fresh root (initialize) or a restart of the broker on an existing one. */
static void startBrokerAt(struct Broker *b,const char *existing) {
    static unsigned serial;
    memset(b,0,sizeof(*b));
    char path[160];
    if(existing)snprintf(b->root,sizeof(b->root),"%s",existing);
    else {
        snprintf(b->root,sizeof(b->root),"%s/bx%02u",fixtureBase,++serial);
        CHECK(!mkdir(b->root,0700) && !chmod(b->root,0700));
        snprintf(path,sizeof(path),"%s/credentials",b->root);CHECK(!mkdir(path,0700));
    }
    snprintf(path,sizeof(path),"%s/credentials",b->root);
    struct BSProfileStore store;CHECK(BSProfileStoreOpen(b->root,&store)==BS_PROFILE_OK);
    if(!existing) {
        struct BSProfileChange init={.kind=BS_PROFILE_INITIALIZE};struct BSProfileOutcome o;
        CHECK(BSProfileStoreApply(&store,&init,NULL,NULL,&o)==BS_PROFILE_OK && o.generation==1);
    }
    struct BSProfileDocument d;CHECK(BSProfileStoreLoad(&store,&d)==BS_PROFILE_OK && (existing || d.generation==1));
    BSProfileStoreSetFault(&store,storeFault,NULL);
    b->credentials=BSSecretOpen(path);CHECK(b->credentials>=0);
    char text[BS_SERVICE_CONFIG_MAX];CHECK(!BSProfileRender(&d,b->root,0,text,sizeof(text)));
    strcpy(fake.applied,text);strcpy(fake.written,text);
    struct BSBrokerBackend backend={NULL,fMutate,fStatus,fMap,fBss,fObserve,fChild,fRespawn,fWrite,fClock,fRelease,fReplace};
    unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES];CHECK(BSProfileStoreHandleKey(&store,key)==BS_PROFILE_OK);
    b->executor=BSBrokerExecutorCreate(b->root,&store,&d,key,&backend);
    CHECK(b->executor && store.lock==-1 && BSBrokerExecutorEpoch(b->executor));
    struct BSControlServerConfig config={BSBrokerExecute,b->executor,BSBrokerExecutorRetain,BSBrokerExecutorRelease};
    struct BSControlServerFixture fixture={NULL,fxEuid,consoleLookup,fxClock,fxMakeReply,fxSend,fxCleared,fxCompleted,NULL,NULL};
    b->server=BSControlServerFixtureCreate(&config,&fixture);CHECK(b->server);
}
static void startBroker(struct Broker *b) { startBrokerAt(b,NULL); }
static void stopBroker(struct Broker *b) {
    unsigned before=atomic_load(&backendReleased);
    BSControlServerStop(b->server);BSControlServerRelease(b->server);BSBrokerExecutorRelease(b->executor);
    for(unsigned i=0;i<500 && atomic_load(&backendReleased)==before;++i)usleep(2000);
    CHECK(atomic_load(&backendReleased)==before+1);
    close(b->credentials);
}

static struct BSControlRequest request(const struct Broker *b,uint32_t op,uint64_t generation) {
    static _Atomic uint64_t ids=1;
    struct BSControlRequest r;memset(&r,0,sizeof(r));
    r.version=BS_CONTROL_VERSION;r.size=sizeof(r);r.operation=op;r.requestId=atomic_fetch_add(&ids,1);
    r.brokerEpoch=BSBrokerExecutorEpoch(b->executor);
    if(op==BS_CONTROL_CONNECT || op==BS_CONTROL_SET_PRIORITY || op==BS_CONTROL_SAVE ||
       op==BS_CONTROL_FORGET || op==BS_CONTROL_REPLACE_SECRET)r.expectedStoreGeneration=generation;
    return r;
}
static int containsSecret(const void *bytes,size_t length) {
    const char *secrets[]={secretA,secretB,secretC};
    for(unsigned s=0;s<3;++s) {
        size_t n=strlen(secrets[s]);
        for(size_t i=0;i+n<=length;++i)if(!memcmp((const char *)bytes+i,secrets[s],n))return 1;
    }
    return 0;
}
/* Direct executor call, exactly as ControlServer's worker makes it. */
static struct BSControlReply call(struct Broker *b,const struct BSControlRequest *r,uid_t peer) {
    CHECK(BSControlValidateRequest(r,sizeof(*r))==0);
    struct BSControlAuthorization a;
    CHECK(BSControlAuthorize(peer,r->operation,consoleLookup,NULL,&a)==BS_CONTROL_OK);
    struct BSControlReply reply;memset(&reply,0,sizeof(reply));reply.result=UINT32_MAX;
    BSBrokerExecute(b->executor,b->server,r,&a,&reply);
    CHECK(reply.result<=BS_CONTROL_OUTCOME_UNKNOWN);
    CHECK(reply.brokerEpoch==BSBrokerExecutorEpoch(b->executor));
    CHECK(!reply.version && !reply.size && !reply.operation && !reply.requestId); /* transport owns them */
    CHECK(!containsSecret(&reply,sizeof(reply)));
    if(r->operation==BS_CONTROL_STATUS) {
        CHECK(!reply.body.status.reserved0[0] && !reply.body.status.reserved0[1]);
        for(unsigned i=0;i<7;++i)CHECK(!reply.body.status.reserved1[i]);
    } else if(r->operation==BS_CONTROL_LIST) {
        CHECK(!reply.body.list.reserved);
        for(unsigned i=0;i<BS_CONTROL_MAX_PROFILES;++i) {
            CHECK(!reply.body.list.entries[i].reservedTail);
            for(unsigned j=0;j<7;++j)CHECK(!reply.body.list.entries[i].reserved[j]);
            if(i>=reply.body.list.count)CHECK(!reply.body.list.entries[i].profileHandle);
        }
    } else if(r->operation==BS_CONTROL_SCAN_RESULTS) {
        CHECK(!reply.body.scan.reserved);
    } else CHECK(!reply.body.mutation.reserved);
    return reply;
}
static struct BSControlReply status(struct Broker *b) {
    struct BSControlRequest r=request(b,BS_CONTROL_STATUS,0);r.brokerEpoch=0;return call(b,&r,501);
}
static struct BSControlReply list(struct Broker *b) {
    struct BSControlRequest r=request(b,BS_CONTROL_LIST,0);return call(b,&r,501);
}
static struct BSControlRequest saveRequest(const struct Broker *b,uint64_t generation,uint64_t handle,
                                           uint32_t mode,const char *ssid,const char *secret,int32_t priority) {
    struct BSControlRequest r=request(b,BS_CONTROL_SAVE,generation);
    r.body.save.profileHandle=handle;r.body.save.mode=mode;r.body.save.priority=priority;
    r.body.save.ssidLength=(uint8_t)strlen(ssid);memcpy(r.body.save.ssid,ssid,strlen(ssid));
    if(secret){r.body.save.secretLength=(uint32_t)strlen(secret);memcpy(r.body.save.secret,secret,strlen(secret));}
    return r;
}
static struct BSControlReply save(struct Broker *b,uint64_t generation,uint64_t handle,uint32_t mode,
                                  const char *ssid,const char *secret,int32_t priority) {
    struct BSControlRequest r=saveRequest(b,generation,handle,mode,ssid,secret,priority);
    struct BSControlReply reply=call(b,&r,501);BSSecretClear(&r,sizeof(r));return reply;
}
static struct BSControlReply profileOp(struct Broker *b,uint32_t op,uint64_t generation,uint64_t handle,int32_t priority) {
    struct BSControlRequest r=request(b,op,generation);
    if(op==BS_CONTROL_SET_PRIORITY){r.body.priority.profileHandle=handle;r.body.priority.priority=priority;}
    else r.body.profile.profileHandle=handle;
    return call(b,&r,501);
}
static struct BSControlReply replaceSecret(struct Broker *b,uint64_t generation,uint64_t handle,const char *secret) {
    struct BSControlRequest r=request(b,BS_CONTROL_REPLACE_SECRET,generation);
    r.body.replaceSecret.profileHandle=handle;r.body.replaceSecret.secretLength=(uint32_t)strlen(secret);
    memcpy(r.body.replaceSecret.secret,secret,strlen(secret));
    struct BSControlReply reply=call(b,&r,501);BSSecretClear(&r,sizeof(r));return reply;
}
static struct BSControlReply simple(struct Broker *b,uint32_t op) {
    struct BSControlRequest r=request(b,op,0);return call(b,&r,501);
}
static struct BSControlReply radio(struct Broker *b,uint32_t state) {
    struct BSControlRequest r=request(b,BS_CONTROL_RADIO,0);r.body.radio.state=state;return call(b,&r,501);
}
static struct BSControlReply results(struct Broker *b,uint64_t snapshot,uint32_t offset) {
    struct BSControlRequest r=request(b,BS_CONTROL_SCAN_RESULTS,0);
    r.body.scanResults.snapshotId=snapshot;r.body.scanResults.offset=offset;return call(b,&r,501);
}
static void expectMutation(const struct BSControlReply *r,uint32_t result,uint32_t disposition) {
    if(r->result!=result || r->body.mutation.disposition!=disposition)
        fprintf(stderr,"mutation result=%u disposition=%u (want %u/%u)\n",r->result,r->body.mutation.disposition,result,disposition);
    CHECK(r->result==result && r->body.mutation.disposition==disposition);
}

/* ---------------- tests ---------------- */

static void testSecurityBits(void) {
    CHECK(BSBrokerSecurityBits("[ESS]")==BS_CONTROL_SECURITY_OPEN);
    CHECK(BSBrokerSecurityBits("")==BS_CONTROL_SECURITY_UNKNOWN);
    CHECK(BSBrokerSecurityBits("[WPA2-PSK-CCMP][ESS]")==BS_CONTROL_SECURITY_WPA2);
    CHECK(BSBrokerSecurityBits("[WPA2-PSK+SAE-CCMP][SAE-H2E][ESS]")==(BS_CONTROL_SECURITY_WPA2|BS_CONTROL_SECURITY_SAE));
    CHECK(BSBrokerSecurityBits("[RSN-SAE-CCMP][MESH]")==BS_CONTROL_SECURITY_SAE);
    CHECK(BSBrokerSecurityBits("[WPA2-EAP-SUITE-B-192-GCMP-256][ESS]")==BS_CONTROL_SECURITY_ENTERPRISE);
    CHECK(BSBrokerSecurityBits("[WPA2-PSK+FT/PSK-CCMP][ESS]")==(BS_CONTROL_SECURITY_WPA2|BS_CONTROL_SECURITY_UNSUPPORTED_AKM));
    CHECK(BSBrokerSecurityBits("[WPA2-SAE-EXT-KEY-GCMP-256][ESS]")==BS_CONTROL_SECURITY_UNSUPPORTED_AKM);
    CHECK(BSBrokerSecurityBits("[WPA-PSK-TKIP][WPA2-PSK-CCMP+TKIP-preauth][ESS]")==(BS_CONTROL_SECURITY_WPA1|BS_CONTROL_SECURITY_WPA2));
    CHECK(BSBrokerSecurityBits("[WEP][ESS]")==BS_CONTROL_SECURITY_WEP);
    CHECK(BSBrokerSecurityBits("[WPA2-OWE-CCMP][ESS]")==BS_CONTROL_SECURITY_OWE);
    CHECK(BSBrokerSecurityBits("[WPA2-?][ESS]")==BS_CONTROL_SECURITY_UNKNOWN);
    CHECK(BSBrokerSecurityBits("[WPA2-BOGUS-CCMP]")&BS_CONTROL_SECURITY_UNKNOWN);
    CHECK(BSBrokerSecurityBits("garbage")&BS_CONTROL_SECURITY_UNKNOWN);
    CHECK(BSBrokerSecurityBits("[WPA2-PSK-CCMP")&BS_CONTROL_SECURITY_UNKNOWN);
    CHECK(!(BSBrokerSecurityBits("[WPA2-SAE-CCMP][ESS]")&(BS_CONTROL_SECURITY_PMF_CAPABLE|BS_CONTROL_SECURITY_PMF_REQUIRED)));
}

static void testStatusAndDiscovery(void) {
    resetFake();struct Broker b;startBroker(&b);
    struct BSControlReply r=status(&b);
    CHECK(r.result==BS_CONTROL_OK && r.storeGeneration==1);
    CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY && r.body.status.phase==BS_CONTROL_PHASE_DISCONNECTED);
    CHECK(!(r.body.status.supportedOperations&(1ULL<<BS_CONTROL_RADIO)));      /* no kernel capability */
    CHECK(r.body.status.supportedOperations&(1ULL<<BS_CONTROL_SAVE));
    CHECK(!(r.body.status.supportedOperations&1ULL) && !(r.body.status.supportedOperations>>12));
    CHECK(r.body.status.radioState==BS_CONTROL_RADIO_UNSUPPORTED && r.body.status.requestedRadioState==BS_CONTROL_RADIO_UNKNOWN);
    CHECK(r.body.status.supportedProfileModes==BS_CONTROL_MODES_ALL && r.body.status.hiddenProfilesSupported==1);
    CHECK(r.body.status.observationFlags==(BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH|BS_CONTROL_OBSERVATION_KERNEL_FRESH));
    CHECK(r.body.status.kernelGeneration==7 && r.body.status.observedAtMonotonicNs);
    /* COMPLETED alone is not connected. */
    fakeLock();fake.status.state=BS_CONTROL_STATE_COMPLETED;fake.status.hasBssid=fake.status.hasFrequency=1;
    fake.status.frequency=5180;fake.status.bssid[0]=2;fake.status.hasSsid=1;fake.status.ssidLength=3;
    memcpy(fake.status.ssid,"lab",3);fakeUnlock();
    r=status(&b);
    CHECK(r.body.status.phase==BS_CONTROL_PHASE_COMPLETED && !r.body.status.portAuthorized);
    CHECK(r.body.status.frequencyMHz==5180 && r.body.status.ssidLength==3 && !memcmp(r.body.status.ssid,"lab",3));
    fakeLock();fake.kernel.authorized=1;fakeUnlock();
    r=status(&b);CHECK(!r.body.status.portAuthorized); /* authorized but no bound owner */
    fakeLock();fake.kernel.bound=1;fakeUnlock();
    r=status(&b);CHECK(r.body.status.portAuthorized);
    fakeLock();fake.observeFail=1;fakeUnlock();
    r=status(&b);
    CHECK(!r.body.status.portAuthorized && r.body.status.observationFlags==BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH);
    CHECK(r.body.status.radioState==BS_CONTROL_RADIO_UNKNOWN && !r.body.status.hiddenProfilesSupported);
    fakeLock();fake.observeFail=0;fake.status.state=BS_CONTROL_STATE_4WAY_HANDSHAKE;fakeUnlock();
    r=status(&b);CHECK(r.body.status.phase==BS_CONTROL_PHASE_FOUR_WAY && !r.body.status.portAuthorized);
    fakeLock();fake.status.state=BS_CONTROL_STATE_AUTHENTICATING;fakeUnlock();
    r=status(&b);CHECK(r.body.status.phase==BS_CONTROL_PHASE_AUTHENTICATING && !r.body.status.ssidLength &&
                       !r.body.status.frequencyMHz);
    fakeLock();fake.statusOutcome=BS_WPA_UNAVAILABLE;fakeUnlock();
    r=status(&b);
    CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_STARTING && r.body.status.phase==BS_CONTROL_PHASE_UNKNOWN &&
          !r.body.status.portAuthorized && !(r.body.status.observationFlags&BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH));
    /* Radio observation mapping. */
    fakeLock();fake.statusOutcome=0;fake.kernel.capabilities|=BS_SUPPLICANT_CAP_RADIO_POWER;fake.kernel.radioValid=1;
    fake.kernel.radioIntent=BS_SUPPLICANT_RADIO_INTENT_OFF;fake.kernel.radioState=BS_SUPPLICANT_RADIO_STATE_OFF;fakeUnlock();
    r=status(&b);
    CHECK(r.body.status.radioState==BS_CONTROL_RADIO_OFF && r.body.status.requestedRadioState==BS_CONTROL_RADIO_OFF);
    CHECK(r.body.status.supportedOperations&(1ULL<<BS_CONTROL_RADIO));
    const uint32_t notOff[]={BS_SUPPLICANT_RADIO_STATE_TRANSITIONING,BS_SUPPLICANT_RADIO_STATE_FAILED,BS_SUPPLICANT_RADIO_STATE_UNKNOWN};
    for(unsigned i=0;i<3;++i) {
        fakeLock();fake.kernel.radioState=notOff[i];fakeUnlock();
        r=status(&b);CHECK(r.body.status.radioState==BS_CONTROL_RADIO_UNKNOWN);
    }
    fakeLock();fake.kernel.radioValid=0;fakeUnlock();
    r=status(&b);CHECK(r.body.status.radioState==BS_CONTROL_RADIO_UNKNOWN && r.body.status.requestedRadioState==BS_CONTROL_RADIO_UNKNOWN);
    fakeLock();fake.kernel.radioValid=1;fake.kernel.radioIntent=BS_SUPPLICANT_RADIO_INTENT_ON;
    fake.kernel.radioState=BS_SUPPLICANT_RADIO_STATE_ON;fakeUnlock();
    r=status(&b);CHECK(r.body.status.radioState==BS_CONTROL_RADIO_ON && r.body.status.requestedRadioState==BS_CONTROL_RADIO_ON);
    /* Events: classified internally, never echoed. */
    struct BSControlEvent event;memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_SSID_TEMP_DISABLED;
    strcpy(event.text,"CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"lab\" auth_failures=1 duration=10 reason=WRONG_KEY");
    BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_CREDENTIAL_REJECTED);
    event.kind=BS_CONTROL_EVENT_ASSOC_REJECT;BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_ASSOC_REJECTED);
    event.kind=BS_CONTROL_EVENT_CONNECTED;BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_NONE);
    /* A wrong WPA2 key, then scans miss the disabled network. */
    event.kind=BS_CONTROL_EVENT_SSID_TEMP_DISABLED;
    strcpy(event.text,"CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"lab\" auth_failures=1 duration=10 reason=WRONG_KEY");
    BSBrokerExecutorNoteEvent(b.executor,&event);
    memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_NETWORK_NOT_FOUND;
    strcpy(event.text,"CTRL-EVENT-NETWORK-NOT-FOUND");BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_CREDENTIAL_REJECTED);
    event.kind=BS_CONTROL_EVENT_CONNECTED;BSBrokerExecutorNoteEvent(b.executor,&event);
    /* A wrong SAE password: the AP rejects the Confirm with status 15, the
     * repeated failures disable the network (CONN_FAILED), scans then miss it. */
    memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_AUTH_REJECT;
    strcpy(event.text,"CTRL-EVENT-AUTH-REJECT 02:00:00:00:00:01 auth_type=3 auth_transaction=2 status_code=15");
    BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_CREDENTIAL_REJECTED);
    memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_SSID_TEMP_DISABLED;
    strcpy(event.text,"CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"lab\" auth_failures=1 duration=10 reason=CONN_FAILED");
    BSBrokerExecutorNoteEvent(b.executor,&event);
    memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_NETWORK_NOT_FOUND;
    strcpy(event.text,"CTRL-EVENT-NETWORK-NOT-FOUND");BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_CREDENTIAL_REJECTED);
    /* Other SAE rejects (commit stage, status 150) stay authentication failures. */
    event.kind=BS_CONTROL_EVENT_CONNECTED;BSBrokerExecutorNoteEvent(b.executor,&event);
    memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_AUTH_REJECT;
    strcpy(event.text,"CTRL-EVENT-AUTH-REJECT 02:00:00:00:00:01 auth_type=3 auth_transaction=1 status_code=15");
    BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_AUTH_REJECTED);
    strcpy(event.text,"CTRL-EVENT-AUTH-REJECT 02:00:00:00:00:01 auth_type=3 auth_transaction=2 status_code=150");
    BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_AUTH_REJECTED);
    /* Without a credential failure, a scan miss is reported as such. */
    memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_NETWORK_NOT_FOUND;
    BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_NETWORK_NOT_FOUND);
    event.kind=BS_CONTROL_EVENT_CONNECTED;BSBrokerExecutorNoteEvent(b.executor,&event);
    /* Epoch: zero discovers; a wrong nonzero epoch is stale for every operation. */
    struct BSControlRequest q=request(&b,BS_CONTROL_STATUS,0);q.brokerEpoch^=1;
    CHECK(call(&b,&q,501).result==BS_CONTROL_STALE_EPOCH);
    for(uint32_t op=BS_CONTROL_LIST;op<=BS_CONTROL_SCAN_RESULTS;++op) {
        struct BSControlRequest s=request(&b,op,1);s.brokerEpoch^=1;
        if(op==BS_CONTROL_CONNECT || op==BS_CONTROL_FORGET)s.body.profile.profileHandle=9;
        if(op==BS_CONTROL_SET_PRIORITY)s.body.priority.profileHandle=9;
        if(op==BS_CONTROL_RADIO)s.body.radio.state=BS_CONTROL_RADIO_ON;
        if(op==BS_CONTROL_SAVE)s=saveRequest(&b,1,0,BS_CONTROL_MODE_OPEN,"x",NULL,0),s.brokerEpoch^=1;
        if(op==BS_CONTROL_REPLACE_SECRET){s.body.replaceSecret.profileHandle=9;s.body.replaceSecret.secretLength=8;
            memcpy(s.body.replaceSecret.secret,"12345678",8);}
        unsigned calls=fake.callCount;
        struct BSControlReply x=call(&b,&s,501);
        CHECK(x.result==BS_CONTROL_STALE_EPOCH && !x.body.mutation.disposition && fake.callCount==calls);
    }
    /* Shutdown refuses mutations, reports STOPPING. */
    BSBrokerExecutorShutdown(b.executor);
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_STOPPING);
    r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    stopBroker(&b);
}

static uint64_t handleOf(struct Broker *b,const char *ssid) {
    struct BSControlReply r=list(b);CHECK(r.result==BS_CONTROL_OK);
    for(unsigned i=0;i<r.body.list.count;++i)
        if(r.body.list.entries[i].ssidLength==strlen(ssid) && !memcmp(r.body.list.entries[i].ssid,ssid,strlen(ssid)))
            return r.body.list.entries[i].profileHandle;
    return 0;
}

static void testProfileLifecycle(void) {
    resetFake();struct Broker b;startBroker(&b);
    /* SAVE create: committed, rendered, RECONFIGURE accepted -> applied. */
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,5);
    expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    uint64_t home=r.body.mutation.profileHandle;
    CHECK(home && r.storeGeneration==2 && countOf(BS_WPA_RECONFIGURE)==1 && credentialFiles(&b)==1);
    CHECK(strstr(fake.applied,"ssid=686f6d65") && strstr(fake.applied,"psk=ext:c-") && !strstr(fake.applied,"disabled=1"));
    CHECK(!strstr(fake.applied,"p-") || strstr(fake.applied,"id_str=\"p-"));
    r=list(&b);
    CHECK(r.result==BS_CONTROL_OK && r.storeGeneration==2 && r.body.list.count==1 &&
          r.body.list.entries[0].profileHandle==home && r.body.list.entries[0].mode==BS_CONTROL_MODE_WPA2 &&
          r.body.list.entries[0].priority==5 && r.body.list.entries[0].ssidLength==4 &&
          !memcmp(r.body.list.entries[0].ssid,"home",4));
    /* LIST never exposes the private profile or credential IDs. */
    {
        const char *id=strstr(fake.applied,"id_str=\"")+8,*credential=strstr(fake.applied,"psk=ext:")+8;
        CHECK(!memmem(&r,sizeof(r),id,(size_t)(strchr(id,'"')-id)) &&
              !memmem(&r,sizeof(r),credential,(size_t)(strchr(credential,'\n')-credential)));
    }
    /* Generation conflicts and validation, all NOT_COMMITTED with no side effects. */
    unsigned writes=fake.writes,reconfigures=countOf(BS_WPA_RECONFIGURE);
    r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"cafe",secretB,0);expectMutation(&r,BS_CONTROL_CONFLICT,BS_CONTROL_NOT_COMMITTED);
    CHECK(r.storeGeneration==2);
    r=save(&b,2,0,BS_CONTROL_MODE_SAE,"home",secretB,0);expectMutation(&r,BS_CONTROL_CONFLICT,BS_CONTROL_NOT_COMMITTED);
    r=save(&b,2,0,BS_CONTROL_MODE_WPA2,"cafe","short",0);expectMutation(&r,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED);
    r=save(&b,2,0,BS_CONTROL_MODE_TRANSITION,"cafe",
           "0123456789012345678901234567890123456789012345678901234567890123",0);
    expectMutation(&r,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED);
    r=save(&b,2,0xdead,BS_CONTROL_MODE_OPEN,"cafe",NULL,0);expectMutation(&r,BS_CONTROL_NOT_FOUND,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.kernel.capabilities=0;fakeUnlock();
    struct BSControlRequest hidden=saveRequest(&b,2,0,BS_CONTROL_MODE_OPEN,"hide",NULL,0);hidden.body.save.hidden=1;
    r=call(&b,&hidden,501);expectMutation(&r,BS_CONTROL_UNSUPPORTED,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.kernel.capabilities=BS_SUPPLICANT_CAP_SCAN_REQUEST;fakeUnlock();
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,2,home^1,3);expectMutation(&r,BS_CONTROL_NOT_FOUND,BS_CONTROL_NOT_COMMITTED);
    r=profileOp(&b,BS_CONTROL_FORGET,3,home,0);expectMutation(&r,BS_CONTROL_CONFLICT,BS_CONTROL_NOT_COMMITTED);
    r=replaceSecret(&b,2,home,"tiny");expectMutation(&r,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED);
    CHECK(fake.writes==writes && countOf(BS_WPA_RECONFIGURE)==reconfigures && credentialFiles(&b)==1);
    /* Hidden with typed-scan support; open profile needs no credential file. */
    r=call(&b,&hidden,501);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    uint64_t hide=r.body.mutation.profileHandle;
    CHECK(hide && hide!=home && r.storeGeneration==3 && credentialFiles(&b)==1 && strstr(fake.applied,"scan_ssid=1"));
    /* SET_PRIORITY, then REPLACE_SECRET retires the old revision once applied. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,home,-7);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(r.body.mutation.profileHandle==home && strstr(fake.applied,"priority=-7") && handleOf(&b,"home")==home);
    r=replaceSecret(&b,4,home,secretB);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(r.storeGeneration==5 && credentialFiles(&b)==1);
    r=replaceSecret(&b,5,hide,secretB);expectMutation(&r,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED); /* open profile */
    /* RECONFIGURE refused: committed, not applied; the superseded credential stays. */
    fakeLock();fake.next[BS_WPA_RECONFIGURE]=BS_WPA_REJECTED;fakeUnlock();
    r=replaceSecret(&b,5,home,secretC);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(r.storeGeneration==6 && credentialFiles(&b)==2);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_APPLICATION);
    /* RECONFIGURE outcome unknown: committed (truthful), application unknown. */
    fakeLock();fake.next[BS_WPA_RECONFIGURE]=BS_WPA_OUTCOME_UNKNOWN;fakeUnlock();
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,6,hide,1);
    expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(credentialFiles(&b)==2);
    /* The next applied commit retires the merged pending revisions. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,7,hide,2);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(credentialFiles(&b)==1);
    /* Config write failure: committed, not applied, nothing sent upstream. */
    reconfigures=countOf(BS_WPA_RECONFIGURE);
    fakeLock();fake.writeFail=1;fakeUnlock();
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,8,hide,3);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(countOf(BS_WPA_RECONFIGURE)==reconfigures);
    fakeLock();fake.writeFail=0;fakeUnlock();
    /* SAVE replace keeps the handle; switching to open drops the credential once applied. */
    r=save(&b,9,home,BS_CONTROL_MODE_OPEN,"home",NULL,4);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(r.body.mutation.profileHandle==home && credentialFiles(&b)==0);
    /* FORGET invalidates the handle. */
    r=profileOp(&b,BS_CONTROL_FORGET,10,hide,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(!r.body.mutation.profileHandle && !handleOf(&b,"hide"));
    r=profileOp(&b,BS_CONTROL_CONNECT,11,hide,0);expectMutation(&r,BS_CONTROL_NOT_FOUND,BS_CONTROL_NOT_COMMITTED);
    /* No operation ever reaches upstream with anything but allowlisted mutations. */
    for(unsigned i=0;i<fake.callCount;++i)CHECK(fake.calls[i]==BS_WPA_RECONFIGURE);
    stopBroker(&b);
}

/* The running child stays bound as SELECT_NETWORK changes its profile.
 * Drive the intermediate four-way handshake through the status double so
 * an old authorized port cannot stand in for the new connection. */
static void testSavedNetworkSwitch(void) {
    resetFake();struct Broker b;startBroker(&b);
    uint64_t handle[2];
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,5);
    handle[0]=r.body.mutation.profileHandle;
    r=save(&b,2,0,BS_CONTROL_MODE_WPA2,"cafe",secretB,1);
    handle[1]=r.body.mutation.profileHandle;
    struct BSControlNetworkMap map;
    CHECK(fMap(NULL,&map)==BS_WPA_ACCEPTED && map.count==2);
    fakeLock();fake.kernel.bound=fake.kernel.authorized=1;
    fake.status.state=BS_CONTROL_STATE_COMPLETED;fake.status.hasIdString=1;
    strcpy(fake.status.idString,map.entries[0].idString);fakeUnlock();
    for(unsigned leg=0;leg<2;++leg) {
        const unsigned dest=1-leg;
        r=profileOp(&b,BS_CONTROL_CONNECT,3,handle[dest],0);
        expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
        CHECK(fake.calls[fake.callCount-1]==BS_WPA_SELECT_NETWORK && fake.ids[fake.callCount-1]==dest);
        r=status(&b);
        CHECK(r.body.status.currentProfileHandle==handle[leg] && r.body.status.targetProfileHandle==handle[dest]);
        fakeLock();strcpy(fake.status.idString,map.entries[dest].idString);
        fake.status.state=BS_CONTROL_STATE_4WAY_HANDSHAKE;fake.kernel.authorized=0;++fake.kernel.generation;fakeUnlock();
        r=status(&b);CHECK(r.body.status.currentProfileHandle==handle[dest] && !r.body.status.portAuthorized);
        fakeLock();fake.status.state=BS_CONTROL_STATE_COMPLETED;fakeUnlock();
        r=status(&b);CHECK(!r.body.status.portAuthorized);
        fakeLock();fake.kernel.authorized=1;fakeUnlock();
        r=status(&b);CHECK(r.body.status.currentProfileHandle==handle[dest] && r.body.status.portAuthorized);
    }
    CHECK(countOf(BS_WPA_SELECT_NETWORK)==2 && !countOf(BS_WPA_DISCONNECT) && !fake.respawns);
    stopBroker(&b);
}

static void testJoinIntent(void) {
    resetFake();struct Broker b;startBroker(&b);
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,5);
    uint64_t home=r.body.mutation.profileHandle;
    r=save(&b,2,0,BS_CONTROL_MODE_SAE,"cafe",secretB,1);
    uint64_t cafe=r.body.mutation.profileHandle;CHECK(r.storeGeneration==3);
    /* CONNECT: SELECT_NETWORK of the id_str-mapped network ID (cafe is 2nd). */
    r=profileOp(&b,BS_CONTROL_CONNECT,3,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    CHECK(countOf(BS_WPA_SELECT_NETWORK)==1 && fake.ids[fake.callCount-1]==1);
    r=status(&b);CHECK(r.body.status.targetProfileHandle==cafe && !r.body.status.currentProfileHandle);
    fakeLock();fake.status.state=BS_CONTROL_STATE_COMPLETED;fake.status.hasNetworkId=fake.status.hasIdString=1;
    const char *p=strstr(fake.applied,"id_str=\"");CHECK(p);
    memcpy(fake.status.idString,p+8,(size_t)(strchr(p+8,'"')-(p+8)));fakeUnlock();
    r=status(&b);CHECK(r.body.status.currentProfileHandle==home); /* as observed, not as requested */
    /* A later apply keeps the selection: only cafe enabled. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,home,6);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    const char *homeBlock=strstr(fake.applied,"ssid=686f6d65"),*cafeBlock=strstr(fake.applied,"ssid=63616665");
    CHECK(homeBlock && cafeBlock);
    CHECK(strstr(homeBlock,"disabled=1") && strstr(homeBlock,"disabled=1")<strstr(homeBlock,"}"));
    CHECK(!strstr(cafeBlock,"disabled=1") || strstr(cafeBlock,"disabled=1")>strstr(cafeBlock,"}"));
    /* Stale console between map and commit: no SELECT, NOT_COMMITTED. */
    unsigned selects=countOf(BS_WPA_SELECT_NETWORK);
    fake.inMap=bumpConsole;
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_STALE_CONSOLE,BS_CONTROL_NOT_COMMITTED);
    fake.inMap=NULL;CHECK(countOf(BS_WPA_SELECT_NETWORK)==selects);
    /* Network missing at runtime (committed, not applied earlier): FAILED. */
    fakeLock();strcpy(fake.applied,"update_config=0\n");fakeUnlock();
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED);
    fakeLock();strcpy(fake.applied,fake.written);fakeUnlock();
    /* SELECT FAIL / unknown. */
    fakeLock();fake.next[BS_WPA_SELECT_NETWORK]=BS_WPA_REJECTED;fakeUnlock();
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.next[BS_WPA_SELECT_NETWORK]=BS_WPA_OUTCOME_UNKNOWN;fakeUnlock();
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE);
    /* DISCONNECT is interface-wide; the next apply renders no automatic join. */
    r=simple(&b,BS_CONTROL_DISCONNECT);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    CHECK(countOf(BS_WPA_DISCONNECT)==1);
    r=status(&b);CHECK(!r.body.status.targetProfileHandle);
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,4,home,7);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    unsigned disabled=0;for(const char *q=fake.applied;(q=strstr(q,"disabled=1"));++q)++disabled;
    CHECK(disabled==2);
    /* CONNECT again, then FORGET the selection: the remaining profile is
     * enabled again (automatic join), applied by RECONFIGURE. */
    r=profileOp(&b,BS_CONTROL_CONNECT,5,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    unsigned reconfigures=countOf(BS_WPA_RECONFIGURE);
    r=profileOp(&b,BS_CONTROL_FORGET,5,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(countOf(BS_WPA_RECONFIGURE)==reconfigures+1);
    CHECK(strstr(fake.applied,"ssid=686f6d65") && !strstr(fake.applied,"disabled=1") && !strstr(fake.applied,"ssid=63616665"));
    r=status(&b);CHECK(!r.body.status.targetProfileHandle);
    /* DISCONNECT unknown outcome and revalidation failure. */
    fakeLock();fake.next[BS_WPA_DISCONNECT]=BS_WPA_OUTCOME_UNKNOWN;fakeUnlock();
    r=simple(&b,BS_CONTROL_DISCONNECT);expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE);
    stopBroker(&b);
}

static void noteKind(struct Broker *b,uint32_t kind,const char *text) {
    struct BSControlEvent event;memset(&event,0,sizeof(event));event.kind=kind;
    snprintf(event.text,sizeof(event.text),"%s",text);BSBrokerExecutorNoteEvent(b->executor,&event);
}
static void notFound(struct Broker *b,unsigned n) {
    for(unsigned i=0;i<n;++i)noteKind(b,BS_CONTROL_EVENT_NETWORK_NOT_FOUND,"CTRL-EVENT-NETWORK-NOT-FOUND");
}
/* A selected network that never appears gives way to automatic join of
 * every saved profile; a connection or a rejected credential does not. */
static void testMissingSelection(void) {
    resetFake();struct Broker b;startBroker(&b);
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,5);
    uint64_t home=r.body.mutation.profileHandle;
    r=save(&b,2,0,BS_CONTROL_MODE_SAE,"cafe",secretB,1);
    uint64_t cafe=r.body.mutation.profileHandle;
    (void)home;
    /* Fewer misses than the bound, or a connection in between: selection kept. */
    r=profileOp(&b,BS_CONTROL_CONNECT,3,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    notFound(&b,BS_BROKER_SELECTION_MISSES-1);BSBrokerExecutorCheckLease(b.executor);
    CHECK(!countOf(BS_WPA_ENABLE_NETWORK_ALL));
    noteKind(&b,BS_CONTROL_EVENT_CONNECTED,"CTRL-EVENT-CONNECTED");
    notFound(&b,BS_BROKER_SELECTION_MISSES-1);BSBrokerExecutorCheckLease(b.executor);
    CHECK(!countOf(BS_WPA_ENABLE_NETWORK_ALL));
    r=status(&b);CHECK(r.body.status.targetProfileHandle==cafe);
    /* A new selection restarts the count; a rejected credential keeps it. */
    r=profileOp(&b,BS_CONTROL_CONNECT,3,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    noteKind(&b,BS_CONTROL_EVENT_SSID_TEMP_DISABLED,"CTRL-EVENT-SSID-TEMP-DISABLED id=1 ssid=\"cafe\" auth_failures=1 duration=10 reason=WRONG_KEY");
    notFound(&b,BS_BROKER_SELECTION_MISSES);BSBrokerExecutorCheckLease(b.executor);
    CHECK(!countOf(BS_WPA_ENABLE_NETWORK_ALL));
    r=status(&b);CHECK(r.body.status.targetProfileHandle==cafe);
    /* The bound of consecutive misses: every profile enabled on disk and at
     * runtime, and the selection ends. */
    r=profileOp(&b,BS_CONTROL_CONNECT,3,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    notFound(&b,BS_BROKER_SELECTION_MISSES);
    unsigned writes=fake.writes;
    BSBrokerExecutorCheckLease(b.executor);
    CHECK(countOf(BS_WPA_ENABLE_NETWORK_ALL)==1 && fake.writes==writes+1);
    CHECK(strstr(fake.written,"ssid=686f6d65") && strstr(fake.written,"ssid=63616665") && !strstr(fake.written,"disabled=1"));
    r=status(&b);CHECK(!r.body.status.targetProfileHandle);
    BSBrokerExecutorCheckLease(b.executor);CHECK(countOf(BS_WPA_ENABLE_NETWORK_ALL)==1);
    /* Later applies keep automatic join. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,cafe,2);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(!strstr(fake.applied,"disabled=1"));
    /* A refused ENABLE_NETWORK keeps the selection, on disk too. */
    r=profileOp(&b,BS_CONTROL_CONNECT,4,cafe,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    fakeLock();fake.next[BS_WPA_ENABLE_NETWORK_ALL]=BS_WPA_REJECTED;fakeUnlock();
    notFound(&b,BS_BROKER_SELECTION_MISSES);BSBrokerExecutorCheckLease(b.executor);
    CHECK(countOf(BS_WPA_ENABLE_NETWORK_ALL)==2 && strstr(fake.written,"disabled=1"));
    r=status(&b);CHECK(r.body.status.targetProfileHandle==cafe);
    stopBroker(&b);
}
static void testScan(void) {
    resetFake();struct Broker b;startBroker(&b);
    fakeLock();fake.next[BS_WPA_SCAN_ONLY]=BS_WPA_REJECTED;fakeUnlock();
    struct BSControlReply r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_BUSY,BS_CONTROL_NOT_COMMITTED);
    r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    fakeLock();fake.next[BS_WPA_SCAN_ONLY]=BS_WPA_OUTCOME_UNKNOWN;fakeUnlock();
    r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE);
    CHECK(countOf(BS_WPA_SCAN_ONLY)==3);
    /* Empty snapshot before results. */
    r=results(&b,0,0);
    CHECK(r.result==BS_CONTROL_OK && r.body.scan.snapshotId && !r.body.scan.totalCount && !r.body.scan.count &&
          r.body.scan.nextOffset==BS_CONTROL_SCAN_END && r.body.scan.state==BS_CONTROL_SCAN_RUNNING &&
          !(r.body.scan.flags&BS_CONTROL_SCAN_COMPLETE));
    struct BSControlEvent event;memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_SCAN_RESULTS;
    BSBrokerExecutorNoteEvent(b.executor,&event);
    fakeLock();fake.bssCount=40;fakeUnlock();
    r=results(&b,0,0);
    uint64_t snapshot=r.body.scan.snapshotId;
    CHECK(r.result==BS_CONTROL_OK && snapshot && r.body.scan.totalCount==40 && r.body.scan.count==32 &&
          r.body.scan.offset==0 && r.body.scan.nextOffset==32 && r.body.scan.state==BS_CONTROL_SCAN_READY && !r.body.scan.flags);
    CHECK(r.body.scan.entries[1].securityBits==BS_CONTROL_SECURITY_WPA2 &&
          r.body.scan.entries[0].securityBits==BS_CONTROL_SECURITY_OPEN && r.body.scan.entries[3].rssiDbm==-43 &&
          r.body.scan.entries[5].bssid[5]==5 && r.body.scan.entries[5].ssidLength==4 &&
          !memcmp(r.body.scan.entries[5].ssid,"ap\0x",4) && r.body.scan.entries[5].frequencyMHz==5180);
    for(unsigned i=0;i<32;++i)CHECK(!r.body.scan.entries[i].reserved0[0] && !r.body.scan.entries[i].reserved1[0]);
    /* Paging names the snapshot and never mixes scans. */
    fakeLock();fake.bssCount=3;fakeUnlock();
    r=results(&b,snapshot,32);
    CHECK(r.result==BS_CONTROL_OK && r.body.scan.snapshotId==snapshot && r.body.scan.totalCount==40 &&
          r.body.scan.count==8 && r.body.scan.offset==32 && r.body.scan.nextOffset==BS_CONTROL_SCAN_END &&
          r.body.scan.entries[0].bssid[5]==32);
    for(unsigned i=8;i<BS_CONTROL_MAX_SCAN_RESULTS;++i)CHECK(!r.body.scan.entries[i].frequencyMHz);
    r=results(&b,snapshot,41);CHECK(r.result==BS_CONTROL_INVALID);
    r=results(&b,snapshot^1,0);CHECK(r.result==BS_CONTROL_NOT_FOUND);
    r=results(&b,0,0);CHECK(r.body.scan.snapshotId!=snapshot && r.body.scan.totalCount==3);
    r=results(&b,snapshot,0);CHECK(r.result==BS_CONTROL_NOT_FOUND); /* superseded */
    /* Snapshot bound and partial iteration are TRUNCATED, never COMPLETE. */
    fakeLock();fake.bssCount=MAX_BSS;fakeUnlock();
    r=results(&b,0,0);CHECK(r.body.scan.totalCount==BS_CONTROL_MAX_SCAN_SNAPSHOT && r.body.scan.flags==BS_CONTROL_SCAN_TRUNCATED);
    snapshot=r.body.scan.snapshotId;
    r=results(&b,snapshot,96);CHECK(r.body.scan.count==32 && r.body.scan.nextOffset==BS_CONTROL_SCAN_END);
    fakeLock();fake.bssCount=10;fake.bssFailAt=BS_WPA_MALFORMED;fake.bssFailIndex=4;fakeUnlock();
    r=results(&b,0,0);CHECK(r.result==BS_CONTROL_OK && r.body.scan.totalCount==4 && r.body.scan.flags==BS_CONTROL_SCAN_TRUNCATED);
    fakeLock();fake.bssFailAt=BS_WPA_UNAVAILABLE;fake.bssFailIndex=0;fakeUnlock();
    r=results(&b,0,0);CHECK(r.result==BS_CONTROL_UNAVAILABLE);
    fakeLock();fake.bssFailAt=0;fake.child=BS_BROKER_CHILD_EXITED;fakeUnlock();
    r=results(&b,0,0);CHECK(r.result==BS_CONTROL_UNAVAILABLE);
    r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    stopBroker(&b);
}

static void testRadio(void) {
    resetFake();struct Broker b;startBroker(&b);
    struct BSControlReply r=radio(&b,BS_CONTROL_RADIO_OFF);
    expectMutation(&r,BS_CONTROL_UNSUPPORTED,BS_CONTROL_NOT_COMMITTED);   /* capability absent */
    fakeLock();fake.observeFail=1;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.observeFail=0;fake.kernel.capabilities|=BS_SUPPLICANT_CAP_RADIO_POWER;fake.kernel.radioValid=1;
    fake.kernel.radioIntent=BS_SUPPLICANT_RADIO_INTENT_ON;fake.kernel.radioState=BS_SUPPLICANT_RADIO_STATE_ON;fakeUnlock();
    CHECK(fake.callCount==0);
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(countOf(BS_WPA_RADIO_DISABLE)==1);
    r=status(&b);CHECK(r.body.status.radioState==BS_CONTROL_RADIO_OFF);
    /* OFF is never undone by joining or scanning. */
    r=save(&b,1,0,BS_CONTROL_MODE_OPEN,"open",NULL,0);uint64_t open=r.body.mutation.profileHandle;
    r=profileOp(&b,BS_CONTROL_CONNECT,2,open,0);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    CHECK(!countOf(BS_WPA_SELECT_NETWORK) && !countOf(BS_WPA_SCAN_ONLY) && !countOf(BS_WPA_RADIO_ENABLE));
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    /* Kernel refuses (e.g. holdoff): FAIL and intent unchanged -> NOT_COMMITTED. */
    fakeLock();fake.next[BS_WPA_RADIO_DISABLE]=BS_WPA_REJECTED;fake.radioIgnore=1;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED);
    /* Accepted but the kernel contradicts it: outcome unknown, never OK. */
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE);
    fakeLock();fake.radioIgnore=0;fake.radioAfterState=BS_SUPPLICANT_RADIO_STATE_TRANSITIONING;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    fakeLock();fake.radioAfterState=BS_SUPPLICANT_RADIO_STATE_FAILED;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_COMMITTED_NOT_APPLIED);
    fakeLock();fake.radioAfterState=0;fake.next[BS_WPA_RADIO_ENABLE]=BS_WPA_OUTCOME_UNKNOWN;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE);
    fakeLock();fake.child=BS_BROKER_CHILD_EXITED;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    /* Only the two fixed radio commands were ever issued for radio requests. */
    for(unsigned i=0;i<fake.callCount;++i)
        CHECK(fake.calls[i]==BS_WPA_RADIO_DISABLE || fake.calls[i]==BS_WPA_RADIO_ENABLE || fake.calls[i]==BS_WPA_RECONFIGURE);
    stopBroker(&b);
}

static void testRevalidationAndIndeterminate(void) {
    resetFake();struct Broker b;startBroker(&b);
    /* Console changes after staging, before publication: vetoed, NOT_COMMITTED,
     * staged credential cleaned, nothing applied. */
    atomic_store(&faultMode,-(int)BS_PROFILE_METADATA_CLOSE);
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,0);
    atomic_store(&faultMode,0);
    expectMutation(&r,BS_CONTROL_STALE_CONSOLE,BS_CONTROL_NOT_COMMITTED);
    CHECK(r.storeGeneration==1 && credentialFiles(&b)==0 && !fake.callCount && !fake.writes);
    r=list(&b);CHECK(r.body.list.count==0);
    /* Console unavailable for a non-root peer at commit. */
    r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    uint64_t home=r.body.mutation.profileHandle;
    /* Root may operate without a console, and stays authorized. */
    pthread_mutex_lock(&console.lock);console.available=0;pthread_mutex_unlock(&console.lock);
    struct BSControlRequest q=request(&b,BS_CONTROL_SET_PRIORITY,2);q.body.priority.profileHandle=home;q.body.priority.priority=9;
    r=call(&b,&q,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    pthread_mutex_lock(&console.lock);console.available=1;++console.generation;pthread_mutex_unlock(&console.lock);
    /* Publication without confirmed directory sync: indeterminate. */
    unsigned reconfigures=countOf(BS_WPA_RECONFIGURE);
    atomic_store(&faultMode,BS_PROFILE_AFTER_RENAME);
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,home,4);
    atomic_store(&faultMode,0);
    expectMutation(&r,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE);
    CHECK(countOf(BS_WPA_RECONFIGURE)==reconfigures && !r.storeGeneration);
    r=list(&b);CHECK(r.result==BS_CONTROL_UNAVAILABLE && !r.storeGeneration);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_STORE);
    /* The next mutation recovers the canonical document first: generation 4
     * was in fact published, so a client still expecting 3 conflicts. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,home,5);expectMutation(&r,BS_CONTROL_CONFLICT,BS_CONTROL_NOT_COMMITTED);
    CHECK(r.storeGeneration==4);
    r=list(&b);CHECK(r.result==BS_CONTROL_OK && r.body.list.entries[0].priority==4 && r.body.list.entries[0].profileHandle==home);
    /* Committed with an IO result after directory sync is still committed. */
    atomic_store(&faultMode,BS_PROFILE_AFTER_DIRECTORY_SYNC);
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,4,home,6);
    atomic_store(&faultMode,0);
    expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);CHECK(r.storeGeneration==5);
    /* A failed staging write is not committed. */
    atomic_store(&faultMode,BS_PROFILE_SECRET_WRITE);
    r=replaceSecret(&b,5,home,secretB);
    atomic_store(&faultMode,0);
    expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED);CHECK(r.storeGeneration==5 && credentialFiles(&b)==1);
    /* Stale console before SCAN/DISCONNECT/RADIO commit: nothing sent. */
    unsigned calls=fake.callCount;
    fake.inMap=NULL;
    struct BSControlAuthorization a;
    struct BSControlRequest s=request(&b,BS_CONTROL_SCAN,0);
    CHECK(BSControlAuthorize(501,BS_CONTROL_SCAN,consoleLookup,NULL,&a)==BS_CONTROL_OK);
    bumpConsole(NULL);
    struct BSControlReply x;memset(&x,0,sizeof(x));x.result=UINT32_MAX;
    BSBrokerExecute(b.executor,b.server,&s,&a,&x);
    expectMutation(&x,BS_CONTROL_STALE_CONSOLE,BS_CONTROL_NOT_COMMITTED);
    s=request(&b,BS_CONTROL_DISCONNECT,0);
    CHECK(BSControlAuthorize(501,BS_CONTROL_DISCONNECT,consoleLookup,NULL,&a)==BS_CONTROL_OK);
    pthread_mutex_lock(&console.lock);console.uid=502;++console.generation;pthread_mutex_unlock(&console.lock);
    memset(&x,0,sizeof(x));x.result=UINT32_MAX;BSBrokerExecute(b.executor,b.server,&s,&a,&x);
    CHECK(x.result==BS_CONTROL_STALE_CONSOLE || x.result==BS_CONTROL_DENIED);
    CHECK(x.body.mutation.disposition==BS_CONTROL_NOT_COMMITTED && fake.callCount==calls);
    pthread_mutex_lock(&console.lock);console.uid=501;++console.generation;pthread_mutex_unlock(&console.lock);
    /* Malformed executor inputs get an explicit result. */
    memset(&x,0,sizeof(x));x.result=UINT32_MAX;a.operation=BS_CONTROL_SCAN;
    BSBrokerExecute(b.executor,b.server,&s,&a,&x);CHECK(x.result==BS_CONTROL_INVALID);
    stopBroker(&b);
}

static void testChildLifecycle(void) {
    resetFake();struct Broker b;startBroker(&b);
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,0);
    uint64_t home=r.body.mutation.profileHandle;
    /* Not applied while the child is stopping; retired after its reap. */
    fakeLock();fake.child=BS_BROKER_CHILD_STOPPING;fakeUnlock();
    r=replaceSecret(&b,2,home,secretB);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(credentialFiles(&b)==2);
    r=profileOp(&b,BS_CONTROL_CONNECT,3,home,0);expectMutation(&r,BS_CONTROL_BUSY,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.child=BS_BROKER_CHILD_EXITED;fakeUnlock();
    BSBrokerExecutorNoteChildExit(b.executor);
    r=status(&b);
    CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_FAILED && r.body.status.lastError==BS_CONTROL_ERROR_CHILD_EXIT &&
          r.body.status.phase==BS_CONTROL_PHASE_DISCONNECTED);
    /* Exited child: commit is not applied, but nothing references old revisions. */
    r=replaceSecret(&b,3,home,secretC);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(credentialFiles(&b)==1 && !fake.respawns);
    /* No automatic restart; an authorized CONNECT respawns into the selection. */
    fakeLock();fake.respawnFail=1;fakeUnlock();
    unsigned writes=fake.writes;
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED);
    CHECK(fake.writes==writes+2 && !strstr(fake.written,"disabled=1")); /* previous intent restored */
    fakeLock();fake.respawnFail=0;fakeUnlock();
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    CHECK(fake.respawns==1 && !countOf(BS_WPA_SELECT_NETWORK));
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY && r.body.status.targetProfileHandle==home &&
                       r.body.status.lastError==BS_CONTROL_ERROR_NONE);
    /* Stale console before respawn: no spawn. */
    fakeLock();fake.child=BS_BROKER_CHILD_EXITED;fakeUnlock();
    fake.inMap=NULL;
    struct BSControlRequest q=request(&b,BS_CONTROL_CONNECT,4);q.body.profile.profileHandle=home;
    struct BSControlAuthorization a;CHECK(BSControlAuthorize(501,BS_CONTROL_CONNECT,consoleLookup,NULL,&a)==BS_CONTROL_OK);
    bumpConsole(NULL);
    struct BSControlReply x;memset(&x,0,sizeof(x));x.result=UINT32_MAX;
    BSBrokerExecute(b.executor,b.server,&q,&a,&x);
    expectMutation(&x,BS_CONTROL_STALE_CONSOLE,BS_CONTROL_NOT_COMMITTED);CHECK(fake.respawns==1);
    r=simple(&b,BS_CONTROL_DISCONNECT);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED); /* nothing to send */
    CHECK(!countOf(BS_WPA_DISCONNECT));
    stopBroker(&b);
}

/* Terminal driver lease loss: a live child whose backend disabled the
 * interface while the kernel reports no bound owner. */
static void loseLease(void) {
    fakeLock();fake.child=BS_BROKER_CHILD_RUNNING;fake.status.state=BS_CONTROL_STATE_INTERFACE_DISABLED;
    fake.kernel.bound=0;fakeUnlock();
}
static void testLeaseLoss(void) {
    resetFake();struct Broker b;startBroker(&b);
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,0);
    expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);uint64_t home=r.body.mutation.profileHandle;
    fakeLock();fake.kernel.capabilities|=BS_SUPPLICANT_CAP_RADIO_POWER;fake.kernel.radioValid=1;
    fake.kernel.radioIntent=BS_SUPPLICANT_RADIO_INTENT_ON;fake.kernel.radioState=BS_SUPPLICANT_RADIO_STATE_ON;fakeUnlock();
    /* Radio OFF and quiesced resets are INTERFACE_DISABLED with the lease bound. */
    fakeLock();fake.status.state=BS_CONTROL_STATE_INTERFACE_DISABLED;fake.kernel.bound=1;fakeUnlock();
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY && r.body.status.lastError==BS_CONTROL_ERROR_NONE);
    /* No bound owner but an ordinary state (e.g. an exiting child) is not a loss. */
    fakeLock();fake.status.state=BS_CONTROL_STATE_DISCONNECTED;fake.kernel.bound=0;fakeUnlock();
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY && r.body.status.lastError==BS_CONTROL_ERROR_NONE);
    BSBrokerExecutorCheckLease(b.executor);CHECK(!fake.replaced && !fake.stopped);
    /* Kernel unobservable: never assumed lost. */
    loseLease();fakeLock();fake.observeFail=1;fakeUnlock();
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY);
    BSBrokerExecutorCheckLease(b.executor);CHECK(!fake.replaced && !fake.stopped);
    fakeLock();fake.observeFail=0;fakeUnlock();
    /* Lost: STATUS is a typed terminal failure, never "ready". */
    r=status(&b);
    CHECK(r.result==BS_CONTROL_OK && r.body.status.serviceState==BS_CONTROL_SERVICE_FAILED &&
          r.body.status.lastError==BS_CONTROL_ERROR_DRIVER_LEASE_LOST &&
          r.body.status.phase==BS_CONTROL_PHASE_DISCONNECTED && !r.body.status.portAuthorized &&
          r.body.status.observationFlags==(BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH|BS_CONTROL_OBSERVATION_KERNEL_FRESH));
    fakeLock();fake.kernel.healthValid=1;fake.kernel.recoveryExhausted=1;fakeUnlock();
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_DRIVER_FAILED);
    fakeLock();fake.kernel.recoveryExhausted=0;fake.kernel.recoveryFailed=1;fakeUnlock();
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_DRIVER_FAILED);
    fakeLock();fake.kernel.healthValid=0;fake.kernel.recoveryFailed=0;fakeUnlock();
    /* CONNECT/SCAN/RADIO are UNAVAILABLE and send nothing; writes are not applied. */
    const unsigned calls=fake.callCount,reconfigures=countOf(BS_WPA_RECONFIGURE);
    r=profileOp(&b,BS_CONTROL_CONNECT,2,home,0);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    r=simple(&b,BS_CONTROL_SCAN);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    CHECK(fake.callCount==calls && !fake.respawns);
    r=replaceSecret(&b,2,home,secretB);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(countOf(BS_WPA_RECONFIGURE)==reconfigures && credentialFiles(&b)==2); /* old revision still referenced */
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_DRIVER_LEASE_LOST);
    /* First automatic replacement; a second loss within ten minutes only stops. */
    BSBrokerExecutorCheckLease(b.executor);
    CHECK(fake.replaced==1 && !fake.stopped && fake.replaceError==BS_CONTROL_ERROR_DRIVER_LEASE_LOST);
    BSBrokerExecutorCheckLease(b.executor); /* the replacement lost its lease again */
    CHECK(fake.replaced==1 && fake.stopped==1 && fake.child==BS_BROKER_CHILD_EXITED);
    BSBrokerExecutorNoteChildExit(b.executor);
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_FAILED &&
                       r.body.status.lastError==BS_CONTROL_ERROR_DRIVER_LEASE_LOST);
    /* Nothing restarts by itself after the stop. */
    for(unsigned i=0;i<5;++i)BSBrokerExecutorCheckLease(b.executor);
    CHECK(fake.replaced==1 && fake.stopped==1 && !fake.respawns);
    /* Reaped child: the superseded revision is retired at the next mutation. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,home,2);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(credentialFiles(&b)==1);
    /* RADIO OFF does not start anything; an explicit RADIO ON respawns once. */
    r=radio(&b,BS_CONTROL_RADIO_OFF);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.respawnFail=1;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED);
    fakeLock();fake.respawnFail=0;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);
    CHECK(fake.respawns==1 && !countOf(BS_WPA_RADIO_ENABLE));
    fakeLock();fake.status.state=BS_CONTROL_STATE_DISCONNECTED;fake.kernel.bound=1;fakeUnlock();
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY && r.body.status.lastError==BS_CONTROL_ERROR_NONE);
    /* That respawn consumed the incident: a later plain exit is not a lease
     * error, and RADIO ON with an exited child stays UNAVAILABLE. */
    fakeLock();fake.child=BS_BROKER_CHILD_EXITED;fakeUnlock();BSBrokerExecutorNoteChildExit(b.executor);
    r=status(&b);CHECK(r.body.status.lastError==BS_CONTROL_ERROR_CHILD_EXIT);
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    CHECK(fake.respawns==1);
    /* Another loss inside the window stops; an authorized CONNECT respawns. */
    loseLease();BSBrokerExecutorCheckLease(b.executor);
    CHECK(fake.replaced==1 && fake.stopped==2);BSBrokerExecutorNoteChildExit(b.executor);
    r=profileOp(&b,BS_CONTROL_CONNECT,4,home,0);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_ACCEPTED);
    CHECK(fake.respawns==2 && !countOf(BS_WPA_SELECT_NETWORK));
    /* Radio intent OFF with a stopped child: a respawn cannot apply ON. */
    loseLease();BSBrokerExecutorCheckLease(b.executor);CHECK(fake.stopped==3);
    fakeLock();fake.kernel.radioIntent=BS_SUPPLICANT_RADIO_INTENT_OFF;fake.kernel.radioState=BS_SUPPLICANT_RADIO_STATE_OFF;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED);
    CHECK(fake.respawns==2);
    fakeLock();fake.kernel.radioIntent=BS_SUPPLICANT_RADIO_INTENT_ON;fake.kernel.radioState=BS_SUPPLICANT_RADIO_STATE_ON;fakeUnlock();
    r=radio(&b,BS_CONTROL_RADIO_ON);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED);CHECK(fake.respawns==3);
    /* Ten minutes after the last automatic restart one more is allowed. A
     * refused replacement does not spend the allowance. */
    fakeLock();fake.clock+=BS_BROKER_LEASE_RESTART_INTERVAL_NS;fakeUnlock();
    loseLease();fakeLock();fake.replaceFail=1;fakeUnlock();
    BSBrokerExecutorCheckLease(b.executor);CHECK(fake.replaced==1 && fake.stopped==3);
    BSBrokerExecutorCheckLease(b.executor);CHECK(fake.replaced==2 && fake.stopped==3);
    BSBrokerExecutorCheckLease(b.executor);CHECK(fake.replaced==2 && fake.stopped==4);
    /* CONNECTED clears the history. */
    fakeLock();fake.child=BS_BROKER_CHILD_RUNNING;fake.status.state=BS_CONTROL_STATE_COMPLETED;fake.kernel.bound=1;fakeUnlock();
    struct BSControlEvent event;memset(&event,0,sizeof(event));event.kind=BS_CONTROL_EVENT_CONNECTED;
    BSBrokerExecutorNoteEvent(b.executor,&event);
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_READY && r.body.status.lastError==BS_CONTROL_ERROR_NONE);
    /* No policy action while stopping or after shutdown. */
    loseLease();fakeLock();fake.child=BS_BROKER_CHILD_STOPPING;fakeUnlock();
    BSBrokerExecutorCheckLease(b.executor);CHECK(fake.replaced==2 && fake.stopped==4);
    loseLease();BSBrokerExecutorShutdown(b.executor);
    BSBrokerExecutorCheckLease(b.executor);CHECK(fake.replaced==2 && fake.stopped==4);
    r=status(&b);CHECK(r.body.status.serviceState==BS_CONTROL_SERVICE_STOPPING);
    stopBroker(&b);
}

/* Handles: deterministic from the private ID and a per-installation key. */
static void readKey(const char *root,unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES]) {
    char path[160];snprintf(path,sizeof(path),"%s/profile-handles.key",root);
    struct stat st;CHECK(!lstat(path,&st) && S_ISREG(st.st_mode) && (st.st_mode&07777)==0600 &&
                         st.st_size==BS_PROFILE_HANDLE_KEY_BYTES && st.st_nlink==1 && st.st_uid==geteuid());
    int fd=open(path,O_RDONLY|O_NOFOLLOW);CHECK(fd>=0);
    CHECK(read(fd,key,BS_PROFILE_HANDLE_KEY_BYTES)==BS_PROFILE_HANDLE_KEY_BYTES);close(fd);
}
static int keyAccepted(const char *root) {
    struct BSProfileStore store;CHECK(BSProfileStoreOpen(root,&store)==BS_PROFILE_OK);
    unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES];int result=BSProfileStoreHandleKey(&store,key);
    BSProfileStoreClose(&store);BSSecretClear(key,sizeof(key));return result==BS_PROFILE_OK;
}
static void testStableHandles(void) {
    resetFake();struct Broker b;startBroker(&b);
    char root[128];snprintf(root,sizeof(root),"%s",b.root);
    unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES],again[BS_PROFILE_HANDLE_KEY_BYTES];readKey(root,key);
    unsigned nonzero=0;for(unsigned i=0;i<sizeof(key);++i)nonzero|=key[i];CHECK(nonzero);
    struct BSControlReply r=save(&b,1,0,BS_CONTROL_MODE_WPA2,"home",secretA,0);
    uint64_t home=r.body.mutation.profileHandle;
    r=save(&b,2,0,BS_CONTROL_MODE_OPEN,"cafe",NULL,3);uint64_t cafe=r.body.mutation.profileHandle;
    CHECK(home && cafe && home!=cafe);
    const uint64_t epoch=BSBrokerExecutorEpoch(b.executor);
    stopBroker(&b);
    /* Restart on the same installation: same key, same handles, new epoch. */
    resetFake();startBrokerAt(&b,root);readKey(root,again);CHECK(!memcmp(key,again,sizeof(key)));
    CHECK(BSBrokerExecutorEpoch(b.executor)!=epoch);
    CHECK(handleOf(&b,"home")==home && handleOf(&b,"cafe")==cafe);
    /* A handle from before the restart works once the request names the new epoch. */
    r=profileOp(&b,BS_CONTROL_SET_PRIORITY,3,home,7);expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    CHECK(r.body.mutation.profileHandle==home);
    struct BSControlRequest stale=request(&b,BS_CONTROL_SET_PRIORITY,4);stale.brokerEpoch=epoch;
    stale.body.priority.profileHandle=home;stale.body.priority.priority=8;
    r=call(&b,&stale,501);CHECK(r.result==BS_CONTROL_STALE_EPOCH && !r.body.mutation.disposition);
    stopBroker(&b);
    /* Another installation key yields unrelated handles for the same IDs. */
    char path[160];snprintf(path,sizeof(path),"%s/profile-handles.key",root);
    unsigned char other[BS_PROFILE_HANDLE_KEY_BYTES];memcpy(other,key,sizeof(other));other[0]^=0x5a;
    int fd=open(path,O_WRONLY|O_TRUNC|O_NOFOLLOW);CHECK(fd>=0 && write(fd,other,sizeof(other))==(ssize_t)sizeof(other));close(fd);
    resetFake();startBrokerAt(&b,root);
    uint64_t otherHome=handleOf(&b,"home"),otherCafe=handleOf(&b,"cafe");
    CHECK(otherHome && otherCafe && otherHome!=home && otherCafe!=cafe && otherHome!=otherCafe);
    stopBroker(&b);
    /* Policy: an unacceptable existing key is rejected, never replaced. */
    CHECK(!chmod(path,0644));CHECK(!keyAccepted(root));CHECK(!chmod(path,0600));CHECK(keyAccepted(root));
    fd=open(path,O_WRONLY|O_APPEND|O_NOFOLLOW);CHECK(fd>=0 && write(fd,"x",1)==1);close(fd);
    CHECK(!keyAccepted(root));
    fd=open(path,O_WRONLY|O_TRUNC|O_NOFOLLOW);CHECK(fd>=0 && write(fd,other,sizeof(other)-1)==(ssize_t)sizeof(other)-1);close(fd);
    CHECK(!keyAccepted(root));
    char moved[176];snprintf(moved,sizeof(moved),"%s.saved",path);CHECK(!rename(path,moved));
    CHECK(!symlink(moved,path));CHECK(!keyAccepted(root));CHECK(!unlink(path));
    CHECK(!link(moved,path));CHECK(!keyAccepted(root));CHECK(!unlink(path));
    struct stat st;CHECK(!lstat(moved,&st) && st.st_size==BS_PROFILE_HANDLE_KEY_BYTES-1); /* never rewritten */
    CHECK(!unlink(moved));
    /* Absent again (e.g. an upgrade from a version without it): a fresh key is
     * created exclusively, with no staging leftovers. */
    CHECK(keyAccepted(root));readKey(root,again);CHECK(memcmp(again,other,sizeof(other)));
    DIR *dir=opendir(root);CHECK(dir);struct dirent *e;
    while((e=readdir(dir)))CHECK(strncmp(e->d_name,".profiles-",10));
    closedir(dir);
    BSSecretClear(key,sizeof(key));BSSecretClear(again,sizeof(again));BSSecretClear(other,sizeof(other));
}

/* Through the real ControlServer fixture: four concurrent reads while one
 * mutation is held inside its commit, plus discard of a stale-console reply. */
static void initPeer(struct Peer *p,uid_t uid) {
    memset(p,0,sizeof(*p));p->uid=uid;CHECK(!pthread_mutex_init(&p->lock,NULL));p->replied=dispatch_semaphore_create(0);
}
static void submit(struct Broker *b,struct Peer *p,const struct BSControlRequest *r) {
    xpc_object_t m=xpc_dictionary_create(NULL,NULL,0);xpc_dictionary_set_data(m,BS_CONTROL_REQUEST_KEY,r,sizeof(*r));
    BSControlServerFixtureSubmit(b->server,p->id,m);xpc_release(m);
}
static struct BSControlReply awaitReply(struct Peer *p) {
    CHECK(!dispatch_semaphore_wait(p->replied,dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC)));
    pthread_mutex_lock(&p->lock);struct BSControlReply r=p->reply;pthread_mutex_unlock(&p->lock);
    CHECK(!containsSecret(&r,sizeof(r)));return r;
}
static void testConcurrentThroughServer(void) {
    resetFake();struct Broker b;startBroker(&b);
    completedSemaphore=dispatch_semaphore_create(0);
    struct Peer peers[6];
    for(unsigned i=0;i<6;++i){initPeer(peers+i,501);peers[i].id=BSControlServerFixtureOpen(b.server,peers+i);CHECK(peers[i].id);}
    fakeLock();fake.bssCount=20;fakeUnlock();
    for(unsigned round=0;round<3;++round) {
        atomic_store(&fake.holdReconfigure,1);
        struct BSControlRequest m=saveRequest(&b,1+round,0,BS_CONTROL_MODE_WPA2,round==0?"one":round==1?"two":"six",secretA,0);
        submit(&b,peers,&m);BSSecretClear(&m,sizeof(m));
        CHECK(!dispatch_semaphore_wait(fake.entered,dispatch_time(DISPATCH_TIME_NOW,10*NSEC_PER_SEC)));
        /* The mutation is inside its commit (store already published). */
        struct BSControlRequest reads[4]={request(&b,BS_CONTROL_STATUS,0),request(&b,BS_CONTROL_LIST,0),
            request(&b,BS_CONTROL_SCAN_RESULTS,0),request(&b,BS_CONTROL_STATUS,0)};
        for(unsigned i=0;i<4;++i)submit(&b,peers+1+i,reads+i);
        for(unsigned i=0;i<4;++i) {
            struct BSControlReply r=awaitReply(peers+1+i);
            CHECK(r.result==BS_CONTROL_OK && r.requestId==reads[i].requestId && r.brokerEpoch==BSBrokerExecutorEpoch(b.executor));
            if(reads[i].operation==BS_CONTROL_SCAN_RESULTS)CHECK(r.body.scan.totalCount==20);
            CHECK(dispatch_semaphore_wait(completedSemaphore,dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC))==0);
        }
        /* A second mutation is held back by the server's one-mutation bound. */
        atomic_store(&fake.holdReconfigure,0);dispatch_semaphore_signal(fake.gate);
        struct BSControlReply r=awaitReply(peers);
        CHECK(dispatch_semaphore_wait(completedSemaphore,dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC))==0);
        expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);CHECK(r.storeGeneration==2+round);
        atomic_fetch_add(&serverClock,2000000000ULL);
    }
    CHECK(atomic_load(&fake.maxConcurrentReads)>=1);
    /* Console change during a mutation: transport discards the reply and closes
     * the peer rather than reporting a possibly false outcome. */
    fake.inMap=bumpConsole;
    uint64_t one=handleOf(&b,"one");
    struct BSControlRequest c=request(&b,BS_CONTROL_CONNECT,4);c.body.profile.profileHandle=one;
    unsigned before=atomic_load(&peers[5].replies);
    submit(&b,peers+5,&c);
    CHECK(dispatch_semaphore_wait(completedSemaphore,dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC))==0);
    fake.inMap=NULL;
    CHECK(atomic_load(&peers[5].replies)==before && !countOf(BS_WPA_SELECT_NETWORK));
    struct BSControlServerFixtureCounts counts=BSControlServerFixtureCounts(b.server);
    CHECK(counts.reads==0 && counts.mutations==0);
    for(unsigned i=0;i<5;++i)BSControlServerFixtureClose(b.server,peers[i].id);
    stopBroker(&b);
    for(unsigned i=0;i<6;++i){dispatch_release(peers[i].replied);pthread_mutex_destroy(&peers[i].lock);}
    dispatch_release(completedSemaphore);
}

/* 802.1X profiles through the executor. The broker's log (stderr)
 * never carries the password, the identity or the certificate. */
static void testEnterpriseProfile(void) {
    resetFake();struct Broker b;startBroker(&b);
    static const char pem[]="-----BEGIN CERTIFICATE-----\nMIIBroker\n-----END CERTIFICATE-----\n";
    static const char identity[]="alice@corp.example";
    char logPath[192];snprintf(logPath,sizeof(logPath),"%s/enterprise.log",fixtureBase);
    fflush(stderr);int saved=dup(2),logFd=open(logPath,O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
    CHECK(saved>=0 && logFd>=0 && dup2(logFd,2)==2);
    static struct BSControlRequest q;q=saveRequest(&b,1,0,BS_CONTROL_MODE_EAP_WPA3,"corp",secretA,4);
    q.body.save.method=BS_CONTROL_EAP_PEAP;q.body.save.phase2=BS_CONTROL_EAP_PHASE2_MSCHAPV2;q.body.save.trust=BS_CONTROL_EAP_CA_FILE;
    q.body.save.identityLength=(uint8_t)strlen(identity);memcpy(q.body.save.identity,identity,strlen(identity));
    q.body.save.serverNameLength=11;memcpy(q.body.save.serverName,"radius.corp",11);
    q.body.save.caLength=sizeof(pem)-1;memcpy(q.body.save.ca,pem,sizeof(pem)-1);
    /* Trust FILE without anchors is refused before anything is stored. */
    static struct BSControlRequest bad;bad=q;bad.body.save.caLength=0;memset(bad.body.save.ca,0,sizeof(bad.body.save.ca));
    struct BSControlReply r=call(&b,&bad,501);
    expectMutation(&r,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED);CHECK(credentialFiles(&b)==0);
    r=call(&b,&q,501);BSSecretClear(&q,sizeof(q));BSSecretClear(&bad,sizeof(bad));
    expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    const uint64_t corp=r.body.mutation.profileHandle;
    CHECK(credentialFiles(&b)==2 && strstr(fake.applied," eap=PEAP\n") && strstr(fake.applied," ieee80211w=2\n") &&
          strstr(fake.applied," key_mgmt=WPA-EAP WPA-EAP-SHA256 FT-EAP\n") && strstr(fake.applied," password=ext:c-") &&
          strstr(fake.applied," ca_cert=\"") && strstr(fake.applied," domain_suffix_match=\"radius.corp\"\n") &&
          !containsSecret(fake.applied,strlen(fake.applied)) && !strstr(fake.applied,identity) && !strstr(fake.applied,"MIIBroker"));
    r=list(&b);CHECK(r.result==BS_CONTROL_OK && r.body.list.count==1 && r.body.list.entries[0].mode==BS_CONTROL_MODE_EAP_WPA3);
    r=replaceSecret(&b,r.storeGeneration,corp,secretB);
    expectMutation(&r,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED);
    /* Failure readouts: an untrusted server stays the answer over the
     * EAP-Failure and temporary disable that follow it. */
    noteKind(&b,BS_CONTROL_EVENT_EAP_CERT_ERROR,"CTRL-EVENT-EAP-TLS-CERT-ERROR reason=1 depth=0 subject='/CN=evil' err='unable to get local issuer certificate'");
    noteKind(&b,BS_CONTROL_EVENT_EAP_FAILURE,"CTRL-EVENT-EAP-FAILURE EAP authentication failed");
    noteKind(&b,BS_CONTROL_EVENT_SSID_TEMP_DISABLED,"CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"corp\" auth_failures=1 duration=10 reason=AUTH_FAILED");
    CHECK(status(&b).body.status.lastError==BS_CONTROL_ERROR_SERVER_UNTRUSTED);
    noteKind(&b,BS_CONTROL_EVENT_CONNECTED,"CTRL-EVENT-CONNECTED - Connection to 02:00:00:00:00:01 completed");
    noteKind(&b,BS_CONTROL_EVENT_EAP_FAILURE,"CTRL-EVENT-EAP-FAILURE EAP authentication failed");
    noteKind(&b,BS_CONTROL_EVENT_SSID_TEMP_DISABLED,"CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"corp\" auth_failures=1 duration=10 reason=AUTH_FAILED");
    CHECK(status(&b).body.status.lastError==BS_CONTROL_ERROR_CREDENTIAL_REJECTED);
    stopBroker(&b);
    fflush(stderr);CHECK(dup2(saved,2)==2);close(saved);
    static char logged[65536];ssize_t n=pread(logFd,logged,sizeof(logged)-1,0);close(logFd);
    CHECK(n>=0);logged[n]=0;
    CHECK(!containsSecret(logged,(size_t)n) && !strstr(logged,"alice") && !strstr(logged,"MIIBroker") &&
          !strstr(logged,"radius.corp"));
    CHECK(!unlink(logPath));
}
int main(int argc,char **argv) {
    if(argc!=2)return 2;
    fixtureBase=argv[1];
    struct stat st;CHECK(!lstat(fixtureBase,&st) && S_ISDIR(st.st_mode) && st.st_uid==geteuid());
    CHECK(geteuid()!=0);
    testSecurityBits();
    testStatusAndDiscovery();
    testProfileLifecycle();
    testEnterpriseProfile();
    testSavedNetworkSwitch();testJoinIntent();
    testMissingSelection();
    testScan();
    testRadio();
    testRevalidationAndIndeterminate();
    testChildLifecycle();
    testLeaseLoss();
    testStableHandles();
    testConcurrentThroughServer();
    resetFake();dispatch_release(fake.entered);dispatch_release(fake.gate);pthread_mutex_destroy(&fake.lock);
    printf("PASS BrokerExecutorTests checks=%u\n",atomic_load(&checks));
    return 0;
}
