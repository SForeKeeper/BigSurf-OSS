/* SPDX-License-Identifier: BSD-3-Clause */
#include "ControlClient.h"
#include "ControlPolicy.h"
#include "ControlServer.h"
#include "ServiceConfig.h"
#include "SecretStore.h"
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

struct BSControlClient {
    xpc_connection_t connection;
    dispatch_queue_t queue;
    uint64_t nextRequestId, timeoutNs;
    uint32_t flags;
    int closed, peerVerified;
};

/* One reply handler invocation is guaranteed per message by libxpc (a reply
 * or an error, including after cancellation), so the pending record is shared
 * by the waiter and that one handler and freed by whichever finishes last. */
struct Pending {
    _Atomic unsigned references;
    dispatch_semaphore_t done;
    xpc_object_t reply;
};
static void releasePending(struct Pending *p) {
    if(atomic_fetch_sub_explicit(&p->references,1,memory_order_acq_rel)!=1)return;
    if(p->reply)xpc_release(p->reply);
    dispatch_release(p->done);free(p);
}

static int zero(const void *bytes,size_t length) {
    const unsigned char *p=bytes;
    for(size_t i=0;i<length;++i)if(p[i])return 0;
    return 1;
}
#define TAIL_ZERO(reply,member) zero((const unsigned char *)&(reply)->body.member+sizeof((reply)->body.member), \
    sizeof((reply)->body)-sizeof((reply)->body.member))

/* ---------------- lifetime ---------------- */

static int optionsValid(const struct BSControlClientOptions *o) {
    return !o || (!o->reserved && !(o->flags&~(uint32_t)BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER) &&
                  o->timeoutNs<=BS_CONTROL_CLIENT_MAX_TIMEOUT_NS);
}
BSControlClient *BSControlClientCreateWithConnection(xpc_connection_t connection,
                                                     const struct BSControlClientOptions *options) {
    if(!connection || !optionsValid(options))return NULL;
    BSControlClient *c=calloc(1,sizeof(*c));
    if(!c)return NULL;
    c->queue=dispatch_queue_create("org.bigsurf.wifi.client",DISPATCH_QUEUE_SERIAL);
    if(!c->queue){free(c);return NULL;}
    c->flags=options?options->flags:0;
    c->timeoutNs=options && options->timeoutNs?options->timeoutNs:BS_CONTROL_CLIENT_DEFAULT_TIMEOUT_NS;
    do arc4random_buf(&c->nextRequestId,sizeof(c->nextRequestId)); while(!(c->nextRequestId>>=1));
    c->connection=connection;
    xpc_connection_set_target_queue(connection,c->queue);
    /* Errors are observed per request through the reply handler; this block
     * captures nothing so it can outlive the client. */
    xpc_connection_set_event_handler(connection,^(xpc_object_t event){ (void)event; });
    xpc_connection_resume(connection);
    return c;
}
BSControlClient *BSControlClientCreate(const struct BSControlClientOptions *options) {
    if(!optionsValid(options))return NULL;
    struct BSControlClientOptions o={BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER,0,BS_CONTROL_CLIENT_DEFAULT_TIMEOUT_NS};
    if(options){o.flags|=options->flags;if(options->timeoutNs)o.timeoutNs=options->timeoutNs;}
    /* System-domain lookup: the broker is a root LaunchDaemon. */
    xpc_connection_t connection=xpc_connection_create_mach_service(BS_CONTROL_MACH_SERVICE,NULL,
                                                                  XPC_CONNECTION_MACH_SERVICE_PRIVILEGED);
    if(!connection)return NULL;
    BSControlClient *c=BSControlClientCreateWithConnection(connection,&o);
    if(!c) {
        /* libxpc forbids releasing a connection that was never activated. */
        xpc_connection_set_event_handler(connection,^(xpc_object_t event){ (void)event; });
        xpc_connection_resume(connection);xpc_connection_cancel(connection);xpc_release(connection);
    }
    return c;
}
static void closeClient(BSControlClient *c) {
    if(c->closed)return;
    c->closed=1;xpc_connection_cancel(c->connection);
}
void BSControlClientDestroy(BSControlClient *c) {
    if(!c)return;
    closeClient(c);xpc_release(c->connection);dispatch_release(c->queue);
    BSSecretClear(c,sizeof(*c));free(c);
}
int BSControlClientIsClosed(const BSControlClient *c) { return !c || c->closed; }

