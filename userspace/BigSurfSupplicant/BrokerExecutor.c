/* SPDX-License-Identifier: BSD-3-Clause */
#include "BrokerExecutor.h"
#include "BrokerLog.h"
#include "SupplicantABI.h"
#include "SecretStore.h"
#include <CommonCrypto/CommonHMAC.h>
#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

_Static_assert(BS_CONTROL_MAX_PROFILES == BS_SERVICE_NETWORKS, "profile bound mirrors store");
_Static_assert(BS_CONTROL_MODE_TRANSITION_H2E == 5, "protocol modes mirror store modes");

struct Handle { char id[65]; uint64_t handle; };
struct Snapshot {
    uint64_t id, observedAt;
    uint32_t state, flags, count;
    struct BSControlBSS entries[BS_CONTROL_MAX_SCAN_SNAPSHOT];
};

struct BSBrokerExecutor {
    _Atomic unsigned references;
    struct BSBrokerBackend backend;
    char root[128];
    uint64_t epoch;
    /* Lock order: commit -> scan -> state. state is never held across a
     * backend call. commit serializes every mutation and all store access. */
    pthread_mutex_t commit, scan, state;
    /* commit only */
    struct BSProfileStore store;
    struct BSProfileRetirement pending;
    unsigned pendingValid, storeUncertain;
    /* state */
    struct BSProfileDocument document;
    unsigned storeAvailable;
    struct Handle handles[BS_SERVICE_NETWORKS];
    unsigned handleCount;
    unsigned join;
    char selected[65];
    /* NETWORK-NOT-FOUND events since the selection was made (state). */
    unsigned selectionMisses;
    uint32_t lastError, scanState, shuttingDown;
    uint64_t nextSnapshot;
    unsigned snapshotValid;
    struct Snapshot snapshot;
    /* state: terminal lease error of the current incident (0 when none). */
    uint32_t leaseError;
    /* commit: automatic lease-loss restart bookkeeping. */
    unsigned autoRestarted;
    uint64_t autoRestartAt;
    unsigned char handleKey[BS_PROFILE_HANDLE_KEY_BYTES];
};

static uint64_t randomNonzero(void) {
    uint64_t value=0;
    while(!value)arc4random_buf(&value,sizeof(value));
    return value;
}
static uint64_t now(const BSBrokerExecutor *e) { return e->backend.clockNs(e->backend.context); }

/* ---------------- state helpers (state lock held) ---------------- */

static uint64_t handleFor(const BSBrokerExecutor *e,const char *id) {
    for(unsigned i=0;i<e->handleCount;++i)if(!strcmp(e->handles[i].id,id))return e->handles[i].handle;
    return 0;
}
/* HMAC-SHA256(installation key, label || ID || counter), first 64 bits. The
 * key never leaves the broker, so a handle reveals nothing about the ID. */
static uint64_t deriveHandle(const BSBrokerExecutor *e,const char *id,uint8_t counter) {
    static const char label[]="bigsurf-profile-handle-v1";
    uint8_t message[sizeof(label)+BS_CONTROL_ID_STRING_MAX+2];
    const size_t n=strnlen(id,BS_CONTROL_ID_STRING_MAX);
    memcpy(message,label,sizeof(label));memcpy(message+sizeof(label),id,n);
    message[sizeof(label)+n]=0;message[sizeof(label)+n+1]=counter;
    uint8_t mac[CC_SHA256_DIGEST_LENGTH];
    CCHmac(kCCHmacAlgSHA256,e->handleKey,sizeof(e->handleKey),message,sizeof(label)+n+2,mac);
    uint64_t value=0;for(unsigned i=0;i<8;++i)value|=(uint64_t)mac[i]<<(8*i);
    BSSecretClear(mac,sizeof(mac));BSSecretClear(message,sizeof(message));
    return value;
}
/* Handles are deterministic per profile ID (stable across restarts) and never
 * reused for another ID within this epoch: the counter only advances on the
 * astronomically unlikely zero or collision. */
static void setDocument(BSBrokerExecutor *e,const struct BSProfileDocument *d) {
    struct Handle next[BS_SERVICE_NETWORKS];unsigned count=0;
    for(unsigned i=0;i<d->count;++i) {
        const char *id=d->entries[i].network.id;
        uint64_t handle=handleFor(e,id);
        for(unsigned counter=0;!handle;++counter) {
            if(counter>255)abort(); /* 256 consecutive 64-bit collisions: broken HMAC */
            handle=deriveHandle(e,id,(uint8_t)counter);
            for(unsigned j=0;j<count;++j)if(next[j].handle==handle)handle=0;
            for(unsigned j=0;handle && j<e->handleCount;++j)if(e->handles[j].handle==handle)handle=0;
        }
        snprintf(next[count].id,sizeof(next[count].id),"%s",id);next[count++].handle=handle;
    }
    memcpy(e->handles,next,sizeof(next));e->handleCount=count;
    e->document=*d;e->storeAvailable=1;
    if(e->join==BS_PROFILE_JOIN_SELECTED) {
        unsigned found=0;
        for(unsigned i=0;i<d->count;++i)if(!strcmp(d->entries[i].network.id,e->selected))found=1;
        /* A forgotten selection leaves automatic join of the remaining
         * profiles, as after the selected network fails to appear. */
        if(!found){e->join=BS_PROFILE_JOIN_AUTOMATIC;e->selected[0]=0;e->selectionMisses=0;}
    }
    BSSecretClear(next,sizeof(next));
}
static int resolve(const BSBrokerExecutor *e,uint64_t handle,struct BSSavedProfile *profile) {
    if(!handle)return -1;
    for(unsigned i=0;i<e->handleCount;++i)if(e->handles[i].handle==handle) {
        for(unsigned j=0;j<e->document.count;++j)
            if(!strcmp(e->document.entries[j].network.id,e->handles[i].id)){*profile=e->document.entries[j];return 0;}
    }
    return -1;
}
static uint64_t generationLocked(const BSBrokerExecutor *e) {
    return e->storeAvailable?e->document.generation:0;
}

static void lock(pthread_mutex_t *m) { if(pthread_mutex_lock(m))abort(); }
static void unlock(pthread_mutex_t *m) { if(pthread_mutex_unlock(m))abort(); }

/* ---------------- lifetime ---------------- */

BSBrokerExecutor *BSBrokerExecutorCreate(const char *root,struct BSProfileStore *store,
    const struct BSProfileDocument *document,const unsigned char handleKey[BS_PROFILE_HANDLE_KEY_BYTES],
    const struct BSBrokerBackend *b) {
    if(!root || !BSServiceRootValid(root) || strlen(root)>=sizeof(((BSBrokerExecutor *)0)->root) ||
       !store || store->lock<0 || !document || BSProfileDocumentValid(document) || !handleKey || !b || !b->mutate ||
       !b->status || !b->networkMap || !b->bss || !b->observe || !b->childState || !b->respawn ||
       !b->writeConfig || !b->clockNs)return NULL;
    BSBrokerExecutor *e=calloc(1,sizeof(*e));
    if(!e)return NULL;
    if(pthread_mutex_init(&e->commit,NULL)) { free(e);return NULL; }
    if(pthread_mutex_init(&e->scan,NULL)) { pthread_mutex_destroy(&e->commit);free(e);return NULL; }
    if(pthread_mutex_init(&e->state,NULL)) {
        pthread_mutex_destroy(&e->scan);pthread_mutex_destroy(&e->commit);free(e);return NULL;
    }
    atomic_init(&e->references,1);
    e->backend=*b;snprintf(e->root,sizeof(e->root),"%s",root);
    e->epoch=randomNonzero();e->nextSnapshot=randomNonzero()>>1;
    e->store=*store;memset(store,0,sizeof(*store));store->directory=store->credentials=store->lock=-1;
    e->join=BS_PROFILE_JOIN_AUTOMATIC;
    memcpy(e->handleKey,handleKey,sizeof(e->handleKey));
    setDocument(e,document);
    return e;
}
void BSBrokerExecutorRetain(void *context) {
    BSBrokerExecutor *e=context;atomic_fetch_add_explicit(&e->references,1,memory_order_relaxed);
}
void BSBrokerExecutorRelease(void *context) {
    BSBrokerExecutor *e=context;
    if(!e || atomic_fetch_sub_explicit(&e->references,1,memory_order_acq_rel)!=1)return;
    BSProfileStoreClose(&e->store);
    if(e->backend.release)e->backend.release(e->backend.context);
    pthread_mutex_destroy(&e->state);pthread_mutex_destroy(&e->scan);pthread_mutex_destroy(&e->commit);
    BSSecretClear(e,sizeof(*e));free(e);
}
uint64_t BSBrokerExecutorEpoch(const BSBrokerExecutor *e) { return e->epoch; }
void BSBrokerExecutorShutdown(BSBrokerExecutor *e) { lock(&e->state);e->shuttingDown=1;unlock(&e->state); }

