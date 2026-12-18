/* SPDX-License-Identifier: BSD-3-Clause */
/* Offline broker harness; never packaged. Runs the production broker daemon
 * (BrokerDaemon.c: supervisor, SupplicantControl queue, executor, SIGTERM
 * path) against a substituted-AP supplicant, replacing only:
 *   - root launchd/IOKit discovery (explicit root, interface en7),
 *   - the native Mach listener (ControlServer host fixture, trusted EUID =
 *     console = this user; the fixture clock advances 1 s per sample so the
 *     per-peer rate limit, tested elsewhere, does not throttle polling),
 *   - the kernel observer (unavailable: the substituted kernel lives inside
 *     the supplicant process, so no unbound observation exists). While the
 *     marker bigsurf-test-terminal-fault exists in the working directory
 *     (shared with the child, whose substituted kernel then publishes one
 *     terminal ERROR per process), it reports a fresh kernel with no bound
 *     owner and an exhausted recovery budget, as the production observer
 *     would after a terminal fault.
 * Usage: BrokerHarness <root> <reply-file>; commands on stdin, one JSON reply
 * line per command appended to reply-file (stdout belongs to the child). */
#include "../BrokerDaemon.h"
#include "SupplicantABI.h"
#include "ControlServerFixture.h"
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static FILE *replies;
static _Atomic uint64_t clockValue=1000000000ULL;
static uid_t self;
struct Peer { pthread_mutex_t lock; struct BSControlReply reply; dispatch_semaphore_t replied; };
static struct Peer peer;
static uint64_t peerId;
static BSControlServer *server;

static uid_t euid(void *c,void *p) { (void)c;(void)p;return self; }
static int console(void *c,uid_t *uid,uint64_t *generation) { (void)c;*uid=self;*generation=1;return 0; }
static uint64_t clockNs(void *c) { (void)c;return atomic_fetch_add(&clockValue,1000000000ULL); }
static xpc_object_t makeReply(void *c,xpc_object_t inbound) { (void)c;(void)inbound;return xpc_dictionary_create(NULL,NULL,0); }
static void sendReply(void *c,void *p,xpc_object_t route) {
    (void)c;(void)p;xpc_object_t data=xpc_dictionary_get_value(route,BS_CONTROL_REPLY_KEY);
    if(!data || xpc_data_get_length(data)!=sizeof(peer.reply))abort();
    pthread_mutex_lock(&peer.lock);memcpy(&peer.reply,xpc_data_get_bytes_ptr(data),sizeof(peer.reply));
    pthread_mutex_unlock(&peer.lock);dispatch_semaphore_signal(peer.replied);
}
static void cleared(void *c,const void *b,size_t n) { (void)c;(void)b;(void)n; }

static BSControlServer *startServer(void *context,const struct BSControlServerConfig *config) {
    (void)context;
    static const struct BSControlServerFixture fixture={NULL,euid,console,clockNs,makeReply,sendReply,cleared,NULL,NULL,NULL};
    server=BSControlServerFixtureCreate(config,&fixture);
    return server;
}
static int observe(void *context,struct BSBrokerDriverObservation *o) {
    (void)context;memset(o,0,sizeof(*o));
    if(access("bigsurf-test-terminal-fault",F_OK))return -1;
    o->capabilities=BS_SUPPLICANT_CAP_SCAN|BS_SUPPLICANT_CAP_SCAN_REQUEST;o->generation=1;o->bound=0;
    o->healthValid=1;o->recoveryExhausted=1;
    return 0;
}

static uint64_t epoch,generation,handles[BS_CONTROL_MAX_PROFILES];
static unsigned handleCount;
static uint64_t requestIds=1;