/* ---------------- reply validation ---------------- */

static int isProfileWrite(uint32_t op) {
    return op==BS_CONTROL_SAVE || op==BS_CONTROL_FORGET || op==BS_CONTROL_SET_PRIORITY ||
           op==BS_CONTROL_REPLACE_SECRET;
}
static uint64_t requestHandle(const struct BSControlRequest *q) {
    switch(q->operation) {
    case BS_CONTROL_CONNECT: case BS_CONTROL_FORGET: return q->body.profile.profileHandle;
    case BS_CONTROL_SET_PRIORITY: return q->body.priority.profileHandle;
    case BS_CONTROL_SAVE: return q->body.save.profileHandle;
    case BS_CONTROL_REPLACE_SECRET: return q->body.replaceSecret.profileHandle;
    default: return 0;
    }
}
static int ssidCanonical(uint8_t length,const uint8_t *ssid,int allowEmpty) {
    if(length>BS_CONTROL_MAX_SSID || (!allowEmpty && !length))return 0;
    return zero(ssid+length,BS_CONTROL_MAX_SSID-length);
}
static int checkStatus(const struct BSControlReply *r) {
    const __typeof__(r->body.status) *s=&r->body.status;
    if(!TAIL_ZERO(r,status))return 0;
    if(s->supportedOperations&~(uint64_t)0xFFEULL)return 0;
    if(s->serviceState>BS_CONTROL_SERVICE_STOPPING || s->phase>BS_CONTROL_PHASE_COMPLETED ||
       s->portAuthorized>1 || (s->observationFlags&~3U) || s->radioState>BS_CONTROL_RADIO_UNSUPPORTED ||
       s->requestedRadioState>BS_CONTROL_RADIO_ON || s->lastError>BS_CONTROL_ERROR_LAST ||
       (s->supportedProfileModes&~BS_CONTROL_MODES_ALL) || s->hiddenProfilesSupported>1)return 0;
    if(!zero(s->reserved0,sizeof(s->reserved0)) || !zero(s->reserved1,sizeof(s->reserved1)) ||
       !ssidCanonical(s->ssidLength,s->ssid,1))return 0;
    /* Port authorization requires COMPLETED plus fresh supplicant and kernel. */
    if(s->portAuthorized && (s->phase!=BS_CONTROL_PHASE_COMPLETED || s->observationFlags!=3U))return 0;
    return 1;
}
static int checkList(const struct BSControlReply *r) {
    const __typeof__(r->body.list) *l=&r->body.list;
    if(!TAIL_ZERO(r,list) || l->count>BS_CONTROL_MAX_PROFILES || l->reserved)return 0;
    for(uint32_t i=0;i<BS_CONTROL_MAX_PROFILES;++i) {
        const struct BSControlProfile *p=l->entries+i;
        if(i>=l->count){if(!zero(p,sizeof(*p)))return 0;continue;}
        if(!p->profileHandle || p->mode>BS_CONTROL_MODE_LAST || p->hidden>1 ||
           p->priority< -999 || p->priority>999 || !zero(p->reserved,sizeof(p->reserved)) ||
           p->reservedTail || !ssidCanonical(p->ssidLength,p->ssid,0))return 0;
        for(uint32_t j=0;j<i;++j) {
            const struct BSControlProfile *o=l->entries+j;
            if(o->profileHandle==p->profileHandle ||
               (o->ssidLength==p->ssidLength && !memcmp(o->ssid,p->ssid,p->ssidLength)))return 0;
        }
    }
    return 1;
}
static int checkScan(const struct BSControlRequest *q,const struct BSControlReply *r) {
    const __typeof__(r->body.scan) *s=&r->body.scan;
    if(!TAIL_ZERO(r,scan) || !s->snapshotId || s->reserved || s->state>BS_CONTROL_SCAN_FAILED ||
       (s->flags&~3U) || s->totalCount>BS_CONTROL_MAX_SCAN_SNAPSHOT)return 0;
    if(q->body.scanResults.snapshotId && s->snapshotId!=q->body.scanResults.snapshotId)return 0;
    if(s->offset!=q->body.scanResults.offset || s->offset>s->totalCount)return 0;
    uint32_t remaining=s->totalCount-s->offset;
    uint32_t expected=remaining>BS_CONTROL_MAX_SCAN_RESULTS?BS_CONTROL_MAX_SCAN_RESULTS:remaining;
    if(s->count!=expected)return 0;
    if(s->nextOffset!=(s->offset+s->count<s->totalCount?s->offset+s->count:BS_CONTROL_SCAN_END))return 0;
    for(uint32_t i=0;i<BS_CONTROL_MAX_SCAN_RESULTS;++i) {
        const struct BSControlBSS *b=s->entries+i;
        if(i>=s->count){if(!zero(b,sizeof(*b)))return 0;continue;}
        if(b->reservedMl || (b->mlFlags&~15U) || (b->eml && !(b->mlFlags&BS_BSS_EML)))return 0;
        if(b->mlFlags) {
            if(!(b->mlFlags&BS_BSS_ML) || b->linkId>=15 || zero(b->mld,6) || (b->mld[0]&1))return 0;
        } else if(b->linkId || !zero(b->mld,6))return 0;
        if(!zero(b->reserved0,sizeof(b->reserved0)) || !zero(b->reserved1,sizeof(b->reserved1)) ||
           (b->securityBits&~0x7FFU) || !ssidCanonical(b->ssidLength,b->ssid,1))return 0;
    }
    return 1;
}
static int checkMutation(const struct BSControlRequest *q,const struct BSControlReply *r) {
    const uint32_t op=q->operation,d=r->body.mutation.disposition,result=r->result;
    const uint64_t handle=r->body.mutation.profileHandle,asked=requestHandle(q);
    if(!TAIL_ZERO(r,mutation) || r->body.mutation.reserved || d>BS_CONTROL_PERSISTENCE_INDETERMINATE)return 0;
    const int command=op==BS_CONTROL_CONNECT || op==BS_CONTROL_DISCONNECT || op==BS_CONTROL_SCAN;
    const int committed=d==BS_CONTROL_COMMITTED_APPLIED || d==BS_CONTROL_COMMITTED_NOT_APPLIED;
    switch(result) {
    case BS_CONTROL_OK:
        if(command?d!=BS_CONTROL_ACCEPTED:!committed)return 0;
        break;
    case BS_CONTROL_OUTCOME_UNKNOWN:
        /* A store commit whose RECONFIGURE outcome is unknown, or any effect
         * the broker itself cannot determine. */
        if(d!=BS_CONTROL_PERSISTENCE_INDETERMINATE &&
           !(d==BS_CONTROL_COMMITTED_NOT_APPLIED && isProfileWrite(op)))return 0;
        break;
    case BS_CONTROL_FAILED:
        /* Radio intent recorded by the kernel but its transition failed. */
        if(d!=BS_CONTROL_NOT_COMMITTED && !(d==BS_CONTROL_COMMITTED_NOT_APPLIED && op==BS_CONTROL_RADIO))return 0;
        break;
    default:
        if(d!=BS_CONTROL_NOT_COMMITTED)return 0;
    }
    switch(op) {
    case BS_CONTROL_DISCONNECT: case BS_CONTROL_SCAN: case BS_CONTROL_RADIO:
        return !handle;
    case BS_CONTROL_SAVE:
        if(committed)return handle && (!asked || handle==asked) &&
                            r->storeGeneration>q->expectedStoreGeneration;
        return !handle;
    case BS_CONTROL_FORGET:
        if(committed)return !handle && r->storeGeneration>q->expectedStoreGeneration;
        return !handle || handle==asked;
    case BS_CONTROL_SET_PRIORITY: case BS_CONTROL_REPLACE_SECRET:
        if(committed)return handle==asked && r->storeGeneration>q->expectedStoreGeneration;
        return !handle || handle==asked;
    case BS_CONTROL_CONNECT:
        if(result==BS_CONTROL_OK)return handle==asked;
        return !handle || handle==asked;
    default: return 0;
    }
}
static int checkReply(const struct BSControlRequest *q,const struct BSControlReply *r) {
    if(!q->requestId || r->version!=BS_CONTROL_VERSION || r->size!=sizeof(*r) ||
       r->operation!=q->operation || r->requestId!=q->requestId || r->result>BS_CONTROL_OUTCOME_UNKNOWN)return 0;
    const uint32_t op=q->operation,result=r->result;
    if(!r->brokerEpoch) {
        /* Transport/admission (or pre-context executor) refusal: never OK,
         * never carries broker state or a body. */
        if(r->storeGeneration || !zero(&r->body,sizeof(r->body)))return 0;
        return result==BS_CONTROL_INVALID || result==BS_CONTROL_DENIED || result==BS_CONTROL_UNAVAILABLE ||
               result==BS_CONTROL_STALE_CONSOLE || result==BS_CONTROL_FAILED || result==BS_CONTROL_BUSY;
    }
    if(result==BS_CONTROL_OK && q->brokerEpoch && r->brokerEpoch!=q->brokerEpoch)return 0;
    if(result==BS_CONTROL_STALE_EPOCH && (!q->brokerEpoch || r->brokerEpoch==q->brokerEpoch))return 0;
    if(!BSControlOperationIsMutation(op)) {
        if(result!=BS_CONTROL_OK)return zero(&r->body,sizeof(r->body));
        if(op==BS_CONTROL_STATUS)return checkStatus(r);
        if(op==BS_CONTROL_LIST)return checkList(r);
        if(op==BS_CONTROL_SCAN_RESULTS)return checkScan(q,r);
        return 0;
    }
    return checkMutation(q,r);
}
int BSControlClientValidateReply(const struct BSControlRequest *request,const void *bytes,size_t length,
                                 struct BSControlReply *reply) {
    if(reply)memset(reply,0,sizeof(*reply));
    if(!request || !bytes || !reply || length!=sizeof(struct BSControlReply))return -1;
    struct BSControlReply copy;memcpy(&copy,bytes,sizeof(copy));
    int ok=checkReply(request,&copy);
    if(ok)*reply=copy;
    BSSecretClear(&copy,sizeof(copy));
    return ok?0:-1;
}