/* ---------------- events ---------------- */

/* hostapd answers an SAE Confirm it cannot verify with status 15
 * (CHALLENGE_FAIL); upstream sme.c treats exactly that AUTH-REJECT as an SAE
 * password mismatch (wpas_notify_sae_password_mismatch). */
static int saePasswordMismatch(const struct BSControlEvent *event) {
    static const char status[]=" status_code=15";
    if(!memchr(event->text,0,sizeof(event->text)))return 0;
    const char *s=strstr(event->text,status);
    return s && !s[sizeof(status)-1] && strstr(event->text," auth_type=3 ") &&
           strstr(event->text," auth_transaction=2 ");
}
static void noteFailure(BSBrokerExecutor *e,uint32_t error) {
    /* A rejected credential stays the answer until a new selection, a new
     * credential or a connection: the temporary disable and the scans that
     * follow it no longer match the disabled network, so upstream reports
     * CONN_FAILED disables and NETWORK-NOT-FOUND for the same attempt. An
     * association reject is a new failure and replaces it. */
    if((e->lastError==BS_CONTROL_ERROR_CREDENTIAL_REJECTED || e->lastError==BS_CONTROL_ERROR_SERVER_UNTRUSTED) &&
       (error==BS_CONTROL_ERROR_NETWORK_NOT_FOUND || error==BS_CONTROL_ERROR_AUTH_REJECTED))return;
    if(e->lastError==BS_CONTROL_ERROR_SERVER_UNTRUSTED && error==BS_CONTROL_ERROR_CREDENTIAL_REJECTED)return;
    e->lastError=error;
}
void BSBrokerExecutorNoteEvent(BSBrokerExecutor *e,const struct BSControlEvent *event) {
    if(!e || !event)return;
    lock(&e->state);
    switch(event->kind) {
    case BS_CONTROL_EVENT_CONNECTED: e->lastError=BS_CONTROL_ERROR_NONE;e->leaseError=0;e->selectionMisses=0;break;
    case BS_CONTROL_EVENT_SCAN_STARTED: e->scanState=BS_CONTROL_SCAN_RUNNING;break;
    case BS_CONTROL_EVENT_SCAN_RESULTS: e->scanState=BS_CONTROL_SCAN_READY;break;
    case BS_CONTROL_EVENT_SCAN_FAILED: e->scanState=BS_CONTROL_SCAN_FAILED;break;
    case BS_CONTROL_EVENT_ASSOC_REJECT: noteFailure(e,BS_CONTROL_ERROR_ASSOC_REJECTED);break;
    case BS_CONTROL_EVENT_AUTH_REJECT:
        noteFailure(e,saePasswordMismatch(event)?BS_CONTROL_ERROR_CREDENTIAL_REJECTED:BS_CONTROL_ERROR_AUTH_REJECTED);
        break;
    case BS_CONTROL_EVENT_NETWORK_NOT_FOUND:
        noteFailure(e,BS_CONTROL_ERROR_NETWORK_NOT_FOUND);
        /* A rejected credential keeps its selection (the network is in range). */
        if(e->join==BS_PROFILE_JOIN_SELECTED && e->lastError==BS_CONTROL_ERROR_NETWORK_NOT_FOUND)++e->selectionMisses;
        break;
    case BS_CONTROL_EVENT_EAP_CERT_ERROR:
        /* The server's certificate failed the profile's CA or server name. */
        e->lastError=BS_CONTROL_ERROR_SERVER_UNTRUSTED;break;
    case BS_CONTROL_EVENT_EAP_FAILURE:
        /* After a certificate error the server was never reached. Otherwise
         * the server refused the identity, password or client certificate. */
        noteFailure(e,BS_CONTROL_ERROR_CREDENTIAL_REJECTED);break;
    case BS_CONTROL_EVENT_SSID_TEMP_DISABLED:
        /* Upstream reason=WRONG_KEY means the 4-way handshake rejected the
         * credential; other temporary disables are authentication failures. */
        noteFailure(e,memchr(event->text,0,sizeof(event->text)) && strstr(event->text," reason=WRONG_KEY")?
            BS_CONTROL_ERROR_CREDENTIAL_REJECTED:BS_CONTROL_ERROR_AUTH_REJECTED);
        break;
    default:break;
    }
    unlock(&e->state);
}
void BSBrokerExecutorNoteChildExit(BSBrokerExecutor *e) {
    if(!e)return;
    lock(&e->state);
    e->lastError=e->leaseError?e->leaseError:BS_CONTROL_ERROR_CHILD_EXIT;
    if(e->scanState==BS_CONTROL_SCAN_RUNNING)e->scanState=BS_CONTROL_SCAN_IDLE;
    unlock(&e->state);
}

/* ---------------- driver lease (see BrokerExecutor.h) ---------------- */

static uint32_t leaseErrorOf(const struct BSBrokerDriverObservation *k) {
    return k->healthValid && (k->recoveryFailed || k->recoveryExhausted)?
        BS_CONTROL_ERROR_DRIVER_FAILED:BS_CONTROL_ERROR_DRIVER_LEASE_LOST;
}
static int leaseLostState(enum BSBrokerChildState child,int supplicant,const struct BSControlStatus *s,
                          int kernel,const struct BSBrokerDriverObservation *k) {
    return child==BS_BROKER_CHILD_RUNNING && supplicant && s->state==BS_CONTROL_STATE_INTERFACE_DISABLED &&
           kernel && !k->bound;
}
static void noteLease(BSBrokerExecutor *e,uint32_t error) {
    lock(&e->state);e->leaseError=error;e->lastError=error;unlock(&e->state);
}
/* For operations that already hold a kernel observation: asks the supplicant
 * only when the kernel reports no bound owner. Records the incident. */
static int leaseLost(BSBrokerExecutor *e,int kernel,const struct BSBrokerDriverObservation *k) {
    if(!kernel || k->bound)return 0;
    enum BSBrokerChildState child=e->backend.childState(e->backend.context);
    if(child!=BS_BROKER_CHILD_RUNNING)return 0;
    struct BSControlStatus s;
    const int supplicant=e->backend.status(e->backend.context,&s)==BS_WPA_ACCEPTED;
    const int lost=leaseLostState(child,supplicant,&s,kernel,k);
    BSSecretClear(&s,sizeof(s));
    if(lost)noteLease(e,leaseErrorOf(k));
    return lost;
}
static void endMissingSelection(BSBrokerExecutor *e);
void BSBrokerExecutorCheckLease(BSBrokerExecutor *e) {
    if(!e)return;
    lock(&e->commit);
    lock(&e->state);unsigned stopping=e->shuttingDown;unlock(&e->state);
    struct BSBrokerDriverObservation k;memset(&k,0,sizeof(k));
    if(!stopping && e->backend.childState(e->backend.context)==BS_BROKER_CHILD_RUNNING) {
        const int kernel=!e->backend.observe(e->backend.context,&k);
        const int lost=leaseLost(e,kernel,&k);
        if(!lost)endMissingSelection(e);
        else if(e->backend.replaceChild) {
            const uint64_t at=now(e);
            const int automatic=!e->autoRestarted || at-e->autoRestartAt>=BS_BROKER_LEASE_RESTART_INTERVAL_NS;
            lock(&e->state);uint32_t error=e->leaseError;unlock(&e->state);
            if(!e->backend.replaceChild(e->backend.context,automatic,error,&k) && automatic) {
                /* The replacement handles this incident; lastError keeps it
                 * as history until CONNECTED. */
                e->autoRestarted=1;e->autoRestartAt=at;
                lock(&e->state);e->leaseError=0;unlock(&e->state);
            }
        }
    }
    unlock(&e->commit);
}

