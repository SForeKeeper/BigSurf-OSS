/* SPDX-License-Identifier: BSD-3-Clause */
/* Host-only tests for ControlClient and the bigsurf-wifi CLI.
 *  1. Pure reply validation: header/epoch rules, every reserved and unused
 *     byte, enum ranges and per-operation consistency.
 *  2. A real in-process anonymous XPC listener with scripted raw replies:
 *     request layout, local refusals, lost/late/malformed replies, peer trust.
 *  3. End to end: real anonymous XPC transport into the ControlServer host
 *     fixture (real transport EUID, injected console), the real BrokerExecutor
 *     and ProfileStore on an owned directory, and an injected supplicant
 *     backend. The CLI runs in-process with piped secrets.
 * No root, launchd, Mach registration, supplicant or radio.
 * Usage: ControlClientTests <owned-private-fixture-directory> */
#include "../WifiCli.h"
#include "../BrokerExecutor.h"
#include "../ControlPolicy.h"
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
#include <time.h>
#include <unistd.h>

static _Atomic unsigned checks;
#define CHECK(x) do { atomic_fetch_add(&checks,1); if(!(x)) { \
    fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#x); abort(); } } while(0)

static const char secretA[]="correct-horse-battery";
static const char secretB[]="second-secret-value-9";
#define EPOCH 0x1122334455667788ULL

/* ---------------- request / reply builders ---------------- */

static struct BSControlRequest req(uint32_t op,uint64_t epoch,uint64_t generation) {
    struct BSControlRequest q;memset(&q,0,sizeof(q));
    q.version=BS_CONTROL_VERSION;q.size=sizeof(q);q.operation=op;q.requestId=77;
    q.brokerEpoch=epoch;q.expectedStoreGeneration=generation;return q;
}
static int profileOp(uint32_t op) {
    return op==BS_CONTROL_CONNECT || op==BS_CONTROL_SET_PRIORITY || op==BS_CONTROL_SAVE ||
           op==BS_CONTROL_FORGET || op==BS_CONTROL_REPLACE_SECRET;
}
static uint64_t handleOf(const struct BSControlRequest *q) {
    switch(q->operation) {
    case BS_CONTROL_SET_PRIORITY: return q->body.priority.profileHandle;
    case BS_CONTROL_SAVE: return q->body.save.profileHandle;
    case BS_CONTROL_REPLACE_SECRET: return q->body.replaceSecret.profileHandle;
    case BS_CONTROL_CONNECT: case BS_CONTROL_FORGET: return q->body.profile.profileHandle;
    default: return 0;
    }
}
/* A minimal valid OK reply for q. */
static struct BSControlReply validReply(const struct BSControlRequest *q) {
    struct BSControlReply r;memset(&r,0,sizeof(r));
    r.version=BS_CONTROL_VERSION;r.size=sizeof(r);r.operation=q->operation;r.requestId=q->requestId;
    r.brokerEpoch=q->brokerEpoch?q->brokerEpoch:EPOCH;r.storeGeneration=q->expectedStoreGeneration+(profileOp(q->operation)?1:0);
    if(!r.storeGeneration)r.storeGeneration=3;
    switch(q->operation) {
    case BS_CONTROL_STATUS:
        r.body.status.supportedOperations=0xFBEULL;r.body.status.serviceState=BS_CONTROL_SERVICE_READY;
        r.body.status.phase=BS_CONTROL_PHASE_COMPLETED;r.body.status.portAuthorized=1;r.body.status.observationFlags=3;
        r.body.status.radioState=BS_CONTROL_RADIO_ON;r.body.status.requestedRadioState=BS_CONTROL_RADIO_ON;
        r.body.status.supportedProfileModes=0x3F;r.body.status.hiddenProfilesSupported=1;
        r.body.status.currentProfileHandle=0xabc;r.body.status.frequencyMHz=5180;
        r.body.status.bssid[0]=2;r.body.status.ssidLength=3;memcpy(r.body.status.ssid,"lab",3);
        break;
    case BS_CONTROL_LIST:
        r.body.list.count=2;
        r.body.list.entries[0].profileHandle=0xabc;r.body.list.entries[0].mode=BS_CONTROL_MODE_WPA2;
        r.body.list.entries[0].priority=5;r.body.list.entries[0].ssidLength=3;memcpy(r.body.list.entries[0].ssid,"lab",3);
        r.body.list.entries[1].profileHandle=0xdef;r.body.list.entries[1].mode=BS_CONTROL_MODE_OPEN;
        r.body.list.entries[1].hidden=1;r.body.list.entries[1].priority=-3;r.body.list.entries[1].ssidLength=2;
        r.body.list.entries[1].ssid[0]=0;r.body.list.entries[1].ssid[1]=0xff;
        break;
    case BS_CONTROL_SCAN_RESULTS: {
        uint32_t total=40,offset=q->body.scanResults.offset,count=total-offset>32?32:total-offset;
        r.body.scan.snapshotId=q->body.scanResults.snapshotId?q->body.scanResults.snapshotId:9;
        r.body.scan.totalCount=total;r.body.scan.offset=offset;r.body.scan.count=count;
        r.body.scan.nextOffset=offset+count<total?offset+count:BS_CONTROL_SCAN_END;
        r.body.scan.state=BS_CONTROL_SCAN_READY;r.body.scan.ageMs=12;
        for(uint32_t i=0;i<count;++i) {
            struct BSControlBSS *b=r.body.scan.entries+i;
            b->bssid[5]=(uint8_t)(offset+i);b->frequencyMHz=2412;b->rssiDbm=-50-(int32_t)(offset+i);
            b->securityBits=BS_CONTROL_SECURITY_WPA2;b->ssidLength=(uint8_t)((offset+i)%3);
            memset(b->ssid,'a',b->ssidLength);
        }
        break;
    }
    case BS_CONTROL_CONNECT: case BS_CONTROL_DISCONNECT: case BS_CONTROL_SCAN:
        r.body.mutation.disposition=BS_CONTROL_ACCEPTED;r.body.mutation.profileHandle=handleOf(q);break;
    case BS_CONTROL_FORGET:
        r.body.mutation.disposition=BS_CONTROL_COMMITTED_APPLIED;break;
    case BS_CONTROL_SAVE:
        r.body.mutation.disposition=BS_CONTROL_COMMITTED_APPLIED;
        r.body.mutation.profileHandle=handleOf(q)?handleOf(q):0x5151;break;
    default:
        r.body.mutation.disposition=BS_CONTROL_COMMITTED_APPLIED;r.body.mutation.profileHandle=handleOf(q);break;
    }
    return r;
}
static int accepts(const struct BSControlRequest *q,const struct BSControlReply *r) {
    struct BSControlReply out;int ok=!BSControlClientValidateReply(q,r,sizeof(*r),&out);
    if(ok)CHECK(!memcmp(&out,r,sizeof(out)));
    else {static const struct BSControlReply none;CHECK(!memcmp(&out,&none,sizeof(out)));}
    return ok;
}
static void flipRejected(const struct BSControlRequest *q,const struct BSControlReply *base,size_t from,size_t to) {
    for(size_t i=from;i<to;++i) {
        struct BSControlReply r=*base;((unsigned char *)&r)[i]^=0x40;
        if(accepts(q,&r))fprintf(stderr,"accepted flip op=%u offset=%zu\n",q->operation,i);
        CHECK(!accepts(q,&r));
    }
}
#define BODY_OFFSET offsetof(struct BSControlReply,body)
#define FIELD(member) (BODY_OFFSET+offsetof(__typeof__(((struct BSControlReply *)0)->body),member))

/* ---------------- 1. pure validation ---------------- */