/* ---------------- transport ---------------- */

#define NO_CREDENTIAL UINT32_MAX
static int transactChecked(BSControlClient *c,struct BSControlRequest *q,struct BSControlReply *reply,
                           uint32_t credentialMode) {
    const int mutation=BSControlOperationIsMutation(q->operation);
    int status;
    if(c->closed){status=BS_CONTROL_CLIENT_CLOSED;goto done;}
    if(mutation && (c->flags&BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER) && !c->peerVerified) {
        status=BS_CONTROL_CLIENT_UNVERIFIED_PEER;goto done;
    }
    q->requestId=c->nextRequestId++;
    if(!c->nextRequestId)c->nextRequestId=1;
    /* The broker's own validator: exact layout, ranges and canonical zeros. */
    if(BSControlValidateRequest(q,sizeof(*q))){status=BS_CONTROL_CLIENT_INVALID_ARGUMENT;goto done;}
    /* Shared with the broker: mode-specific credential rules (SAVE uses the
     * request's mode; REPLACE_SECRET the caller-supplied listed mode). */
    if(credentialMode!=NO_CREDENTIAL && BSControlValidateRequestCredential(q,sizeof(*q),credentialMode)) {
        status=BS_CONTROL_CLIENT_INVALID_ARGUMENT;goto done;
    }
    struct Pending *p=calloc(1,sizeof(*p));
    xpc_object_t message=p?xpc_dictionary_create(NULL,NULL,0):NULL;
    if(p)p->done=dispatch_semaphore_create(0);
    if(!message || !p->done) {
        if(message)xpc_release(message);
        if(p && p->done)dispatch_release(p->done);
        free(p);closeClient(c);
        status=BS_CONTROL_CLIENT_TRANSPORT; /* nothing was sent */
        goto done;
    }
    atomic_init(&p->references,2);
    /* libxpc copies these bytes; its copy cannot be cleared from here. */
    xpc_dictionary_set_data(message,BS_CONTROL_REQUEST_KEY,q,sizeof(*q));
    xpc_connection_send_message_with_reply(c->connection,message,c->queue,^(xpc_object_t r) {
        if(r)p->reply=xpc_retain(r);
        dispatch_semaphore_signal(p->done);releasePending(p);
    });
    xpc_release(message);
    const int64_t wait=c->timeoutNs>(uint64_t)INT64_MAX?INT64_MAX:(int64_t)c->timeoutNs;
    int valid=0,arrived=!dispatch_semaphore_wait(p->done,dispatch_time(DISPATCH_TIME_NOW,wait));
    int transport=1;
    if(arrived && p->reply && xpc_get_type(p->reply)==XPC_TYPE_DICTIONARY) {
        transport=0;
        xpc_object_t data=xpc_dictionary_get_count(p->reply)==1?
            xpc_dictionary_get_value(p->reply,BS_CONTROL_REPLY_KEY):NULL;
        valid=data && xpc_get_type(data)==XPC_TYPE_DATA &&
              !BSControlClientValidateReply(q,xpc_data_get_bytes_ptr(data),xpc_data_get_length(data),reply);
    }
    releasePending(p);
    int trusted=1;
    if(valid && (c->flags&BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER)) {
        /* Reliable once a message from the peer has been received. */
        trusted=xpc_connection_get_euid(c->connection)==0;
        if(trusted)c->peerVerified=1;
    }
    if(valid && trusted){status=BS_CONTROL_CLIENT_REPLY;goto done;}
    memset(reply,0,sizeof(*reply));closeClient(c);
    if(mutation)status=BS_CONTROL_CLIENT_OUTCOME_UNKNOWN;
    else if(!valid)status=transport?BS_CONTROL_CLIENT_TRANSPORT:BS_CONTROL_CLIENT_PROTOCOL;
    else status=BS_CONTROL_CLIENT_UNTRUSTED_PEER;
done:
    BSSecretClear(q,sizeof(*q));
    return status;
}
static int transact(BSControlClient *c,struct BSControlRequest *q,struct BSControlReply *reply) {
    return transactChecked(c,q,reply,NO_CREDENTIAL);
}
static int start(BSControlClient *c,struct BSControlRequest *q,struct BSControlReply *reply,uint32_t op,
                 uint64_t epoch,uint64_t generation) {
    memset(q,0,sizeof(*q));
    if(reply)memset(reply,0,sizeof(*reply));
    if(!c || !reply)return -1;
    q->version=BS_CONTROL_VERSION;q->size=sizeof(*q);q->operation=op;
    q->brokerEpoch=epoch;q->expectedStoreGeneration=generation;
    return 0;
}
static int invalid(struct BSControlRequest *q) {
    BSSecretClear(q,sizeof(*q));return BS_CONTROL_CLIENT_INVALID_ARGUMENT;
}