/* ---------------- security text ---------------- */

static const char *const akms[]={
    "FT/SAE-EXT-KEY","FT-FILS-SHA384","FT-FILS-SHA256","EAP-SUITE-B-192","SAE-EXT-KEY","FILS-SHA384",
    "FILS-SHA256","EAP-SUITE-B","EAP-SHA384","EAP-SHA256","PSK-SHA256","FT/EAP","FT/PSK","FT/SAE",
    "None","EAP","PSK","SAE","OWE","DPP"};
static uint32_t akmBits(const char *name,size_t length,int rsn) {
    #define IS(text) (length==sizeof(text)-1 && !memcmp(name,text,length))
    if(IS("PSK") || IS("PSK-SHA256"))return rsn?BS_CONTROL_SECURITY_WPA2:BS_CONTROL_SECURITY_WPA1;
    if(IS("SAE"))return rsn?BS_CONTROL_SECURITY_SAE:BS_CONTROL_SECURITY_UNSUPPORTED_AKM;
    if(IS("EAP") || IS("EAP-SHA256") || IS("EAP-SHA384") || IS("EAP-SUITE-B") ||
       IS("EAP-SUITE-B-192") || IS("FT/EAP") || IS("FILS-SHA256") || IS("FILS-SHA384") ||
       IS("FT-FILS-SHA256") || IS("FT-FILS-SHA384"))return BS_CONTROL_SECURITY_ENTERPRISE;
    if(IS("OWE"))return BS_CONTROL_SECURITY_OWE;
    #undef IS
    return BS_CONTROL_SECURITY_UNSUPPORTED_AKM; /* FT/PSK, FT/SAE, SAE-EXT-KEY, DPP, None */
}
/* One "[PROTO-AKM+AKM-CIPHERS]" group from upstream wpa_supplicant_ie_txt. */
static uint32_t protectedGroup(const char *body,size_t length,int rsn) {
    if(length==1 && body[0]=='?')return BS_CONTROL_SECURITY_UNKNOWN;
    uint32_t bits=rsn?0:BS_CONTROL_SECURITY_WPA1;size_t position=0;
    for(;;) {
        size_t match=0;
        for(unsigned i=0;i<sizeof(akms)/sizeof(akms[0]);++i) {
            size_t n=strlen(akms[i]);
            if(n>match && n<=length-position && !memcmp(body+position,akms[i],n) &&
               (position+n==length || body[position+n]=='+' || body[position+n]=='-'))match=n;
        }
        if(!match)return bits|BS_CONTROL_SECURITY_UNKNOWN;
        bits|=akmBits(body+position,match,rsn);position+=match;
        if(position==length || body[position]=='-')return bits;
        ++position; /* '+' */
    }
}
uint32_t BSBrokerSecurityBits(const char *flags) {
    if(!flags || !flags[0])return BS_CONTROL_SECURITY_UNKNOWN;
    uint32_t bits=0;int protectedSeen=0;
    for(const char *p=flags;*p;) {
        if(*p!='[')return bits|BS_CONTROL_SECURITY_UNKNOWN;
        const char *end=strchr(p,']');
        if(!end)return bits|BS_CONTROL_SECURITY_UNKNOWN;
        const char *body=p+1;size_t length=(size_t)(end-body);
        if(length>5 && !memcmp(body,"WPA2-",5)){bits|=protectedGroup(body+5,length-5,1);protectedSeen=1;}
        else if(length>4 && !memcmp(body,"RSN-",4)){bits|=protectedGroup(body+4,length-4,1);protectedSeen=1;}
        else if(length>4 && !memcmp(body,"WPA-",4)){bits|=protectedGroup(body+4,length-4,0);protectedSeen=1;}
        else if(length==3 && !memcmp(body,"WEP",3)){bits|=BS_CONTROL_SECURITY_WEP;protectedSeen=1;}
        else if(length==4 && !memcmp(body,"OSEN",4)){bits|=BS_CONTROL_SECURITY_UNSUPPORTED_AKM;protectedSeen=1;}
        p=end+1;
    }
    if(!protectedSeen)bits|=BS_CONTROL_SECURITY_OPEN;
    return bits;
}

/* ---------------- reply helpers ---------------- */

static void mutationReply(struct BSControlReply *reply,uint32_t result,uint32_t disposition,uint64_t handle) {
    reply->result=result;reply->body.mutation.disposition=disposition;
    reply->body.mutation.profileHandle=handle;
}
/* Supplicant command outcomes, truthfully. OUTCOME_UNKNOWN cannot be called
 * NOT_COMMITTED: the command may have taken effect, so its disposition is
 * PERSISTENCE_INDETERMINATE ("effect indeterminate") for every operation. */
static void commandReply(struct BSControlReply *reply,enum BSControlOutcome outcome,uint64_t handle,
                         uint32_t rejected) {
    switch(outcome) {
    case BS_WPA_ACCEPTED: mutationReply(reply,BS_CONTROL_OK,BS_CONTROL_ACCEPTED,handle);break;
    case BS_WPA_REJECTED: mutationReply(reply,rejected,BS_CONTROL_NOT_COMMITTED,handle);break;
    case BS_WPA_UNAVAILABLE: mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,handle);break;
    case BS_WPA_OUTCOME_UNKNOWN:
        mutationReply(reply,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE,handle);break;
    default: mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,handle);break;
    }
}
static void setError(BSBrokerExecutor *e,uint32_t error) { lock(&e->state);e->lastError=error;unlock(&e->state); }

static int context(BSBrokerExecutor *e,const struct BSControlRequest *request) {
    lock(&e->state);uint64_t generation=generationLocked(e);unlock(&e->state);
    return BSControlValidateContext(request,sizeof(*request),e->epoch,generation);
}
static int radioOff(const struct BSBrokerDriverObservation *k) {
    return k->radioValid && (k->radioIntent==BS_SUPPLICANT_RADIO_INTENT_OFF ||
                             k->radioState==BS_SUPPLICANT_RADIO_STATE_OFF);
}

/* ---------------- STATUS ---------------- */