static void testValidation(void) {
    const uint32_t ops[]={BS_CONTROL_STATUS,BS_CONTROL_LIST,BS_CONTROL_SCAN,BS_CONTROL_CONNECT,BS_CONTROL_DISCONNECT,
        BS_CONTROL_RADIO,BS_CONTROL_SET_PRIORITY,BS_CONTROL_SAVE,BS_CONTROL_FORGET,BS_CONTROL_REPLACE_SECRET,
        BS_CONTROL_SCAN_RESULTS};
    for(size_t k=0;k<sizeof(ops)/sizeof(ops[0]);++k) {
        const uint32_t op=ops[k];
        struct BSControlRequest q=req(op,op==BS_CONTROL_STATUS || op==BS_CONTROL_LIST?0:EPOCH,profileOp(op)?6:0);
        if(handleOf(&q)==0 && (op==BS_CONTROL_CONNECT || op==BS_CONTROL_FORGET))q.body.profile.profileHandle=0xabc;
        if(op==BS_CONTROL_SET_PRIORITY)q.body.priority.profileHandle=0xabc;
        if(op==BS_CONTROL_REPLACE_SECRET)q.body.replaceSecret.profileHandle=0xabc;
        struct BSControlReply base=validReply(&q);
        CHECK(accepts(&q,&base));
        /* Header correlation. */
        struct BSControlReply r=base;r.version=1;CHECK(!accepts(&q,&r));
        r=base;r.size=sizeof(r)-1;CHECK(!accepts(&q,&r));
        r=base;r.operation=op%11+1;CHECK(!accepts(&q,&r));
        r=base;r.requestId=78;CHECK(!accepts(&q,&r));
        r=base;r.result=BS_CONTROL_OUTCOME_UNKNOWN+1;CHECK(!accepts(&q,&r));
        struct BSControlReply out;
        CHECK(BSControlClientValidateReply(&q,&base,sizeof(base)-1,&out));
        CHECK(BSControlClientValidateReply(&q,&base,sizeof(base)+1,&out));
        CHECK(BSControlClientValidateReply(NULL,&base,sizeof(base),&out));
        struct BSControlRequest noId=q;noId.requestId=0;CHECK(!accepts(&noId,&base));
        /* Epoch: OK must echo a named epoch; epoch 0 only for refusals. */
        r=base;r.brokerEpoch=0;CHECK(!accepts(&q,&r));
        if(q.brokerEpoch){r=base;r.brokerEpoch=EPOCH+1;CHECK(!accepts(&q,&r));}
        else {r=base;r.brokerEpoch=EPOCH+1;CHECK(accepts(&q,&r));}
        /* Transport refusal shape: epoch 0, generation 0, empty body. */
        struct BSControlReply refusal;memset(&refusal,0,sizeof(refusal));
        refusal.version=BS_CONTROL_VERSION;refusal.size=sizeof(refusal);refusal.operation=op;refusal.requestId=q.requestId;
        const uint32_t transportResults[]={BS_CONTROL_INVALID,BS_CONTROL_DENIED,BS_CONTROL_UNAVAILABLE,
            BS_CONTROL_STALE_CONSOLE,BS_CONTROL_FAILED,BS_CONTROL_BUSY};
        for(size_t i=0;i<6;++i){refusal.result=transportResults[i];CHECK(accepts(&q,&refusal));}
        const uint32_t executorOnly[]={BS_CONTROL_OK,BS_CONTROL_NOT_FOUND,BS_CONTROL_UNSUPPORTED,BS_CONTROL_CONFLICT,
            BS_CONTROL_STALE_EPOCH,BS_CONTROL_TIMEOUT,BS_CONTROL_OUTCOME_UNKNOWN};
        for(size_t i=0;i<7;++i){refusal.result=executorOnly[i];CHECK(!accepts(&q,&refusal));}
        refusal.result=BS_CONTROL_BUSY;
        flipRejected(&q,&refusal,offsetof(struct BSControlReply,storeGeneration),sizeof(refusal));
        /* STALE_EPOCH must name a different epoch and needs a named request epoch. */
        struct BSControlReply stale;memset(&stale,0,sizeof(stale));stale=refusal;stale.result=BS_CONTROL_STALE_EPOCH;
        stale.brokerEpoch=EPOCH+9;stale.storeGeneration=4;
        if(BSControlOperationIsMutation(op))stale.body.mutation.disposition=BS_CONTROL_NOT_COMMITTED;
        CHECK(accepts(&q,&stale)==(q.brokerEpoch!=0));
        stale.brokerEpoch=q.brokerEpoch?q.brokerEpoch:EPOCH;CHECK(!accepts(&q,&stale));
        if(!BSControlOperationIsMutation(op)) {
            /* Executor error for a read: body must be empty. */
            struct BSControlReply error=base;error.result=BS_CONTROL_UNAVAILABLE;
            memset(&error.body,0,sizeof(error.body));CHECK(accepts(&q,&error));
            flipRejected(&q,&error,BODY_OFFSET,sizeof(error));
        }
    }

    /* STATUS: every unused/reserved byte, ranges and port consistency. */
    struct BSControlRequest q=req(BS_CONTROL_STATUS,0,0);
    struct BSControlReply base=validReply(&q),r;
    flipRejected(&q,&base,FIELD(status)+sizeof(base.body.status),sizeof(base));
    flipRejected(&q,&base,FIELD(status.reserved0),FIELD(status.reserved0)+2);
    flipRejected(&q,&base,FIELD(status.reserved1),FIELD(status.reserved1)+7);
    flipRejected(&q,&base,FIELD(status.ssid)+3,FIELD(status.ssid)+BS_CONTROL_MAX_SSID);
    r=base;r.body.status.supportedOperations|=1;CHECK(!accepts(&q,&r));
    r=base;r.body.status.supportedOperations|=1ULL<<12;CHECK(!accepts(&q,&r));
    r=base;r.body.status.serviceState=5;CHECK(!accepts(&q,&r));
    r=base;r.body.status.phase=8;CHECK(!accepts(&q,&r));
    r=base;r.body.status.portAuthorized=2;CHECK(!accepts(&q,&r));
    r=base;r.body.status.observationFlags=4;CHECK(!accepts(&q,&r));
    r=base;r.body.status.radioState=4;CHECK(!accepts(&q,&r));
    r=base;r.body.status.requestedRadioState=BS_CONTROL_RADIO_UNSUPPORTED;CHECK(!accepts(&q,&r));
    r=base;r.body.status.lastError=BS_CONTROL_ERROR_DRIVER_LEASE_LOST;CHECK(accepts(&q,&r));
    r=base;r.body.status.lastError=BS_CONTROL_ERROR_DRIVER_FAILED;r.body.status.serviceState=BS_CONTROL_SERVICE_FAILED;
    CHECK(accepts(&q,&r));
    r=base;r.body.status.lastError=BS_CONTROL_ERROR_LAST+1;CHECK(!accepts(&q,&r));
    r=base;r.body.status.supportedProfileModes=0x100;CHECK(!accepts(&q,&r));
    r=base;r.body.status.hiddenProfilesSupported=2;CHECK(!accepts(&q,&r));
    r=base;r.body.status.ssidLength=33;CHECK(!accepts(&q,&r));
    r=base;r.body.status.ssidLength=0;memset(r.body.status.ssid,0,sizeof(r.body.status.ssid));CHECK(accepts(&q,&r));
    r=base;r.body.status.phase=BS_CONTROL_PHASE_FOUR_WAY;CHECK(!accepts(&q,&r));
    r=base;r.body.status.observationFlags=1;CHECK(!accepts(&q,&r));
    r=base;r.body.status.portAuthorized=0;r.body.status.observationFlags=1;CHECK(accepts(&q,&r));

    /* LIST. */
    q=req(BS_CONTROL_LIST,0,0);base=validReply(&q);
    flipRejected(&q,&base,FIELD(list.reserved),FIELD(list.reserved)+4);
    for(unsigned i=0;i<2;++i) {
        flipRejected(&q,&base,FIELD(list.entries[i].reserved),FIELD(list.entries[i].reserved)+7);
        flipRejected(&q,&base,FIELD(list.entries[i].reservedTail),FIELD(list.entries[i].reservedTail)+4);
        flipRejected(&q,&base,FIELD(list.entries[i].ssid)+base.body.list.entries[i].ssidLength,
                     FIELD(list.entries[i].ssid)+BS_CONTROL_MAX_SSID);
    }
    flipRejected(&q,&base,FIELD(list.entries[2]),sizeof(base));
    r=base;r.body.list.count=33;CHECK(!accepts(&q,&r));
    r=base;r.body.list.count=3;CHECK(!accepts(&q,&r)); /* zero entry counted */
    r=base;r.body.list.entries[1].profileHandle=0xabc;CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[1].ssidLength=3;memcpy(r.body.list.entries[1].ssid,"lab",3);CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].profileHandle=0;CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].mode=BS_CONTROL_MODE_LAST+1;CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].mode=BS_CONTROL_MODE_EAP_WPA3;CHECK(accepts(&q,&r));
    r=base;r.body.list.entries[0].hidden=2;CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].priority=1000;CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].priority=-1000;CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].priority=999;CHECK(accepts(&q,&r));
    r=base;r.body.list.entries[0].ssidLength=0;memset(r.body.list.entries[0].ssid,0,32);CHECK(!accepts(&q,&r));
    r=base;r.body.list.entries[0].ssidLength=33;CHECK(!accepts(&q,&r));
    r=base;r.body.list.count=0;memset(r.body.list.entries,0,sizeof(r.body.list.entries));CHECK(accepts(&q,&r));
    r.storeGeneration=0;CHECK(accepts(&q,&r)); /* legacy stores report generation 0 */

    /* SCAN_RESULTS: paging arithmetic and BSS canonical form. */
    q=req(BS_CONTROL_SCAN_RESULTS,EPOCH,0);base=validReply(&q);
    flipRejected(&q,&base,FIELD(scan.reserved),FIELD(scan.reserved)+4);
    flipRejected(&q,&base,FIELD(scan.entries[0].reserved0),FIELD(scan.entries[0].reserved0)+2);
    flipRejected(&q,&base,FIELD(scan.entries[0].reserved1),FIELD(scan.entries[0].reserved1)+3);
    flipRejected(&q,&base,FIELD(scan.entries[1].ssid)+1,FIELD(scan.entries[1].ssid)+32);
    flipRejected(&q,&base,FIELD(scan)+sizeof(base.body.scan),sizeof(base));
    r=base;r.body.scan.snapshotId=0;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.count=31;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.nextOffset=33;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.offset=1;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.totalCount=129;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.state=4;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.flags=4;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.flags=BS_CONTROL_SCAN_TRUNCATED;CHECK(accepts(&q,&r));
    r=base;r.body.scan.entries[0].securityBits=2048;CHECK(!accepts(&q,&r));
    r=base;r.body.scan.entries[0].ssidLength=33;CHECK(!accepts(&q,&r));
    struct BSControlRequest page=req(BS_CONTROL_SCAN_RESULTS,EPOCH,0);
    page.body.scanResults.snapshotId=9;page.body.scanResults.offset=32;
    struct BSControlReply second=validReply(&page);
    CHECK(accepts(&page,&second) && second.body.scan.count==8 && second.body.scan.nextOffset==BS_CONTROL_SCAN_END);
    flipRejected(&page,&second,FIELD(scan.entries[8]),sizeof(second));
    r=second;r.body.scan.snapshotId=10;CHECK(!accepts(&page,&r));
    r=second;r.body.scan.nextOffset=40;CHECK(!accepts(&page,&r));
    r=second;r.body.scan.totalCount=0;r.body.scan.count=0;r.body.scan.offset=32;CHECK(!accepts(&page,&r));
    struct BSControlReply empty=validReply(&q);empty.body.scan.totalCount=0;empty.body.scan.count=0;
    empty.body.scan.nextOffset=BS_CONTROL_SCAN_END;memset(empty.body.scan.entries,0,sizeof(empty.body.scan.entries));
    CHECK(accepts(&q,&empty));

    /* Mutation dispositions, handles and generations. */
    q=req(BS_CONTROL_SAVE,EPOCH,6);base=validReply(&q);
    flipRejected(&q,&base,FIELD(mutation.reserved),FIELD(mutation.reserved)+4);
    flipRejected(&q,&base,FIELD(mutation)+sizeof(base.body.mutation),sizeof(base));
    r=base;r.body.mutation.disposition=5;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.disposition=BS_CONTROL_ACCEPTED;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.disposition=BS_CONTROL_NOT_COMMITTED;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.profileHandle=0;CHECK(!accepts(&q,&r));
    r=base;r.storeGeneration=6;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.disposition=BS_CONTROL_COMMITTED_NOT_APPLIED;CHECK(accepts(&q,&r));
    r.result=BS_CONTROL_OUTCOME_UNKNOWN;CHECK(accepts(&q,&r));
    r=base;r.result=BS_CONTROL_OUTCOME_UNKNOWN;r.body.mutation.disposition=BS_CONTROL_PERSISTENCE_INDETERMINATE;
    r.body.mutation.profileHandle=0;CHECK(accepts(&q,&r));
    r.body.mutation.profileHandle=5;CHECK(!accepts(&q,&r));
    r=base;r.result=BS_CONTROL_CONFLICT;r.body.mutation.disposition=0;r.body.mutation.profileHandle=0;CHECK(accepts(&q,&r));
    r.body.mutation.profileHandle=1;CHECK(!accepts(&q,&r));
    r=base;r.result=BS_CONTROL_FAILED;r.body.mutation.disposition=BS_CONTROL_COMMITTED_NOT_APPLIED;CHECK(!accepts(&q,&r));
    struct BSControlRequest replaceQ=req(BS_CONTROL_SAVE,EPOCH,6);replaceQ.body.save.profileHandle=0x77;
    r=validReply(&replaceQ);CHECK(accepts(&replaceQ,&r));r.body.mutation.profileHandle=0x78;CHECK(!accepts(&replaceQ,&r));

    q=req(BS_CONTROL_RADIO,EPOCH,0);q.body.radio.state=BS_CONTROL_RADIO_OFF;base=validReply(&q);
    CHECK(accepts(&q,&base));
    r=base;r.result=BS_CONTROL_FAILED;r.body.mutation.disposition=BS_CONTROL_COMMITTED_NOT_APPLIED;CHECK(accepts(&q,&r));
    r=base;r.result=BS_CONTROL_OUTCOME_UNKNOWN;r.body.mutation.disposition=BS_CONTROL_COMMITTED_NOT_APPLIED;CHECK(!accepts(&q,&r));
    r.body.mutation.disposition=BS_CONTROL_PERSISTENCE_INDETERMINATE;CHECK(accepts(&q,&r));
    r=base;r.body.mutation.disposition=BS_CONTROL_ACCEPTED;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.profileHandle=1;CHECK(!accepts(&q,&r));

    q=req(BS_CONTROL_CONNECT,EPOCH,6);q.body.profile.profileHandle=0xabc;base=validReply(&q);
    r=base;r.body.mutation.profileHandle=0xabd;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.profileHandle=0;CHECK(!accepts(&q,&r));
    r=base;r.body.mutation.disposition=BS_CONTROL_COMMITTED_APPLIED;CHECK(!accepts(&q,&r));
    r=base;r.result=BS_CONTROL_NOT_FOUND;r.body.mutation.disposition=0;r.body.mutation.profileHandle=0;CHECK(accepts(&q,&r));
    r=base;r.result=BS_CONTROL_UNAVAILABLE;r.body.mutation.disposition=0;CHECK(accepts(&q,&r));
    r.body.mutation.disposition=BS_CONTROL_ACCEPTED;CHECK(!accepts(&q,&r));

    q=req(BS_CONTROL_FORGET,EPOCH,6);q.body.profile.profileHandle=0xabc;base=validReply(&q);
    r=base;r.body.mutation.profileHandle=0xabc;CHECK(!accepts(&q,&r));
    r=base;r.storeGeneration=5;CHECK(!accepts(&q,&r));
    q=req(BS_CONTROL_SET_PRIORITY,EPOCH,6);q.body.priority.profileHandle=0xabc;base=validReply(&q);
    r=base;r.body.mutation.profileHandle=0;CHECK(!accepts(&q,&r));
    r=base;r.result=BS_CONTROL_NOT_FOUND;r.body.mutation.disposition=0;r.body.mutation.profileHandle=0;CHECK(accepts(&q,&r));
    q=req(BS_CONTROL_DISCONNECT,EPOCH,0);base=validReply(&q);
    r=base;r.body.mutation.profileHandle=1;CHECK(!accepts(&q,&r));
    r=base;r.result=BS_CONTROL_OUTCOME_UNKNOWN;r.body.mutation.disposition=BS_CONTROL_PERSISTENCE_INDETERMINATE;CHECK(accepts(&q,&r));
    r.body.mutation.disposition=BS_CONTROL_COMMITTED_NOT_APPLIED;CHECK(!accepts(&q,&r));
}

