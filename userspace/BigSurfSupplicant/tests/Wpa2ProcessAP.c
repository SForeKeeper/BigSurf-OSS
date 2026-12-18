/* SPDX-License-Identifier: BSD-3-Clause */
/* Test-only WPA2 AP peer. The station is the unmodified upstream process:
 * config parsing, scanning, SME, RSN, EAPOL and wpas_glue all run normally.
 * Only its IOKit/firmware boundary is replaced by Wpa2KernelBridge.cpp.
 * AP cryptography uses the same verified upstream primitives as hostapd. */
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "common/wpa_common.h"
#include "common/eapol_common.h"
#include "crypto/sha1.h"
#include "crypto/aes_wrap.h"
#include "Wpa2TestBridge.h"

static const u8 own[]={2,3,4,5,6,7},peer[]={2,20,21,22,23,24};
static const u8 rsn[]={48,
#ifdef BIGSURF_SAE_TRANSITION_TEST
    24,
#else
    20,
#endif
    1,0,0,15,172,4,1,0,0,15,172,4,
#ifdef BIGSURF_SAE_TRANSITION_TEST
    2,0,0,15,172,2,
#else
    1,0,
#endif
    0,15,172,
#ifdef BIGSURF_SAE_TEST
    8,
#else
    2,
#endif
#ifdef BIGSURF_PMF_TEST
    0xc0,0
#else
    0,0
#endif
#ifdef BIGSURF_SAE_H2E_TEST
    ,244,1,0x20
#endif
};
size_t TestApRsnInfo(u8 *out,size_t capacity) {
    if(capacity<sizeof(rsn))return 0;os_memcpy(out,rsn,sizeof(rsn));return sizeof(rsn);
}
#ifdef BIGSURF_SAE_TEST
#define AP_AKM WPA_KEY_MGMT_SAE
#define AP_DESCRIPTOR_VERSION 0
#else
#define AP_AKM WPA_KEY_MGMT_PSK
#define AP_DESCRIPTOR_VERSION 2
#endif
static u8 pmk[32],anonce[32],gtk[16];
static struct wpa_ptk ptk;
static unsigned phase,connections;
static void require(int,const char *);
static enum { AP_PRESENT, AP_SILENT, AP_RESTARTED, AP_REDISCOVERED } beacon_outage;

/* Called for a scan covering the AP channel. Restart just after the first
 * empty scan so the station must request another scan to find this BSS. */
int TestApVisibleOnScan(void) {
    if (beacon_outage == AP_SILENT) {
        require(!TestKernelAuthorized() && !TestKernelData(), "port closed during AP outage");
        beacon_outage = AP_RESTARTED;
        return 0;
    }
    if (beacon_outage == AP_RESTARTED)
        beacon_outage = AP_REDISCOVERED;
    return 1;
}

/* The AP disappears without sending a management frame. The firmware's
 * missed-beacon notification is the only input to the station. */