static uint32_t phaseOf(enum BSControlState state) {
    switch(state) {
    case BS_CONTROL_STATE_DISCONNECTED: case BS_CONTROL_STATE_INTERFACE_DISABLED:
    case BS_CONTROL_STATE_INACTIVE: return BS_CONTROL_PHASE_DISCONNECTED;
    case BS_CONTROL_STATE_SCANNING: return BS_CONTROL_PHASE_SCANNING;
    case BS_CONTROL_STATE_AUTHENTICATING: return BS_CONTROL_PHASE_AUTHENTICATING;
    case BS_CONTROL_STATE_ASSOCIATING: case BS_CONTROL_STATE_ASSOCIATED: return BS_CONTROL_PHASE_ASSOCIATING;
    case BS_CONTROL_STATE_4WAY_HANDSHAKE: return BS_CONTROL_PHASE_FOUR_WAY;
    case BS_CONTROL_STATE_GROUP_HANDSHAKE: return BS_CONTROL_PHASE_GROUP_KEY;
    case BS_CONTROL_STATE_COMPLETED: return BS_CONTROL_PHASE_COMPLETED;
    }
    return BS_CONTROL_PHASE_UNKNOWN;
}
static uint32_t observedRadio(int kernel,const struct BSBrokerDriverObservation *k,uint32_t *requested) {
    *requested=BS_CONTROL_RADIO_UNKNOWN;
    if(!kernel)return BS_CONTROL_RADIO_UNKNOWN;
    if(!(k->capabilities&BS_SUPPLICANT_CAP_RADIO_POWER))return BS_CONTROL_RADIO_UNSUPPORTED;
    if(!k->radioValid)return BS_CONTROL_RADIO_UNKNOWN;
    if(k->radioIntent==BS_SUPPLICANT_RADIO_INTENT_OFF)*requested=BS_CONTROL_RADIO_OFF;
    else if(k->radioIntent==BS_SUPPLICANT_RADIO_INTENT_ON)*requested=BS_CONTROL_RADIO_ON;
    /* OFF only after the kernel's confirmed stop; TRANSITIONING/FAILED are not OFF. */
    if(k->radioState==BS_SUPPLICANT_RADIO_STATE_OFF)return BS_CONTROL_RADIO_OFF;
    if(k->radioState==BS_SUPPLICANT_RADIO_STATE_ON)return BS_CONTROL_RADIO_ON;
    return BS_CONTROL_RADIO_UNKNOWN;
}
static void executeStatus(BSBrokerExecutor *e,struct BSControlReply *reply) {
    struct BSControlStatus s;struct BSBrokerDriverObservation k;memset(&k,0,sizeof(k));
    const int supplicant=e->backend.status(e->backend.context,&s)==BS_WPA_ACCEPTED;
    const int kernel=!e->backend.observe(e->backend.context,&k);
    const enum BSBrokerChildState child=e->backend.childState(e->backend.context);
    const uint64_t observedAt=now(e);
    lock(&e->state);
    uint64_t current=0,target=0;
    if(supplicant && s.hasIdString) {
        uint64_t handle=handleFor(e,s.idString);
        if(s.state>=BS_CONTROL_STATE_ASSOCIATED)current=handle;
        else if(s.state>=BS_CONTROL_STATE_AUTHENTICATING)target=handle;
    }
    if(e->join==BS_PROFILE_JOIN_SELECTED)target=handleFor(e,e->selected);
    const int lost=leaseLostState(child,supplicant,&s,kernel,&k);
    if(lost){e->leaseError=leaseErrorOf(&k);e->lastError=e->leaseError;}
    uint32_t error=e->lastError,stopping=e->shuttingDown;
    unlock(&e->state);
    struct BSControlReply *r=reply;
    uint64_t operations=0;
    for(uint32_t op=BS_CONTROL_STATUS;op<=BS_CONTROL_SCAN_RESULTS;++op)
        if(op!=BS_CONTROL_RADIO)operations|=1ULL<<op;
    /* Radio power is implemented only on kernels with the capability. */
    if(kernel && (k.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER))operations|=1ULL<<BS_CONTROL_RADIO;
    r->body.status.supportedOperations=operations;
    r->body.status.currentProfileHandle=current;r->body.status.targetProfileHandle=target;
    r->body.status.observedAtMonotonicNs=observedAt;
    /* A running child without its driver lease is not ready: it can never
     * scan or join again (see the lease policy in BrokerExecutor.h). */
    r->body.status.serviceState=stopping?BS_CONTROL_SERVICE_STOPPING:lost?BS_CONTROL_SERVICE_FAILED:
        child==BS_BROKER_CHILD_RUNNING?(supplicant?BS_CONTROL_SERVICE_READY:BS_CONTROL_SERVICE_STARTING):
        child==BS_BROKER_CHILD_STOPPING?BS_CONTROL_SERVICE_STOPPING:
        child==BS_BROKER_CHILD_EXITED?BS_CONTROL_SERVICE_FAILED:BS_CONTROL_SERVICE_UNAVAILABLE;
    r->body.status.phase=supplicant?phaseOf(s.state):BS_CONTROL_PHASE_UNKNOWN;
    r->body.status.observationFlags=(supplicant?BS_CONTROL_OBSERVATION_SUPPLICANT_FRESH:0U)|
                                    (kernel?BS_CONTROL_OBSERVATION_KERNEL_FRESH:0U);
    if(kernel)r->body.status.kernelGeneration=k.generation;
    /* COMPLETED alone is never authorization: the kernel must report the
     * controlled port authorized for its bound owner in the same STATUS. */
    r->body.status.portAuthorized=supplicant && kernel && s.state==BS_CONTROL_STATE_COMPLETED &&
        k.bound==1 && k.authorized==1;
    uint32_t requested;
    r->body.status.radioState=observedRadio(kernel,&k,&requested);
    r->body.status.requestedRadioState=requested;
    if(!error && child==BS_BROKER_CHILD_EXITED)error=BS_CONTROL_ERROR_CHILD_EXIT;
    r->body.status.lastError=error;
    r->body.status.supportedProfileModes=BS_CONTROL_MODES_ALL;
    r->body.status.hiddenProfilesSupported=kernel && (k.capabilities&BS_SUPPLICANT_CAP_SCAN_REQUEST)?1U:0U;
    if(supplicant && s.state>=BS_CONTROL_STATE_ASSOCIATED) {
        if(s.hasFrequency)r->body.status.frequencyMHz=s.frequency;
        if(s.hasBssid)memcpy(r->body.status.bssid,s.bssid,6);
        if(s.hasSsid && s.ssidLength<=BS_CONTROL_MAX_SSID) {
            r->body.status.ssidLength=(uint8_t)s.ssidLength;memcpy(r->body.status.ssid,s.ssid,s.ssidLength);
        }
    }
    BSSecretClear(&s,sizeof(s));
    r->result=BS_CONTROL_OK;
}

/* ---------------- LIST ---------------- */

static unsigned hexNibble(char c) { return (unsigned)(isdigit((unsigned char)c)?c-'0':tolower((unsigned char)c)-'a'+10); }
static void executeList(BSBrokerExecutor *e,struct BSControlReply *reply) {
    lock(&e->state);
    if(!e->storeAvailable){unlock(&e->state);reply->result=BS_CONTROL_UNAVAILABLE;return;}
    reply->body.list.count=e->document.count;
    for(unsigned i=0;i<e->document.count;++i) {
        const struct BSServiceProfile *n=&e->document.entries[i].network;
        struct BSControlProfile *p=reply->body.list.entries+i;
        p->profileHandle=handleFor(e,n->id);p->mode=n->mode;p->hidden=n->hidden;p->priority=n->priority;
        size_t length=strlen(n->ssid)/2;p->ssidLength=(uint8_t)length;
        for(size_t j=0;j<length;++j)p->ssid[j]=(uint8_t)(hexNibble(n->ssid[2*j])<<4|hexNibble(n->ssid[2*j+1]));
    }
    unlock(&e->state);
    reply->result=BS_CONTROL_OK;
}

/* ---------------- SCAN_RESULTS ---------------- */

static void convertBss(const struct BSControlBss *b,struct BSControlBSS *out) {
    memset(out,0,sizeof(*out));
    memcpy(out->bssid,b->bssid,6);
    if(b->hasFrequency)out->frequencyMHz=b->frequency;
    if(b->hasLevel)out->rssiDbm=b->level;
    out->securityBits=BSBrokerSecurityBits(b->flags);
    if(b->hasMl) {
        memcpy(out->mld,b->mld,6);out->linkId=b->linkId;out->eml=b->eml;
        out->mlFlags=BS_BSS_ML|(b->hasEml?BS_BSS_EML:0)|(b->hasEht?BS_BSS_EHT:0)|(b->hasRsn?BS_BSS_RSN:0);
    }
    if(b->hasSsid && b->ssidLength<=BS_CONTROL_MAX_SSID) {
        out->ssidLength=(uint8_t)b->ssidLength;memcpy(out->ssid,b->ssid,b->ssidLength);
    }
}
/* Pin the BSS rows for paged reads. TRUNCATED marks a known incomplete
 * snapshot (entry bound reached or iteration failed). */