int BSControlClientStatus(BSControlClient *c,uint64_t epoch,struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_STATUS,epoch,0))return invalid(&q);
    return transact(c,&q,reply);
}
int BSControlClientList(BSControlClient *c,uint64_t epoch,struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_LIST,epoch,0))return invalid(&q);
    return transact(c,&q,reply);
}
int BSControlClientScanResults(BSControlClient *c,uint64_t epoch,uint64_t snapshot,uint32_t offset,
                               struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_SCAN_RESULTS,epoch,0) || !epoch)return invalid(&q);
    q.body.scanResults.snapshotId=snapshot;q.body.scanResults.offset=offset;
    return transact(c,&q,reply);
}
static int simple(BSControlClient *c,uint32_t op,uint64_t epoch,struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,op,epoch,0) || !epoch)return invalid(&q);
    return transact(c,&q,reply);
}
int BSControlClientScan(BSControlClient *c,uint64_t epoch,struct BSControlReply *reply) {
    return simple(c,BS_CONTROL_SCAN,epoch,reply);
}
int BSControlClientDisconnect(BSControlClient *c,uint64_t epoch,struct BSControlReply *reply) {
    return simple(c,BS_CONTROL_DISCONNECT,epoch,reply);
}
int BSControlClientRadio(BSControlClient *c,uint64_t epoch,uint32_t state,struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_RADIO,epoch,0) || !epoch ||
       (state!=BS_CONTROL_RADIO_ON && state!=BS_CONTROL_RADIO_OFF))return invalid(&q);
    q.body.radio.state=state;
    return transact(c,&q,reply);
}
static int profile(BSControlClient *c,uint32_t op,uint64_t epoch,uint64_t generation,uint64_t handle,
                   struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,op,epoch,generation) || !epoch || !handle)return invalid(&q);
    q.body.profile.profileHandle=handle;
    return transact(c,&q,reply);
}
int BSControlClientConnect(BSControlClient *c,uint64_t epoch,uint64_t generation,uint64_t handle,
                           struct BSControlReply *reply) {
    return profile(c,BS_CONTROL_CONNECT,epoch,generation,handle,reply);
}
int BSControlClientForget(BSControlClient *c,uint64_t epoch,uint64_t generation,uint64_t handle,
                          struct BSControlReply *reply) {
    return profile(c,BS_CONTROL_FORGET,epoch,generation,handle,reply);
}
int BSControlClientSetPriority(BSControlClient *c,uint64_t epoch,uint64_t generation,uint64_t handle,
                               int32_t priority,struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_SET_PRIORITY,epoch,generation) || !epoch || !handle ||
       priority< -999 || priority>999)return invalid(&q);
    q.body.priority.profileHandle=handle;q.body.priority.priority=priority;
    return transact(c,&q,reply);
}
int BSControlClientSave(BSControlClient *c,uint64_t epoch,uint64_t generation,
                        const struct BSControlClientProfile *p,const uint8_t *secret,size_t secretLength,
                        struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_SAVE,epoch,generation) || !epoch || !p || !p->ssid ||
       !p->ssidLength || p->ssidLength>BS_CONTROL_MAX_SSID || p->mode>BS_CONTROL_MODE_TRANSITION_H2E ||
       p->hidden>1 || p->priority< -999 || p->priority>999 || secretLength>BS_CONTROL_MAX_SECRET ||
       (secretLength && !secret))return invalid(&q);
    q.body.save.profileHandle=p->profileHandle;q.body.save.mode=p->mode;q.body.save.hidden=p->hidden;
    q.body.save.priority=p->priority;q.body.save.ssidLength=(uint8_t)p->ssidLength;
    memcpy(q.body.save.ssid,p->ssid,p->ssidLength);
    q.body.save.secretLength=(uint32_t)secretLength;
    if(secretLength)memcpy(q.body.save.secret,secret,secretLength);
    return transactChecked(c,&q,reply,0);
}
int BSControlClientSaveEnterprise(BSControlClient *c,uint64_t epoch,uint64_t generation,
                                  const struct BSControlClientProfile *p,const struct BSControlClientEnterprise *e,
                                  const uint8_t *secret,size_t secretLength,struct BSControlReply *reply) {
    struct BSControlRequest *q=calloc(1,sizeof(*q));
    if(!q){if(reply)memset(reply,0,sizeof(*reply));return BS_CONTROL_CLIENT_INVALID_ARGUMENT;}
    int status;
    if(start(c,q,reply,BS_CONTROL_SAVE,epoch,generation) || !epoch || !p || !e || !p->ssid ||
       !p->ssidLength || p->ssidLength>BS_CONTROL_MAX_SSID ||
       (p->mode!=BS_CONTROL_MODE_EAP_WPA2 && p->mode!=BS_CONTROL_MODE_EAP_WPA3) ||
       p->hidden>1 || p->priority< -999 || p->priority>999 || !secret || !secretLength ||
       secretLength>BS_CONTROL_MAX_SECRET || e->method>UINT8_MAX || e->phase2>UINT8_MAX || e->trust>UINT8_MAX ||
       e->identityLength>BS_CONTROL_MAX_EAP_TEXT || e->anonymousLength>BS_CONTROL_MAX_EAP_TEXT ||
       e->serverNameLength>BS_CONTROL_MAX_EAP_TEXT || e->caLength>BS_CONTROL_MAX_EAP_FILE ||
       e->clientLength>BS_CONTROL_MAX_EAP_FILE || (e->identityLength && !e->identity) ||
       (e->anonymousLength && !e->anonymous) || (e->serverNameLength && !e->serverName) ||
       (e->caLength && !e->ca) || (e->clientLength && !e->client)) {
        status=invalid(q);goto done;
    }
    __typeof__(q->body.save) *s=&q->body.save;
    s->profileHandle=p->profileHandle;s->mode=p->mode;s->hidden=p->hidden;s->priority=p->priority;
    s->ssidLength=(uint8_t)p->ssidLength;memcpy(s->ssid,p->ssid,p->ssidLength);
    s->secretLength=(uint32_t)secretLength;memcpy(s->secret,secret,secretLength);
    s->method=(uint8_t)e->method;s->phase2=(uint8_t)e->phase2;s->trust=(uint8_t)e->trust;
    s->identityLength=(uint8_t)e->identityLength;s->anonymousLength=(uint8_t)e->anonymousLength;
    s->serverNameLength=(uint8_t)e->serverNameLength;
    if(e->identityLength)memcpy(s->identity,e->identity,e->identityLength);
    if(e->anonymousLength)memcpy(s->anonymous,e->anonymous,e->anonymousLength);
    if(e->serverNameLength)memcpy(s->serverName,e->serverName,e->serverNameLength);
    s->caLength=e->caLength;s->clientLength=e->clientLength;
    if(e->caLength)memcpy(s->ca,e->ca,e->caLength);
    if(e->clientLength)memcpy(s->client,e->client,e->clientLength);
    status=transactChecked(c,q,reply,0);
done:
    BSSecretClear(q,sizeof(*q));free(q);
    return status;
}
int BSControlClientReplaceSecret(BSControlClient *c,uint64_t epoch,uint64_t generation,uint64_t handle,
                                 uint32_t mode,const uint8_t *secret,size_t secretLength,
                                 struct BSControlReply *reply) {
    struct BSControlRequest q;
    if(start(c,&q,reply,BS_CONTROL_REPLACE_SECRET,epoch,generation) || !epoch || !handle || !secret ||
       !secretLength || secretLength>BS_CONTROL_MAX_SECRET || mode==BS_CONTROL_MODE_OPEN ||
       mode>BS_CONTROL_MODE_LAST)return invalid(&q);
    q.body.replaceSecret.profileHandle=handle;q.body.replaceSecret.secretLength=(uint32_t)secretLength;
    memcpy(q.body.replaceSecret.secret,secret,secretLength);
    return transactChecked(c,&q,reply,mode);
}