static void pure_beacon_loss(void *ctx, void *unused) {
    (void)ctx;
    (void)unused;
    beacon_outage = AP_SILENT;
    require(TestKernelPeerDisconnect(2), "firmware reports missed beacons");
    require(!TestKernelAuthorized() && !TestKernelData(), "beacon loss revokes the port");
}
#ifdef BIGSURF_PMF_TEST
static u8 igtk[16];
static unsigned query_requests,query_responses,igtk_id=4,rekey_done;
static void group_rekey(void *,void *);
static size_t management_frame(u8 *frame,unsigned subtype,int protected_frame,uint64_t pn) {
    os_memset(frame,0,64);frame[0]=subtype;frame[1]=protected_frame?0x40:0;
    os_memcpy(frame+4,own,6);os_memcpy(frame+10,peer,6);os_memcpy(frame+16,peer,6);
    if(protected_frame) {
        frame[24]=pn;frame[25]=pn>>8;frame[27]=0x20;
        for(unsigned i=0;i<4;++i)frame[28+i]=pn>>(16+8*i);
    }
    return protected_frame?32:24;
}
static void protected_loss(void *ctx,void *unused) {
    (void)ctx;(void)unused;
    require(query_requests==1 && query_responses==1 && TestKernelAuthorized() && TestKernelData(),
            "valid SA Query retains connection beyond upstream timeout");
    fprintf(stderr,"TEST_AP_PMF_SA_QUERY\n");
    u8 frame[64],input[40],digest[16];management_frame(frame,0xc0,0,0);os_memset(frame+4,255,6);
    frame[24]=3;frame[26]=76;frame[27]=16;frame[28]=igtk_id;frame[30]=1;
    input[0]=0xc0;input[1]=0;os_memcpy(input+2,frame+4,18);os_memcpy(input+20,frame+24,20);
    require(omac1_aes_128(igtk,input,sizeof(input),digest)==0,"independent upstream AP BIP CMAC");
    os_memcpy(frame+36,digest,8);frame[43]^=1;
    require(!TestKernelManagement(frame,44,0x243) && TestKernelAuthorized(),"bad BIP MIC cannot force loss even with hardware MIC success");
    frame[43]^=1;
    require(TestKernelManagement(frame,44,3)==2 && !TestKernelAuthorized() && !TestKernelData(),
            "valid BIP deauthentication closes controlled port");
    fprintf(stderr,"TEST_AP_PMF_BIP_LOSS\n");
}
static void unprotected_loss(void *ctx,void *unused) {
    (void)ctx;(void)unused;u8 frame[64];management_frame(frame,0xc0,0,0);frame[24]=6;
    require(TestKernelManagement(frame,26,3)==1 && TestKernelAuthorized(),"unprotected loss delivered without tearing down session");
    fprintf(stderr,"TEST_AP_PMF_UNPROTECTED\n");
}
void TestApManagement(const u8 *frame,size_t length) {
    require(length==28 && frame[0]==0xd0 && frame[1]==0x40 && frame[24]==8 &&
            !os_memcmp(frame+4,peer,6) && !os_memcmp(frame+10,own,6),"actual production SA Query protected TX frame");
    if(frame[25]==0) {
        require(++query_requests==1,"SA Query should complete before retry");
        u8 reply[64];size_t offset=management_frame(reply,0xd0,0,0);
        reply[offset]=8;reply[offset+1]=1;os_memcpy(reply+offset+2,frame+26,2);
        require(!TestKernelManagement(reply,28,3),"plaintext SA Query response rejected");
        offset=management_frame(reply,0xd0,1,1);reply[offset]=8;reply[offset+1]=1;
        os_memcpy(reply+offset+2,frame+26,2);reply[offset+2]^=1;
        require(TestKernelManagement(reply,36,0x243)==3,"protected wrong-transaction response delivered for SME filtering");
        reply[offset+2]^=1;reply[24]=2;
        require(!TestKernelManagement(reply,36,0x203),"bad CCMP MIC cannot satisfy query");
        require(TestKernelManagement(reply,36,0x243)==3 && !TestKernelManagement(reply,36,0x243),"valid SA Query accepted exactly once by replay protection");
        reply[24]=3;reply[offset+1]=0;reply[offset+2]=0x55;reply[offset+3]=0x66;
        require(TestKernelManagement(reply,36,0x243)==3,"AP initiates its own protected SA Query");
    } else {
        require(frame[25]==1 && frame[26]==0x55 && frame[27]==0x66 && ++query_responses==1,"upstream echoes AP query transaction ID");
        eloop_register_timeout(1,200000,protected_loss,NULL,NULL);
    }
}
#endif
static void peer_loss(void *ctx,void *unused) {
    (void)ctx;(void)unused;const unsigned source=connections-1;
    require(TestKernelPeerDisconnect(source),"AP loss accepted by production parser");
    require(!TestKernelAuthorized() && !TestKernelData(),"AP loss closes ordinary traffic");
    fprintf(stderr,"TEST_AP_LOSS source=%u\n",source);
}
#ifdef BIGSURF_RECOVERY_TEST
static void firmware_fault(void *ctx,void *unused) {
    (void)ctx;(void)unused;
    require(TestKernelRecover(BIGSURF_RECOVERY_PHASE!=7 && BIGSURF_RECOVERY_PHASE!=10)!=0,"production reset event or terminal shutdown");
    require(!TestKernelAuthorized() && !TestKernelData(),"firmware reset closes ordinary traffic");
}
#endif
#define KEY_BASE (4+sizeof(struct wpa_eapol_key)+16+2)
#define MIC_OFFSET (4+sizeof(struct wpa_eapol_key))