static int exchange(struct BSControlRequest *r,struct BSControlReply *out) {
    r->version=BS_CONTROL_VERSION;r->size=sizeof(*r);r->requestId=requestIds++;
    xpc_object_t m=xpc_dictionary_create(NULL,NULL,0);xpc_dictionary_set_data(m,BS_CONTROL_REQUEST_KEY,r,sizeof(*r));
    BSControlServerFixtureSubmit(server,peerId,m);xpc_release(m);
    if(dispatch_semaphore_wait(peer.replied,dispatch_time(DISPATCH_TIME_NOW,40*NSEC_PER_SEC)))return -1;
    pthread_mutex_lock(&peer.lock);*out=peer.reply;pthread_mutex_unlock(&peer.lock);
    if(out->requestId!=r->requestId)return -1;
    epoch=out->brokerEpoch;generation=out->storeGeneration;return 0;
}
static void hex(char *text,const uint8_t *bytes,size_t n) {
    for(size_t i=0;i<n;++i)snprintf(text+2*i,3,"%02x",bytes[i]);text[2*n]=0;
}
static void emit(const char *command,const struct BSControlReply *r,int failed) {
    if(failed){fprintf(replies,"{\"command\":\"%s\",\"transport\":\"lost\"}\n",command);fflush(replies);return;}
    fprintf(replies,"{\"command\":\"%s\",\"result\":%u,\"epoch_nonzero\":%d,\"generation\":%llu",
            command,r->result,r->brokerEpoch!=0,(unsigned long long)r->storeGeneration);
    char text[2*BS_CONTROL_MAX_SSID+1];
    switch(r->operation) {
    case BS_CONTROL_STATUS:
        hex(text,r->body.status.ssid,r->body.status.ssidLength);
        fprintf(replies,",\"service\":%u,\"phase\":%u,\"port\":%u,\"flags\":%u,\"radio\":%u,\"error\":%u,"
                "\"current\":%d,\"target\":%d,\"ssid\":\"%s\",\"frequency\":%u,\"operations\":%llu",
                r->body.status.serviceState,r->body.status.phase,r->body.status.portAuthorized,
                r->body.status.observationFlags,r->body.status.radioState,r->body.status.lastError,
                r->body.status.currentProfileHandle && handleCount && r->body.status.currentProfileHandle==handles[0],
                r->body.status.targetProfileHandle && handleCount && r->body.status.targetProfileHandle==handles[0],
                text,r->body.status.frequencyMHz,(unsigned long long)r->body.status.supportedOperations);
        break;
    case BS_CONTROL_LIST:
        fprintf(replies,",\"count\":%u,\"ssids\":[",r->body.list.count);
        for(unsigned i=0;i<r->body.list.count;++i) {
            hex(text,r->body.list.entries[i].ssid,r->body.list.entries[i].ssidLength);
            fprintf(replies,"%s{\"ssid\":\"%s\",\"priority\":%d,\"mode\":%u}",i?",":"",text,
                    r->body.list.entries[i].priority,r->body.list.entries[i].mode);
        }
        fprintf(replies,"]");
        break;
    case BS_CONTROL_SCAN_RESULTS:
        fprintf(replies,",\"total\":%u,\"count\":%u,\"state\":%u,\"scan_flags\":%u,\"bss\":[",r->body.scan.totalCount,
                r->body.scan.count,r->body.scan.state,r->body.scan.flags);
        for(unsigned i=0;i<r->body.scan.count && i<BS_CONTROL_MAX_SCAN_RESULTS;++i) {
            hex(text,r->body.scan.entries[i].ssid,r->body.scan.entries[i].ssidLength);
            fprintf(replies,"%s{\"ssid\":\"%s\",\"frequency\":%u,\"security\":%u}",i?",":"",text,
                    r->body.scan.entries[i].frequencyMHz,r->body.scan.entries[i].securityBits);
        }
        fprintf(replies,"]");
        break;
    default:
        fprintf(replies,",\"disposition\":%u,\"handle_matches\":%d",r->body.mutation.disposition,
                r->body.mutation.profileHandle && handleCount && r->body.mutation.profileHandle==handles[0]);
        break;
    }
    fprintf(replies,"}\n");fflush(replies);
}
static void *commands(void *unused) {
    (void)unused;char line[128];
    while(fgets(line,sizeof(line),stdin)) {
        line[strcspn(line,"\n")]=0;
        struct BSControlRequest r;memset(&r,0,sizeof(r));struct BSControlReply reply;memset(&reply,0,sizeof(reply));
        unsigned index=0;int priority=0;char word[16]={0};
        r.brokerEpoch=epoch;
        if(!strcmp(line,"status")){r.operation=BS_CONTROL_STATUS;r.brokerEpoch=0;}
        else if(!strcmp(line,"list"))r.operation=BS_CONTROL_LIST;
        else if(!strcmp(line,"scan"))r.operation=BS_CONTROL_SCAN;
        else if(!strcmp(line,"results"))r.operation=BS_CONTROL_SCAN_RESULTS;
        else if(!strcmp(line,"disconnect"))r.operation=BS_CONTROL_DISCONNECT;
        else if(sscanf(line,"connect %u",&index)==1 && index<handleCount) {
            r.operation=BS_CONTROL_CONNECT;r.expectedStoreGeneration=generation;r.body.profile.profileHandle=handles[index];
        } else if(sscanf(line,"priority %u %d",&index,&priority)==2 && index<handleCount) {
            r.operation=BS_CONTROL_SET_PRIORITY;r.expectedStoreGeneration=generation;
            r.body.priority.profileHandle=handles[index];r.body.priority.priority=priority;
        } else if(sscanf(line,"radio %15s",word)==1 && (!strcmp(word,"on") || !strcmp(word,"off"))) {
            r.operation=BS_CONTROL_RADIO;r.body.radio.state=!strcmp(word,"on")?BS_CONTROL_RADIO_ON:BS_CONTROL_RADIO_OFF;
        } else {fprintf(replies,"{\"command\":\"%s\",\"harness\":\"unknown\"}\n",line);fflush(replies);continue;}
        if(r.operation!=BS_CONTROL_STATUS && !epoch) {
            struct BSControlRequest s={0};s.operation=BS_CONTROL_STATUS;
            if(exchange(&s,&reply)){emit(line,&reply,1);continue;}
            r.brokerEpoch=epoch;
            if(r.expectedStoreGeneration)r.expectedStoreGeneration=generation;
        }
        int failed=exchange(&r,&reply);
        if(!failed && r.operation==BS_CONTROL_LIST && reply.result==BS_CONTROL_OK) {
            handleCount=reply.body.list.count;
            for(unsigned i=0;i<handleCount;++i)handles[i]=reply.body.list.entries[i].profileHandle;
        }
        emit(line,&reply,failed);
    }
    return NULL;
}
static void ready(void *context,BSControlServer *s,BSBrokerExecutor *executor) {
    (void)context;(void)executor;
    peerId=BSControlServerFixtureOpen(s,&peer);
    if(!peerId)abort();
    pthread_t thread;if(pthread_create(&thread,NULL,commands,NULL))abort();
    pthread_detach(thread);
}
int main(int argc,char **argv) {
    if(argc!=3)return 2;
    self=geteuid();if(!self)return 2; /* never as root */
    int fd=open(argv[2],O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
    if(fd<0 || !(replies=fdopen(fd,"a")))return 2;
    pthread_mutex_init(&peer.lock,NULL);peer.replied=dispatch_semaphore_create(0);
    struct BSServiceRuntime runtime;
    if(BSServicePrepare(argv[1],&runtime))return 78;
    static const struct BSBrokerDaemonHooks hooks={NULL,startServer,observe,ready};
    int status=BSBrokerRunWithHooks(&runtime,"en7",&hooks);
    BSServiceClose(&runtime);return status;
}