static int buildSnapshot(BSBrokerExecutor *e,struct Snapshot *s) {
    memset(s,0,sizeof(*s));
    int first=1;uint32_t previous=0;struct BSControlBss b;
    for(;;) {
        enum BSControlOutcome o=e->backend.bss(e->backend.context,first,previous,&b);
        if(o==BS_WPA_END)break;
        if(o!=BS_WPA_ACCEPTED) {
            if(!s->count && (o==BS_WPA_UNAVAILABLE || o==BS_WPA_OUTCOME_UNKNOWN))return BS_CONTROL_UNAVAILABLE;
            s->flags|=BS_CONTROL_SCAN_TRUNCATED;break;
        }
        if(s->count==BS_CONTROL_MAX_SCAN_SNAPSHOT){s->flags|=BS_CONTROL_SCAN_TRUNCATED;break;}
        convertBss(&b,s->entries+s->count++);first=0;previous=b.id;
    }
    s->observedAt=now(e);
    return BS_CONTROL_OK;
}
static void executeScanResults(BSBrokerExecutor *e,const struct BSControlRequest *request,
                               struct BSControlReply *reply) {
    uint64_t id=request->body.scanResults.snapshotId;uint32_t offset=request->body.scanResults.offset;
    if(!id) {
        if(e->backend.childState(e->backend.context)!=BS_BROKER_CHILD_RUNNING) {
            reply->result=BS_CONTROL_UNAVAILABLE;return;
        }
        struct Snapshot *s=malloc(sizeof(*s));
        if(!s){reply->result=BS_CONTROL_FAILED;return;}
        lock(&e->scan);
        int result=buildSnapshot(e,s);
        if(result==BS_CONTROL_OK) {
            lock(&e->state);
            s->id=++e->nextSnapshot;if(!s->id)s->id=++e->nextSnapshot;
            s->state=e->scanState;e->snapshot=*s;e->snapshotValid=1;
            unlock(&e->state);
        }
        unlock(&e->scan);free(s);
        if(result!=BS_CONTROL_OK){reply->result=(uint32_t)result;return;}
    }
    lock(&e->state);
    const struct Snapshot *s=&e->snapshot;
    if(!e->snapshotValid || (id && id!=s->id)){unlock(&e->state);reply->result=BS_CONTROL_NOT_FOUND;return;}
    if(offset>s->count){unlock(&e->state);reply->result=BS_CONTROL_INVALID;return;}
    uint32_t count=s->count-offset;if(count>BS_CONTROL_MAX_SCAN_RESULTS)count=BS_CONTROL_MAX_SCAN_RESULTS;
    reply->body.scan.snapshotId=s->id;reply->body.scan.observedAtMonotonicNs=s->observedAt;
    uint64_t current=now(e),age=current>s->observedAt?(current-s->observedAt)/1000000ULL:0;
    reply->body.scan.ageMs=age>UINT32_MAX?UINT32_MAX:(uint32_t)age;
    reply->body.scan.totalCount=s->count;reply->body.scan.offset=offset;reply->body.scan.count=count;
    reply->body.scan.nextOffset=offset+count<s->count?offset+count:BS_CONTROL_SCAN_END;
    reply->body.scan.state=s->state;reply->body.scan.flags=s->flags;
    memcpy(reply->body.scan.entries,s->entries+offset,count*sizeof(s->entries[0]));
    unlock(&e->state);
    reply->result=BS_CONTROL_OK;
}

/* ---------------- configuration application (commit held) ---------------- */

static int renderAndWrite(BSBrokerExecutor *e,const struct BSProfileDocument *d,unsigned join,const char *selected) {
    char *text=malloc(BS_SERVICE_CONFIG_MAX);
    if(!text)return -1;
    int result=BSProfileRenderJoin(d,e->root,join,join==BS_PROFILE_JOIN_SELECTED?selected:NULL,
                                   text,BS_SERVICE_CONFIG_MAX);
    if(!result)result=e->backend.writeConfig(e->backend.context,text)?-1:0;
    free(text);return result;
}
static void currentJoin(BSBrokerExecutor *e,unsigned *join,char selected[65],struct BSProfileDocument *d) {
    lock(&e->state);*join=e->join;memcpy(selected,e->selected,65);if(d)*d=e->document;unlock(&e->state);
}
/* A selected network that BS_BROKER_SELECTION_MISSES scans in a row did not
 * find gives way to automatic join: every saved profile is enabled again, on
 * disk and at runtime (ENABLE_NETWORK all, the counterpart of the
 * SELECT_NETWORK that disabled the others), so upstream joins the
 * highest-priority one in range. Commit held, child running with its lease. */
static void endMissingSelection(BSBrokerExecutor *e) {
    lock(&e->state);
    const int missing=e->join==BS_PROFILE_JOIN_SELECTED && e->selectionMisses>=BS_BROKER_SELECTION_MISSES;
    const uint64_t handle=missing?handleFor(e,e->selected):0;
    unsigned misses=e->selectionMisses;
    if(missing)e->selectionMisses=0; /* one attempt per run of misses */
    unlock(&e->state);
    if(!missing)return;
    struct BSProfileDocument *d=malloc(sizeof(*d));
    if(!d)return;
    unsigned join;char selected[65];
    currentJoin(e,&join,selected,d);
    if(!renderAndWrite(e,d,BS_PROFILE_JOIN_AUTOMATIC,NULL)) {
        enum BSControlOutcome o=e->backend.mutate(e->backend.context,BS_WPA_ENABLE_NETWORK_ALL,0);
        if(o==BS_WPA_ACCEPTED || o==BS_WPA_OUTCOME_UNKNOWN) {
            lock(&e->state);e->join=BS_PROFILE_JOIN_AUTOMATIC;e->selected[0]=0;unlock(&e->state);
            BSLog("broker","selected profile %016llx not found in %u scans; automatic join of every saved profile",
                  (unsigned long long)handle,misses);
        } else (void)renderAndWrite(e,d,join,selected); /* keep the selection on disk */
    }
    BSSecretClear(d,sizeof(*d));free(d);
}
/* Merge an older not-yet-retired token into one minted for the current
 * generation; the store still revalidates that no ID remains referenced. */
static void mergePending(BSBrokerExecutor *e,struct BSProfileRetirement *token) {
    if(!e->pendingValid)return;
    for(unsigned i=0;i<e->pending.count && token->count<BS_SERVICE_NETWORKS;++i) {
        unsigned duplicate=0;
        for(unsigned j=0;j<token->count;++j)
            if(BSProfileCredentialIdEqual(token->credentialIds[j],e->pending.credentialIds[i]))duplicate=1;
        if(!duplicate)memcpy(token->credentialIds[token->count++],e->pending.credentialIds[i],65);
    }
    e->pendingValid=0;BSSecretClear(&e->pending,sizeof(e->pending));
}
static void housekeeping(BSBrokerExecutor *e) {
    if(e->storeUncertain && BSProfileStoreRecover(&e->store)==BS_PROFILE_OK) {
        struct BSProfileDocument d;
        if(BSProfileStoreLoad(&e->store,&d)==BS_PROFILE_OK) {
            lock(&e->state);setDocument(e,&d);unlock(&e->state);e->storeUncertain=0;
        }
    }
    /* A reaped child no longer references any credential revision. */
    if(e->pendingValid && !e->storeUncertain &&
       e->backend.childState(e->backend.context)==BS_BROKER_CHILD_EXITED) {
        lock(&e->state);uint64_t generation=generationLocked(e);unlock(&e->state);
        if(e->pending.generation==generation)(void)BSProfileStoreRetire(&e->store,&e->pending,generation);
        e->pendingValid=0;BSSecretClear(&e->pending,sizeof(e->pending));
    }
}

