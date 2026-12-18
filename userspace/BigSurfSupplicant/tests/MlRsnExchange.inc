// SPDX-License-Identifier: BSD-3-Clause
// Included by the backend fixture when linked with the verified hostap RSN
// implementation. The peers exchange SAE H2E commits and confirms, then carry
// EAPOL-Key messages through the backend event queue. ML_KEY is the observed
// IOKit boundary. No station or firmware table is simulated here.
#include "rsn_supp/wpa.h"
#include "common/eapol_common.h"
#include "crypto/aes_wrap.h"
#include "common/sae.h"

enum { ML_REKEY, ML_EXTRA_LINK, ML_NO_BEACON_PROTECTION, ML_WRONG_AP_MLD, ML_MISSING_LINK, ML_MISSING_GTK };
static int mlScenario;
static const unsigned mlIds[]={2,9};
static struct sae_data mlStationSae;
static u8 mlApPmk[32],mlStationPmk[32];
static int mlSaeTransaction;
static u8 mlAuthAp[6];
static const u8 mlAuthMle[]={255,10,107,0,0,7};
static int mlSaeGroups[]={19,0};
static u8 mlRsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,8,0xc0,0};
static u8 mlRsnxe[]={244,1,0x20}; // SAE H2E, one capability octet.
static struct wpa_sm *mlSm;
static struct driver_sta_mlo_info mlInfo;
static struct wpa_ptk mlPtk;
static enum wpa_states mlState;
static u8 mlNonce[32];
static unsigned mlDisconnects,mlInstalls;
static struct BSMlKey mlInstalled[16];
static const size_t mlMic=4+sizeof(struct wpa_eapol_key);
static const size_t mlHeader=4+sizeof(struct wpa_eapol_key)+16+2;

