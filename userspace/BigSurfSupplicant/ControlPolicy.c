/* SPDX-License-Identifier: BSD-3-Clause */
#include "ControlPolicy.h"
#include "SecretStore.h"
#include "ServiceConfig.h"
#include <string.h>
#include <stddef.h>

static int zero(const void *data,size_t length) {
    const unsigned char *p=data;
    for(size_t i=0;i<length;++i)if(p[i])return 0;
    return 1;
}
static int operationValid(uint32_t op) { return op>=BS_CONTROL_STATUS && op<=BS_CONTROL_SCAN_RESULTS; }
int BSControlOperationIsMutation(uint32_t op) {
    return op==BS_CONTROL_SCAN || (op>=BS_CONTROL_CONNECT && op<=BS_CONTROL_REPLACE_SECRET);
}
static int profileOperation(uint32_t op) {
    return op==BS_CONTROL_CONNECT || op==BS_CONTROL_SET_PRIORITY || op==BS_CONTROL_SAVE ||
           op==BS_CONTROL_FORGET || op==BS_CONTROL_REPLACE_SECRET;
}
static int modeValid(uint32_t mode) { return mode<=BS_CONTROL_MODE_LAST; }
static int enterpriseMode(uint32_t mode) {
    return mode==BS_CONTROL_MODE_EAP_WPA2 || mode==BS_CONTROL_MODE_EAP_WPA3;
}
_Static_assert(BS_CONTROL_MODE_EAP_WPA2==BS_PROFILE_MODE_EAP_WPA2 && BS_CONTROL_MODE_EAP_WPA3==BS_PROFILE_MODE_EAP_WPA3,
               "protocol enterprise modes mirror store modes");
_Static_assert(BS_CONTROL_MAX_EAP_TEXT==BS_ENTERPRISE_TEXT_MAX && BS_CONTROL_MAX_EAP_FILE==BS_ENTERPRISE_FILE_MAX,
               "protocol enterprise bounds mirror store bounds");
_Static_assert((int)BS_CONTROL_EAP_TLS==(int)BS_EAP_TLS && (int)BS_CONTROL_EAP_PHASE2_PAP==(int)BS_EAP_PHASE2_PAP &&
               (int)BS_CONTROL_EAP_CA_SYSTEM==(int)BS_EAP_CA_SYSTEM,"protocol EAP values mirror store values");
/* Layout of the 802.1X part of SAVE: lengths in range, canonical zero tails;
 * every field zero for the other modes. Semantics are BSEnterpriseValid's. */
static int saveEnterpriseCanonical(const struct BSControlRequest *q) {
    const __typeof__(q->body.save) *s=&q->body.save;
    if(!enterpriseMode(s->mode))
        return zero(&s->method,sizeof(*s)-offsetof(__typeof__(*s),method));
    if(s->identityLength>BS_CONTROL_MAX_EAP_TEXT || s->anonymousLength>BS_CONTROL_MAX_EAP_TEXT ||
       s->serverNameLength>BS_CONTROL_MAX_EAP_TEXT || !zero(s->reserved2,sizeof(s->reserved2)) ||
       s->caLength>BS_CONTROL_MAX_EAP_FILE || s->clientLength>BS_CONTROL_MAX_EAP_FILE ||
       !zero(s->identity+s->identityLength,sizeof(s->identity)-s->identityLength) ||
       !zero(s->anonymous+s->anonymousLength,sizeof(s->anonymous)-s->anonymousLength) ||
       !zero(s->serverName+s->serverNameLength,sizeof(s->serverName)-s->serverNameLength) ||
       !zero(s->ca+s->caLength,sizeof(s->ca)-s->caLength) ||
       !zero(s->client+s->clientLength,sizeof(s->client)-s->clientLength))return 0;
    return 1;
}
int BSControlEnterpriseFromSave(const struct BSControlRequest *q,struct BSEnterpriseProfile *e) {
    if(!q || !e)return -1;
    memset(e,0,sizeof(*e));
    const __typeof__(q->body.save) *s=&q->body.save;
    if(q->operation!=BS_CONTROL_SAVE || !enterpriseMode(s->mode) || !saveEnterpriseCanonical(q) ||
       memchr(s->identity,0,s->identityLength) || memchr(s->anonymous,0,s->anonymousLength) ||
       memchr(s->serverName,0,s->serverNameLength))return -1;
    e->method=s->method;e->phase2=s->phase2;e->ca=s->trust;
    memcpy(e->identity,s->identity,s->identityLength);
    memcpy(e->anonymous,s->anonymous,s->anonymousLength);
    memcpy(e->serverName,s->serverName,s->serverNameLength);
    if(BSEnterpriseValid(e)){memset(e,0,sizeof(*e));return -1;}
    return 0;
}