/* ---------------- profile mutations ---------------- */

struct Publish {
    BSControlServer *server;
    const struct BSControlAuthorization *authorization;
    int revalidation, called;
    struct BSProfileDocument next;
};
static int beforePublish(void *context,const struct BSProfileDocument *previous,const struct BSProfileDocument *next) {
    (void)previous;struct Publish *p=context;p->called=1;
    p->revalidation=BSControlServerRevalidate(p->server,p->authorization);
    if(p->revalidation!=BS_CONTROL_OK)return 1;
    p->next=*next;return 0;
}
static void hexSsid(const uint8_t *ssid,size_t length,char out[65]) {
    static const char digits[]="0123456789abcdef";
    for(size_t i=0;i<length;++i){out[2*i]=digits[ssid[i]>>4];out[2*i+1]=digits[ssid[i]&15];}
    out[2*length]=0;
}
static uint32_t storeResult(unsigned result) {
    switch(result) {
    case BS_PROFILE_CONFLICT: return BS_CONTROL_CONFLICT;
    case BS_PROFILE_NOT_FOUND: return BS_CONTROL_NOT_FOUND;
    case BS_PROFILE_INVALID: return BS_CONTROL_INVALID;
    case BS_PROFILE_BUSY: return BS_CONTROL_BUSY;
    default: return BS_CONTROL_FAILED;
    }
}
static void executeProfile(BSBrokerExecutor *e,BSControlServer *server,const struct BSControlRequest *request,
                           const struct BSControlAuthorization *authorization,struct BSControlReply *reply) {
    const uint32_t op=request->operation;
    lock(&e->state);unsigned available=e->storeAvailable;unlock(&e->state);
    if(!available || e->storeUncertain) {
        setError(e,BS_CONTROL_ERROR_STORE);
        mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);return;
    }
    int result=context(e,request);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    uint64_t handle=op==BS_CONTROL_SAVE?request->body.save.profileHandle:
        op==BS_CONTROL_SET_PRIORITY?request->body.priority.profileHandle:
        op==BS_CONTROL_REPLACE_SECRET?request->body.replaceSecret.profileHandle:request->body.profile.profileHandle;
    struct BSSavedProfile resolved;memset(&resolved,0,sizeof(resolved));
    struct BSProfileChange change;memset(&change,0,sizeof(change));
    lock(&e->state);
    change.expectedGeneration=e->document.generation;
    int found=handle && !resolve(e,handle,&resolved);
    unsigned count=e->document.count,duplicate=0;
    char ssid[65]={0};
    if(op==BS_CONTROL_SAVE) {
        hexSsid(request->body.save.ssid,request->body.save.ssidLength,ssid);
        for(unsigned i=0;i<e->document.count;++i)
            if(!strcasecmp(e->document.entries[i].network.ssid,ssid) &&
               (!found || strcmp(e->document.entries[i].network.id,resolved.network.id)))duplicate=1;
    }
    unlock(&e->state);
    if(handle && !found){mutationReply(reply,BS_CONTROL_NOT_FOUND,BS_CONTROL_NOT_COMMITTED,0);return;}
    switch(op) {
    case BS_CONTROL_SAVE: {
        if(duplicate){mutationReply(reply,BS_CONTROL_CONFLICT,BS_CONTROL_NOT_COMMITTED,0);return;}
        if(!found && count==BS_SERVICE_NETWORKS){mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,0);return;}
        if(BSControlValidateRequestCredential(request,sizeof(*request),0)) {
            mutationReply(reply,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED,0);return;
        }
        if(request->body.save.hidden) {
            struct BSBrokerDriverObservation k;
            if(e->backend.observe(e->backend.context,&k) || !(k.capabilities&BS_SUPPLICANT_CAP_SCAN_REQUEST)) {
                mutationReply(reply,BS_CONTROL_UNSUPPORTED,BS_CONTROL_NOT_COMMITTED,0);return;
            }
        }
        change.kind=found?BS_PROFILE_REPLACE:BS_PROFILE_CREATE;
        change.profileId=found?resolved.network.id:NULL;
        change.profile.mode=request->body.save.mode;change.profile.hidden=request->body.save.hidden;
        change.profile.priority=request->body.save.priority;memcpy(change.profile.ssid,ssid,sizeof(ssid));
        change.secret=request->body.save.secret;change.secretLength=request->body.save.secretLength;
        if(request->body.save.mode==BS_CONTROL_MODE_EAP_WPA2 || request->body.save.mode==BS_CONTROL_MODE_EAP_WPA3) {
            /* Validated above (BSControlValidateRequestCredential). */
            if(BSControlEnterpriseFromSave(request,&change.enterprise)) {
                mutationReply(reply,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED,0);return;
            }
            change.ca=request->body.save.ca;change.caLength=request->body.save.caLength;
            change.client=request->body.save.client;change.clientLength=request->body.save.clientLength;
        }
        break;
    }
    case BS_CONTROL_REPLACE_SECRET:
        if(BSControlValidateRequestCredential(request,sizeof(*request),resolved.network.mode)) {
            mutationReply(reply,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED,handle);return;
        }
        change.kind=BS_PROFILE_REPLACE_SECRET;change.profileId=resolved.network.id;
        change.secret=request->body.replaceSecret.secret;change.secretLength=request->body.replaceSecret.secretLength;
        break;
    case BS_CONTROL_SET_PRIORITY:
        change.kind=BS_PROFILE_PRIORITY;change.profileId=resolved.network.id;
        change.priority=request->body.priority.priority;break;
    case BS_CONTROL_FORGET:
        change.kind=BS_PROFILE_FORGET;change.profileId=resolved.network.id;break;
    default: mutationReply(reply,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED,0);return;
    }
    struct Publish *publish=calloc(1,sizeof(*publish));
    struct BSProfileOutcome *outcome=calloc(1,sizeof(*outcome));
    if(!publish || !outcome) {
        free(publish);free(outcome);mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,0);return;
    }
    publish->server=server;publish->authorization=authorization;publish->revalidation=BS_CONTROL_FAILED;
    BSProfileStoreApply(&e->store,&change,beforePublish,publish,outcome);
    BSSecretClear(&change,sizeof(change));
    if(outcome->commitState==BS_PROFILE_NOT_COMMITTED) {
        uint32_t code=outcome->result==BS_PROFILE_VETOED?
            (publish->called && publish->revalidation!=BS_CONTROL_OK?(uint32_t)publish->revalidation:BS_CONTROL_FAILED):
            storeResult(outcome->result);
        if(outcome->result==BS_PROFILE_CONFLICT) {
            struct BSProfileDocument d;
            if(BSProfileStoreLoad(&e->store,&d)==BS_PROFILE_OK){lock(&e->state);setDocument(e,&d);unlock(&e->state);}
        } else if(code==BS_CONTROL_FAILED)setError(e,BS_CONTROL_ERROR_STORE);
        mutationReply(reply,code,BS_CONTROL_NOT_COMMITTED,op==BS_CONTROL_SAVE?0:handle);
        goto done;
    }
    if(outcome->commitState==BS_PROFILE_PERSISTENCE_INDETERMINATE) {
        /* Publication may or may not be durable; the canonical document is
         * unknown until BSProfileStoreRecover succeeds. Never apply/retire. */
        e->storeUncertain=1;
        lock(&e->state);e->storeAvailable=0;e->lastError=BS_CONTROL_ERROR_STORE;unlock(&e->state);
        mutationReply(reply,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE,0);
        goto done;
    }
    /* Committed: beforePublish captured the exact published document. */
    lock(&e->state);
    const uint64_t wasSelected=e->join==BS_PROFILE_JOIN_SELECTED?handleFor(e,e->selected):0;
    setDocument(e,&publish->next);
    if(wasSelected && e->join==BS_PROFILE_JOIN_AUTOMATIC)
        BSLog("broker","selected profile %016llx forgotten; automatic join of every saved profile",
              (unsigned long long)wasSelected);
    uint64_t resolvedHandle=op==BS_CONTROL_FORGET?0:handleFor(e,outcome->profileId);
    uint64_t generation=e->document.generation;
    unlock(&e->state);
    struct BSProfileRetirement token=outcome->retirement;
    mergePending(e,&token);
    unsigned join;char selected[65];struct BSProfileDocument *d=malloc(sizeof(*d));
    int applied=0,unknown=0;
    enum BSBrokerChildState child=e->backend.childState(e->backend.context);
    /* A child without its driver lease cannot apply anything; it still
     * references the superseded revisions until it is reaped. */
    struct BSBrokerDriverObservation k;memset(&k,0,sizeof(k));
    const int usable=child==BS_BROKER_CHILD_RUNNING &&
        !leaseLost(e,!e->backend.observe(e->backend.context,&k),&k);
    if(d) {
        currentJoin(e,&join,selected,d);
        if(!renderAndWrite(e,d,join,selected) && usable) {
            enum BSControlOutcome o=e->backend.mutate(e->backend.context,BS_WPA_RECONFIGURE,0);
            applied=o==BS_WPA_ACCEPTED;unknown=o==BS_WPA_OUTCOME_UNKNOWN;
        }
        BSSecretClear(d,sizeof(*d));free(d);
    }
    if(applied || child==BS_BROKER_CHILD_EXITED || child==BS_BROKER_CHILD_NONE) {
        /* No runtime references the superseded revisions any more. */
        if(token.count)(void)BSProfileStoreRetire(&e->store,&token,generation);
    } else if(token.count){e->pending=token;e->pendingValid=1;}
    BSSecretClear(&token,sizeof(token));
    lock(&e->state);e->lastError=applied?BS_CONTROL_ERROR_NONE:BS_CONTROL_ERROR_APPLICATION;unlock(&e->state);
    mutationReply(reply,unknown?BS_CONTROL_OUTCOME_UNKNOWN:BS_CONTROL_OK,
                  applied?BS_CONTROL_COMMITTED_APPLIED:BS_CONTROL_COMMITTED_NOT_APPLIED,resolvedHandle);