// sae_parse_commit and sae_check_confirm report the start of the appended
// Basic MLE. Both peers validate its MLD address at that parser boundary.
static void mlParseSae(struct sae_data *peer,const u8 *bytes,size_t length,const u8 *mld,int transaction) {
    int offset=-1;
    if(transaction==1) {
        check(!sae_parse_commit(peer,bytes,length,NULL,NULL,mlSaeGroups,1,&offset) &&
              !sae_process_commit(peer),"SAE H2E peer accepts commit");
    } else check(!sae_check_confirm(peer,bytes,length,&offset),"SAE peer verifies confirm");
    check(offset>=0 && (size_t)offset+12==length && !memcmp(bytes+offset,mlAuthMle,sizeof(mlAuthMle)) &&
          !memcmp(bytes+offset+6,mld,6),"SAE frame carries one matching MLD identity");
}
static void mlReceiveSae(const union wpa_event_data *data) {
    check(data->auth.auth_type==3 && data->auth.auth_transaction==mlSaeTransaction &&
          data->auth.status_code==(mlSaeTransaction==1?126:0),"SAE transaction and H2E status survive RX");
    mlParseSae(&mlStationSae,data->auth.ies,data->auth.ies_len,mlAuthAp,mlSaeTransaction);
}
static void mlAuthenticateSae(const struct wpa_driver_ops *ops,struct wpa_driver_auth_params *auth) {
    const u8 *station=ops->get_mac_addr(instance),*ap=auth->ap_mld_addr;
    memcpy(mlAuthAp,ap,6);
    struct sae_data authenticator={0};
    struct sae_pt *pt=sae_derive_pt(mlSaeGroups,auth->ssid,auth->ssid_len,(const u8 *)"test-passphrase",15,NULL,0);
    check(pt && !sae_set_group(&mlStationSae,19) && !sae_set_group(&authenticator,19),"initialize independent SAE peers");
    mlStationSae.akmp=authenticator.akmp=WPA_KEY_MGMT_SAE;
    check(!sae_prepare_commit_pt(&mlStationSae,pt,station,ap,NULL,NULL) &&
          !sae_prepare_commit_pt(&authenticator,pt,ap,station,NULL,NULL),"derive H2E password elements with both MLD addresses");
    sae_deinit_pt(pt);
    for(mlSaeTransaction=1;mlSaeTransaction<=2;++mlSaeTransaction) {
        const int commit=mlSaeTransaction==1,status=commit?126:0;
        struct wpabuf *out=wpabuf_alloc(512),*reply=wpabuf_alloc(512);
        check(out && reply,"allocate SAE transaction frames");
        wpabuf_put_le16(out,mlSaeTransaction);wpabuf_put_le16(out,status);
        check(!(commit?sae_write_commit(&mlStationSae,out,NULL,NULL,0):sae_write_confirm(&mlStationSae,out)),
              "encode station SAE body");
        auth->auth_alg=WPA_AUTH_ALG_SAE;auth->auth_data=wpabuf_head(out);auth->auth_data_len=wpabuf_len(out);
        check(!ops->authenticate(instance,auth) && last_auth.length>=42 && !memcmp(last_auth.bssid,auth->bssid,6) &&
              !memcmp(last_auth.frame+4,auth->bssid,6) && !memcmp(last_auth.frame+10,station,6),
              "backend routes MLD authentication over association BSSID");
        mlParseSae(&authenticator,last_auth.frame+30,last_auth.length-30,station,mlSaeTransaction);
        check(!(commit?sae_write_commit(&authenticator,reply,NULL,NULL,0):sae_write_confirm(&authenticator,reply)),
              "encode AP SAE body");
        wpabuf_put_data(reply,mlAuthMle,sizeof(mlAuthMle));wpabuf_put_data(reply,ap,6);
        clear_queue();tx_done(last_auth.cookie,1);deliver();clear_queue();auth_reply(3,mlSaeTransaction,status);
        memcpy(events[0].data+4,station,6);
        memcpy(events[0].data+30,wpabuf_head(reply),wpabuf_len(reply));events[0].length=30+wpabuf_len(reply);
        unsigned before=auth_received;deliver();check(auth_received==before+1,"deliver AP SAE body through backend");
        wpabuf_free(out);wpabuf_free(reply);
    }
    check(mlStationSae.h2e && authenticator.h2e && mlStationSae.pmk_len==32 && authenticator.pmk_len==32 &&
          !memcmp(mlStationSae.pmk,authenticator.pmk,32),"independently confirmed SAE H2E peers share a PMK");
    memcpy(mlApPmk,authenticator.pmk,32);memcpy(mlStationPmk,mlStationSae.pmk,32);
    sae_clear_data(&mlStationSae);sae_clear_data(&authenticator);
}
static void mlReceiveRsn(const union wpa_event_data *event) {
    check(event->eapol_rx.link_id==2 && !memcmp(event->eapol_rx.src,mlInfo.ap_mld_addr,6),
          "backend delivers EAPOL from AP MLD on association link");
    wpa_sm_rx_eapol(mlSm,event->eapol_rx.src,event->eapol_rx.data,event->eapol_rx.data_len,event->eapol_rx.encrypted);
}
static void mlRecordKey(const struct BSMlKey *request) {
    check(mlInstalls<ARRAY_SIZE(mlInstalled),"bounded install history");
    mlInstalled[mlInstalls++]=*request;
}
static int mlSetKey(void *ctx,int link,enum wpa_alg alg,const u8 *peer,int idx,int tx,
                    const u8 *seq,size_t seqLen,const u8 *material,size_t length,enum key_flag flags) {
    struct wpa_driver_set_key_params p={0};
    p.addr=peer;p.key_idx=idx;p.link_id=link;p.alg=alg;p.set_tx=tx;p.seq=seq;p.seq_len=seqLen;
    p.key=material;p.key_len=length;p.key_flag=flags;
    return wpa_driver_bigsurf_ops.set_key(ctx,&p);
}
static void mlSetState(void *ctx,enum wpa_states state) {
    mlState=state;
    if(state==WPA_COMPLETED)check(!wpa_driver_bigsurf_ops.set_operstate(ctx,1),"RSN completion submits authorization");
}
static enum wpa_states mlGetState(void *ctx){(void)ctx;return mlState;}
static void mlDeauth(void *ctx,u16 reason){(void)reason;++mlDisconnects;wpa_driver_bigsurf_ops.set_supp_port(ctx,0);}
static void *mlNetwork(void *ctx){return ctx;}
static void mlCancel(void *ctx){(void)ctx;}
static int mlBeacon(void *ctx){(void)ctx;return 0;}
static int mlProtect(void *ctx,const u8 *peer,int direction,int type){(void)ctx;(void)peer;(void)direction;(void)type;return 0;}
static u8 *mlAllocate(void *ctx,u8 type,const void *data,u16 length,size_t *size,void **body) {
    (void)ctx;*size=4+length;u8 *packet=os_zalloc(*size);if(!packet)return NULL;
    packet[0]=2;packet[1]=type;WPA_PUT_BE16(packet+2,length);*body=packet+4;
    if(data)memcpy(*body,data,length);
    return packet;
}
static int mlSend(void *ctx,const u8 *dest,u16 proto,const u8 *payload,size_t size) {
    check(!memcmp(dest,mlInfo.ap_mld_addr,6),"RSN addresses EAPOL to AP MLD");
    return wpa_driver_bigsurf_ops.tx_control_port(ctx,dest,proto,payload,size,!wpa_sm_has_ptk_installed(mlSm),2);
}
static void mlApplyInfo(const struct wpa_driver_ops *ops) {
    check(!ops->get_sta_mlo_info(instance,&mlInfo),"read backend association snapshot");
    struct wpa_sm_mlo mlo={0};
    memcpy(mlo.ap_mld_addr,mlInfo.ap_mld_addr,6);mlo.req_links=mlInfo.req_links;
    mlo.valid_links=mlInfo.valid_links;mlo.assoc_link_id=mlInfo.assoc_link_id;
    for(unsigned i=0;i<ARRAY_SIZE(mlIds);++i) {
        unsigned id=mlIds[i];if(!(mlo.req_links&BIT(id)))continue;
        struct wpa_sm_link *link=&mlo.links[id];
        memcpy(link->addr,mlInfo.links[id].addr,6);memcpy(link->bssid,mlInfo.links[id].bssid,6);
        link->ap_rsne=mlRsn;link->ap_rsne_len=sizeof(mlRsn);link->ap_rsnxe=mlRsnxe;link->ap_rsnxe_len=sizeof(mlRsnxe);
    }
    check(!wpa_sm_set_mlo_params(mlSm,&mlo),"install accepted link addresses and security IEs in RSN");
}
// Exercise the RSN functions called by wpas_link_reconfig and
// wpas_setup_link_reconfig with the backend's synchronous snapshot and KDEs.
static void mlChanged(enum wpa_event_type kind,const union wpa_event_data *data) {
    mlApplyInfo(&wpa_driver_bigsurf_ops);
    if(kind==EVENT_LINK_RECONFIG)return;
    const struct reconfig_info *info=&data->reconfig_info;
    check(info->added_links==BIT(9) && info->count==1 && info->status_list[0]==9 &&
          !WPA_GET_LE16(info->status_list+1) && info->resp_ie_len==1U+info->resp_ie[0] &&
          !wpa_sm_install_mlo_group_keys(mlSm,info->resp_ie+1,info->resp_ie[0],info->added_links),
          "hostap consumes the restored link's status and KDEs");
}