static void testText(void) {
    char t[BS_CONTROL_SSID_TEXT_MAX];
    CHECK(BSControlFormatSsid((const uint8_t *)"lab",3,t,sizeof(t))==3 && !strcmp(t,"lab"));
    CHECK(BSControlFormatSsid((const uint8_t *)"a\"b\\c",5,t,sizeof(t))==7 && !strcmp(t,"a\\\"b\\\\c"));
    const uint8_t control[]={0,0x1b,'[','2','J',0x7f};
    BSControlFormatSsid(control,sizeof(control),t,sizeof(t));CHECK(!strcmp(t,"\\x00\\x1b[2J\\x7f"));
    const uint8_t accented[]={0x63,0x61,0x66,0xc3,0xa9};
    BSControlFormatSsid(accented,sizeof(accented),t,sizeof(t));CHECK(!strcmp(t,"caf\xc3\xa9"));
    const uint8_t emoji[]={0xf0,0x9f,0x93,0xb6};
    BSControlFormatSsid(emoji,sizeof(emoji),t,sizeof(t));CHECK(!strcmp(t,"\xf0\x9f\x93\xb6"));
    const uint8_t overlong[]={0xc0,0xaf,0xe0,0x80,0xaf};
    BSControlFormatSsid(overlong,sizeof(overlong),t,sizeof(t));CHECK(!strcmp(t,"\\xc0\\xaf\\xe0\\x80\\xaf"));
    const uint8_t bidi[]={'a',0xe2,0x80,0xae,'b'};
    BSControlFormatSsid(bidi,sizeof(bidi),t,sizeof(t));CHECK(!strcmp(t,"a\\xe2\\x80\\xaeb"));
    const uint8_t c1[]={0xc2,0x85,0xc2,0xa0};
    BSControlFormatSsid(c1,sizeof(c1),t,sizeof(t));CHECK(!strcmp(t,"\\xc2\\x85\xc2\xa0"));
    const uint8_t surrogate[]={0xed,0xa0,0x80};
    BSControlFormatSsid(surrogate,sizeof(surrogate),t,sizeof(t));CHECK(!strcmp(t,"\\xed\\xa0\\x80"));
    const uint8_t truncated[]={'x',0xe2,0x82};
    BSControlFormatSsid(truncated,sizeof(truncated),t,sizeof(t));CHECK(!strcmp(t,"x\\xe2\\x82"));
    const uint8_t zwj[]={0xe2,0x80,0x8b,0xef,0xbb,0xbf};
    BSControlFormatSsid(zwj,sizeof(zwj),t,sizeof(t));CHECK(!strcmp(t,"\\xe2\\x80\\x8b\\xef\\xbb\\xbf"));
    uint8_t worst[32];memset(worst,0xff,sizeof(worst));
    CHECK(BSControlFormatSsid(worst,32,t,sizeof(t))==128 && strlen(t)==128);
    char small[5];CHECK(BSControlFormatSsid(worst,32,small,sizeof(small))==128 && !strcmp(small,"\\xff"));
    uint32_t mode;
    CHECK(!BSControlModeParse("transition-h2e",&mode) && mode==5 && BSControlModeParse("WPA2",&mode));
    CHECK(!strcmp(BSControlModeName(4),"sae-h2e") && !strcmp(BSControlModeName(9),"unknown"));
    CHECK(!strcmp(BSControlResultName(12),"outcome-unknown") && !strcmp(BSControlResultName(13),"unknown"));
    CHECK(!strcmp(BSControlClientStatusName(BS_CONTROL_CLIENT_OUTCOME_UNKNOWN),"outcome-unknown"));
}

