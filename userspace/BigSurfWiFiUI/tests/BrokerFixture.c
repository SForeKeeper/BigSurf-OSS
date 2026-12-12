/* SPDX-License-Identifier: BSD-3-Clause */
/* See BrokerFixture.h. Modeled on the end-to-end part of
 * userspace/BigSurfSupplicant/tests/ControlClientTests.c. */
#include "BrokerFixture.h"
#include "../../BigSurfSupplicant/BrokerExecutor.h"
#include "../../BigSurfSupplicant/tests/ControlServerFixture.h"
#include "SupplicantABI.h"
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define REQUIRE(x) do { if(!(x)) { fprintf(stderr,"fixture: %s:%d: %s\n",__FILE__,__LINE__,#x); abort(); } } while(0)

static struct {
    pthread_mutex_t lock;
    char root[256];
    char written[BS_SERVICE_CONFIG_MAX], applied[BS_SERVICE_CONFIG_MAX];
    unsigned mutations[16];
    unsigned bssCount, radioCapable, joined, eventSent, statusPolls;
    enum BSUIFixtureJoin join;
    uint32_t selectedId;
    int selected;
    uid_t console;
    uint64_t consoleGeneration, clock;
    BSBrokerExecutor *executor;
    BSControlServer *server;
    xpc_connection_t listener;
    xpc_endpoint_t endpoint;
} fx={.lock=PTHREAD_MUTEX_INITIALIZER};

/* Network id -> id_str from the applied configuration, in order. */
static int idStringFor(uint32_t id,char *out,size_t capacity) {
    const char *p=fx.applied;uint32_t index=0;
    while((p=strstr(p,"id_str=\""))) {
        p+=8;const char *end=strchr(p,'"');REQUIRE(end && (size_t)(end-p)<capacity);
        if(index++==id){memcpy(out,p,(size_t)(end-p));out[end-p]=0;return 0;}
        p=end;
    }
    return -1;
}
/* SSID of network id from the applied configuration (hex form ssid=HEX). */
static size_t ssidFor(uint32_t id,uint8_t *ssid) {
    const char *p=fx.applied;uint32_t index=0;
    while((p=strstr(p,"\n ssid="))) {
        p+=7;
        if(index++==id) {
            size_t n=0;
            while(n<32 && p[2*n] && p[2*n]!='\n') {unsigned v;sscanf(p+2*n,"%2x",&v);ssid[n++]=(uint8_t)v;}
            return n;
        }
    }
    return 0;
}

static enum BSControlOutcome fMutate(void *c,enum BSControlMutation op,uint32_t id) {
    (void)c;pthread_mutex_lock(&fx.lock);
    if((unsigned)op<16)++fx.mutations[op];
    if(op==BS_WPA_RECONFIGURE)memcpy(fx.applied,fx.written,sizeof(fx.applied));
    if(op==BS_WPA_SELECT_NETWORK){fx.selected=1;fx.selectedId=id;fx.joined=0;fx.eventSent=0;fx.statusPolls=0;}
    if(op==BS_WPA_DISCONNECT){fx.selected=0;fx.joined=0;}
    pthread_mutex_unlock(&fx.lock);return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome fStatus(void *c,struct BSControlStatus *s) {
    (void)c;memset(s,0,sizeof(*s));
    struct BSControlEvent event;memset(&event,0,sizeof(event));int send=0;
    pthread_mutex_lock(&fx.lock);
    s->state=BS_CONTROL_STATE_DISCONNECTED;
    if(fx.selected) {
        ++fx.statusPolls;
        if(fx.join==BSUI_JOIN_SUCCEEDS && fx.statusPolls>=2)fx.joined=1;
        if(fx.join==BSUI_JOIN_SUCCEEDS && !fx.joined)s->state=BS_CONTROL_STATE_4WAY_HANDSHAKE;
        if(fx.joined)s->state=BS_CONTROL_STATE_COMPLETED;
        if(fx.join==BSUI_JOIN_WRONG_KEY && !fx.eventSent && fx.statusPolls>=2) {
            event.kind=BS_CONTROL_EVENT_SSID_TEMP_DISABLED;
            snprintf(event.text,sizeof(event.text),"<3>CTRL-EVENT-SSID-TEMP-DISABLED id=0 ssid=\"x\" auth_failures=1 duration=10 reason=WRONG_KEY");
            event.length=strlen(event.text);send=1;fx.eventSent=1;
        }
        if(fx.join==BSUI_JOIN_NOT_FOUND && !fx.eventSent) {
            event.kind=BS_CONTROL_EVENT_NETWORK_NOT_FOUND;
            snprintf(event.text,sizeof(event.text),"<3>CTRL-EVENT-NETWORK-NOT-FOUND");
            event.length=strlen(event.text);send=1;fx.eventSent=1;
        }
        if(s->state>=BS_CONTROL_STATE_4WAY_HANDSHAKE && !idStringFor(fx.selectedId,s->idString,sizeof(s->idString))) {
            s->hasIdString=1;s->hasNetworkId=1;s->networkId=fx.selectedId;
            s->hasBssid=1;s->bssid[0]=2;s->bssid[5]=1;
            s->hasFrequency=1;s->frequency=5180;
            s->ssidLength=ssidFor(fx.selectedId,s->ssid);s->hasSsid=s->ssidLength>0;
        }
    }
    BSBrokerExecutor *executor=fx.executor;
    pthread_mutex_unlock(&fx.lock);
    if(send && executor)BSBrokerExecutorNoteEvent(executor,&event);
    return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome fMap(void *c,struct BSControlNetworkMap *m) {
    (void)c;memset(m,0,sizeof(*m));pthread_mutex_lock(&fx.lock);
    const char *p=fx.applied;
    while((p=strstr(p,"id_str=\"")) && m->count<BS_CONTROL_NETWORKS_MAX) {
        p+=8;const char *end=strchr(p,'"');REQUIRE(end && end-p<=64);
        struct BSControlNetworkMapEntry *e=m->entries+m->count;
        e->id=m->count;e->hasIdString=1;memcpy(e->idString,p,(size_t)(end-p));++m->count;p=end;
    }
    pthread_mutex_unlock(&fx.lock);return BS_WPA_ACCEPTED;
}
/* BSS 0: "a\x1b[m" open; BSS 1: the associated "lab" BSS 02:..:01 with
 * WPA2+SAE; others alternate WPA2 / open "net". */
static enum BSControlOutcome fBss(void *c,int first,uint32_t previous,struct BSControlBss *b) {
    (void)c;memset(b,0,sizeof(*b));
    unsigned index=first?0:previous+1-100;
    pthread_mutex_lock(&fx.lock);unsigned count=fx.bssCount;pthread_mutex_unlock(&fx.lock);
    if(index>=count)return BS_WPA_END;
    b->id=100+index;b->bssid[0]=2;b->bssid[5]=(uint8_t)index;b->hasFrequency=1;b->frequency=index==1?5180:2412;
    b->hasLevel=1;b->level=-40-(int32_t)index;b->hasSsid=1;
    if(index==0){b->ssidLength=4;memcpy(b->ssid,"a\x1b[m",4);snprintf(b->flags,sizeof(b->flags),"[ESS]");}
    else if(index==1){b->ssidLength=3;memcpy(b->ssid,"lab",3);snprintf(b->flags,sizeof(b->flags),"[RSN-PSK+SAE-CCMP][ESS]");}
    else {
        b->ssidLength=3;memcpy(b->ssid,"net",3);
        snprintf(b->flags,sizeof(b->flags),index%2?"[WPA2-PSK-CCMP][ESS]":"[WPA2-EAP-CCMP][ESS]");
    }
    return BS_WPA_ACCEPTED;
}
static int fObserve(void *c,struct BSBrokerDriverObservation *o) {
    (void)c;memset(o,0,sizeof(*o));pthread_mutex_lock(&fx.lock);
    o->capabilities=BS_SUPPLICANT_CAP_SCAN_REQUEST|(fx.radioCapable?BS_SUPPLICANT_CAP_RADIO_POWER:0);
    o->generation=3;o->bound=1;o->authorized=fx.joined;
    if(fx.radioCapable){o->radioValid=1;o->radioIntent=BS_SUPPLICANT_RADIO_INTENT_ON;o->radioState=BS_SUPPLICANT_RADIO_STATE_ON;}
    pthread_mutex_unlock(&fx.lock);return 0;
}
static enum BSBrokerChildState fChild(void *c) { (void)c;return BS_BROKER_CHILD_RUNNING; }
static int fRespawn(void *c) { (void)c;return -1; }
static int fWrite(void *c,const char *text) {
    (void)c;pthread_mutex_lock(&fx.lock);REQUIRE(strlen(text)<sizeof(fx.written));strcpy(fx.written,text);
    pthread_mutex_unlock(&fx.lock);return 0;
}
static uint64_t fClock(void *c) { (void)c;pthread_mutex_lock(&fx.lock);uint64_t v=fx.clock+=1000000ULL;pthread_mutex_unlock(&fx.lock);return v; }

struct NetPeer { xpc_connection_t connection; uint64_t id; int refused; };
static uid_t fxEuid(void *c,void *peer) { (void)c;return xpc_connection_get_euid(((struct NetPeer *)peer)->connection); }
/* The server's own console cache runs on this sampler (uid 0: login window). */
static int fxSample(void *c,uid_t *uid,char *name,size_t capacity) {
    (void)c;pthread_mutex_lock(&fx.lock);*uid=fx.console;pthread_mutex_unlock(&fx.lock);
    snprintf(name,capacity,"%s",*uid?"console-user":"loginwindow");return 0;
}
static uint64_t fxClock(void *c) { (void)c;return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static xpc_object_t fxMakeReply(void *c,xpc_object_t inbound) { (void)c;return xpc_dictionary_create_reply(inbound); }
static void fxSend(void *c,void *peer,xpc_object_t reply) {
    (void)c;xpc_connection_send_message(((struct NetPeer *)peer)->connection,reply);
}

int BSUIFixtureStart(const char *root,unsigned bssCount) {
    REQUIRE(root && root[0]=='/' && strlen(root)<sizeof(fx.root)-32 && !fx.server);
    strcpy(fx.root,root);fx.bssCount=bssCount;fx.console=getuid();fx.consoleGeneration=1;
    char path[512];snprintf(path,sizeof(path),"%s/credentials",root);
    if(mkdir(path,0700))return -1;
    snprintf(path,sizeof(path),"%s/profiles.conf",root);
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0600);if(fd<0)return -1;
    REQUIRE(write(fd,"bigsurf-profiles 2 1\n",21)==21);close(fd);
    struct BSProfileStore store;if(BSProfileStoreOpen(root,&store)!=BS_PROFILE_OK)return -1;
    struct BSProfileDocument d;if(BSProfileStoreLoad(&store,&d)!=BS_PROFILE_OK)return -1;
    char text[BS_SERVICE_CONFIG_MAX];REQUIRE(!BSProfileRender(&d,root,0,text,sizeof(text)));
    strcpy(fx.applied,text);strcpy(fx.written,text);
    struct BSBrokerBackend backend={NULL,fMutate,fStatus,fMap,fBss,fObserve,fChild,fRespawn,fWrite,fClock,NULL,NULL};
    unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES];REQUIRE(BSProfileStoreHandleKey(&store,key)==BS_PROFILE_OK);
    BSBrokerExecutor *executor=BSBrokerExecutorCreate(root,&store,&d,key,&backend);REQUIRE(executor);
    struct BSControlServerConfig config={BSBrokerExecute,executor,BSBrokerExecutorRetain,BSBrokerExecutorRelease};
    struct BSControlServerFixture hooks={NULL,fxEuid,NULL,fxClock,fxMakeReply,fxSend,NULL,NULL,NULL,fxSample};
    fx.server=BSControlServerFixtureCreate(&config,&hooks);REQUIRE(fx.server);
    pthread_mutex_lock(&fx.lock);fx.executor=executor;pthread_mutex_unlock(&fx.lock); /* the server keeps it alive */
    dispatch_queue_t queue=dispatch_queue_create("ui-test.broker-listener",DISPATCH_QUEUE_SERIAL);
    fx.listener=xpc_connection_create(NULL,queue);REQUIRE(fx.listener);
    BSControlServer *server=fx.server;
    xpc_connection_set_event_handler(fx.listener,^(xpc_object_t event) {
        if(xpc_get_type(event)!=XPC_TYPE_CONNECTION)return;
        struct NetPeer *peer=calloc(1,sizeof(*peer));REQUIRE(peer);
        peer->connection=(xpc_connection_t)xpc_retain(event);
        xpc_connection_set_event_handler(peer->connection,^(xpc_object_t message) {
            if(xpc_get_type(message)==XPC_TYPE_DICTIONARY) {
                /* As the native listener: typed refusal, after one fresh
                 * console sample, for a peer the policy refuses. */
                if(!peer->id && !peer->refused) {
                    peer->id=BSControlServerFixtureAccept(server,peer,message);
                    if(!peer->id){peer->refused=1;return;}
                }
                if(peer->id)BSControlServerFixtureSubmit(server,peer->id,message);
                else xpc_connection_cancel(peer->connection);
            } else if(peer->id){BSControlServerFixtureClose(server,peer->id);peer->id=0;}
        });
        xpc_connection_resume(peer->connection);
    });
    xpc_connection_resume(fx.listener);
    fx.endpoint=xpc_endpoint_create(fx.listener);REQUIRE(fx.endpoint);
    return 0;
}
BSControlClient *BSUIFixtureClient(void) {
    xpc_connection_t c=xpc_connection_create_from_endpoint(fx.endpoint);REQUIRE(c);
    struct BSControlClientOptions o={0,0,5ULL*NSEC_PER_SEC};
    return BSControlClientCreateWithConnection(c,&o);
}
void BSUIFixtureSetJoin(enum BSUIFixtureJoin join) { pthread_mutex_lock(&fx.lock);fx.join=join;pthread_mutex_unlock(&fx.lock); }
void BSUIFixtureSetConsole(uid_t uid,int notify) {
    pthread_mutex_lock(&fx.lock);fx.console=uid;pthread_mutex_unlock(&fx.lock);
    if(notify)BSControlServerFixtureConsoleNotify(fx.server);
}
void BSUIFixtureSetRadioCapability(int capable) {
    pthread_mutex_lock(&fx.lock);fx.radioCapable=capable?1:0;pthread_mutex_unlock(&fx.lock);
}
unsigned BSUIFixtureMutations(unsigned operation) {
    pthread_mutex_lock(&fx.lock);unsigned v=operation<16?fx.mutations[operation]:0;pthread_mutex_unlock(&fx.lock);return v;
}
long BSUIFixtureCredential(const char *ssidHex,uint8_t *bytes,size_t capacity) {
    char path[512];snprintf(path,sizeof(path),"%s/profiles.conf",fx.root);
    char text[8192];int fd=open(path,O_RDONLY);if(fd<0)return -1;
    ssize_t n=read(fd,text,sizeof(text)-1);close(fd);if(n<0)return -1;text[n]=0;
    char needle[80];snprintf(needle,sizeof(needle)," %s ",ssidHex);
    const char *line=strstr(text,needle);if(!line)return -1;
    const char *end=strchr(line,'\n');if(!end)return -1;
    const char *id=end;while(id>line && id[-1]!=' ')--id;
    snprintf(path,sizeof(path),"%s/credentials/%.*s",fx.root,(int)(end-id),id);
    fd=open(path,O_RDONLY|O_NOFOLLOW);if(fd<0)return -1;
    n=read(fd,bytes,capacity);close(fd);return n;
}
int BSUIFixtureConfigContains(const uint8_t *bytes,size_t length) {
    pthread_mutex_lock(&fx.lock);
    int found=length && (memmem(fx.written,strlen(fx.written),bytes,length) || memmem(fx.applied,strlen(fx.applied),bytes,length));
    pthread_mutex_unlock(&fx.lock);return found?1:0;
}
void BSUIFixtureStop(void) { if(fx.server)BSControlServerStop(fx.server); }