static void mlStart(const struct wpa_driver_ops *ops) {
    struct wpa_sm_ctx *ctx=os_zalloc(sizeof(*ctx));check(ctx!=NULL,"allocate RSN callbacks");
    ctx->ctx=instance;ctx->get_state=mlGetState;ctx->set_state=mlSetState;ctx->get_network_ctx=mlNetwork;
    ctx->set_key=mlSetKey;ctx->get_bssid=ops->get_bssid;ctx->get_beacon_ie=mlBeacon;ctx->ether_send=mlSend;
    ctx->alloc_eapol=mlAllocate;ctx->mlme_setprotection=mlProtect;ctx->deauthenticate=mlDeauth;ctx->cancel_auth_timeout=mlCancel;
    mlSm=wpa_sm_init(ctx);check(mlSm!=NULL,"initialize verified RSN machine");
    mlApplyInfo(ops);
    struct rsn_supp_config config={0};config.network_ctx=instance;config.ssid=(const u8 *)"AP1";
    config.ssid_len=3;config.allowed_pairwise_cipher=WPA_CIPHER_CCMP;config.beacon_prot=mlScenario!=ML_NO_BEACON_PROTECTION;
    wpa_sm_set_config(mlSm,&config);wpa_sm_set_own_addr(mlSm,ops->get_mac_addr(instance));
    wpa_sm_set_param(mlSm,WPA_PARAM_PROTO,WPA_PROTO_RSN);wpa_sm_set_param(mlSm,WPA_PARAM_KEY_MGMT,WPA_KEY_MGMT_SAE);
    wpa_sm_set_param(mlSm,WPA_PARAM_PAIRWISE,WPA_CIPHER_CCMP);wpa_sm_set_param(mlSm,WPA_PARAM_GROUP,WPA_CIPHER_CCMP);
    wpa_sm_set_param(mlSm,WPA_PARAM_MGMT_GROUP,WPA_CIPHER_AES_128_CMAC);wpa_sm_set_param(mlSm,WPA_PARAM_MFP,2);
    wpa_sm_set_param(mlSm,WPA_PARAM_RSN_ENABLED,1);
    check(!wpa_sm_set_assoc_wpa_ie(mlSm,mlRsn,sizeof(mlRsn)) &&
          !wpa_sm_set_assoc_rsnxe(mlSm,mlRsnxe,sizeof(mlRsnxe)),"configure SAE/PMF association IEs");
    wpa_sm_set_pmk(mlSm,mlStationPmk,sizeof(mlStationPmk),NULL,mlInfo.ap_mld_addr);
    wpa_sm_notify_assoc(mlSm,mlInfo.links[2].bssid);
    mlInstalls=mlDisconnects=0;mlState=WPA_ASSOCIATED;last_port.authorized=0;
}
// The AP uses the same numeric key indices on both affiliates. The link
// and generation are distinguishable in the key material and the RSC/IPN.
static u8 *mlKde(u8 *dst,unsigned selector,const u8 *data,size_t length) {
    dst[0]=221;dst[1]=4+length;WPA_PUT_BE32(dst+2,selector);memcpy(dst+6,data,length);
    return dst+6+length;
}
static u8 *mlGroupKdes(u8 *pos,unsigned id,unsigned generation) {
    for(unsigned kind=0;kind<3;++kind) {
        u8 body[25]={0};
        unsigned index=kind==0?1:kind==1?4:6;
        size_t prefix=kind==0?7:9;
        if(!kind){body[0]=(id<<4)|index;body[1]=id;body[2]=generation;}
        else {body[0]=index;body[2]=id;body[3]=generation;body[8]=id<<4;}
        memset(body+prefix,id+index+generation,16);
        pos=mlKde(pos,RSN_KEY_DATA_MLO_GTK+kind,body,prefix+16);
    }
    return pos;
}
static u8 *mlLinkKde(u8 *pos,unsigned id) {
    u8 body[7+sizeof(mlRsn)+sizeof(mlRsnxe)]={0};
    body[0]=id|0x30;
    const u8 other[]={2,3,4,5,6,0x77};
    memcpy(body+1,id==7?other:mlInfo.links[id].bssid,6);
    memcpy(body+7,mlRsn,sizeof(mlRsn));memcpy(body+7+sizeof(mlRsn),mlRsnxe,sizeof(mlRsnxe));
    return mlKde(pos,RSN_KEY_DATA_MLO_LINK,body,sizeof(body));
}
static unsigned mlDeliver(unsigned flags,unsigned replay,const u8 *ies,size_t size,int encrypted) {
    u8 packet[768]={2,IEEE802_1X_TYPE_EAPOL_KEY};
    struct wpa_eapol_key *key=(void *)(packet+4);
    key->type=2;WPA_PUT_BE16(key->key_info,flags);WPA_PUT_BE16(key->key_length,16);
    WPA_PUT_BE64(key->replay_counter,replay);
    if(flags&WPA_KEY_INFO_KEY_TYPE)memcpy(key->key_nonce,mlNonce,32);
    if(flags&WPA_KEY_INFO_ENCR_KEY_DATA) {
        u8 plain[512]={0};size_t padded=(size+7)&~(size_t)7;
        check(padded>=16 && padded<=sizeof(plain),"wrapped KDEs fit the AP frame");
        memcpy(plain,ies,size);if(size<padded)plain[size]=221;
        check(!aes_wrap(mlPtk.kek,mlPtk.kek_len,padded/8,plain,packet+mlHeader),"AP wraps MLO KDEs");
        size=padded+8;
    } else memcpy(packet+mlHeader,ies,size);
    WPA_PUT_BE16(packet+mlMic+16,size);WPA_PUT_BE16(packet+2,mlHeader+size-4);
    if(flags&WPA_KEY_INFO_MIC)
        check(!wpa_eapol_key_mic(mlPtk.kck,mlPtk.kck_len,WPA_KEY_MGMT_SAE,RSN_HASH_NOT_SPECIFIED,0,
                                 packet,mlHeader+size,packet+mlMic),"AP signs EAPOL using SAE AKM");
    clear_queue();struct BSSupplicantEvent *e=&events[write_index++];
    e->kind=BS_SUPPLICANT_EVENT_EAPOL_RX;e->frequency=5180;e->flags=encrypted;e->length=8+mlHeader+size;
    memcpy(e->data,mlInfo.links[2].bssid,6);memcpy(e->data+8,packet,mlHeader+size);
    unsigned sent=eapol_sent;deliver();
    if(sent!=eapol_sent){clear_queue();eapol_tx_done(last_eapol.cookie,1);deliver();}
    return eapol_sent-sent;
}
static void mlFirst(unsigned replay,int encrypted) {
    memset(mlNonce,replay,32);
    u8 mac[12];mlKde(mac,RSN_KEY_DATA_MAC_ADDR,mlInfo.ap_mld_addr,6);
    check(mlDeliver(WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_ACK,replay,mac,sizeof(mac),encrypted)==1,"M1 elicits M2");
    struct wpa_eapol_ie_parse kde={0};const u8 *reply=last_eapol.data;
    check(last_eapol.length>=mlHeader && !wpa_parse_kde_ies(reply+mlHeader,last_eapol.length-mlHeader,&kde) &&
          kde.mac_addr && !memcmp(kde.mac_addr,wpa_driver_bigsurf_ops.get_mac_addr(instance),6) &&
          !kde.mlo_link[2] && kde.mlo_link[9] && kde.mlo_link_len[9]==7 &&
          !memcmp(kde.mlo_link[9]+1,mlInfo.links[9].addr,6),"M2 carries STA MLD MAC and requested partner KDE");
    const struct wpa_eapol_key *key=(const void *)(reply+4);
    check(!wpa_pmk_to_ptk(mlApPmk,sizeof(mlApPmk),"Pairwise key expansion",kde.mac_addr,mlInfo.ap_mld_addr,
                          key->key_nonce,mlNonce,&mlPtk,WPA_KEY_MGMT_SAE,WPA_CIPHER_CCMP,NULL,0,0),"derive AP PTK");
    u8 copy[768],mic[16];check(last_eapol.length<=sizeof(copy),"bounded M2");
    memcpy(copy,reply,last_eapol.length);memset(copy+mlMic,0,16);
    check(!wpa_eapol_key_mic(mlPtk.kck,mlPtk.kck_len,WPA_KEY_MGMT_SAE,RSN_HASH_NOT_SPECIFIED,0,
                             copy,last_eapol.length,mic) && !memcmp(mic,reply+mlMic,16),"M2 MIC authenticates both MLD addresses");
}
static unsigned mlThird(unsigned replay,int encrypted,unsigned partnerGeneration) {
    u8 ies[512],*p=mlKde(ies,RSN_KEY_DATA_MAC_ADDR,mlInfo.ap_mld_addr,6);
    if(mlScenario==ML_WRONG_AP_MLD)memcpy(ies+6,mlInfo.links[2].bssid,6);
    for(unsigned i=0;i<ARRAY_SIZE(mlIds);++i) {
        unsigned id=mlIds[i];
        if(i==0 || mlScenario!=ML_MISSING_LINK)p=mlLinkKde(p,id);
        if(i==0 || mlScenario!=ML_MISSING_GTK)p=mlGroupKdes(p,id,i?partnerGeneration:1);
    }
    if(mlScenario==ML_EXTRA_LINK){p=mlLinkKde(p,7);p=mlGroupKdes(p,7,1);}
    return mlDeliver(WPA_KEY_INFO_KEY_TYPE|WPA_KEY_INFO_INSTALL|WPA_KEY_INFO_ACK|WPA_KEY_INFO_MIC|
                     WPA_KEY_INFO_SECURE|WPA_KEY_INFO_ENCR_KEY_DATA,replay,ies,p-ies,encrypted);
}
static int mlHasKey(unsigned start,int id,unsigned index,unsigned generation) {
    for(unsigned i=start;i<mlInstalls;++i) {
        const struct BSMlKey *r=&mlInstalled[i];const struct BSSupplicantKey *k=&r->key;
        if(r->linkId!=id || k->index!=index || !k->action)continue;
        if(id<0)return !k->group && !memcmp(k->peer,mlInfo.ap_mld_addr,6) && !memcmp(k->material,mlPtk.tk,16);
        u8 material[16];memset(material,id+index+generation,16);
        return k->group && k->receivePn==(unsigned)(id+256*generation) && !memcmp(k->material,material,16);
    }
    return 0;
}
static void mlTestRsn(const struct wpa_driver_ops *ops) {
    check(!eloop_init(),"initialize RSN timers");mlStart(ops);
    check(!ops->set_supp_port(instance,1) && !last_port.authorized,"early SAE authorization waits for completion");
    mlFirst(1,0);
    check(!mlInstalls && !last_port.authorized,"M2 leaves port closed");
    unsigned replies=mlThird(2,0,1);
    if(mlScenario==ML_WRONG_AP_MLD || mlScenario==ML_MISSING_LINK || mlScenario==ML_MISSING_GTK) {
        check(!replies && mlDisconnects && !mlInstalls && !last_port.authorized,"inconsistent M3 refused before key installation");
    } else {
        check(replies==1 && mlState==WPA_COMPLETED && last_port.authorized && !mlDisconnects,"MLD handshake completes");
        const int beacon=mlScenario!=ML_NO_BEACON_PROTECTION;
        unsigned initial=1+2*(2+beacon),rotated=initial+2+beacon;
        check(mlInstalls==initial && mlHasKey(0,-1,0,0),"one MLD PTK and only accepted group owners reach IPC");
        for(unsigned i=0;i<ARRAY_SIZE(mlIds);++i)
            check(mlHasKey(0,mlIds[i],1,1) && mlHasKey(0,mlIds[i],4,1) && mlHasKey(0,mlIds[i],6,1)==beacon,
                  "group keys retain their affiliate, RSC/IPN and negotiated beacon-protection policy");
        check(!mlThird(2,1,1) && mlInstalls==initial,"same replay counter cannot install or acknowledge M3 twice");
        u8 group[128];u8 *end=mlGroupKdes(group,9,2);
        check(mlDeliver(WPA_KEY_INFO_ACK|WPA_KEY_INFO_SECURE|WPA_KEY_INFO_MIC|WPA_KEY_INFO_ENCR_KEY_DATA,
                        3,group,end-group,1)==1 && mlInstalls==rotated && mlState==WPA_COMPLETED &&
              mlHasKey(initial,9,1,2) && mlHasKey(initial,9,4,2) && mlHasKey(initial,9,6,2)==beacon,
              "partner-only group rekey preserves PTK and association-link keys");
        u8 previous[16];memcpy(previous,mlPtk.tk,16);mlFirst(4,1);
        check(mlThird(5,1,2)==1 && mlState==WPA_COMPLETED && mlInstalls==rotated+1 &&
              memcmp(previous,mlPtk.tk,16) && mlHasKey(rotated,-1,0,0),"PTK rekey replaces only the MLD owner");
    }
    if(mlScenario==ML_REKEY) {
        struct BSMlChange change={last_association.cookie,4,4,0,2,0};
        clear_queue();struct BSSupplicantEvent *event=&events[write_index++];
        event->kind=BS_SUPPLICANT_EVENT_LINK_REMOVED;event->flags=BIT(9);event->length=sizeof(change);
        memcpy(event->data,&change,sizeof(change));deliver();
        check(mlInfo.valid_links==4 && mlState==WPA_COMPLETED && last_port.authorized,
              "AP removal updates RSN while the survivor stays authorized");
        struct wpa_mlo_reconfig_info setup={0};setup.add_links=BIT(9);setup.add_link_freq[9]=2412;
        memcpy(setup.add_link_bssid[9],submitted_ml.links[9].bssid,6);
        check(!ops->setup_link_reconfig(instance,&setup),"hostap setup selector carries sparse ID, BSSID and association cookie");
        change.accepted=change.tidLinks=516;
        clear_queue();event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_LINK_SETUP;event->flags=BIT(9);event->frequency=2412;
        memcpy(event->data,&change,sizeof(change));
        u8 *body=event->data+sizeof(change);body[0]=1;body[1]=9;
        u8 *end=mlGroupKdes(body+5,9,3);body[4]=(u8)(end-(body+5));event->length=end-event->data;
        const unsigned before=mlInstalls;deliver();
        check(mlInfo.valid_links==516 && mlInstalls==before+3 && mlHasKey(before,9,1,3) &&
              mlHasKey(before,9,4,3) && mlHasKey(before,9,6,3) && last_port.authorized && !mlDisconnects,
              "protected setup installs only restored GTK, IGTK and BIGTK without a new PTK");
    }
    wpa_sm_deinit(mlSm);mlSm=NULL;eloop_destroy();
}