/* ---------------- 2. raw scripted XPC server ---------------- */

enum Script { SCRIPT_VALID, SCRIPT_FLIP, SCRIPT_DROP, SCRIPT_SILENT, SCRIPT_EXTRA_KEY, SCRIPT_WRONG_TYPE,
              SCRIPT_SHORT, SCRIPT_ERROR_REPLY };
struct Raw {
    xpc_connection_t listener;
    xpc_endpoint_t endpoint;
    dispatch_queue_t queue;
    _Atomic int script;
    _Atomic unsigned requests;
    _Atomic size_t flipOffset;
    pthread_mutex_t lock;
    struct BSControlRequest last;
    xpc_object_t held[8];unsigned heldCount;
};
static struct Raw raw;
static void rawMessage(xpc_connection_t peer,xpc_object_t message) {
    CHECK(xpc_get_type(message)==XPC_TYPE_DICTIONARY && xpc_dictionary_get_count(message)==1);
    xpc_object_t data=xpc_dictionary_get_value(message,BS_CONTROL_REQUEST_KEY);
    CHECK(data && xpc_get_type(data)==XPC_TYPE_DATA && xpc_data_get_length(data)==sizeof(struct BSControlRequest));
    struct BSControlRequest q;memcpy(&q,xpc_data_get_bytes_ptr(data),sizeof(q));
    /* Every request the client sends satisfies the broker's own validator. */
    CHECK(BSControlValidateRequest(&q,sizeof(q))==0);
    pthread_mutex_lock(&raw.lock);raw.last=q;pthread_mutex_unlock(&raw.lock);
    atomic_fetch_add(&raw.requests,1);
    int script=atomic_load(&raw.script);
    if(script==SCRIPT_DROP){xpc_connection_cancel(peer);return;}
    if(script==SCRIPT_SILENT) {
        /* Keep the reply route alive but never answer. */
        pthread_mutex_lock(&raw.lock);
        if(raw.heldCount<8)raw.held[raw.heldCount++]=xpc_retain(message);
        pthread_mutex_unlock(&raw.lock);return;
    }
    struct BSControlReply r=validReply(&q);
    if(script==SCRIPT_ERROR_REPLY) {
        memset(&r.body,0,sizeof(r.body));r.result=BS_CONTROL_DENIED;r.brokerEpoch=0;r.storeGeneration=0;
    }
    if(script==SCRIPT_FLIP)((unsigned char *)&r)[atomic_load(&raw.flipOffset)]^=1;
    xpc_object_t reply=xpc_dictionary_create_reply(message);CHECK(reply);
    if(script==SCRIPT_WRONG_TYPE)xpc_dictionary_set_string(reply,BS_CONTROL_REPLY_KEY,"no");
    else xpc_dictionary_set_data(reply,BS_CONTROL_REPLY_KEY,&r,script==SCRIPT_SHORT?sizeof(r)-4:sizeof(r));
    if(script==SCRIPT_EXTRA_KEY)xpc_dictionary_set_uint64(reply,"extra",1);
    xpc_connection_send_message(peer,reply);xpc_release(reply);
}
static void rawStart(void) {
    memset(&raw,0,sizeof(raw));pthread_mutex_init(&raw.lock,NULL);
    raw.queue=dispatch_queue_create("test.raw",DISPATCH_QUEUE_SERIAL);
    raw.listener=xpc_connection_create(NULL,raw.queue);CHECK(raw.listener);
    xpc_connection_set_event_handler(raw.listener,^(xpc_object_t peer) {
        if(xpc_get_type(peer)!=XPC_TYPE_CONNECTION)return;
        xpc_connection_t connection=(xpc_connection_t)peer;
        xpc_connection_set_event_handler(connection,^(xpc_object_t event) {
            if(xpc_get_type(event)==XPC_TYPE_DICTIONARY)rawMessage(connection,event);
        });
        xpc_connection_resume(connection);
    });
    xpc_connection_resume(raw.listener);
    raw.endpoint=xpc_endpoint_create(raw.listener);CHECK(raw.endpoint);
}
static BSControlClient *rawClient(uint32_t flags,uint64_t timeoutNs) {
    xpc_connection_t c=xpc_connection_create_from_endpoint(raw.endpoint);CHECK(c);
    struct BSControlClientOptions o={flags,0,timeoutNs};
    BSControlClient *client=BSControlClientCreateWithConnection(c,&o);CHECK(client);return client;
}
static struct BSControlRequest lastRequest(void) {
    pthread_mutex_lock(&raw.lock);struct BSControlRequest q=raw.last;pthread_mutex_unlock(&raw.lock);return q;
}
static int allZero(const void *bytes,size_t length) {
    const unsigned char *p=bytes;for(size_t i=0;i<length;++i)if(p[i])return 0;return 1;
}

