/* SPDX-License-Identifier: BSD-3-Clause */
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "drivers/driver.h"
#include "rsn_supp/wpa.h"
#include "common/eapol_common.h"
#include "crypto/aes_wrap.h"
#include "crypto/sha1.h"
#include "Wpa2TestBridge.h"
extern const struct wpa_driver_ops wpa_driver_bigsurf_ops;
static const struct wpa_driver_ops *ops=&wpa_driver_bigsurf_ops;
static const u8 own[]={2,3,4,5,6,7},peer[]={2,20,21,22,23,24},ssid[]="AP1";
static const u8 rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
static unsigned checks,authEvents,assocEvents,disconnects,keyRequests;
static unsigned expectDisabled,disabled;
static void *driver;
static struct wpa_sm *sm;
static enum wpa_states state;
static u8 pmk[32],stationPmk[32],anonce[32],gtk[16];
static uint64_t groupRsc;
static struct wpa_ptk apPtk;
static void check(int ok,const char *label){++checks;if(!ok){fprintf(stderr,"FAIL %s\n",label);exit(1);}}
static void stop_loop(void *a,void *b){(void)a;(void)b;eloop_terminate();}
static void pump(void){eloop_register_timeout(0,100000,stop_loop,NULL,NULL);eloop_run();}
static void set_state(void *ctx,enum wpa_states value) {
    (void)ctx;state=value;
    if(value==WPA_COMPLETED)check(ops->set_supp_port(driver,1)==0,"completed upstream handshake explicitly authorizes driver port");
}
static enum wpa_states get_state(void *ctx){(void)ctx;return state;}
static void deauthenticate(void *ctx,u16 reason){(void)ctx;(void)reason;++disconnects;ops->set_supp_port(driver,0);}
static void reconnect(void *ctx){(void)ctx;++disconnects;}
static void *network(void *ctx){return ctx;}
static int bssid(void *ctx,u8 *address){(void)ctx;return ops->get_bssid(driver,address);}
static int beacon(void *ctx){(void)ctx;return 0;}
static void cancel(void *ctx){(void)ctx;}
static int protection(void *ctx,const u8 *address,int type,int key_type){(void)ctx;(void)address;(void)type;(void)key_type;return 0;}
static int set_key(void *ctx,int link,enum wpa_alg alg,const u8 *addr,int index,int transmit,
                   const u8 *seq,size_t seq_len,const u8 *key,size_t key_len,enum key_flag flags) {
    (void)ctx;++keyRequests;struct wpa_driver_set_key_params request;os_memset(&request,0,sizeof(request));
    request.ifname="en7";request.alg=alg;request.addr=addr;request.key_idx=index;request.set_tx=transmit;
    request.seq=seq;request.seq_len=seq_len;request.key=key;request.key_len=key_len;request.key_flag=flags;request.link_id=link;
    return ops->set_key(driver,&request);
}
static int send_eapol(void *ctx,const u8 *destination,u16 proto,const u8 *payload,size_t length) {
    (void)ctx;return ops->tx_control_port(driver,destination,proto,payload,length,!wpa_sm_has_ptk_installed(sm),-1);
}
static u8 *allocate_eapol(void *ctx,u8 type,const void *bytes,u16 length,size_t *size,void **body) {
    (void)ctx;*size=4+length;u8 *out=os_zalloc(*size);if(!out)return NULL;
    out[0]=2;out[1]=type;WPA_PUT_BE16(out+2,length);*body=out+4;if(bytes)os_memcpy(out+4,bytes,length);return out;
}
static int add_pmkid(void *ctx,void *net,const u8 *bssid,const u8 *pmkid,const u8 *cache,const u8 *pmk,size_t len,u32 life,u8 threshold,int akm) {
    (void)ctx;(void)net;(void)bssid;(void)pmkid;(void)cache;(void)pmk;(void)len;(void)life;(void)threshold;(void)akm;return 0;
}
static int remove_pmkid(void *ctx,void *net,const u8 *bssid,const u8 *pmkid,const u8 *cache) {
    (void)ctx;(void)net;(void)bssid;(void)pmkid;(void)cache;return 0;
}
void wpa_supplicant_event(void *ctx,enum wpa_event_type event,union wpa_event_data *data) {
    (void)ctx;
    switch(event) {
    case EVENT_AUTH:check(data->auth.status_code==0,"Open System exchange completes");++authEvents;break;
    case EVENT_ASSOC:
        ++assocEvents;state=WPA_ASSOCIATED;
        // Upper-layer network selection supplies the PMK on each association;
        // the real RSN machine deliberately erases its copy on disconnection.
        wpa_sm_set_pmk(sm,stationPmk,sizeof(stationPmk),NULL,peer);wpa_sm_notify_assoc(sm,peer);break;
    case EVENT_EAPOL_RX:
        wpa_sm_rx_eapol(sm,data->eapol_rx.src,data->eapol_rx.data,data->eapol_rx.data_len,data->eapol_rx.encrypted);break;
    case EVENT_EAPOL_TX_STATUS:check(data->eapol_tx_status.ack,"firmware boundary reports actual ACK");break;
    case EVENT_TX_STATUS:check(data->tx_status.ack,"auth TX acknowledged");break;
    case EVENT_DISASSOC:case EVENT_DEAUTH:++disconnects;state=WPA_DISCONNECTED;wpa_sm_notify_disassoc(sm);break;
    case EVENT_INTERFACE_DISABLED:
        // A terminal key or RX-fence fault revokes the port and closes the lease;
        // the next backend poll reports disassociation, then disables the interface.
        check(expectDisabled && !disabled && state==WPA_DISCONNECTED && !TestKernelAuthorized() && !TestKernelData(),
              "terminal key failure disables the interface after port revocation and disassociation");
        ++disabled;break;
    default:check(0,"unexpected backend event in WPA2 exchange");
    }
}
static void connect_backend(void) {
    const unsigned authBefore=authEvents,assocBefore=assocEvents;
    struct wpa_driver_auth_params auth;os_memset(&auth,0,sizeof(auth));auth.freq=5180;auth.bssid=peer;auth.ssid=ssid;auth.ssid_len=3;auth.auth_alg=WPA_AUTH_ALG_OPEN;
    check(ops->authenticate(driver,&auth)==0,"production backend authentication submitted");pump();check(authEvents==authBefore+1,"authentication response delivered through backend");
    struct wpa_driver_associate_params assoc;os_memset(&assoc,0,sizeof(assoc));assoc.bssid=peer;assoc.ssid=ssid;assoc.ssid_len=3;assoc.freq.freq=5180;
    assoc.wpa_proto=WPA_PROTO_RSN;assoc.pairwise_suite=assoc.group_suite=WPA_CIPHER_CCMP;assoc.key_mgmt_suite=WPA_KEY_MGMT_PSK;assoc.wpa_ie=rsn;assoc.wpa_ie_len=sizeof(rsn);
    check(ops->associate(driver,&assoc)==0,"production backend association submitted");pump();check(assocEvents==assocBefore+1 && !TestKernelAuthorized() && !TestKernelData(),"association cannot authorize ordinary data");
}
static void setup(int wrong_password) {
    expectDisabled=disabled=0;TestKernelReset();authEvents=assocEvents=disconnects=keyRequests=0;state=WPA_DISCONNECTED;groupRsc=0;
    check(eloop_init()==0,"real upstream eloop initialized");driver=ops->init(NULL,"en7");check(driver!=NULL,"actual BigSurf backend opens substituted device");
    struct wpa_sm_ctx *context=os_zalloc(sizeof(*context));check(context!=NULL,"allocate upstream RSN callbacks");context->ctx=&state;
    context->set_state=set_state;context->get_state=get_state;context->deauthenticate=deauthenticate;context->reconnect=reconnect;
    context->set_key=set_key;context->get_network_ctx=network;context->get_bssid=bssid;context->ether_send=send_eapol;
    context->get_beacon_ie=beacon;context->cancel_auth_timeout=cancel;context->alloc_eapol=allocate_eapol;
    context->add_pmkid=add_pmkid;context->remove_pmkid=remove_pmkid;context->mlme_setprotection=protection;
    sm=wpa_sm_init(context);check(sm!=NULL,"real upstream RSN state machine initialized");
    wpa_sm_set_param(sm,WPA_PARAM_PROTO,WPA_PROTO_RSN);wpa_sm_set_param(sm,WPA_PARAM_PAIRWISE,WPA_CIPHER_CCMP);
    wpa_sm_set_param(sm,WPA_PARAM_GROUP,WPA_CIPHER_CCMP);wpa_sm_set_param(sm,WPA_PARAM_KEY_MGMT,WPA_KEY_MGMT_PSK);
    wpa_sm_set_param(sm,WPA_PARAM_RSN_ENABLED,1);wpa_sm_set_param(sm,WPA_PARAM_DENY_PTK0_REKEY,0);
    wpa_sm_set_own_addr(sm,own);wpa_sm_set_ssid(sm,ssid,3);
    struct rsn_supp_config config;os_memset(&config,0,sizeof(config));config.network_ctx=&state;config.ssid=ssid;config.ssid_len=3;config.allowed_pairwise_cipher=WPA_CIPHER_CCMP;
    wpa_sm_set_config(sm,&config);
    check(wpa_sm_set_assoc_wpa_ie(sm,rsn,sizeof(rsn))==0 && wpa_sm_set_ap_rsn_ie(sm,rsn,sizeof(rsn))==0,"real RSN parser accepts negotiated PSK CCMP profile");
    check(pbkdf2_sha1(wrong_password?"incorrect-password":"test-passphrase",ssid,3,4096,stationPmk,32)==0,"upstream passphrase derivation");
    connect_backend();
}
static void teardown(void) {
    ops->deinit(driver);driver=NULL;wpa_sm_deinit(sm);sm=NULL;eloop_destroy();forced_memzero(stationPmk,sizeof(stationPmk));
    check(!TestKernelAuthorized(),"service teardown closes production port");
}
#define KEY_BASE (4+sizeof(struct wpa_eapol_key)+16+2)
#define MIC_OFFSET (4+sizeof(struct wpa_eapol_key))
static size_t message(u8 *out,unsigned info,uint64_t replay,const u8 *kde,size_t kdeLength) {
    os_memset(out,0,512);out[0]=2;out[1]=IEEE802_1X_TYPE_EAPOL_KEY;
    struct wpa_eapol_key *key=(void *)(out+4);key->type=2;WPA_PUT_BE16(key->key_info,info);WPA_PUT_BE16(key->key_length,16);
    WPA_PUT_BE64(key->replay_counter,replay);
    if(info&WPA_KEY_INFO_KEY_TYPE)os_memcpy(key->key_nonce,anonce,32);
    for(unsigned i=0;i<6;++i)key->key_rsc[i]=groupRsc>>(8*i);
    size_t dataLength=0;
    if(kdeLength) {
        u8 plain[256]={0};os_memcpy(plain,kde,kdeLength);size_t padded=(kdeLength+7)&~(size_t)7;
        if(padded<16)padded=16;if(padded>kdeLength)plain[kdeLength]=0xdd;
        check(aes_wrap(apPtk.kek,apPtk.kek_len,padded/8,plain,out+KEY_BASE)==0,"AP fixture wraps GTK KDE with upstream AES");dataLength=padded+8;
    }
    WPA_PUT_BE16(out+MIC_OFFSET+16,dataLength);const size_t length=KEY_BASE+dataLength;WPA_PUT_BE16(out+2,length-4);
    if(info&WPA_KEY_INFO_MIC)check(wpa_eapol_key_mic(apPtk.kck,apPtk.kck_len,WPA_KEY_MGMT_PSK,RSN_HASH_NOT_SPECIFIED,2,out,length,out+MIC_OFFSET)==0,"AP fixture signs EAPOL with upstream MIC");
    return length;
}
static int valid_mic(const u8 *packet,size_t length) {
    u8 copy[512],mic[16];if(length>sizeof(copy) || length<KEY_BASE)return 0;
    os_memcpy(copy,packet,length);os_memset(copy+MIC_OFFSET,0,16);
    return wpa_eapol_key_mic(apPtk.kck,apPtk.kck_len,WPA_KEY_MGMT_PSK,RSN_HASH_NOT_SPECIFIED,2,copy,length,mic)==0 && !os_memcmp(mic,packet+MIC_OFFSET,16);
}
static int start_handshake(uint64_t counter,unsigned nonce) {
    for(unsigned i=0;i<32;++i)anonce[i]=i+nonce;
    u8 packet[512],reply[512];size_t length=message(packet,2|WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_ACK,counter,NULL,0);
    const unsigned before=TestKernelTxCount();check(TestKernelReceive(packet,length,0),"M1 passes production EAPOL receive path");pump();
    check(TestKernelTxCount()==before+1,"real RSN state machine produces M2 through backend");int encrypted=0;length=TestKernelLastTx(reply,sizeof(reply),&encrypted);
    check(length>=KEY_BASE,"M2 framing bounded");struct wpa_eapol_key *key=(void *)(reply+4);
    check(wpa_pmk_to_ptk(pmk,32,"Pairwise key expansion",own,peer,key->key_nonce,anonce,&apPtk,WPA_KEY_MGMT_PSK,WPA_CIPHER_CCMP,NULL,0,0)==0,"AP fixture derives PTK from actual M2 SNonce");
    check((WPA_GET_BE16(key->key_info)&(WPA_KEY_INFO_MIC|WPA_KEY_INFO_KEY_TYPE))==(WPA_KEY_INFO_MIC|WPA_KEY_INFO_KEY_TYPE),"M2 key flags");
    return valid_mic(reply,length);
}
static size_t third(u8 *packet,uint64_t counter,unsigned gtkid) {
    u8 kde[64];os_memcpy(kde,rsn,sizeof(rsn));size_t pos=sizeof(rsn);
    kde[pos++]=0xdd;kde[pos++]=22;kde[pos++]=0;kde[pos++]=15;kde[pos++]=172;kde[pos++]=1;kde[pos++]=gtkid;kde[pos++]=0;
    os_memcpy(kde+pos,gtk,16);pos+=16;
    return message(packet,2|WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_ACK|WPA_KEY_INFO_MIC|WPA_KEY_INFO_SECURE|WPA_KEY_INFO_INSTALL|WPA_KEY_INFO_ENCR_KEY_DATA,counter,kde,pos);
}
static size_t group_first(u8 *packet,uint64_t counter,unsigned id) {
    u8 kde[24]={0xdd,22,0,15,172,1,0,0};kde[6]=id;os_memcpy(kde+8,gtk,16);
    return message(packet,2|WPA_KEY_INFO_ACK|WPA_KEY_INFO_MIC|WPA_KEY_INFO_SECURE|WPA_KEY_INFO_ENCR_KEY_DATA,counter,kde,sizeof(kde));
}
int main(void) {
    wpa_debug_level=MSG_WARNING;
    check(pbkdf2_sha1("test-passphrase",ssid,3,4096,pmk,32)==0,"AP fixture PMK derived");for(unsigned i=0;i<16;++i)gtk[i]=0x80+i;
    setup(0);check(start_handshake(1,1),"AP validates upstream M2 MIC with correct password");
    check(!TestKernelAuthorized() && TestKernelKeyCommands()==0,"M1/M2 cannot install keys or open port");
    u8 packet[512],reply[512];size_t length=third(packet,2,1);
    check(TestKernelReceive(packet,length,0),"M3 passes production EAPOL path");pump();
    check(state==WPA_COMPLETED && TestKernelAuthorized() && TestKernelData(),"actual four-way completion opens production encrypted data path");
    check(TestKernelMatches(0,0,apPtk.tk) && TestKernelMatches(1,1,gtk) && TestKernelKeyCommands()==2,"actual PTK GTK reach firmware key owner exactly once");
    int encrypted=0;length=TestKernelLastTx(reply,sizeof(reply),&encrypted);
    check(valid_mic(reply,length) && !encrypted && TestKernelLastTxKeyCommands()==0,"initial M4 MIC is valid and precedes PTK encryption activation");
    const unsigned transmitted=TestKernelTxCount();length=third(packet,2,1);check(TestKernelReceive(packet,length,0),"replayed M3 reaches RSN replay check");pump();
    check(TestKernelTxCount()==transmitted && TestKernelKeyCommands()==2,"same replay counter does not reinstall keys or retransmit");
    length=third(packet,3,1);check(TestKernelReceive(packet,length,1),"retransmitted M3 with increased replay counter reaches upstream");pump();
    check(TestKernelKeyCommands()==2 && TestKernelAuthorized(),"M3 retransmission never resets installed traffic keys");
    check(start_handshake(4,42),"PTK rekey M2 MIC valid");
    length=third(packet,5,1);check(TestKernelReceive(packet,length,2),"PTK rekey M3 received under existing key");pump();
    check(state==WPA_COMPLETED && TestKernelAuthorized() && TestKernelMatches(0,0,apPtk.tk),"real PTK rekey installs replacement and resumes authorized data");
    check(TestKernelKeyCommands()==4 && TestKernelLastTxKeyCommands()==2,"PTK rekey M4 precedes removal/replacement and never reinstalls identical GTK");
    for(unsigned i=0;i<16;++i)gtk[i]^=0x55;groupRsc=9;length=group_first(packet,6,2);
    check(TestKernelReceive(packet,length,1),"GTK rotation M1 received with new PTK");pump();
    check(state==WPA_COMPLETED && TestKernelAuthorized() && TestKernelMatches(2,1,gtk) && TestKernelKeyCommands()==5,"actual group handshake installs new GTK ID while retaining authorized port");
    length=TestKernelLastTx(reply,sizeof(reply),&encrypted);
    check(valid_mic(reply,length) && encrypted && !(WPA_GET_BE16(((struct wpa_eapol_key *)(reply+4))->key_info)&WPA_KEY_INFO_KEY_TYPE),"GTK M2 MIC and encrypted transmission verified");
    check(!TestKernelGroupFrame(2,9) && TestKernelGroupFrame(2,10) && !TestKernelGroupFrame(2,10),"GTK RSC from real handshake controls production multicast replay window");
    groupRsc=0;length=group_first(packet,7,2);check(TestKernelReceive(packet,length,2),"duplicate GTK material with lower RSC received");pump();
    check(TestKernelKeyCommands()==5 && !TestKernelGroupFrame(2,10) && TestKernelGroupFrame(2,11),"repeated GTK exchange cannot roll back production replay counter");
    check(ops->deauthenticate(driver,peer,3)==0 && !TestKernelAuthorized() && !TestKernelData(),"local deauthentication closes data synchronously");pump();
    check(state==WPA_DISCONNECTED && disconnects==1,"upstream RSN observes local disconnect");
    connect_backend();check(start_handshake(1,99),"same backend and RSN state machine reconnect with fresh replay epoch");
    length=third(packet,2,1);check(TestKernelReceive(packet,length,0),"reconnect M3 received");pump();
    check(state==WPA_COMPLETED && TestKernelAuthorized() && TestKernelKeyCommands()==7,"same service completes a second full WPA2 connection");teardown();
    setup(1);check(!start_handshake(1,7),"wrong password M2 fails AP MIC verification");length=third(packet,2,1);
    check(TestKernelReceive(packet,length,0),"valid AP M3 delivered to wrong-password station");pump();
    check(!TestKernelAuthorized() && TestKernelKeyCommands()==0 && !TestKernelData(),"wrong password cannot install traffic keys or authorize data");teardown();
    setup(0);check(start_handshake(1,33),"bad-MIC scenario reaches M2");length=third(packet,2,1);packet[MIC_OFFSET]^=0x80;
    check(TestKernelReceive(packet,length,0),"corrupted M3 delivered to real MIC verifier");pump();
    check(!TestKernelAuthorized() && TestKernelKeyCommands()==0,"bad M3 MIC cannot install keys");packet[MIC_OFFSET]^=0x80;
    check(TestKernelReceive(packet,length,0),"correct M3 with same counter accepted after bad MIC");pump();
    check(TestKernelAuthorized() && TestKernelKeyCommands()==2,"bad MIC does not poison valid retry state");teardown();
    for(unsigned failure=1;failure<=2;++failure) {
        setup(0);check(start_handshake(1,10+failure),"failure scenario reaches authenticated M2");expectDisabled=1;TestKernelFault(failure);
        length=third(packet,2,1);check(TestKernelReceive(packet,length,0),"failure scenario M3 delivered");pump();
        check(!TestKernelAuthorized() && !TestKernelData() && disconnects && disabled==1,"key acknowledgement or RX fence failure closes upstream connection");teardown();
    }
    printf("PASS Wpa2ExchangeTests checks=%u\n",checks);
}