static int validateAligned(const struct BSControlRequest *r) {
    if(r->version!=BS_CONTROL_VERSION || r->size!=sizeof(*r) || !operationValid(r->operation) ||
       r->flags || !r->requestId)return -1;
    if(r->operation!=BS_CONTROL_STATUS && r->operation!=BS_CONTROL_LIST && !r->brokerEpoch)return -1;
    if(!profileOperation(r->operation) && r->expectedStoreGeneration)return -1;
    switch(r->operation) {
    case BS_CONTROL_STATUS: case BS_CONTROL_LIST: case BS_CONTROL_SCAN: case BS_CONTROL_DISCONNECT:
        return zero(&r->body,sizeof(r->body))?0:-1;
    case BS_CONTROL_SCAN_RESULTS:
        if(r->body.scanResults.reserved || r->body.scanResults.offset>=BS_CONTROL_MAX_SCAN_SNAPSHOT ||
           (!r->body.scanResults.snapshotId && r->body.scanResults.offset))return -1;
        return zero((const unsigned char *)&r->body.scanResults+sizeof(r->body.scanResults),
                    sizeof(r->body)-sizeof(r->body.scanResults))?0:-1;
    case BS_CONTROL_CONNECT: case BS_CONTROL_FORGET:
        if(!r->body.profile.profileHandle || !zero(r->body.profile.reserved,sizeof(r->body.profile.reserved)))return -1;
        return zero((const unsigned char *)&r->body.profile+sizeof(r->body.profile),
                    sizeof(r->body)-sizeof(r->body.profile))?0:-1;
    case BS_CONTROL_RADIO:
        if((r->body.radio.state!=BS_CONTROL_RADIO_OFF && r->body.radio.state!=BS_CONTROL_RADIO_ON) ||
           r->body.radio.reserved)return -1;
        return zero((const unsigned char *)&r->body.radio+sizeof(r->body.radio),
                    sizeof(r->body)-sizeof(r->body.radio))?0:-1;
    case BS_CONTROL_SET_PRIORITY:
        if(!r->body.priority.profileHandle || r->body.priority.reserved ||
           r->body.priority.priority < -999 || r->body.priority.priority > 999)return -1;
        return zero((const unsigned char *)&r->body.priority+sizeof(r->body.priority),
                    sizeof(r->body)-sizeof(r->body.priority))?0:-1;
    case BS_CONTROL_SAVE: {
        const struct BSControlRequest *q=r;
        if(!modeValid(q->body.save.mode) || q->body.save.hidden>1 ||
           q->body.save.priority < -999 || q->body.save.priority > 999 ||
           !q->body.save.ssidLength || q->body.save.ssidLength>BS_CONTROL_MAX_SSID ||
           !zero(q->body.save.reserved0,sizeof(q->body.save.reserved0)) || q->body.save.reserved1 ||
           !zero(q->body.save.ssid+q->body.save.ssidLength,
                 sizeof(q->body.save.ssid)-q->body.save.ssidLength) ||
           q->body.save.secretLength>BS_CONTROL_MAX_SECRET ||
           !zero(q->body.save.secret+q->body.save.secretLength,
                 sizeof(q->body.save.secret)-q->body.save.secretLength) ||
           !saveEnterpriseCanonical(q))return -1;
        if(q->body.save.mode==BS_CONTROL_MODE_OPEN) {
            if(q->body.save.secretLength)return -1;
        } else if(!q->body.save.secretLength ||
                  memchr(q->body.save.secret,0,q->body.save.secretLength))return -1;
        return 0;
    }
    case BS_CONTROL_REPLACE_SECRET:
        if(!r->body.replaceSecret.profileHandle || !r->body.replaceSecret.secretLength ||
           r->body.replaceSecret.secretLength>BS_CONTROL_MAX_SECRET || r->body.replaceSecret.reserved ||
           !zero(r->body.replaceSecret.secret+r->body.replaceSecret.secretLength,
                 sizeof(r->body.replaceSecret.secret)-r->body.replaceSecret.secretLength) ||
           memchr(r->body.replaceSecret.secret,0,r->body.replaceSecret.secretLength))return -1;
        return zero((const unsigned char *)&r->body.replaceSecret+sizeof(r->body.replaceSecret),
                    sizeof(r->body)-sizeof(r->body.replaceSecret))?0:-1;
    default:return -1;
    }
}