done:
    BSSecretClear(publish,sizeof(*publish));BSSecretClear(outcome,sizeof(*outcome));
    free(publish);free(outcome);BSSecretClear(&resolved,sizeof(resolved));
}

/* ---------------- CONNECT / DISCONNECT / SCAN / RADIO ---------------- */

static void executeConnect(BSBrokerExecutor *e,BSControlServer *server,const struct BSControlRequest *request,
                           const struct BSControlAuthorization *authorization,struct BSControlReply *reply) {
    lock(&e->state);unsigned available=e->storeAvailable;unlock(&e->state);
    if(!available || e->storeUncertain){mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);return;}
    int result=context(e,request);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    uint64_t handle=request->body.profile.profileHandle;
    struct BSSavedProfile profile;
    lock(&e->state);int missing=resolve(e,handle,&profile);unlock(&e->state);
    if(missing){mutationReply(reply,BS_CONTROL_NOT_FOUND,BS_CONTROL_NOT_COMMITTED,0);return;}
    struct BSBrokerDriverObservation k;memset(&k,0,sizeof(k));
    const int kernel=!e->backend.observe(e->backend.context,&k);
    if(kernel && radioOff(&k)) {
        /* Joining never implies radio ON; the owner must request ON first. */
        mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,handle);return;
    }
    enum BSBrokerChildState child=e->backend.childState(e->backend.context);
    if(child==BS_BROKER_CHILD_STOPPING){mutationReply(reply,BS_CONTROL_BUSY,BS_CONTROL_NOT_COMMITTED,handle);return;}
    if(child==BS_BROKER_CHILD_RUNNING && leaseLost(e,kernel,&k)) {
        /* Never "accepted" by a supplicant that can no longer join. */
        mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,handle);return;
    }
    if(child!=BS_BROKER_CHILD_RUNNING) {
        /* Explicit, authorized respawn: render this selection, then start one
         * child that joins only this profile. Never automatic. */
        result=BSControlServerRevalidate(server,authorization);
        if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,handle);return;}
        struct BSProfileDocument *d=malloc(sizeof(*d));
        unsigned join;char selected[65];
        if(!d){mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,handle);return;}
        currentJoin(e,&join,selected,d);
        int started=!renderAndWrite(e,d,BS_PROFILE_JOIN_SELECTED,profile.network.id) &&
                    !e->backend.respawn(e->backend.context);
        if(started) {
            lock(&e->state);e->join=BS_PROFILE_JOIN_SELECTED;e->selectionMisses=0;
            memcpy(e->selected,profile.network.id,sizeof(e->selected));e->lastError=BS_CONTROL_ERROR_NONE;
            e->leaseError=0;e->scanState=BS_CONTROL_SCAN_IDLE;unlock(&e->state);
            mutationReply(reply,BS_CONTROL_OK,BS_CONTROL_ACCEPTED,handle);
        } else {
            (void)renderAndWrite(e,d,join,selected); /* restore the previous intent on disk */
            mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,handle);
        }
        BSSecretClear(d,sizeof(*d));free(d);return;
    }
    struct BSControlNetworkMap map;uint32_t networkId=0;
    enum BSControlOutcome o=e->backend.networkMap(e->backend.context,&map);
    if(o!=BS_WPA_ACCEPTED){commandReply(reply,o==BS_WPA_UNAVAILABLE?o:BS_WPA_MALFORMED,handle,BS_CONTROL_FAILED);return;}
    /* Local lookup (the executor links no upstream transport code). Non-empty
     * id_str values are unique in a map the adapter accepted. */
    int mapped=0;
    for(unsigned i=0;i<map.count && i<BS_CONTROL_NETWORKS_MAX;++i)
        if(map.entries[i].hasIdString && !strcmp(map.entries[i].idString,profile.network.id)) {
            networkId=map.entries[i].id;mapped=1;break;
        }
    if(!mapped) {
        /* The runtime does not hold this profile (e.g. committed, not applied). */
        setError(e,BS_CONTROL_ERROR_APPLICATION);
        mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,handle);return;
    }
    result=BSControlServerRevalidate(server,authorization);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,handle);return;}
    o=e->backend.mutate(e->backend.context,BS_WPA_SELECT_NETWORK,networkId);
    if(o==BS_WPA_ACCEPTED || o==BS_WPA_OUTCOME_UNKNOWN) {
        lock(&e->state);e->join=BS_PROFILE_JOIN_SELECTED;e->selectionMisses=0;
        memcpy(e->selected,profile.network.id,sizeof(e->selected));
        if(o==BS_WPA_ACCEPTED)e->lastError=BS_CONTROL_ERROR_NONE;
        unlock(&e->state);
    }
    commandReply(reply,o,handle,BS_CONTROL_FAILED);
}
static void executeDisconnect(BSBrokerExecutor *e,BSControlServer *server,const struct BSControlRequest *request,
                              const struct BSControlAuthorization *authorization,struct BSControlReply *reply) {
    int result=context(e,request);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    enum BSBrokerChildState child=e->backend.childState(e->backend.context);
    result=BSControlServerRevalidate(server,authorization);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    enum BSControlOutcome o=BS_WPA_ACCEPTED;
    if(child==BS_BROKER_CHILD_RUNNING)o=e->backend.mutate(e->backend.context,BS_WPA_DISCONNECT,0);
    if(o==BS_WPA_ACCEPTED || o==BS_WPA_OUTCOME_UNKNOWN) {
        lock(&e->state);e->join=BS_PROFILE_JOIN_NONE;e->selected[0]=0;unlock(&e->state);
    }
    commandReply(reply,o,0,BS_CONTROL_FAILED);
}
static void executeScan(BSBrokerExecutor *e,BSControlServer *server,const struct BSControlRequest *request,
                        const struct BSControlAuthorization *authorization,struct BSControlReply *reply) {
    int result=context(e,request);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    struct BSBrokerDriverObservation k;memset(&k,0,sizeof(k));
    const int kernel=e->backend.childState(e->backend.context)==BS_BROKER_CHILD_RUNNING &&
        !e->backend.observe(e->backend.context,&k);
    if(e->backend.childState(e->backend.context)!=BS_BROKER_CHILD_RUNNING || (kernel && radioOff(&k)) ||
       leaseLost(e,kernel,&k)) {
        mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);return;
    }
    result=BSControlServerRevalidate(server,authorization);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    enum BSControlOutcome o=e->backend.mutate(e->backend.context,BS_WPA_SCAN_ONLY,0);
    if(o==BS_WPA_ACCEPTED){lock(&e->state);e->scanState=BS_CONTROL_SCAN_RUNNING;unlock(&e->state);}
    commandReply(reply,o,0,BS_CONTROL_BUSY); /* upstream FAIL-BUSY/FAIL: not started */
}
/* Single radio integration point. The kernel's unbound RADIO_STATUS is the
 * only source of truth for the reply; the supplicant's OK only means its
 * radio_disable call returned. */