static void require(int result,const char *what) {
    if(!result){fprintf(stderr,"TEST_AP_FAILURE %s\n",what);exit(90);}
}
static size_t message(u8 *out,unsigned info,uint64_t counter,const u8 *kde,size_t kdeLength) {
    os_memset(out,0,512);out[0]=2;out[1]=IEEE802_1X_TYPE_EAPOL_KEY;
    struct wpa_eapol_key *key=(void *)(out+4);key->type=2;
    WPA_PUT_BE16(key->key_info,info);WPA_PUT_BE16(key->key_length,16);
    WPA_PUT_BE64(key->replay_counter,counter);os_memcpy(key->key_nonce,anonce,32);
    size_t dataLength=0;
    if(kdeLength) {
        u8 plain[256]={0};require(kdeLength<sizeof(plain),"KDE bound");os_memcpy(plain,kde,kdeLength);
        size_t padded=(kdeLength+7)&~(size_t)7;if(padded<16)padded=16;
        if(padded>kdeLength)plain[kdeLength]=0xdd;
        require(aes_wrap(ptk.kek,ptk.kek_len,padded/8,plain,out+KEY_BASE)==0,"AES wrap");dataLength=padded+8;
    }
    WPA_PUT_BE16(out+MIC_OFFSET+16,dataLength);const size_t length=KEY_BASE+dataLength;WPA_PUT_BE16(out+2,length-4);
    if(info&WPA_KEY_INFO_MIC)require(wpa_eapol_key_mic(ptk.kck,ptk.kck_len,AP_AKM,RSN_HASH_NOT_SPECIFIED,AP_DESCRIPTOR_VERSION,out,length,out+MIC_OFFSET)==0,"MIC generation");
    return length;
}
static int valid_mic(const u8 *packet,size_t length) {
    u8 copy[512],mic[16];if(length>sizeof(copy) || length<KEY_BASE)return 0;
    os_memcpy(copy,packet,length);os_memset(copy+MIC_OFFSET,0,16);
    return wpa_eapol_key_mic(ptk.kck,ptk.kck_len,AP_AKM,RSN_HASH_NOT_SPECIFIED,AP_DESCRIPTOR_VERSION,copy,length,mic)==0 && !os_memcmp(mic,packet+MIC_OFFSET,16);
}
#ifdef BIGSURF_PMF_TEST
static void group_rekey(void *ctx,void *unused) {
    (void)ctx;(void)unused;
    u8 kde[54]={0xdd,22,0,15,172,1,1,0},packet[512];os_memcpy(kde+8,gtk,16);
    const u8 header[]={0xdd,28,0,15,172,9,5,0,0,0,0,0,0,0};os_memcpy(kde+24,header,sizeof(header));
    for(unsigned i=0;i<16;++i)igtk[i]^=0x55;igtk_id=5;os_memcpy(kde+38,igtk,16);
    const size_t length=message(packet,AP_DESCRIPTOR_VERSION|WPA_KEY_INFO_ACK|WPA_KEY_INFO_MIC|WPA_KEY_INFO_SECURE|WPA_KEY_INFO_ENCR_KEY_DATA,3,kde,sizeof(kde));
    phase=5;require(TestKernelReceive(packet,length,1),"protected IGTK rotation EAPOL ingress");
}
#endif
static void send_message(void *ctx,void *unused) {
    (void)ctx;(void)unused;u8 packet[512];size_t length;
    if(phase==1)length=message(packet,AP_DESCRIPTOR_VERSION|WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_ACK,1,NULL,0);
    else if(phase==2) {
        u8 kde[128];size_t kde_length=sizeof(rsn)+24;os_memcpy(kde,rsn,sizeof(rsn));
        const u8 header[]={0xdd,22,0,15,172,1,1,0};os_memcpy(kde+sizeof(rsn),header,8);
        os_memcpy(kde+sizeof(rsn)+8,gtk,16);
#ifdef BIGSURF_PMF_TEST
        const u8 igtk_header[]={0xdd,28,0,15,172,9,4,0,0,0,0,0,0,0};
        os_memcpy(kde+kde_length,igtk_header,sizeof(igtk_header));kde_length+=sizeof(igtk_header);
        os_memcpy(kde+kde_length,igtk,16);kde_length+=16;
#endif
        length=message(packet,AP_DESCRIPTOR_VERSION|WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_ACK|WPA_KEY_INFO_MIC|WPA_KEY_INFO_SECURE|WPA_KEY_INFO_INSTALL|WPA_KEY_INFO_ENCR_KEY_DATA,2,kde,kde_length);
    } else {require(0,"invalid AP send phase");return;}
    require(TestKernelReceive(packet,length,0),"AP EAPOL ingress");
}
void TestApAssociated(void) {
    require(!phase,"fresh AP association");++connections;
    if (beacon_outage != AP_PRESENT)
        require(beacon_outage == AP_REDISCOVERED, "new association follows rediscovery of the AP");
#ifdef BIGSURF_SAE_TEST
    require(TestKernelSaePmk(pmk),"AP PMK comes from actual SAE exchange");
#else
    require(pbkdf2_sha1("test-passphrase",(const u8 *)"lab",3,4096,pmk,32)==0,"AP PMK");
#endif
    // Fixed nonces are confined to this deterministic offline fixture.
    for(unsigned i=0;i<32;++i)anonce[i]=i+connections;
    for(unsigned i=0;i<16;++i)gtk[i]=0x80+i+connections;
#ifdef BIGSURF_PMF_TEST
    igtk_id=4;for(unsigned i=0;i<16;++i)igtk[i]=0xa0+i+connections;
#endif
    phase=1;eloop_register_timeout(0,100000,send_message,NULL,NULL);
#if !defined(BIGSURF_PMF_TEST) && !defined(BIGSURF_RECOVERY_TEST)
    if(connections==5)TestKernelFault(4);
#endif
}
void TestApTransmitted(const u8 *packet,size_t length) {
    require(length>=KEY_BASE && length<=512 && packet[1]==IEEE802_1X_TYPE_EAPOL_KEY,"station EAPOL framing");
    const struct wpa_eapol_key *key=(const void *)(packet+4);const unsigned info=WPA_GET_BE16(key->key_info);
    if(phase==1) {
        require(WPA_GET_BE64(key->replay_counter)==1 && info==(AP_DESCRIPTOR_VERSION|WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_MIC),"M2 flags/replay");
        require(wpa_pmk_to_ptk(pmk,32,"Pairwise key expansion",own,peer,key->key_nonce,anonce,&ptk,AP_AKM,WPA_CIPHER_CCMP,NULL,0,0)==0,"AP PTK");
        if(!valid_mic(packet,length)) {
            // Wrong credentials are an expected negative case, never a reason
            // for the fixture to install keys or authorize the station.
            require(!TestKernelAuthorized() && !TestKernelData(),"bad credentials remain closed");
            fprintf(stderr,"TEST_AP_BAD_PASSWORD\n");phase=4;return;
        }
        require(!TestKernelAuthorized() && !TestKernelData(),"M2 data remains closed");
        phase=2;eloop_register_timeout(0,100000,send_message,NULL,NULL);
    } else if(phase==2) {
        require(WPA_GET_BE64(key->replay_counter)==2 && info==(AP_DESCRIPTOR_VERSION|WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_MIC|WPA_KEY_INFO_SECURE),"M4 flags/replay");
        require(valid_mic(packet,length),"M4 MIC");
        require(!TestKernelAuthorized(),"M4 precedes authorization");phase=3;
#if !defined(BIGSURF_PMF_TEST) && !defined(BIGSURF_RECOVERY_TEST)
        if(connections==4)TestKernelFault(3);
#endif
#ifdef BIGSURF_PMF_TEST
    } else if(phase==5) {
        require(WPA_GET_BE64(key->replay_counter)==3 && info==(AP_DESCRIPTOR_VERSION|WPA_KEY_INFO_MIC|WPA_KEY_INFO_SECURE) && valid_mic(packet,length),
                "actual group rekey response MIC/replay");
        require(TestKernelMatches(5,1,igtk) && !TestKernelMatches(4,1,igtk) && TestKernelAuthorized() && TestKernelData(),
                "IGTK rotation preserves controlled-port grant");
        phase=3;rekey_done=1;fprintf(stderr,"TEST_AP_PMF_IGTK_REKEY\n");
        eloop_register_timeout(0,200000,unprotected_loss,NULL,NULL);
#endif
    } else require(0,"unexpected station EAPOL");
}
void TestApPort(int authorized) {
    if(!authorized){require(!TestKernelAuthorized() && !TestKernelData(),"port revoke");return;}
    require(phase==3 && TestKernelAuthorized() && TestKernelData(),"completed secure packet path");
    require(TestKernelMatches(0,0,ptk.tk) && TestKernelMatches(1,1,gtk),"negotiated PTK/GTK installed");
    fprintf(stderr,"TEST_AP_AUTHORIZED connection=%u\n",connections);
    if (getenv("BIGSURF_TEST_PURE_BEACON_LOSS")) {
        if (connections == 1)
            eloop_register_timeout(0,200000,pure_beacon_loss,NULL,NULL);
        else {
            require(connections == 2 && beacon_outage == AP_REDISCOVERED, "rejoined after one pure beacon loss");
            fprintf(stderr,"PASS pure beacon loss, empty scan and authorized rejoin\n");
            eloop_terminate();
        }
        return;
    }
#ifdef BIGSURF_PMF_TEST
    require(TestKernelMatches(igtk_id,1,igtk),"actual upstream IGTK KDE installed");
#endif
#ifdef BIGSURF_RECOVERY_TEST
    if((BIGSURF_RECOVERY_PHASE==5 && connections==1) ||
       (BIGSURF_RECOVERY_PHASE==6 && connections<=4) ||
       (BIGSURF_RECOVERY_PHASE==7 && connections==1) ||
       (BIGSURF_RECOVERY_PHASE==8 && connections==1) ||
       (BIGSURF_RECOVERY_PHASE==9 && connections<=4) ||
       (BIGSURF_RECOVERY_PHASE==10 && connections==1))
        eloop_register_timeout(0,200000,firmware_fault,NULL,NULL);
#elif defined(BIGSURF_PMF_TEST)
    if(connections==1 && !rekey_done)eloop_register_timeout(0,200000,group_rekey,NULL,NULL);
#else
    if(connections<=3)eloop_register_timeout(0,200000,peer_loss,NULL,NULL);
#endif
}
void TestApStop(void) {
    eloop_cancel_timeout(pure_beacon_loss,NULL,NULL);
    eloop_cancel_timeout(send_message,NULL,NULL);eloop_cancel_timeout(peer_loss,NULL,NULL);phase=0;
#ifdef BIGSURF_RECOVERY_TEST
    eloop_cancel_timeout(firmware_fault,NULL,NULL);
#endif
#ifdef BIGSURF_PMF_TEST
    eloop_cancel_timeout(unprotected_loss,NULL,NULL);eloop_cancel_timeout(protected_loss,NULL,NULL);
    eloop_cancel_timeout(group_rekey,NULL,NULL);
    forced_memzero(igtk,sizeof(igtk));
#endif
    forced_memzero(pmk,sizeof(pmk));forced_memzero(&ptk,sizeof(ptk));
#ifdef BIGSURF_SAE_TEST
    TestApSaeStop();
#endif
}