static int copyAndValidate(const void *packet,size_t length,struct BSControlRequest *copy) {
    memset(copy,0,sizeof(*copy));
    if(!packet || length!=sizeof(*copy) || length>BS_CONTROL_MAX_PACKET)return -1;
    memcpy(copy,packet,sizeof(*copy));
    return validateAligned(copy);
}
int BSControlValidateRequest(const void *packet,size_t length) {
    struct BSControlRequest copy;int result=copyAndValidate(packet,length,&copy);
    BSSecretClear(&copy,sizeof(copy));
    return result;
}
int BSControlValidateContext(const void *packet,size_t length,uint64_t epoch,uint64_t generation) {
    struct BSControlRequest copy;
    int result=copyAndValidate(packet,length,&copy)?BS_CONTROL_INVALID:BS_CONTROL_OK;
    if(result==BS_CONTROL_OK) {
        if(!epoch)result=BS_CONTROL_UNAVAILABLE;
        else if(copy.brokerEpoch && copy.brokerEpoch!=epoch)result=BS_CONTROL_STALE_EPOCH;
        else if(profileOperation(copy.operation) && copy.expectedStoreGeneration!=generation)
            result=BS_CONTROL_CONFLICT;
    }
    BSSecretClear(&copy,sizeof(copy));return result;
}
int BSControlValidateRequestCredential(const void *packet,size_t length,uint32_t resolvedMode) {
    struct BSControlRequest copy;int result=copyAndValidate(packet,length,&copy);
    if(!result) {
        uint32_t mode;
        const uint8_t *secret;size_t secretLength;
        if(copy.operation==BS_CONTROL_SAVE) {
            mode=copy.body.save.mode;secret=copy.body.save.secret;secretLength=copy.body.save.secretLength;
        } else if(copy.operation==BS_CONTROL_REPLACE_SECRET) {
            mode=resolvedMode;secret=copy.body.replaceSecret.secret;
            secretLength=copy.body.replaceSecret.secretLength;
        } else result=-1;
        if(!result && copy.operation==BS_CONTROL_SAVE && enterpriseMode(mode)) {
            struct BSEnterpriseProfile e;
            result=BSControlEnterpriseFromSave(&copy,&e) ||
                BSEnterpriseValidateCredentials(&e,secret,secretLength,copy.body.save.ca,copy.body.save.caLength,
                                                copy.body.save.client,copy.body.save.clientLength)?-1:0;
        } else if(!result && enterpriseMode(mode)) {
            /* A new password for a saved 802.1X profile; its files stay. */
            result=!secretLength || secretLength>BS_SECRET_MAX || memchr(secret,0,secretLength)?-1:0;
        } else if(!result) {
            result=BSServiceValidateCredential(mode,secret,secretLength);
        }
    }
    BSSecretClear(&copy,sizeof(copy));
    return result;
}

int BSControlAuthorize(uid_t peer,uint32_t op,BSControlConsoleLookup lookup,void *context,
                       struct BSControlAuthorization *authorization) {
    if(!authorization)return BS_CONTROL_INVALID;
    memset(authorization,0,sizeof(*authorization));
    if(!operationValid(op))return BS_CONTROL_INVALID;
    uid_t console=0;uint64_t generation=0;
    int found=lookup && !lookup(context,&console,&generation) && console!=0 && console!=(uid_t)-1 && generation!=0;
    if(peer!=0 && !found)return BS_CONTROL_UNAVAILABLE;
    if(peer!=0 && peer!=console)return BS_CONTROL_DENIED;
    authorization->peerUid=peer;authorization->consoleUid=found?console:0;
    authorization->operation=op;authorization->valid=1;authorization->consoleAvailable=(uint32_t)found;
    authorization->consoleGeneration=generation;
    return BS_CONTROL_OK;
}
int BSControlRevalidateMutation(const struct BSControlAuthorization *a,
                               BSControlConsoleLookup lookup,void *context) {
    if(!a || a->valid!=1 || !operationValid(a->operation) || a->reserved || a->consoleAvailable>1)
        return BS_CONTROL_INVALID;
    if(!BSControlOperationIsMutation(a->operation))return BS_CONTROL_INVALID;
    uid_t console=0;uint64_t generation=0;
    int found=lookup && !lookup(context,&console,&generation) && console!=0 && console!=(uid_t)-1 && generation!=0;
    if(!found && a->peerUid!=0)return BS_CONTROL_UNAVAILABLE;
    if(generation!=a->consoleGeneration || (uint32_t)found!=a->consoleAvailable || (found && console!=a->consoleUid))
        return BS_CONTROL_STALE_CONSOLE;
    if(found && a->peerUid!=0 && a->peerUid!=console)return BS_CONTROL_DENIED;
    return BS_CONTROL_OK;
}