static void executeRadio(BSBrokerExecutor *e,BSControlServer *server,const struct BSControlRequest *request,
                         const struct BSControlAuthorization *authorization,struct BSControlReply *reply) {
    int result=context(e,request);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    const uint32_t wanted=request->body.radio.state;
    const uint32_t intent=wanted==BS_CONTROL_RADIO_OFF?BS_SUPPLICANT_RADIO_INTENT_OFF:BS_SUPPLICANT_RADIO_INTENT_ON;
    const uint32_t state=wanted==BS_CONTROL_RADIO_OFF?BS_SUPPLICANT_RADIO_STATE_OFF:BS_SUPPLICANT_RADIO_STATE_ON;
    struct BSBrokerDriverObservation k;memset(&k,0,sizeof(k));
    if(e->backend.observe(e->backend.context,&k)){mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);return;}
    if(!(k.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER)) {
        mutationReply(reply,BS_CONTROL_UNSUPPORTED,BS_CONTROL_NOT_COMMITTED,0);return;
    }
    /* Only the bound owner (the supervised supplicant) may change intent. */
    enum BSBrokerChildState child=e->backend.childState(e->backend.context);
    lock(&e->state);const uint32_t leaseError=e->leaseError;unlock(&e->state);
    if(child==BS_BROKER_CHILD_EXITED && leaseError && wanted==BS_CONTROL_RADIO_ON && k.radioValid &&
       k.radioIntent==BS_SUPPLICANT_RADIO_INTENT_ON) {
        /* Explicit lease-loss recovery: the kernel already holds ON intent, so
         * ON means "start the supplicant again". One child per request, with
         * the configuration (join intent) already on disk. */
        result=BSControlServerRevalidate(server,authorization);
        if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
        if(e->backend.respawn(e->backend.context)) {
            mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,0);return;
        }
        lock(&e->state);e->leaseError=0;e->lastError=BS_CONTROL_ERROR_NONE;e->scanState=BS_CONTROL_SCAN_IDLE;unlock(&e->state);
        mutationReply(reply,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED,0);return;
    }
    if(child!=BS_BROKER_CHILD_RUNNING || leaseLost(e,1,&k)) {
        mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);return;
    }
    result=BSControlServerRevalidate(server,authorization);
    if(result!=BS_CONTROL_OK){mutationReply(reply,(uint32_t)result,BS_CONTROL_NOT_COMMITTED,0);return;}
    enum BSControlOutcome o=e->backend.mutate(e->backend.context,
        wanted==BS_CONTROL_RADIO_OFF?BS_WPA_RADIO_DISABLE:BS_WPA_RADIO_ENABLE,0);
    struct BSBrokerDriverObservation after;memset(&after,0,sizeof(after));
    int observed=!e->backend.observe(e->backend.context,&after) && after.radioValid;
    if(o==BS_WPA_UNAVAILABLE){mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);return;}
    if(!observed || o==BS_WPA_OUTCOME_UNKNOWN || (o!=BS_WPA_ACCEPTED && o!=BS_WPA_REJECTED)) {
        mutationReply(reply,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE,0);return;
    }
    if(after.radioIntent!=intent) {
        /* The kernel did not record this intent: refused (e.g. Busy/holdoff),
         * or an accepted reply the kernel contradicts. */
        if(o==BS_WPA_REJECTED)mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_NOT_COMMITTED,0);
        else mutationReply(reply,BS_CONTROL_OUTCOME_UNKNOWN,BS_CONTROL_PERSISTENCE_INDETERMINATE,0);
        return;
    }
    if(after.radioState==state && o==BS_WPA_ACCEPTED)
        mutationReply(reply,BS_CONTROL_OK,BS_CONTROL_COMMITTED_APPLIED,0);
    else if(after.radioState==BS_SUPPLICANT_RADIO_STATE_FAILED || o==BS_WPA_REJECTED)
        mutationReply(reply,BS_CONTROL_FAILED,BS_CONTROL_COMMITTED_NOT_APPLIED,0);
    else mutationReply(reply,BS_CONTROL_OK,BS_CONTROL_COMMITTED_NOT_APPLIED,0); /* TRANSITIONING */
}

/* ---------------- entry ---------------- */

void BSBrokerExecute(void *contextPointer,BSControlServer *server,const struct BSControlRequest *request,
                     const struct BSControlAuthorization *authorization,struct BSControlReply *reply) {
    BSBrokerExecutor *e=contextPointer;
    if(!reply)return;
    if(!e || !server || !request || !authorization || !authorization->valid ||
       authorization->operation!=request->operation) {
        reply->result=BS_CONTROL_INVALID;return;
    }
    reply->brokerEpoch=e->epoch;
    const uint32_t op=request->operation;
    if(!BSControlOperationIsMutation(op)) {
        int result=context(e,request);
        if(result!=BS_CONTROL_OK)reply->result=(uint32_t)result;
        else if(op==BS_CONTROL_STATUS)executeStatus(e,reply);
        else if(op==BS_CONTROL_LIST)executeList(e,reply);
        else if(op==BS_CONTROL_SCAN_RESULTS)executeScanResults(e,request,reply);
        else reply->result=BS_CONTROL_INVALID;
    } else {
        lock(&e->commit);
        lock(&e->state);unsigned stopping=e->shuttingDown;unlock(&e->state);
        if(stopping)mutationReply(reply,BS_CONTROL_UNAVAILABLE,BS_CONTROL_NOT_COMMITTED,0);
        else {
            housekeeping(e);
            switch(op) {
            case BS_CONTROL_SAVE: case BS_CONTROL_REPLACE_SECRET:
            case BS_CONTROL_SET_PRIORITY: case BS_CONTROL_FORGET:
                executeProfile(e,server,request,authorization,reply);break;
            case BS_CONTROL_CONNECT: executeConnect(e,server,request,authorization,reply);break;
            case BS_CONTROL_DISCONNECT: executeDisconnect(e,server,request,authorization,reply);break;
            case BS_CONTROL_SCAN: executeScan(e,server,request,authorization,reply);break;
            case BS_CONTROL_RADIO: executeRadio(e,server,request,authorization,reply);break;
            default: mutationReply(reply,BS_CONTROL_INVALID,BS_CONTROL_NOT_COMMITTED,0);break;
            }
        }
        unlock(&e->commit);
    }
    lock(&e->state);reply->storeGeneration=generationLocked(e);unlock(&e->state);
}