/* ---------------- text ---------------- */

const char *BSControlClientStatusName(int status) {
    static const char *const names[]={"reply","invalid-argument","closed","transport","protocol",
        "outcome-unknown","untrusted-peer","unverified-peer"};
    return status>=0 && (size_t)status<sizeof(names)/sizeof(names[0])?names[status]:"unknown";
}
const char *BSControlResultName(uint32_t result) {
    static const char *const names[]={"ok","invalid","denied","unavailable","stale-console","not-found",
        "failed","unsupported","busy","conflict","stale-epoch","timeout","outcome-unknown"};
    return result<sizeof(names)/sizeof(names[0])?names[result]:"unknown";
}
static const char *const modeNames[]={"open","wpa2","sae","transition","sae-h2e","transition-h2e","eap-wpa2","eap-wpa3"};
const char *BSControlModeName(uint32_t mode) {
    return mode<sizeof(modeNames)/sizeof(modeNames[0])?modeNames[mode]:"unknown";
}
int BSControlModeParse(const char *name,uint32_t *mode) {
    if(!name || !mode)return -1;
    for(uint32_t i=0;i<sizeof(modeNames)/sizeof(modeNames[0]);++i)
        if(!strcmp(name,modeNames[i])){*mode=i;return 0;}
    return -1;
}
/* Well-formed shortest-form UTF-8 scalar value (no surrogates). */
static size_t utf8(const uint8_t *s,size_t n,uint32_t *cp) {
    if(s[0]<0xC2 || s[0]>0xF4)return 0;
    size_t length=s[0]<0xE0?2:s[0]<0xF0?3:4;
    if(length>n)return 0;
    uint32_t v=s[0]&(length==2?0x1F:length==3?0x0F:0x07);
    for(size_t i=1;i<length;++i){if((s[i]&0xC0)!=0x80)return 0;v=v<<6|(s[i]&0x3F);}
    if((length==3 && v<0x800) || (length==4 && (v<0x10000 || v>0x10FFFF)) || (v>=0xD800 && v<=0xDFFF))return 0;
    *cp=v;return length;
}
/* Exclude C1 controls, invisible/format and bidirectional controls, fillers,
 * tags and noncharacters: they could disguise or reorder displayed SSIDs. */