static void testRawTransport(void) {
    rawStart();
    struct BSControlReply r;
    /* Option validation. */
    xpc_connection_t spare=xpc_connection_create_from_endpoint(raw.endpoint);
    struct BSControlClientOptions bad={0,1,0};CHECK(!BSControlClientCreateWithConnection(spare,&bad));
    bad.reserved=0;bad.flags=2;CHECK(!BSControlClientCreateWithConnection(spare,&bad));
    bad.flags=0;bad.timeoutNs=BS_CONTROL_CLIENT_MAX_TIMEOUT_NS+1;CHECK(!BSControlClientCreateWithConnection(spare,&bad));
    CHECK(!BSControlClientCreateWithConnection(NULL,NULL));
    /* Ownership was not taken: activate and cancel before the last release. */
    xpc_connection_set_event_handler(spare,^(xpc_object_t event){ (void)event; });
    xpc_connection_resume(spare);xpc_connection_cancel(spare);xpc_release(spare);

    BSControlClient *c=rawClient(0,2*NSEC_PER_SEC);
    atomic_store(&raw.script,SCRIPT_VALID);
    CHECK(BSControlClientStatus(c,0,&r)==BS_CONTROL_CLIENT_REPLY && r.result==BS_CONTROL_OK && r.brokerEpoch==EPOCH);
    struct BSControlRequest q=lastRequest();
    CHECK(q.version==BS_CONTROL_VERSION && q.size==sizeof(q) && q.operation==BS_CONTROL_STATUS && q.flags==0 && q.requestId &&
          !q.brokerEpoch && !q.expectedStoreGeneration && allZero(&q.body,sizeof(q.body)));
    const uint64_t firstId=q.requestId;
    CHECK(BSControlClientList(c,EPOCH,&r)==BS_CONTROL_CLIENT_REPLY && r.body.list.count==2);
    q=lastRequest();CHECK(q.requestId==firstId+1 && q.brokerEpoch==EPOCH);

    /* Exact request layout for each typed call. */
    const uint8_t ssid[]={'h',0,'m'};
    struct BSControlClientProfile p={0,BS_CONTROL_MODE_WPA2,1,-12,3,ssid};
    CHECK(BSControlClientSave(c,EPOCH,6,&p,(const uint8_t *)secretA,strlen(secretA),&r)==BS_CONTROL_CLIENT_REPLY);
    q=lastRequest();
    CHECK(q.operation==BS_CONTROL_SAVE && q.brokerEpoch==EPOCH && q.expectedStoreGeneration==6 && !q.body.save.profileHandle &&
          q.body.save.mode==1 && q.body.save.hidden==1 && q.body.save.priority==-12 && q.body.save.ssidLength==3 &&
          !memcmp(q.body.save.ssid,ssid,3) && q.body.save.secretLength==strlen(secretA) &&
          !memcmp(q.body.save.secret,secretA,strlen(secretA)));
    CHECK(r.body.mutation.disposition==BS_CONTROL_COMMITTED_APPLIED && r.body.mutation.profileHandle==0x5151);
    CHECK(BSControlClientReplaceSecret(c,EPOCH,7,0xabc,BS_CONTROL_MODE_SAE,(const uint8_t *)"x",1,&r)==BS_CONTROL_CLIENT_REPLY);
    q=lastRequest();CHECK(q.operation==BS_CONTROL_REPLACE_SECRET && q.body.replaceSecret.profileHandle==0xabc &&
                          q.body.replaceSecret.secretLength==1 && q.body.replaceSecret.secret[0]=='x');
    CHECK(BSControlClientSetPriority(c,EPOCH,8,0xabc,999,&r)==BS_CONTROL_CLIENT_REPLY);
    q=lastRequest();CHECK(q.body.priority.priority==999 && q.body.priority.profileHandle==0xabc && q.expectedStoreGeneration==8);
    CHECK(BSControlClientConnect(c,EPOCH,8,0xabc,&r)==BS_CONTROL_CLIENT_REPLY && r.body.mutation.disposition==BS_CONTROL_ACCEPTED);
    q=lastRequest();CHECK(q.operation==BS_CONTROL_CONNECT && q.body.profile.profileHandle==0xabc);
    CHECK(BSControlClientForget(c,EPOCH,8,0xabc,&r)==BS_CONTROL_CLIENT_REPLY);
    CHECK(BSControlClientDisconnect(c,EPOCH,&r)==BS_CONTROL_CLIENT_REPLY);
    q=lastRequest();CHECK(q.operation==BS_CONTROL_DISCONNECT && !q.expectedStoreGeneration);
    CHECK(BSControlClientScan(c,EPOCH,&r)==BS_CONTROL_CLIENT_REPLY);
    CHECK(BSControlClientRadio(c,EPOCH,BS_CONTROL_RADIO_OFF,&r)==BS_CONTROL_CLIENT_REPLY);
    q=lastRequest();CHECK(q.body.radio.state==BS_CONTROL_RADIO_OFF);
    CHECK(BSControlClientScanResults(c,EPOCH,0,0,&r)==BS_CONTROL_CLIENT_REPLY && r.body.scan.nextOffset==32);
    CHECK(BSControlClientScanResults(c,EPOCH,9,32,&r)==BS_CONTROL_CLIENT_REPLY && r.body.scan.count==8);

    /* Local refusals send nothing. */
    unsigned before=atomic_load(&raw.requests);
    CHECK(BSControlClientSave(c,EPOCH,6,&p,(const uint8_t *)"short",5,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    struct BSControlClientProfile open={0,BS_CONTROL_MODE_OPEN,0,0,3,ssid};
    CHECK(BSControlClientSave(c,EPOCH,6,&open,(const uint8_t *)secretA,strlen(secretA),&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    struct BSControlClientProfile longSsid={0,BS_CONTROL_MODE_OPEN,0,0,33,ssid};
    CHECK(BSControlClientSave(c,EPOCH,6,&longSsid,NULL,0,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    struct BSControlClientProfile nulSecret=p;
    CHECK(BSControlClientSave(c,EPOCH,6,&nulSecret,(const uint8_t *)"abcd\0efgh",9,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientSave(c,0,6,&open,NULL,0,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientReplaceSecret(c,EPOCH,6,0xabc,BS_CONTROL_MODE_OPEN,(const uint8_t *)"x",1,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientReplaceSecret(c,EPOCH,6,0xabc,BS_CONTROL_MODE_WPA2,(const uint8_t *)"1234567",7,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientSetPriority(c,EPOCH,6,0xabc,1000,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientConnect(c,EPOCH,6,0,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientRadio(c,EPOCH,BS_CONTROL_RADIO_UNKNOWN,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientScanResults(c,EPOCH,0,5,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientScanResults(c,EPOCH,9,BS_CONTROL_MAX_SCAN_SNAPSHOT,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientScan(c,0,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientStatus(NULL,0,&r)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(BSControlClientStatus(c,0,NULL)==BS_CONTROL_CLIENT_INVALID_ARGUMENT);
    CHECK(atomic_load(&raw.requests)==before && !BSControlClientIsClosed(c));

    /* A refusal reply (epoch 0) is a valid reply, not a client failure. */
    atomic_store(&raw.script,SCRIPT_ERROR_REPLY);
    CHECK(BSControlClientConnect(c,EPOCH,8,0xabc,&r)==BS_CONTROL_CLIENT_REPLY && r.result==BS_CONTROL_DENIED);
    CHECK(!BSControlClientIsClosed(c));

    /* Malformed read replies close the client; nothing is retried. */
    const int malformed[]={SCRIPT_FLIP,SCRIPT_EXTRA_KEY,SCRIPT_WRONG_TYPE,SCRIPT_SHORT};
    for(size_t i=0;i<4;++i) {
        atomic_store(&raw.script,malformed[i]);
        atomic_store(&raw.flipOffset,FIELD(status.reserved1)+2);
        BSControlClient *m=rawClient(0,2*NSEC_PER_SEC);
        before=atomic_load(&raw.requests);
        CHECK(BSControlClientStatus(m,0,&r)==BS_CONTROL_CLIENT_PROTOCOL && allZero(&r,sizeof(r)));
        CHECK(atomic_load(&raw.requests)==before+1 && BSControlClientIsClosed(m));
        CHECK(BSControlClientStatus(m,0,&r)==BS_CONTROL_CLIENT_CLOSED && atomic_load(&raw.requests)==before+1);
        BSControlClientDestroy(m);
        /* The same damage to a mutation reply is an unknown outcome. */
        m=rawClient(0,2*NSEC_PER_SEC);
        atomic_store(&raw.flipOffset,FIELD(mutation.reserved));
        CHECK(BSControlClientDisconnect(m,EPOCH,&r)==BS_CONTROL_CLIENT_OUTCOME_UNKNOWN && BSControlClientIsClosed(m));
        CHECK(atomic_load(&raw.requests)==before+2);
        BSControlClientDestroy(m);
    }
    /* Header damage (request ID). */
    atomic_store(&raw.script,SCRIPT_FLIP);atomic_store(&raw.flipOffset,offsetof(struct BSControlReply,requestId));
    BSControlClient *m=rawClient(0,2*NSEC_PER_SEC);
    CHECK(BSControlClientList(m,0,&r)==BS_CONTROL_CLIENT_PROTOCOL);BSControlClientDestroy(m);

    /* Lost replies: peer cancels the connection. */
    atomic_store(&raw.script,SCRIPT_DROP);
    m=rawClient(0,2*NSEC_PER_SEC);before=atomic_load(&raw.requests);
    CHECK(BSControlClientStatus(m,0,&r)==BS_CONTROL_CLIENT_TRANSPORT && BSControlClientIsClosed(m));
    BSControlClientDestroy(m);
    m=rawClient(0,2*NSEC_PER_SEC);
    CHECK(BSControlClientSave(m,EPOCH,6,&p,(const uint8_t *)secretA,strlen(secretA),&r)==BS_CONTROL_CLIENT_OUTCOME_UNKNOWN);
    CHECK(BSControlClientSave(m,EPOCH,6,&p,(const uint8_t *)secretA,strlen(secretA),&r)==BS_CONTROL_CLIENT_CLOSED);
    CHECK(atomic_load(&raw.requests)==before+2); /* exactly one send each, never a retry */
    BSControlClientDestroy(m);

    /* Late replies: timeout, then the client refuses further use. */
    atomic_store(&raw.script,SCRIPT_SILENT);
    m=rawClient(0,200*NSEC_PER_MSEC);before=atomic_load(&raw.requests);
    struct timespec t0,t1;clock_gettime(CLOCK_MONOTONIC,&t0);
    CHECK(BSControlClientForget(m,EPOCH,8,0xabc,&r)==BS_CONTROL_CLIENT_OUTCOME_UNKNOWN);
    clock_gettime(CLOCK_MONOTONIC,&t1);
    double elapsed=(double)(t1.tv_sec-t0.tv_sec)+(double)(t1.tv_nsec-t0.tv_nsec)/1e9;
    CHECK(elapsed>=0.19 && elapsed<5);
    CHECK(BSControlClientStatus(m,0,&r)==BS_CONTROL_CLIENT_CLOSED);
    BSControlClientDestroy(m);
    m=rawClient(0,200*NSEC_PER_MSEC);
    CHECK(BSControlClientStatus(m,0,&r)==BS_CONTROL_CLIENT_TRANSPORT);
    BSControlClientDestroy(m);
    CHECK(atomic_load(&raw.requests)==before+2);
    pthread_mutex_lock(&raw.lock);
    for(unsigned i=0;i<raw.heldCount;++i) {
        /* A reply after the client gave up is never delivered to a caller. */
        xpc_object_t reply=xpc_dictionary_create_reply(raw.held[i]);
        if(reply)xpc_release(reply);
        xpc_release(raw.held[i]);
    }
    raw.heldCount=0;pthread_mutex_unlock(&raw.lock);

    /* Peer trust: an in-process (non-root) peer fails REQUIRE_ROOT_PEER. */
    atomic_store(&raw.script,SCRIPT_VALID);
    m=rawClient(BS_CONTROL_CLIENT_REQUIRE_ROOT_PEER,2*NSEC_PER_SEC);before=atomic_load(&raw.requests);
    CHECK(BSControlClientSave(m,EPOCH,6,&p,(const uint8_t *)secretA,strlen(secretA),&r)==BS_CONTROL_CLIENT_UNVERIFIED_PEER);
    CHECK(BSControlClientDisconnect(m,EPOCH,&r)==BS_CONTROL_CLIENT_UNVERIFIED_PEER);
    CHECK(atomic_load(&raw.requests)==before && !BSControlClientIsClosed(m));
    if(geteuid()!=0) {
        CHECK(BSControlClientStatus(m,0,&r)==BS_CONTROL_CLIENT_UNTRUSTED_PEER && BSControlClientIsClosed(m));
        CHECK(atomic_load(&raw.requests)==before+1);
        CHECK(BSControlClientSave(m,EPOCH,6,&p,(const uint8_t *)secretA,strlen(secretA),&r)==BS_CONTROL_CLIENT_CLOSED);
        CHECK(atomic_load(&raw.requests)==before+1);
    }
    BSControlClientDestroy(m);
    BSControlClientDestroy(c);
    BSControlClientDestroy(NULL);
}

/* ---------------- 3. end to end ---------------- */

struct Fake {
    pthread_mutex_t lock;
    char written[BS_SERVICE_CONFIG_MAX], applied[BS_SERVICE_CONFIG_MAX];
    unsigned mutations[16];
    unsigned bssCount;
    uint64_t clock;
    unsigned leaseLost; /* backend disabled the interface; kernel has no owner */
};
static struct Fake fake={.lock=PTHREAD_MUTEX_INITIALIZER};
static enum BSControlOutcome fMutate(void *c,enum BSControlMutation op,uint32_t id) {
    (void)c;(void)id;pthread_mutex_lock(&fake.lock);
    if((unsigned)op<16)++fake.mutations[op];
    if(op==BS_WPA_RECONFIGURE)memcpy(fake.applied,fake.written,sizeof(fake.applied));
    pthread_mutex_unlock(&fake.lock);return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome fStatus(void *c,struct BSControlStatus *s) {
    (void)c;memset(s,0,sizeof(*s));pthread_mutex_lock(&fake.lock);
    s->state=fake.leaseLost?BS_CONTROL_STATE_INTERFACE_DISABLED:BS_CONTROL_STATE_DISCONNECTED;
    pthread_mutex_unlock(&fake.lock);return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome fMap(void *c,struct BSControlNetworkMap *m) {
    (void)c;memset(m,0,sizeof(*m));pthread_mutex_lock(&fake.lock);
    const char *p=fake.applied;
    while((p=strstr(p,"id_str=\"")) && m->count<BS_CONTROL_NETWORKS_MAX) {
        p+=8;const char *end=strchr(p,'"');CHECK(end && end-p<=64);
        struct BSControlNetworkMapEntry *e=m->entries+m->count;
        e->id=m->count;e->hasIdString=1;memcpy(e->idString,p,(size_t)(end-p));++m->count;p=end;
    }
    pthread_mutex_unlock(&fake.lock);return BS_WPA_ACCEPTED;
}
static enum BSControlOutcome fBss(void *c,int first,uint32_t previous,struct BSControlBss *b) {
    (void)c;memset(b,0,sizeof(*b));
    unsigned index=first?0:previous+1-100;
    if(index>=fake.bssCount)return BS_WPA_END;
    b->id=100+index;b->bssid[0]=2;b->bssid[5]=(uint8_t)index;b->hasFrequency=1;b->frequency=5180;
    b->hasLevel=1;b->level=-40-(int32_t)index;b->hasSsid=1;
    if(index==0){b->ssidLength=4;memcpy(b->ssid,"a\x1b[m",4);}
    else {b->ssidLength=3;memcpy(b->ssid,"net",3);}
    snprintf(b->flags,sizeof(b->flags),index%2?"[WPA2-PSK-CCMP][ESS]":"[ESS]");
    return BS_WPA_ACCEPTED;
}
static int fObserve(void *c,struct BSBrokerDriverObservation *o) {
    (void)c;memset(o,0,sizeof(*o));o->capabilities=BS_SUPPLICANT_CAP_SCAN_REQUEST;o->generation=3;return 0;
}
static enum BSBrokerChildState fChild(void *c) { (void)c;return BS_BROKER_CHILD_RUNNING; }
static int fRespawn(void *c) { (void)c;return -1; }
static int fWrite(void *c,const char *text) {
    (void)c;CHECK(!strstr(text,secretA) && !strstr(text,secretB));
    pthread_mutex_lock(&fake.lock);CHECK(strlen(text)<sizeof(fake.written));strcpy(fake.written,text);
    pthread_mutex_unlock(&fake.lock);return 0;
}
static uint64_t fClock(void *c) { (void)c;pthread_mutex_lock(&fake.lock);uint64_t v=fake.clock+=1000000ULL;pthread_mutex_unlock(&fake.lock);return v; }

/* Real anonymous XPC transport bound into the ControlServer host fixture. */
struct NetPeer { xpc_connection_t connection; uint64_t id; };
static BSControlServer *server;
static xpc_endpoint_t brokerEndpoint;
static uid_t fxEuid(void *c,void *peer) { (void)c;return xpc_connection_get_euid(((struct NetPeer *)peer)->connection); }
static int fxConsole(void *c,uid_t *uid,uint64_t *generation) { (void)c;*uid=getuid();*generation=1;return 0; }
static uint64_t fxClock(void *c) { (void)c;return clock_gettime_nsec_np(CLOCK_MONOTONIC); }
static xpc_object_t fxMakeReply(void *c,xpc_object_t inbound) { (void)c;return xpc_dictionary_create_reply(inbound); }
static void fxSend(void *c,void *peer,xpc_object_t reply) {
    (void)c;xpc_connection_send_message(((struct NetPeer *)peer)->connection,reply);
}
static void waitPeersDrained(void) {
    for(unsigned i=0;i<1000 && BSControlServerFixtureCounts(server).peers;++i)usleep(2000);
    CHECK(!BSControlServerFixtureCounts(server).peers);
}

struct Run { int rc; char *out, *err; };
static unsigned connects;
static BSControlClient *testConnect(void *context) {
    (void)context;++connects;
    xpc_connection_t c=xpc_connection_create_from_endpoint(brokerEndpoint);CHECK(c);
    struct BSControlClientOptions o={0,0,5*NSEC_PER_SEC};
    BSControlClient *client=BSControlClientCreateWithConnection(c,&o);CHECK(client);return client;
}
static struct Run cli(const char *secret,const char *const *arguments) {
    char *argv[16];int argc=0;argv[argc++]="bigsurf-wifi";
    for(;arguments[argc-1];++argc)argv[argc]=(char *)arguments[argc-1];
    argv[argc]=NULL;
    int fds[2];CHECK(!pipe(fds));
    if(secret){size_t n=strlen(secret);CHECK(write(fds[1],secret,n)==(ssize_t)n);}
    close(fds[1]);
    struct Run run={0};size_t outLength=0,errLength=0;
    FILE *out=open_memstream(&run.out,&outLength),*err=open_memstream(&run.err,&errLength);
    CHECK(out && err);
    struct BSWifiCliEnvironment env={out,err,fds[0],testConnect,NULL,10,3};
    run.rc=BSWifiCliRun(argc,argv,&env);
    fclose(out);fclose(err);close(fds[0]);
    if(getenv("BS_CLIENT_TEST_ECHO")) {
        fprintf(stderr,"$");for(int i=1;i<argc;++i)fprintf(stderr," %s",argv[i]);
        fprintf(stderr,"  [exit %d]\n%s%s",run.rc,run.out,run.err);
    }
    CHECK(!strstr(run.out,secretA) && !strstr(run.err,secretA) && !strstr(run.out,secretB) && !strstr(run.err,secretB));
    waitPeersDrained();
    return run;
}
static void freeRun(struct Run *r) { free(r->out);free(r->err); }
#define RUN(secret,...) cli(secret,(const char *const[]){__VA_ARGS__,NULL})
static uint64_t handleFromList(const char *out,const char *ssidText) {
    const char *line=strstr(out,ssidText);CHECK(line);
    while(line>out && line[-1]!='\n')--line;
    return strtoull(line+2,NULL,16);
}
static char *readFile(const char *path,size_t *length) {
    int fd=open(path,O_RDONLY);if(fd<0)return NULL;
    char *buffer=calloc(1,4097);ssize_t n=read(fd,buffer,4096);close(fd);
    if(n<0){free(buffer);return NULL;}
    if(length)*length=(size_t)n;return buffer;
}
static char *credentialFor(const char *root,const char *profiles,const char *ssidHex,size_t *length) {
    const char *line=strstr(profiles,ssidHex);CHECK(line);
    const char *end=strchr(line,'\n');CHECK(end);
    const char *id=end;while(id>line && id[-1]!=' ')--id;
    char path[256];snprintf(path,sizeof(path),"%s/credentials/%.*s",root,(int)(end-id),id);
    struct stat s;CHECK(!lstat(path,&s) && S_ISREG(s.st_mode) && (s.st_mode&0777)==0600);
    return readFile(path,length);
}

static void testEndToEnd(const char *base) {
    char root[128];snprintf(root,sizeof(root),"%s/e2e",base);
    CHECK(!mkdir(root,0700) && !chmod(root,0700));
    char path[256];snprintf(path,sizeof(path),"%s/credentials",root);CHECK(!mkdir(path,0700));
    /* Exactly the explicit empty v2 store the installer creates. */
    snprintf(path,sizeof(path),"%s/profiles.conf",root);
    int fd=open(path,O_WRONLY|O_CREAT|O_EXCL,0600);CHECK(fd>=0);
    CHECK(write(fd,"bigsurf-profiles 2 1\n",21)==21);close(fd);CHECK(!chmod(path,0600));
    struct BSProfileStore store;CHECK(BSProfileStoreOpen(root,&store)==BS_PROFILE_OK);
    struct BSProfileDocument d;CHECK(BSProfileStoreLoad(&store,&d)==BS_PROFILE_OK && d.generation==1 && !d.count);
    char text[BS_SERVICE_CONFIG_MAX];CHECK(!BSProfileRender(&d,root,0,text,sizeof(text)));
    strcpy(fake.applied,text);strcpy(fake.written,text);fake.bssCount=40;
    struct BSBrokerBackend backend={NULL,fMutate,fStatus,fMap,fBss,fObserve,fChild,fRespawn,fWrite,fClock,NULL,NULL};
    unsigned char key[BS_PROFILE_HANDLE_KEY_BYTES];CHECK(BSProfileStoreHandleKey(&store,key)==BS_PROFILE_OK);
    BSBrokerExecutor *executor=BSBrokerExecutorCreate(root,&store,&d,key,&backend);CHECK(executor);
    struct BSControlServerConfig config={BSBrokerExecute,executor,BSBrokerExecutorRetain,BSBrokerExecutorRelease};
    struct BSControlServerFixture hooks={NULL,fxEuid,fxConsole,fxClock,fxMakeReply,fxSend,NULL,NULL,NULL,NULL};
    server=BSControlServerFixtureCreate(&config,&hooks);CHECK(server);
    BSBrokerExecutorRelease(executor); /* the server holds its own reference */
    dispatch_queue_t queue=dispatch_queue_create("test.broker-listener",DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener=xpc_connection_create(NULL,queue);CHECK(listener);
    xpc_connection_set_event_handler(listener,^(xpc_object_t event) {
        if(xpc_get_type(event)!=XPC_TYPE_CONNECTION)return;
        struct NetPeer *peer=calloc(1,sizeof(*peer));CHECK(peer);
        peer->connection=(xpc_connection_t)xpc_retain(event);
        xpc_connection_set_event_handler(peer->connection,^(xpc_object_t message) {
            if(xpc_get_type(message)==XPC_TYPE_DICTIONARY) {
                /* Transport EUID is read once a message exists. */
                if(!peer->id)peer->id=BSControlServerFixtureOpen(server,peer);
                if(peer->id)BSControlServerFixtureSubmit(server,peer->id,message);
                else xpc_connection_cancel(peer->connection);
            } else if(peer->id){BSControlServerFixtureClose(server,peer->id);peer->id=0;}
        });
        xpc_connection_resume(peer->connection);
    });
    xpc_connection_resume(listener);
    brokerEndpoint=xpc_endpoint_create(listener);CHECK(brokerEndpoint);

    struct Run r=RUN(NULL,"status");
    CHECK(r.rc==0 && strstr(r.out,"Service:       ready") && strstr(r.out,"State:         disconnected") &&
          strstr(r.out,"store generation 1") && strstr(r.out,"Hidden SSIDs:  supported"));
    freeRun(&r);
    r=RUN(NULL,"list");CHECK(r.rc==0 && strstr(r.out,"No saved networks."));freeRun(&r);

    /* Usage errors never connect. */
    unsigned before=connects;
    r=RUN(NULL,"save","lab");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"save","lab","wpa3");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"save","--hex","6c6","open");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"save","--priority","1000","lab","open");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"save","--password","x","lab","wpa2");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"save","lab","wpa2",secretA);CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"save","012345678901234567890123456789012","open");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"connect","xyz");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"connect","00000000000000000");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"connect","0");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"radio","maybe");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"priority","abc","x");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"bogus");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"status","extra");CHECK(r.rc==2);freeRun(&r);
    r=RUN(NULL,"--help");CHECK(r.rc==0 && strstr(r.out,"replace-secret"));freeRun(&r);
    CHECK(connects==before);

    /* Save: piped secret with one trailing newline removed. */
    char piped[64];snprintf(piped,sizeof(piped),"%s\n",secretA);
    r=RUN(piped,"save","--priority","10","lab","wpa2");
    CHECK(r.rc==0 && strstr(r.out,"save: done and applied") && strstr(r.out,"store generation 2"));freeRun(&r);
    snprintf(path,sizeof(path),"%s/profiles.conf",root);
    char *profiles=readFile(path,NULL);CHECK(profiles && !strncmp(profiles,"bigsurf-profiles 2 2\n",21));
    CHECK(strstr(profiles," wpa2 6c6162 0 10 c-") && !strstr(profiles,secretA));
    size_t length=0;char *credential=credentialFor(root,profiles,"6c6162",&length);
    CHECK(credential && length==strlen(secretA) && !memcmp(credential,secretA,length));
    free(credential);free(profiles);
    CHECK(!strstr(fake.applied,secretA) && strstr(fake.applied,"priority=10"));

    /* Bad secrets are refused locally (nothing reaches the broker). */
    r=RUN("short\n","save","other","wpa2");CHECK(r.rc==1 && strstr(r.err,"8-63 bytes"));freeRun(&r);
    r=RUN("","save","other","sae");CHECK(r.rc==1 && strstr(r.err,"empty password"));freeRun(&r);
    r=RUN("two\nlines\n","save","other","sae");CHECK(r.rc==1 && strstr(r.err,"line-break"));freeRun(&r);
    char *huge=malloc(1100);memset(huge,'z',1099);huge[1099]=0;
    r=RUN(huge,"save","other","sae");CHECK(r.rc==1 && strstr(r.err,"exceeds 1024"));freeRun(&r);free(huge);
    /* Duplicate SSID is refused with guidance before any mutation. */
    r=RUN(piped,"save","lab","wpa2");CHECK(r.rc==1 && strstr(r.err,"already saved as profile"));freeRun(&r);
    snprintf(path,sizeof(path),"%s/profiles.conf",root);
    profiles=readFile(path,NULL);CHECK(!strncmp(profiles,"bigsurf-profiles 2 2\n",21));free(profiles);

    /* Binary SSID via --hex, hidden, open (no secret read). */
    r=RUN(NULL,"save","--hex","--hidden","--priority","-5","00ff1b","open");
    CHECK(r.rc==0 && strstr(r.out,"store generation 3"));freeRun(&r);
    r=RUN(NULL,"list");
    CHECK(r.rc==0 && strstr(r.out,"\"lab\"") && strstr(r.out,"\"\\x00\\xff\\x1b\"") && strstr(r.out,"wpa2") &&
          strstr(r.out,"yes") && strstr(r.out,"      10  ") && strstr(r.out,"      -5  "));
    uint64_t lab=handleFromList(r.out,"\"lab\""),binary=handleFromList(r.out,"\"\\x00");
    CHECK(lab && binary && lab!=binary);freeRun(&r);
    char labText[17],binaryText[19];
    snprintf(labText,sizeof(labText),"%llx",(unsigned long long)lab);
    snprintf(binaryText,sizeof(binaryText),"0x%016llx",(unsigned long long)binary);

    /* Priority, replace-secret, replace and connect against real handles. */
    r=RUN(NULL,"priority",labText,"-999");CHECK(r.rc==0 && strstr(r.out,"priority: done and applied"));freeRun(&r);
    snprintf(piped,sizeof(piped),"%s",secretB); /* no newline at all */
    r=RUN(piped,"replace-secret",labText);CHECK(r.rc==0);freeRun(&r);
    snprintf(path,sizeof(path),"%s/profiles.conf",root);profiles=readFile(path,NULL);
    CHECK(!strncmp(profiles,"bigsurf-profiles 2 5\n",21) && strstr(profiles," wpa2 6c6162 0 -999 c-"));
    credential=credentialFor(root,profiles,"6c6162",&length);
    CHECK(length==strlen(secretB) && !memcmp(credential,secretB,length));free(credential);free(profiles);
    r=RUN(NULL,"replace-secret",binaryText);CHECK(r.rc==1 && strstr(r.err,"open networks"));freeRun(&r);
    r=RUN(NULL,"save","--replace",binaryText,"--hex","00ff1b","open");CHECK(r.rc==0);freeRun(&r);
    r=RUN(NULL,"save","--replace",labText,"--hex","00ff1b","open");CHECK(r.rc==1 && strstr(r.err,"already saved"));freeRun(&r);
    r=RUN(NULL,"connect",labText);
    CHECK(r.rc==0 && strstr(r.out,"Joining \"lab\"") && strstr(r.out,"connect: accepted"));freeRun(&r);
    CHECK(fake.mutations[BS_WPA_SELECT_NETWORK]==1);
    r=RUN(NULL,"list");CHECK(r.rc==0 && strstr(r.out,"> "));freeRun(&r);
    r=RUN(NULL,"connect","123456789abcdef0");CHECK(r.rc==1 && strstr(r.err,"no saved network"));freeRun(&r);
    CHECK(fake.mutations[BS_WPA_SELECT_NETWORK]==1);

    /* Lost driver lease: STATUS is a typed failure with recovery guidance;
     * CONNECT/SCAN are refused without being sent (never "accepted"). */
    pthread_mutex_lock(&fake.lock);fake.leaseLost=1;pthread_mutex_unlock(&fake.lock);
    r=RUN(NULL,"status");
    CHECK(r.rc==0 && strstr(r.out,"Service:       failed") && strstr(r.out,"Last error:    driver lease lost") &&
          strstr(r.out,"Recovery:") && strstr(r.out,"radio on"));freeRun(&r);
    r=RUN(NULL,"connect",labText);
    CHECK(r.rc==1 && strstr(r.err,"connect: unavailable") && strstr(r.err,"driver lease lost") &&
          strstr(r.err,"nothing was changed") && !strstr(r.out,"accepted"));freeRun(&r);
    r=RUN(NULL,"scan");CHECK(r.rc==1 && strstr(r.err,"unavailable"));freeRun(&r);
    CHECK(fake.mutations[BS_WPA_SELECT_NETWORK]==1 && !fake.mutations[BS_WPA_SCAN_ONLY]);
    pthread_mutex_lock(&fake.lock);fake.leaseLost=0;pthread_mutex_unlock(&fake.lock);
    r=RUN(NULL,"status");CHECK(r.rc==0 && strstr(r.out,"Service:       ready") && !strstr(r.out,"Recovery:"));freeRun(&r);
    /* Handles are restart-stable: the listed handle is the derived one. */
    r=RUN(NULL,"list");CHECK(r.rc==0 && handleFromList(r.out,"\"lab\"")==lab);freeRun(&r);

    /* Scan: accepted, polled, paged (40 entries over two pages), escaped SSIDs. */
    r=RUN(NULL,"scan");
    CHECK(r.rc==0 && strstr(r.out,"40 networks") && strstr(r.out,"scan still running") &&
          strstr(r.out,"\"a\\x1b[m\"") && strstr(r.out,"wpa2") && strstr(r.out,"open") &&
          strstr(r.out,"02:00:00:00:00:27"));
    CHECK(!strchr(r.out,0x1b));freeRun(&r);
    CHECK(fake.mutations[BS_WPA_SCAN_ONLY]==1);
    r=RUN(NULL,"scan","--cached");CHECK(r.rc==0 && strstr(r.out,"40 networks"));freeRun(&r);
    CHECK(fake.mutations[BS_WPA_SCAN_ONLY]==1);

    /* Radio without the kernel capability is refused by the broker. */
    r=RUN(NULL,"radio","off");CHECK(r.rc==1 && strstr(r.err,"unsupported"));freeRun(&r);
    r=RUN(NULL,"disconnect");CHECK(r.rc==0 && strstr(r.out,"disconnect: accepted"));freeRun(&r);
    CHECK(fake.mutations[BS_WPA_DISCONNECT]==1);

    /* Forget removes the profile and (after the applied reload) its credential. */
    r=RUN(NULL,"forget",labText);CHECK(r.rc==0 && strstr(r.out,"Forgetting \"lab\""));freeRun(&r);
    r=RUN(NULL,"forget",binaryText);CHECK(r.rc==0);freeRun(&r);
    r=RUN(NULL,"list");CHECK(r.rc==0 && strstr(r.out,"No saved networks."));freeRun(&r);
    snprintf(path,sizeof(path),"%s/credentials",root);
    int credentials=open(path,O_RDONLY|O_DIRECTORY);CHECK(credentials>=0);
    DIR *dir=fdopendir(credentials);CHECK(dir);unsigned files=0;struct dirent *e;
    while((e=readdir(dir)))if(e->d_name[0]!='.')++files;
    closedir(dir);CHECK(files==0);
    r=RUN(NULL,"forget",labText);CHECK(r.rc==1);freeRun(&r);

    /* Broker gone: reads report unavailable, nothing changed. */
    BSControlServerStop(server);
    r=RUN(NULL,"status");CHECK(r.rc==3 && strstr(r.err,"nothing was changed"));freeRun(&r);
    xpc_connection_cancel(listener);xpc_release(listener);
    BSControlServerRelease(server);server=NULL;
}

int main(int argc,char **argv) {
    if(argc!=2 || argv[1][0]!='/'){fputs("usage: ControlClientTests ABSOLUTE_FIXTURE_DIRECTORY\n",stderr);return 2;}
    testText();
    testValidation();
    testRawTransport();
    testEndToEnd(argv[1]);
    printf("PASS ControlClientTests checks=%u\n",atomic_load(&checks));
    return 0;
}
