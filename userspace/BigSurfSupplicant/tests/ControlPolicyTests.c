/* SPDX-License-Identifier: BSD-3-Clause */
#include "../ControlPolicy.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct Console { uid_t uid; uint64_t generation; int available; };
static int consoleLookup(void *context,uid_t *uid,uint64_t *generation) {
    struct Console *c=context;if(!c->available)return -1;*uid=c->uid;*generation=c->generation;return 0;
}
static struct BSControlRequest base(uint32_t op) {
    struct BSControlRequest r;memset(&r,0,sizeof(r));
    r.version=BS_CONTROL_VERSION;r.size=sizeof(r);r.operation=op;r.requestId=1;r.brokerEpoch=1;return r;
}
static void validMutation(uint32_t op,struct BSControlRequest *r) {
    *r=base(op);
    if(op==BS_CONTROL_SCAN || op==BS_CONTROL_DISCONNECT){}
    else if(op==BS_CONTROL_SCAN_RESULTS)r->body.scanResults.snapshotId=9;
    else if(op==BS_CONTROL_RADIO)r->body.radio.state=BS_CONTROL_RADIO_ON;
    else if(op==BS_CONTROL_SET_PRIORITY) {r->expectedStoreGeneration=1;r->body.priority.profileHandle=7;r->body.priority.priority=3;}
    else if(op==BS_CONTROL_SAVE) {
        r->expectedStoreGeneration=1;
        r->body.save.mode=BS_CONTROL_MODE_WPA2;r->body.save.priority=5;
        r->body.save.ssidLength=3;memcpy(r->body.save.ssid,"abc",3);
        r->body.save.secretLength=8;memcpy(r->body.save.secret,"password",8);
    } else if(op==BS_CONTROL_REPLACE_SECRET) {
        r->expectedStoreGeneration=1;
        r->body.replaceSecret.profileHandle=7;r->body.replaceSecret.secretLength=8;
        memcpy(r->body.replaceSecret.secret,"password",8);
    } else if(op==BS_CONTROL_CONNECT || op==BS_CONTROL_FORGET) {
        r->expectedStoreGeneration=1;r->body.profile.profileHandle=7;
    }
}
static void testPackets(void) {
    struct BSControlRequest r=base(BS_CONTROL_STATUS);
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    assert(sizeof(r)==17720 && r.size==sizeof(r));
    assert(BSControlValidateRequest(&r,sizeof(r)-1)<0);
    assert(BSControlValidateRequest(&r,sizeof(r)+1)<0);
    assert(BSControlValidateRequest(NULL,sizeof(r))<0);
    r.version=BS_CONTROL_VERSION-1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.version=BS_CONTROL_VERSION+1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.version=BS_CONTROL_VERSION;
    r.size=sizeof(r)-1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.size=sizeof(r)+1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.size=sizeof(r);
    r.flags=1;assert(BSControlValidateRequest(&r,sizeof(r))<0);r.flags=0;
    r.body.read.reserved=1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    struct BSControlRequest mutation;
    const uint32_t mutations[]={BS_CONTROL_SCAN,BS_CONTROL_CONNECT,BS_CONTROL_DISCONNECT,
        BS_CONTROL_RADIO,BS_CONTROL_SET_PRIORITY,BS_CONTROL_SAVE,BS_CONTROL_FORGET,
        BS_CONTROL_REPLACE_SECRET,BS_CONTROL_SCAN_RESULTS};
    for(size_t i=0;i<sizeof(mutations)/sizeof(mutations[0]);++i) {
        validMutation(mutations[i],&mutation);
        assert(BSControlValidateRequest(&mutation,sizeof(mutation))==0);
        mutation.flags=1;assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    }
    mutation=base(BS_CONTROL_FORGET);mutation.body.profile.profileHandle=0;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    mutation.body.profile.profileHandle=8;mutation.body.profile.reserved[0]=1;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    validMutation(BS_CONTROL_SET_PRIORITY,&mutation);mutation.body.priority.priority=1000;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    mutation.body.priority.priority=-999;assert(BSControlValidateRequest(&mutation,sizeof(mutation))==0);
    validMutation(BS_CONTROL_RADIO,&mutation);mutation.body.radio.state=BS_CONTROL_RADIO_UNKNOWN;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    mutation.body.radio.state=BS_CONTROL_RADIO_UNSUPPORTED;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    mutation.body.radio.state=BS_CONTROL_RADIO_OFF;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))==0);
    mutation.body.radio.state=BS_CONTROL_RADIO_ON;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))==0);
    validMutation(BS_CONTROL_CONNECT,&mutation);mutation.body.profile.reserved[1]=1;
    assert(BSControlValidateRequest(&mutation,sizeof(mutation))<0);
    r=base(BS_CONTROL_STATUS);
    unsigned char unaligned[sizeof(r)+1];memcpy(unaligned+1,&r,sizeof(r));
    assert(BSControlValidateRequest(unaligned+1,sizeof(r))==0);
    unaligned[1+offsetof(struct BSControlRequest,flags)]=1;
    assert(BSControlValidateRequest(unaligned+1,sizeof(r))<0);
}
static void rejectDirtyRange(const struct BSControlRequest *valid,size_t offset,size_t length) {
    assert(offset<=sizeof(*valid) && length<=sizeof(*valid)-offset);
    for(size_t i=0;i<length;++i) {
        struct BSControlRequest r=*valid;
        unsigned char *bytes=(unsigned char *)&r;
        assert(bytes[offset+i]==0);bytes[offset+i]=1;
        assert(BSControlValidateRequest(&r,sizeof(r))<0);
    }
}
static void testCanonicalPadding(void) {
    struct BSControlRequest r;
    for(uint32_t op=BS_CONTROL_STATUS;op<=BS_CONTROL_SCAN_RESULTS;++op) {
        if(op==BS_CONTROL_STATUS || op==BS_CONTROL_LIST)r=base(op);
        else validMutation(op,&r);
        assert(BSControlValidateRequest(&r,sizeof(r))==0);
        size_t used=0;
        switch(op) {
        case BS_CONTROL_STATUS: case BS_CONTROL_LIST: case BS_CONTROL_SCAN: case BS_CONTROL_DISCONNECT:
            used=sizeof(r.body.read);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.read.reserved),sizeof(r.body.read.reserved));break;
        case BS_CONTROL_SCAN_RESULTS:
            used=sizeof(r.body.scanResults);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.scanResults.reserved),sizeof(r.body.scanResults.reserved));break;
        case BS_CONTROL_CONNECT: case BS_CONTROL_FORGET:
            used=sizeof(r.body.profile);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.profile.reserved),sizeof(r.body.profile.reserved));break;
        case BS_CONTROL_RADIO:
            used=sizeof(r.body.radio);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.radio.reserved),sizeof(r.body.radio.reserved));break;
        case BS_CONTROL_SET_PRIORITY:
            used=sizeof(r.body.priority);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.priority.reserved),sizeof(r.body.priority.reserved));break;
        case BS_CONTROL_SAVE:
            used=sizeof(r.body.save);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.save.reserved0),sizeof(r.body.save.reserved0));
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.save.reserved1),sizeof(r.body.save.reserved1));
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.save.ssid)+r.body.save.ssidLength,
                             sizeof(r.body.save.ssid)-r.body.save.ssidLength);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.save.secret)+r.body.save.secretLength,
                             sizeof(r.body.save.secret)-r.body.save.secretLength);break;
        case BS_CONTROL_REPLACE_SECRET:
            used=sizeof(r.body.replaceSecret);
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.replaceSecret.reserved),sizeof(r.body.replaceSecret.reserved));
            rejectDirtyRange(&r,offsetof(struct BSControlRequest,body.replaceSecret.secret)+r.body.replaceSecret.secretLength,
                             sizeof(r.body.replaceSecret.secret)-r.body.replaceSecret.secretLength);break;
        }
        rejectDirtyRange(&r,offsetof(struct BSControlRequest,body)+used,sizeof(r.body)-used);
        r.requestId=0;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    }
}
static void testScanResultsPages(void) {
    struct BSControlRequest r=base(BS_CONTROL_SCAN_RESULTS);
    r.body.scanResults.offset=0;
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    r.body.scanResults.offset=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.body.scanResults.snapshotId=27;r.body.scanResults.offset=0;
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    r.body.scanResults.offset=BS_CONTROL_MAX_SCAN_SNAPSHOT-1;
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    r.body.scanResults.offset=BS_CONTROL_MAX_SCAN_SNAPSHOT;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.body.scanResults.offset=0;r.body.scanResults.reserved=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.body.scanResults.reserved=0;r.expectedStoreGeneration=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.expectedStoreGeneration=0;r.brokerEpoch=0;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r=base(BS_CONTROL_DISCONNECT);assert(BSControlValidateRequest(&r,sizeof(r))==0);
    r.body.profile.profileHandle=7;assert(BSControlValidateRequest(&r,sizeof(r))<0);
}
static void testContextValidation(void) {
    struct BSControlRequest r=base(BS_CONTROL_STATUS);
    r.brokerEpoch=0;
    assert(BSControlValidateContext(&r,sizeof(r),17,23)==BS_CONTROL_OK);
    r.operation=BS_CONTROL_LIST;
    assert(BSControlValidateContext(&r,sizeof(r),17,23)==BS_CONTROL_OK);
    assert(BSControlValidateContext(&r,sizeof(r),0,23)==BS_CONTROL_UNAVAILABLE);
    r=base(BS_CONTROL_SCAN);
    assert(BSControlValidateContext(&r,sizeof(r),1,23)==BS_CONTROL_OK);
    assert(BSControlValidateContext(&r,sizeof(r),0,23)==BS_CONTROL_UNAVAILABLE);
    r.brokerEpoch=16;
    assert(BSControlValidateContext(&r,sizeof(r),17,23)==BS_CONTROL_STALE_EPOCH);
    const uint32_t profiles[]={BS_CONTROL_CONNECT,BS_CONTROL_SET_PRIORITY,BS_CONTROL_SAVE,
                               BS_CONTROL_FORGET,BS_CONTROL_REPLACE_SECRET};
    for(size_t i=0;i<sizeof(profiles)/sizeof(profiles[0]);++i) {
        validMutation(profiles[i],&r);
        assert(BSControlValidateContext(&r,sizeof(r),1,1)==BS_CONTROL_OK);
        assert(BSControlValidateContext(&r,sizeof(r),1,2)==BS_CONTROL_CONFLICT);
        assert(BSControlValidateContext(&r,sizeof(r),2,2)==BS_CONTROL_STALE_EPOCH);
    }
    validMutation(BS_CONTROL_SCAN,&r);r.expectedStoreGeneration=1;
    assert(BSControlValidateContext(&r,sizeof(r),1,1)==BS_CONTROL_INVALID);
    validMutation(BS_CONTROL_CONNECT,&r);
    assert(BSControlValidateContext(&r,sizeof(r),1,1)==BS_CONTROL_OK);
    struct Console c={.uid=502,.generation=4,.available=1};struct BSControlAuthorization a;
    assert(BSControlAuthorize(501,BS_CONTROL_CONNECT,consoleLookup,&c,&a)==BS_CONTROL_DENIED);
}
static void testSaveCreateAndReplacement(void) {
    struct BSControlRequest r;validMutation(BS_CONTROL_SAVE,&r);
    assert(r.body.save.profileHandle==BS_CONTROL_PROFILE_HANDLE_NONE);
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),99)==0);
    r.body.save.profileHandle=19; /* replacement resolves to broker-owned handle */
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    r.body.save.mode=99;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.hidden=2;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.priority=1000;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.ssidLength=33;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.ssid[3]=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.reserved0[0]=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.reserved1=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.secretLength=0;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.secret[0]=0;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.mode=BS_CONTROL_MODE_OPEN;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    r.body.save.secretLength=0;memset(r.body.save.secret,0,sizeof(r.body.save.secret));
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_OPEN)==0);
}
static void testCredentialModeRules(void) {
    struct BSControlRequest r;
    for(uint32_t mode=BS_CONTROL_MODE_OPEN;mode<=BS_CONTROL_MODE_TRANSITION_H2E;++mode) {
        validMutation(BS_CONTROL_SAVE,&r);r.body.save.mode=mode;
        if(mode==BS_CONTROL_MODE_OPEN) {
            r.body.save.secretLength=0;memset(r.body.save.secret,0,sizeof(r.body.save.secret));
        }
        assert(BSControlValidateRequest(&r,sizeof(r))==0);
        assert(BSControlValidateRequestCredential(&r,sizeof(r),mode)==0);
    }
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.mode=BS_CONTROL_MODE_TRANSITION;
    r.body.save.secretLength=64;memset(r.body.save.secret,'a',64);
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_TRANSITION)<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.mode=BS_CONTROL_MODE_SAE;
    r.body.save.secretLength=BS_CONTROL_MAX_SECRET;
    memset(r.body.save.secret,'x',sizeof(r.body.save.secret));
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_SAE)==0);
}
static void testSecretOnlyReplacement(void) {
    struct BSControlRequest r;validMutation(BS_CONTROL_REPLACE_SECRET,&r);
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_WPA2)==0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_OPEN)<0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_SAE)==0);
    r.body.replaceSecret.secretLength=0;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_REPLACE_SECRET,&r);r.body.replaceSecret.secretLength=1025;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_REPLACE_SECRET,&r);r.body.replaceSecret.secret[0]=0;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_REPLACE_SECRET,&r);r.body.replaceSecret.secretLength=64;
    memset(r.body.replaceSecret.secret,'g',64);
    assert(BSControlValidateRequest(&r,sizeof(r))==0);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_WPA2)<0);
    memset(r.body.replaceSecret.secret,'a',64);
    assert(BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_WPA2)==0);
    validMutation(BS_CONTROL_REPLACE_SECRET,&r);r.body.replaceSecret.profileHandle=0;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_REPLACE_SECRET,&r);r.body.replaceSecret.reserved=1;
    assert(BSControlValidateRequest(&r,sizeof(r))<0);
}
static void testScanReplyShape(void) {
    struct BSControlBSS b;memset(&b,0,sizeof(b));
    b.bssid[0]=0x02;b.frequencyMHz=2412;b.rssiDbm=-48;
    b.securityBits=BS_CONTROL_SECURITY_WPA2|BS_CONTROL_SECURITY_SAE;
    b.ssidLength=3;memcpy(b.ssid,"abc",3);
    assert(b.bssid[0]==0x02 && b.frequencyMHz==2412 && b.rssiDbm==-48);
    assert(b.securityBits==(BS_CONTROL_SECURITY_WPA2|BS_CONTROL_SECURITY_SAE));
    assert(b.ssidLength==3 && memcmp(b.ssid,"abc",3)==0);
    struct BSControlReply reply={0};
    reply.version=BS_CONTROL_VERSION;reply.size=sizeof(reply);reply.operation=BS_CONTROL_SCAN_RESULTS;
    reply.body.scan.snapshotId=99;reply.body.scan.totalCount=3;reply.body.scan.offset=2;
    reply.body.scan.count=1;reply.body.scan.nextOffset=BS_CONTROL_SCAN_END;
    reply.body.scan.state=BS_CONTROL_SCAN_READY;reply.body.scan.flags=BS_CONTROL_SCAN_COMPLETE;
    assert(sizeof(reply)==2264 && reply.body.scan.snapshotId==99 && reply.body.scan.totalCount==3 &&
           reply.body.scan.offset==2 && reply.body.scan.count==1 &&
           reply.body.scan.nextOffset==BS_CONTROL_SCAN_END && reply.body.scan.state==BS_CONTROL_SCAN_READY &&
           reply.body.scan.flags==BS_CONTROL_SCAN_COMPLETE);
    const uint32_t dispositions[]={BS_CONTROL_NOT_COMMITTED,BS_CONTROL_ACCEPTED,
        BS_CONTROL_COMMITTED_APPLIED,BS_CONTROL_COMMITTED_NOT_APPLIED,BS_CONTROL_PERSISTENCE_INDETERMINATE};
    for(size_t i=0;i<sizeof(dispositions)/sizeof(dispositions[0]);++i)
        for(size_t j=i+1;j<sizeof(dispositions)/sizeof(dispositions[0]);++j)
            assert(dispositions[i]!=dispositions[j]);
}
static void testAuthorization(void) {
    struct Console c={.uid=501,.generation=10,.available=1};struct BSControlAuthorization a;
    for(uint32_t op=BS_CONTROL_STATUS;op<=BS_CONTROL_SCAN_RESULTS;++op) {
        assert(BSControlAuthorize(501,op,consoleLookup,&c,&a)==BS_CONTROL_OK);
        assert(a.valid && a.peerUid==501 && a.consoleUid==501 && a.operation==op && a.consoleGeneration==10);
        assert(BSControlAuthorize(502,op,consoleLookup,&c,&a)==BS_CONTROL_DENIED);
        assert(BSControlAuthorize(0,op,consoleLookup,&c,&a)==BS_CONTROL_OK);
    }
    assert(BSControlOperationIsMutation(BS_CONTROL_SCAN));
    assert(BSControlOperationIsMutation(BS_CONTROL_CONNECT));
    assert(BSControlOperationIsMutation(BS_CONTROL_DISCONNECT));
    assert(!BSControlOperationIsMutation(BS_CONTROL_SCAN_RESULTS));
    assert(!BSControlOperationIsMutation(BS_CONTROL_STATUS));

    c.generation=0;
    assert(BSControlAuthorize(501,BS_CONTROL_STATUS,consoleLookup,&c,&a)==BS_CONTROL_UNAVAILABLE);
    assert(BSControlAuthorize(0,BS_CONTROL_SCAN,consoleLookup,&c,&a)==BS_CONTROL_OK);
    assert(!a.consoleAvailable && a.consoleGeneration==0);
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_OK);
    c.generation=11;
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_STALE_CONSOLE);

    c.generation=10;
    assert(BSControlAuthorize(501,BS_CONTROL_SCAN,consoleLookup,&c,&a)==BS_CONTROL_OK);
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_OK);
    c.available=0;
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_UNAVAILABLE);
    c.available=1;c.uid=501;c.generation=11; /* away and back to same UID */
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_STALE_CONSOLE);
    c.generation=10;
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_OK);
    c.uid=502;
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_STALE_CONSOLE);

    c.uid=0;c.generation=10;
    assert(BSControlAuthorize(501,BS_CONTROL_STATUS,consoleLookup,&c,&a)==BS_CONTROL_UNAVAILABLE);
    c.uid=(uid_t)-1;
    assert(BSControlAuthorize(501,BS_CONTROL_STATUS,consoleLookup,&c,&a)==BS_CONTROL_UNAVAILABLE);
    assert(BSControlAuthorize((uid_t)-1,BS_CONTROL_SCAN,consoleLookup,&c,&a)==BS_CONTROL_UNAVAILABLE);
    c.uid=501;c.generation=10;
    assert(BSControlAuthorize(501,BS_CONTROL_STATUS,consoleLookup,&c,&a)==BS_CONTROL_OK);
    assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_INVALID);
    assert(BSControlAuthorize(501,0,consoleLookup,&c,&a)==BS_CONTROL_INVALID);
    assert(!a.valid && BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_INVALID);
    assert(BSControlAuthorize(501,BS_CONTROL_SCAN_RESULTS+1,consoleLookup,&c,&a)==BS_CONTROL_INVALID);
    assert(BSControlAuthorize(0,BS_CONTROL_SCAN,consoleLookup,&c,&a)==BS_CONTROL_OK);
    a.valid=2;assert(BSControlRevalidateMutation(&a,consoleLookup,&c)==BS_CONTROL_INVALID);
}
static const char pem[]="-----BEGIN CERTIFICATE-----\nMIIB\n-----END CERTIFICATE-----\n";
static void enterpriseSave(struct BSControlRequest *r,uint8_t method,uint8_t phase2,uint8_t trust) {
    validMutation(BS_CONTROL_SAVE,r);
    r->body.save.mode=BS_CONTROL_MODE_EAP_WPA2;r->body.save.method=method;r->body.save.phase2=phase2;
    r->body.save.trust=trust;
    r->body.save.identityLength=13;memcpy(r->body.save.identity,"alice@example",13);
    if(trust==BS_CONTROL_EAP_CA_FILE){r->body.save.caLength=sizeof(pem)-1;memcpy(r->body.save.ca,pem,sizeof(pem)-1);}
    if(trust!=BS_CONTROL_EAP_CA_NONE){r->body.save.serverNameLength=18;memcpy(r->body.save.serverName,"radius.example.org",18);}
    if(method==BS_CONTROL_EAP_TLS) {
        r->body.save.clientLength=32;r->body.save.client[0]=0x30;r->body.save.client[1]=0x82;
        memset(r->body.save.client+2,7,30);
    }
}
static int accepted(const struct BSControlRequest *r) {
    return !BSControlValidateRequest(r,sizeof(*r)) &&
           !BSControlValidateRequestCredential(r,sizeof(*r),r->body.save.mode);
}
static void testEnterpriseSave(void) {
    static struct BSControlRequest r;
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_FILE);assert(accepted(&r));
    r.body.save.mode=BS_CONTROL_MODE_EAP_WPA3;assert(accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_TTLS,BS_CONTROL_EAP_PHASE2_PAP,BS_CONTROL_EAP_CA_SYSTEM);assert(accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_TLS,BS_CONTROL_EAP_PHASE2_NONE,BS_CONTROL_EAP_CA_FILE);assert(accepted(&r));
    /* A missing CA is refused unless the user chose not to validate. */
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_FILE);
    r.body.save.caLength=0;memset(r.body.save.ca,0,sizeof(r.body.save.ca));
    assert(!BSControlValidateRequest(&r,sizeof(r)) && BSControlValidateRequestCredential(&r,sizeof(r),r.body.save.mode)<0);
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_SYSTEM);
    r.body.save.serverNameLength=0;memset(r.body.save.serverName,0,sizeof(r.body.save.serverName));assert(!accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_NONE);assert(accepted(&r));
    /* Without validation a TTLS/PAP password would go to anyone in clear. */
    enterpriseSave(&r,BS_CONTROL_EAP_TTLS,BS_CONTROL_EAP_PHASE2_PAP,BS_CONTROL_EAP_CA_NONE);assert(!accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_PAP,BS_CONTROL_EAP_CA_FILE);assert(!accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_TLS,BS_CONTROL_EAP_PHASE2_NONE,BS_CONTROL_EAP_CA_FILE);
    r.body.save.clientLength=0;memset(r.body.save.client,0,sizeof(r.body.save.client));assert(!accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_FILE);
    r.body.save.clientLength=32;r.body.save.client[0]=0x30;assert(!accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_FILE);
    r.body.save.identity[3]=0;assert(!accepted(&r));
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_FILE);
    r.body.save.identityLength=0;memset(r.body.save.identity,0,sizeof(r.body.save.identity));assert(!accepted(&r));
    /* Canonical zero tails and no 802.1X fields on a personal profile. */
    enterpriseSave(&r,BS_CONTROL_EAP_PEAP,BS_CONTROL_EAP_PHASE2_MSCHAPV2,BS_CONTROL_EAP_CA_FILE);
    r.body.save.ca[sizeof(r.body.save.ca)-1]=1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.method=BS_CONTROL_EAP_PEAP;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    validMutation(BS_CONTROL_SAVE,&r);r.body.save.client[100]=1;assert(BSControlValidateRequest(&r,sizeof(r))<0);
    /* A new password for a saved 802.1X profile. */
    validMutation(BS_CONTROL_REPLACE_SECRET,&r);
    assert(!BSControlValidateRequestCredential(&r,sizeof(r),BS_CONTROL_MODE_EAP_WPA3));
}
int main(void) {
    testEnterpriseSave();
    testPackets();testCanonicalPadding();testScanResultsPages();testContextValidation();
    testSaveCreateAndReplacement();testCredentialModeRules();testSecretOnlyReplacement();
    testScanReplyShape();testAuthorization();
    puts("ControlPolicyTests: ok");return 0;
}