static int displayable(uint32_t v) {
    if(v<0xA0 || v==0xAD || v==0x34F || v==0x61C || v==0x115F || v==0x1160 || v==0x17B4 || v==0x17B5 ||
       (v>=0x180B && v<=0x180F) || (v>=0x200B && v<=0x200F) || (v>=0x2028 && v<=0x202E) ||
       (v>=0x2060 && v<=0x206F) || v==0x3164 || (v>=0xFE00 && v<=0xFE0F) || v==0xFEFF || v==0xFFA0 ||
       (v>=0xFFF0 && v<=0xFFFB) || (v>=0xFDD0 && v<=0xFDEF) || (v&0xFFFE)==0xFFFE ||
       (v>=0xE0000 && v<=0xE0FFF))return 0;
    return 1;
}
size_t BSControlFormatSsid(const uint8_t *ssid,size_t length,char *text,size_t capacity) {
    static const char digits[]="0123456789abcdef";
    size_t used=0;
    #define EMIT(c) do { if(used+1<capacity)text[used]=(char)(c); ++used; } while(0)
    for(size_t i=0;ssid && i<length;) {
        uint8_t b=ssid[i];uint32_t cp;size_t n;
        if(b>=0x20 && b<0x7F) {
            if(b=='"' || b=='\\')EMIT('\\');
            EMIT(b);++i;
        } else if((n=utf8(ssid+i,length-i,&cp)) && displayable(cp)) {
            for(size_t j=0;j<n;++j)EMIT(ssid[i+j]);
            i+=n;
        } else {
            EMIT('\\');EMIT('x');EMIT(digits[b>>4]);EMIT(digits[b&15]);++i;
        }
    }
    #undef EMIT
    if(capacity)text[used<capacity?used:capacity-1]=0;
    return used;
}
