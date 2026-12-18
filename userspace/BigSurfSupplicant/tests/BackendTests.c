/* SPDX-License-Identifier: BSD-3-Clause */
#include "utils/includes.h"
#include "utils/common.h"
#include "utils/eloop.h"
#include "drivers/driver.h"
#include "DriverConnection.h"
#include "MlScanInfo.h"
extern const struct wpa_driver_ops wpa_driver_bigsurf_ops;
static unsigned checks,closes,completed,aborted;
static eloop_timeout_handler timer;
static void *timer_context,*instance;
static struct BSSupplicantEvent events[8];
static unsigned read_index,write_index;
static int reentrant_close;
static unsigned auth_sent,auth_received,tx_statuses,auth_timeouts;
static int last_ack,last_auth_status,last_auth_type;
static struct BSSupplicantAuth last_auth;
static IOReturn auth_send_result;
static unsigned assoc_sent,assoc_received,assoc_rejected,disassociated;
static unsigned last_assoc_status;
static struct BSSupplicantAssociate last_association;
static int request_ies_pending;
static unsigned eapol_sent,eapol_received,eapol_statuses;
static int last_encrypted,eapol_ack;
static struct BSSupplicantEapol last_eapol;
static IOReturn eapol_send_result;
static struct BSSupplicantKey last_key;
static struct BSSupplicantPort last_port;
static IOReturn key_result,port_result;
static unsigned key_calls,port_calls;
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
extern int BSMccInterruptedKey(const struct BSSupplicantKey *,struct BSSupplicantEvent *,uint64_t *,unsigned);
static int mcc_bridge_scenario=-1;
#endif
static unsigned deauth_events,deauth_calls;
static unsigned missing_capability;
static uint64_t remote_generation;
static int expected_peer_loss=-1;
static unsigned peer_loss_events;
static int pmf_capability;
static int directed_capability=1;
static unsigned scan_requests;
static struct BSSupplicantScan last_scan;
static unsigned ml_capability,ml_probes,ml_association;
static struct BSMlSetup submitted_ml;
static int ml_keys;
#ifdef BIGSURF_ML_RSN_TEST
void BSMlRsnStart(const struct BSMlAssociationInfo *);
int BSMlRsnKey(const struct BSMlKey *);
int BSMlRsnEapol(const struct BSSupplicantEapol *);
int BSMlRsnPort(const struct BSSupplicantPort *);
void BSMlRsnFinish(void);
static void mlReceiveSae(const union wpa_event_data *data);
static void mlReceiveRsn(const union wpa_event_data *data);
static void mlRecordKey(const struct BSMlKey *request);
static void mlChanged(enum wpa_event_type,const union wpa_event_data *);
#endif
static unsigned ml_callbacks,ml_m1;
// hostapd wire layout for partner 9 declined with AP_UNABLE_TO_HANDLE_NEW_STA.
// The AID belongs only to the outer fixed response.
static u8 ml_req_ie[]={255,25,107,0,1,9,2,3,4,5,6,7,0,0,
    0,11,0x39,0,7,2,3,4,5,6,12,0x11,0};
static u8 ml_resp_ie[]={255,42,107,0x30,1,11,2,0,0,0,0,0x77,2,8,0,0,
    0,26,0xf9,9,20,2,3,4,5,6,0x99,100,0,0,0,0,0,0,0,0,0,0,1,8,0x31,4,17,0};
static struct BSSupplicantMlProbe last_ml;
static int recovery_capability;
static int thermal_capability=1,clock_failure;
static struct os_reltime test_time={100,0};
static unsigned interface_disabled,interface_enabled;
/* Terminal lease loss: INTERFACE_DISABLED delivered after the transport was
 * closed (counted apart from quiesced resets, which keep the transport). */
static unsigned terminal_disabled,transport_live;
static char last_log[256];
static unsigned logged_errors;
static unsigned management_sent,management_statuses,management_received,unprotected_received;
static struct BSSupplicantManagement last_management;
static IOReturn management_result;
/* Radio power boundary: the mock kernel stages one RADIO_OFF/ERROR/regulatory
 * event and epoch exactly as the production kernel publishes them. */
static int radio_capability;
static unsigned radio_calls,radio_status_calls;
static struct BSSupplicantRadio last_radio;
static IOReturn radio_result,radio_status_result;
static struct BSSupplicantRadioStatus radio_status_value;
static int radio_epoch; /* 0 none; 1 RADIO_OFF; 2 ERROR; 3 idle REGULATORY_LOSS */
static struct BSSupplicantDisconnected radio_loss;
static uint32_t radio_frequency;
static unsigned radio_event_flags;
static int radio_generation_step=1;
static void clear_queue(void);
/* #92 roaming: kernel capabilities, the last deauthentication request, the
 * LINK observation and the upstream events of the roaming scenario. */
static int roam_mode,roam_capability;
static struct BSSupplicantDeauthenticate last_deauth;
static struct BSSupplicantLink link_value;
static IOReturn link_result;
static unsigned roam_disconnects,roam_assoc,roam_auth,roam_rx_mgmt,roam_tx_status,roam_signal;
static int roam_reassoc,roam_auth_type,roam_signal_above,roam_signal_value;
static size_t roam_rx_length;
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
extern int BSRadioKernel(const struct BSSupplicantRadio *,const uint8_t *,uint32_t,unsigned,struct BSSupplicantEvent *,uint64_t *,struct BSSupplicantRadioStatus *);
extern void BSRadioKernelReset(void);
static int radio_bridge=-1;
static const uint8_t *radio_bridge_peer;
#endif
static const u8 rsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,2,0,0};
static void check(int ok,const char *label){++checks;if(!ok){fprintf(stderr,"FAIL %s\n",label);exit(1);}}
static int allocation_failure=-1;
static unsigned channel_sequence=1,channel_notifications;
void *os_zalloc(size_t size){
    if(allocation_failure==0)return NULL;
    if(allocation_failure>0)--allocation_failure;
    return calloc(1,size);
}
static unsigned service_visible_messages;
void wpa_msg(void *ctx,int level,const char *format,...){
    (void)ctx;(void)format;
    /* Production service uses -q: INFO messages never reach its output. */
    if(level>=MSG_WARNING)++service_visible_messages;
}
void wpa_printf(int level,const char *format,...){
    if(level<MSG_ERROR)return;
    va_list arguments;va_start(arguments,format);vsnprintf(last_log,sizeof(last_log),format,arguments);va_end(arguments);
    ++logged_errors;
}
int os_get_reltime(struct os_reltime *time){*time=test_time;return clock_failure;}
int eloop_register_timeout(unsigned int secs,unsigned int usecs,eloop_timeout_handler handler,void *context,void *user){
    (void)secs;(void)usecs;(void)user;timer=handler;timer_context=context;return 0;
}
int eloop_cancel_timeout(eloop_timeout_handler handler,void *context,void *user){
    (void)user;if(timer==handler && timer_context==context){timer=NULL;return 1;}return 0;
}
void wpa_supplicant_event(void *context,enum wpa_event_type kind,union wpa_event_data *data){
#ifdef BIGSURF_ML_RSN_TEST
    if(kind==EVENT_LINK_RECONFIG || kind==EVENT_SETUP_LINK_RECONFIG){mlChanged(kind,data);return;}
#endif
    (void)context;
    if(kind==EVENT_CHANNEL_LIST_CHANGED){check(data!=NULL,"regulatory notification has nl80211-shaped event data");++channel_notifications;return;}
    if(roam_mode) {
        if(kind==EVENT_DEAUTH || kind==EVENT_DISASSOC)++roam_disconnects;
        else if(kind==EVENT_ASSOC){++roam_assoc;roam_reassoc=data->assoc_info.reassoc;}
        else if(kind==EVENT_AUTH){++roam_auth;roam_auth_type=data->auth.auth_type;}
        else if(kind==EVENT_RX_MGMT){++roam_rx_mgmt;roam_rx_length=data->rx_mgmt.frame_len;}
        else if(kind==EVENT_TX_STATUS && data->tx_status.stype==13){++roam_tx_status;check(data->tx_status.ack,"action TX status reported");}
        else if(kind==EVENT_SIGNAL_CHANGE) {
            ++roam_signal;roam_signal_above=data->signal_change.above_threshold;roam_signal_value=data->signal_change.data.signal;
            check(data->signal_change.frequency==5180,"signal change names the link frequency");
        }
        return;
    }
    if(kind==EVENT_INTERFACE_DISABLED) {
        if(transport_live)++interface_disabled;else ++terminal_disabled;
        check(data==NULL,"reset disable has no invented peer data");
    }
    else if(kind==EVENT_INTERFACE_ENABLED){++interface_enabled;check(data==NULL,"reset enable does not publish authorization");}
    else if(kind==EVENT_SCAN_RESULTS){++completed;if(data->scan_info.aborted)++aborted;}
    else if(kind==EVENT_AUTH) {
#ifdef BIGSURF_ML_RSN_TEST
        if(ml_keys)mlReceiveSae(data);
#endif
        ++auth_received;last_auth_status=data->auth.status_code;last_auth_type=data->auth.auth_type;
        check(data->auth.frame_body_len>=6 && data->auth.ies_len==data->auth.frame_body_len-6,"auth body and opaque elements retained");
    } else if(kind==EVENT_TX_STATUS && data->tx_status.stype==13) {
        ++management_statuses;
        check(data->tx_status.type==0 && data->tx_status.data_len==28 && data->tx_status.data[0]==0xd0 &&
              data->tx_status.data[24]==8 && data->tx_status.data[26]==0x12 && data->tx_status.link_id==-1 &&
              data->tx_status.ack==1,"copied SA Query TX result retains body and actual ACK");
    } else if(kind==EVENT_RX_MGMT) {
        ++management_received;check(data->rx_mgmt.frame_len==28 && data->rx_mgmt.frame[24]==8 &&
            data->rx_mgmt.frame[26]==0x12 && data->rx_mgmt.freq==5180 && data->rx_mgmt.link_id==-1,"verified management frame delivered upstream");
    } else if(kind==EVENT_UNPROT_DEAUTH || kind==EVENT_UNPROT_DISASSOC) {
        ++unprotected_received;
        const u8 *sa=kind==EVENT_UNPROT_DEAUTH?data->unprot_deauth.sa:data->unprot_disassoc.sa;
        const u8 *da=kind==EVENT_UNPROT_DEAUTH?data->unprot_deauth.da:data->unprot_disassoc.da;
        const unsigned reason=kind==EVENT_UNPROT_DEAUTH?data->unprot_deauth.reason_code:data->unprot_disassoc.reason_code;
        check(reason==6 && !memcmp(sa,last_association.bssid,6) && !memcmp(da,"\2\3\4\5\6\7",6),
              "unprotected peer disconnect is SA Query input with original addresses/reason");
    } else if(kind==EVENT_TX_STATUS) {
        ++tx_statuses;last_ack=data->tx_status.ack;
        check(data->tx_status.type==0 && data->tx_status.stype==11 && data->tx_status.data_len>=30 &&
              data->tx_status.data[0]==0xb0 && data->tx_status.link_id==(ml_association?2:-1),"real management TX result");
    } else if(kind==EVENT_AUTH_TIMED_OUT)++auth_timeouts;
    else if(kind==EVENT_ASSOC) {
        if(ml_association) {
            struct driver_sta_mlo_info info;
            check(data->assoc_info.assoc_link_id==2 && !wpa_driver_bigsurf_ops.get_sta_mlo_info(instance,&info) &&
                  info.req_links==516 && info.valid_links==(ml_keys?516:4) && info.assoc_link_id==2 && info.default_map &&
                  !memcmp(info.ap_mld_addr,submitted_ml.ap.address,6) && info.links[9].freq==2412 &&
                  info.links[9].bssid[5]==0x99 && memcmp(info.links[2].addr,info.links[9].addr,6),
                  "synchronous ML snapshot retains the requested and accepted affiliates at EVENT_ASSOC");
            check(data->assoc_info.resp_ies_len==4+sizeof(ml_resp_ie) &&
                  !memcmp(data->assoc_info.resp_ies+4,ml_resp_ie,sizeof(ml_resp_ie)) &&
                  data->assoc_info.req_ies_len==9+last_association.ieLength+sizeof(ml_req_ie) &&
                  !memcmp(data->assoc_info.req_ies+9+last_association.ieLength,ml_req_ie,sizeof(ml_req_ie)),
                  "ML association event keeps both IE images");
            ++ml_callbacks;
        }
        ++assoc_received;u8 bssid[6],ssid[32];
        check(!data->assoc_info.authorized && data->assoc_info.freq==5180,"association never implies port authorization");
        check(wpa_driver_bigsurf_ops.get_bssid(instance,bssid)==0 && !memcmp(bssid,last_association.bssid,6) &&
              wpa_driver_bigsurf_ops.get_ssid(instance,ssid)==3 && !memcmp(ssid,"AP1",3),"identity available during association callback");
        check(data->assoc_info.req_ies_len==last_association.ieLength+9+(ml_association?sizeof(ml_req_ie):0) && !memcmp(data->assoc_info.req_ies+9,last_association.ies,last_association.ieLength) &&
              data->assoc_info.req_ies[0]==0 && data->assoc_info.req_ies[5]==1,"full transmitted SSID/rates/RSN IEs retained in association event");
    } else if(kind==EVENT_ASSOC_REJECT){++assoc_rejected;last_assoc_status=data->assoc_reject.status_code;}
    else if((kind==EVENT_DEAUTH || kind==EVENT_DISASSOC) && expected_peer_loss>=0) {
        ++peer_loss_events;
        const u8 *addr=kind==EVENT_DEAUTH?data->deauth_info.addr:data->disassoc_info.addr;
        const unsigned reason=kind==EVENT_DEAUTH?data->deauth_info.reason_code:data->disassoc_info.reason_code;
        const int local=kind==EVENT_DEAUTH?data->deauth_info.locally_generated:data->disassoc_info.locally_generated;
        check(kind==(expected_peer_loss==1?EVENT_DISASSOC:EVENT_DEAUTH) &&
              reason==(expected_peer_loss==BS_SUPPLICANT_LOSS_LOCAL_REGULATORY?BS_SUPPLICANT_REGULATORY_REASON:expected_peer_loss==2?4U:3U) &&
              local==(expected_peer_loss==2 || expected_peer_loss==BS_SUPPLICANT_LOSS_LOCAL_REGULATORY) &&
              addr && !memcmp(addr,"\2\24\25\26\27\30",6),"peer event preserves kind/reason/origin/address");
    }
    else if(kind==EVENT_DISASSOC){++disassociated;check(data->disassoc_info.locally_generated,"transport loss reports local disassociation");}
    else if(kind==EVENT_DEAUTH){++deauth_events;check(data->deauth_info.locally_generated && data->deauth_info.reason_code==3,"local deauthentication reason delivered");}
    else if(kind==EVENT_EAPOL_RX) {
        ++eapol_received;last_encrypted=data->eapol_rx.encrypted;
#ifdef BIGSURF_ML_RSN_TEST
        if(ml_keys){mlReceiveRsn(data);return;}
#endif
        if(ml_association) {
            check(data->eapol_rx.link_id==2 && !memcmp(data->eapol_rx.src,submitted_ml.ap.address,6) &&
                  data->eapol_rx.data_len==99 && WPA_GET_BE16(data->eapol_rx.data+5)==0x008a,
                  "unprotected pairwise M1 enters hostap on the association link with AP MLD source");
            ++ml_m1;return;
        }
        check(data->eapol_rx.data_len==8 && data->eapol_rx.data[4]==0x11 && data->eapol_rx.link_id==-1,"EAPOL payload and link retained");
    } else if(kind==EVENT_EAPOL_TX_STATUS) {
        ++eapol_statuses;eapol_ack=data->eapol_tx_status.ack;
        if(ml_keys) {
            check(eapol_ack && data->eapol_tx_status.link_id==2 &&
                  !memcmp(data->eapol_tx_status.dst,last_eapol.destination,6),
                  "MLD EAPOL completion retains destination and association link");
            return;
        }
        check(data->eapol_tx_status.data_len==8 && data->eapol_tx_status.data[4]==0x11 &&
              !memcmp(data->eapol_tx_status.dst,last_eapol.destination,6) && data->eapol_tx_status.link_id==-1,"copied EAPOL TX payload and destination retained");
    } else check(0,"unexpected event");
    if(reentrant_close){wpa_driver_bigsurf_ops.deinit(instance);instance=NULL;
        if(expected_peer_loss>=0)check(!memcmp(kind==EVENT_DEAUTH?data->deauth_info.addr:data->disassoc_info.addr,
                                              "\2\24\25\26\27\30",6),"peer event address survives callback deinit");
        if(kind==EVENT_ASSOC)check(!memcmp(data->assoc_info.req_ies+9,rsn,sizeof(rsn)),"association IEs remain valid after callback deinitializes driver");
        if(kind==EVENT_EAPOL_TX_STATUS)check(data->eapol_tx_status.data[4]==0x11,"EAPOL TX callback data survives deinit");
        if(kind==EVENT_EAPOL_RX)check(data->eapol_rx.data[4]==0x11,"EAPOL RX callback data survives deinit");}
}
IOReturn BSDriverOpen(struct BSDriverConnection *connection){
    memset(connection,0,sizeof(*connection));connection->connection=1;
    connection->status.capabilities=BS_SUPPLICANT_CAP_SCAN|BS_SUPPLICANT_CAP_AUTH_FRAMES|BS_SUPPLICANT_CAP_ASSOCIATION|BS_SUPPLICANT_CAP_EAPOL|BS_SUPPLICANT_CAP_CCMP_KEYS|BS_SUPPLICANT_CAP_PORT|BS_SUPPLICANT_CAP_DEAUTHENTICATE;
    connection->status.capabilities&=~missing_capability;
    if(pmf_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_PMF;
    if(directed_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_SCAN_REQUEST;
    if(recovery_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_RECOVERY;
    if(thermal_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_THERMAL_RECOVERY;
    if(radio_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_RADIO_POWER;
    if(ml_keys)connection->status.capabilities|=BS_SUPPLICANT_CAP_ML_KEYS|BS_SUPPLICANT_CAP_ML_RECONFIG;
    if(ml_association)connection->status.capabilities|=BS_SUPPLICANT_CAP_ML_ASSOC;
    if(ml_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_ML_DISCOVERY|BS_SUPPLICANT_CAP_BSS_SELECTION;
    if(roam_capability)connection->status.capabilities|=BS_SUPPLICANT_CAP_BSS_SELECTION|BS_SUPPLICANT_CAP_ROAM|BS_SUPPLICANT_CAP_FAST_TRANSITION|BS_SUPPLICANT_CAP_ACTION_FRAMES;
    connection->status.generation=7;transport_live=1;
    memcpy(connection->identity.address,"\2\3\4\5\6\7",6);
    if(ml_keys)connection->identity.address[5]=0x42;
    strcpy(connection->identity.interfaceName,"en7");return 0;
}
void BSDriverClose(struct BSDriverConnection *connection){if(connection->connection){++closes;transport_live=0;}connection->connection=0;}
IOReturn BSDriverBind(struct BSDriverConnection *connection){(void)connection;return 0;}
IOReturn BSDriverRefresh(struct BSDriverConnection *connection){
    if(remote_generation){connection->status.generation=remote_generation;connection->status.bound=1;connection->status.authorized=0;}
    return 0;
}
IOReturn BSDriverChannels(struct BSDriverConnection *connection,struct BSSupplicantChannels *out) {
    (void)connection;memset(out,0,sizeof(*out));out->version=BS_SUPPLICANT_ABI_VERSION;out->size=sizeof(*out);
    out->count=4;out->sequence=channel_sequence;
    out->channels[0]=(struct BSSupplicantChannel){2412,1,0};
    out->channels[1]=(struct BSSupplicantChannel){5180,36,0};
    out->channels[2]=(struct BSSupplicantChannel){5280,56,BS_SUPPLICANT_CHANNEL_NO_IR|BS_SUPPLICANT_CHANNEL_RADAR};
    out->channels[3]=(struct BSSupplicantChannel){5300,60,BS_SUPPLICANT_CHANNEL_DISABLED};
    out->rateCount2G=out->rateCount5G=1;out->rates2G[0]=10;out->rates5G[0]=60;return 0;
}
IOReturn BSDriverScan(struct BSDriverConnection *connection){(void)connection;return 0;}
IOReturn BSDriverMlProbe(struct BSDriverConnection *c,const struct BSSupplicantMlProbe *p) {
    check(p->scan.lease.generation==c->status.generation,"directed probe uses active lease");
    last_ml=*p;++ml_probes;return kIOReturnSuccess;
}
IOReturn BSDriverScanRequest(struct BSDriverConnection *connection,const struct BSSupplicantScan *request) {
    check(request->lease.generation==connection->status.generation,"scan generation retained");
    last_scan=*request;++scan_requests;return 0;
}
IOReturn BSDriverManagement(struct BSDriverConnection *connection,const struct BSSupplicantManagement *request) {
    check(request->lease.generation==connection->status.generation,"management TX generation retained");
    last_management=*request;++management_sent;return management_result;
}
IOReturn BSDriverAuthenticate(struct BSDriverConnection *connection,const struct BSSupplicantAuth *auth){
    check(auth->lease.generation==connection->status.generation && auth->lease.size==sizeof(auth->lease),"auth retains originating generation");
    last_auth=*auth;++auth_sent;return auth_send_result;
}
IOReturn BSDriverAssociate(struct BSDriverConnection *connection,const struct BSSupplicantAssociate *association){
    check(association->lease.generation==connection->status.generation,"association originating generation retained");
    last_association=*association;++assoc_sent;request_ies_pending=1;return 0;
}
IOReturn BSDriverMlAuth(struct BSDriverConnection *c,const struct BSSupplicantAuth *auth,const struct BSMlPeer *ap) {
    check(ap->id==2 && ap->address[5]==0x77,"ML auth names the scan MLD and association link");
    return BSDriverAuthenticate(c,auth);
}
IOReturn BSDriverMlAssociate(struct BSDriverConnection *c,const struct BSSupplicantAssociate *a,const struct BSMlSetup *setup,uint16_t *refused) {
    *refused=0;submitted_ml=*setup;
    return BSDriverAssociate(c,a);
}
IOReturn BSDriverMlInfo(struct BSDriverConnection *c,const struct BSMlQuery *q,struct BSMlAssociationInfo *info) {
    check(q->cookie==last_association.cookie && q->lease.generation==c->status.generation,"query matches the accepted attempt");
    memset(info,0,sizeof(*info));info->query=*q;info->ap=submitted_ml.ap;info->requested=submitted_ml.requested;
    info->accepted=ml_keys?info->requested:4;info->defaultMap=1;info->tidLinks=info->accepted;info->aid=7;
    memcpy(info->localMld,c->identity.address,6);
    for(unsigned i=0;i<BS_ML_LINKS;++i)if(info->requested&(1U<<i)) {
        memcpy(info->links[i].local,c->identity.address,6);info->links[i].local[5]^=(i^2);
        memcpy(info->links[i].bssid,submitted_ml.links[i].bssid,6);info->links[i].frequency=submitted_ml.links[i].frequency;
    }
#ifdef BIGSURF_ML_RSN_TEST
    BSMlRsnStart(info);
#endif
    return 0;
}
IOReturn BSDriverEapol(struct BSDriverConnection *connection,const struct BSSupplicantEapol *eapol) {
    check(eapol->lease.generation==connection->status.generation,"EAPOL generation retained");
    last_eapol=*eapol;++eapol_sent;
#ifdef BIGSURF_ML_RSN_TEST
    if(BSMlRsnEapol(eapol))return kIOReturnNotReady;
#endif
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
    if(mcc_bridge_scenario==4) {
        struct BSSupplicantKey selected={0};memcpy(selected.peer,eapol->destination,6);clear_queue();
        check(BSMccInterruptedKey(&selected,&events[0],&remote_generation,4)==0 && remote_generation==connection->status.generation,
              "production EAPOL wait completes across a CHUB in the same epoch");
        remote_generation=0;return kIOReturnSuccess;
    }
#endif
    return eapol_send_result;
}
IOReturn BSDriverMlRestore(struct BSDriverConnection *connection,const struct BSMlRestore *request)
{
    return ml_keys && request->query.cookie==last_association.cookie &&
        request->query.lease.generation==connection->status.generation && request->linkId==9 &&
        request->frequency==submitted_ml.links[9].frequency &&
        !memcmp(request->bssid,submitted_ml.links[9].bssid,6)?kIOReturnSuccess:kIOReturnBadArgument;
}
IOReturn BSDriverMlKey(struct BSDriverConnection *connection,const struct BSMlKey *request) {
    check(ml_keys && request->cookie==last_association.cookie &&
          request->key.lease.generation==connection->status.generation && !request->reserved,
          "scoped key mutation retains its association and lease");
#ifdef BIGSURF_ML_RSN_TEST
    if(BSMlRsnKey(request))return kIOReturnNotReady;
    mlRecordKey(request);
#endif
    ++key_calls;return key_result;
}
IOReturn BSDriverKey(struct BSDriverConnection *connection,const struct BSSupplicantKey *key) {
    check(key->lease.generation==connection->status.generation,"key retains originating generation");
    last_key=*key;++key_calls;
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
    if(mcc_bridge_scenario>=0) {
        /* Exact kernel key call, then its post-return watchdog. Only an epoch
         * the kernel actually published is staged for this backend. */
        clear_queue();
        const int result=BSMccInterruptedKey(key,&events[0],&remote_generation,(unsigned)mcc_bridge_scenario);
        check((result!=0)==(mcc_bridge_scenario==3),"only invalid policy cancels the kernel key operation");
        if(remote_generation!=connection->status.generation)write_index=1;else remote_generation=0;
        return result?kIOReturnNotReady:kIOReturnSuccess;
    }
#endif
    return key_result;
}
IOReturn BSDriverPort(struct BSDriverConnection *connection,const struct BSSupplicantPort *portRequest) {
    check(portRequest->lease.generation==connection->status.generation,"port retains originating generation");
#ifdef BIGSURF_ML_RSN_TEST
    if(BSMlRsnPort(portRequest))return kIOReturnNotReady;
#endif
    last_port=*portRequest;++port_calls;return port_result;
}
IOReturn BSDriverReadEvent(struct BSDriverConnection *connection,struct BSSupplicantEvent *event){
    if(remote_generation && remote_generation!=connection->status.generation){BSDriverRefresh(connection);return kIOReturnNotPermitted;}
    if(request_ies_pending) {
        memset(event,0,sizeof(*event));event->kind=BS_SUPPLICANT_EVENT_ASSOC_REQUEST_IES;
        event->link=ml_association?3:0;event->frequency=5180;event->length=9+last_association.ieLength;
        const u8 prefix[]={0,3,'A','P','1',1,2,0x8c,0x98};memcpy(event->data,prefix,sizeof(prefix));
        memcpy(event->data+9,last_association.ies,last_association.ieLength);
        if(ml_association){memcpy(event->data+event->length,ml_req_ie,sizeof(ml_req_ie));event->length+=sizeof(ml_req_ie);}
        request_ies_pending=0;return 0;
    }
    (void)connection;if(read_index==write_index)return kIOReturnNotReady;
    *event=events[read_index++];
    if(ml_association && BSLinkScopedEvent(event->kind))event->link=3;
    return 0;
}
IOReturn BSDriverDeauthenticate(struct BSDriverConnection *connection,const struct BSSupplicantDeauthenticate *deauth) {
    check(deauth->lease.generation==connection->status.generation,"local disconnect binds original generation");++deauth_calls;last_deauth=*deauth;
    ++connection->status.generation;read_index=0;write_index=1;memset(events,0,sizeof(events));
    request_ies_pending=0;events[0].kind=BS_SUPPLICANT_EVENT_STATE;return 0;
}
static int refuse_roam;
IOReturn BSDriverRoam(struct BSDriverConnection *connection,const struct BSSupplicantRoam *request) {
    check(request->frequency==5180 && request->ssidLength==3 && !memcmp(request->ssid,"AP1",3) &&
          memcmp(request->bssid,request->leave.peer,6),"checked roam identifies its new BSS");
    if(refuse_roam)return kIOReturnNotFound;
    return BSDriverDeauthenticate(connection,&request->leave);
}

IOReturn BSDriverRadio(struct BSDriverConnection *connection,const struct BSSupplicantRadio *radio) {
    check(radio->lease.generation==connection->status.generation && radio->lease.size==sizeof(radio->lease) &&
          radio->lease.version==BS_SUPPLICANT_ABI_VERSION && !radio->reserved && radio->intent<=1,"radio request bound to current lease");
    check(connection->status.capabilities&BS_SUPPLICANT_CAP_RADIO_POWER,"radio request only with kernel capability");
    last_radio=*radio;++radio_calls;connection->status.bound=1;connection->status.authorized=0; /* production refresh */
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
    if(radio_bridge>=0) {
        struct BSSupplicantEvent event;uint64_t generation=0;struct BSSupplicantRadioStatus status;
        const int result=BSRadioKernel(radio,radio_bridge_peer,5180,(unsigned)radio_bridge,&event,&generation,&status);
        if(result>=100)return kIOReturnNotPermitted;
        clear_queue();if(generation!=connection->status.generation){events[0]=event;write_index=1;}
        connection->status.generation=generation;radio_status_value=status;
        return result?kIOReturnIOError:kIOReturnSuccess;
    }
#endif
    if(radio_epoch) {
        clear_queue();connection->status.generation+=radio_generation_step;
        struct BSSupplicantEvent *event=&events[write_index++];event->flags=radio_event_flags;
        if(radio_epoch==2)event->kind=BS_SUPPLICANT_EVENT_ERROR;
        else {
            struct BSSupplicantDisconnected loss=radio_loss;
            event->kind=radio_epoch==1?BS_SUPPLICANT_EVENT_RADIO_OFF:BS_SUPPLICANT_EVENT_REGULATORY_LOSS;
            event->length=sizeof(loss);event->frequency=radio_frequency;
            if(radio_epoch==3){memset(&loss,0,sizeof(loss));loss.source=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;loss.reason=BS_SUPPLICANT_REGULATORY_REASON;}
            loss.previousGeneration=radio->lease.generation;memcpy(event->data,&loss,sizeof(loss));
        }
    }
    return radio_result;
}
IOReturn BSDriverRadioStatus(struct BSDriverConnection *connection,struct BSSupplicantRadioStatus *status) {
    ++radio_status_calls;check(connection->connection!=0,"radio status needs only an open connection");
    *status=radio_status_value;if(!status->generation)status->generation=connection->status.generation;
    return radio_status_result;
}
IOReturn BSDriverLink(struct BSDriverConnection *connection,struct BSSupplicantLink *link) {
    check(connection->connection!=0,"link observation needs an open connection");*link=link_value;return link_result;
}
static void radio_reset(void) {
    radio_result=radio_status_result=0;radio_epoch=0;radio_frequency=0;radio_event_flags=0;radio_generation_step=1;
    memset(&radio_loss,0,sizeof(radio_loss));radio_loss.source=BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF;radio_loss.reason=BS_SUPPLICANT_RADIO_OFF_REASON;
    memset(&radio_status_value,0,sizeof(radio_status_value));radio_status_value.version=BS_SUPPLICANT_ABI_VERSION;
    radio_status_value.size=sizeof(radio_status_value);radio_status_value.intent=BS_SUPPLICANT_RADIO_INTENT_ON;
    radio_status_value.state=BS_SUPPLICANT_RADIO_STATE_ON;radio_status_value.bound=1;
}
static void deliver(void){eloop_timeout_handler call=timer;void *context=timer_context;check(call!=NULL,"poll scheduled");timer=NULL;call(context,NULL);}
/* After a terminal fault exactly one deferred poll reports the interface
 * disabled upstream (no peer data, transport already closed), then polling
 * stops for good. */
static int terminal_settled(void){
#if defined(BIGSURF_TEST_LEGACY_BACKEND) || defined(BIGSURF_TEST_PRE_RADIO_BACKEND) || defined(BIGSURF_TEST_PRE_TERMINAL_BACKEND)
    return !timer; /* older backends stop polling silently after a fault */
#endif
    if(!timer)return 0;
    const unsigned before=terminal_disabled,resets=interface_disabled;deliver();
    return terminal_disabled==before+1 && interface_disabled==resets && !timer;
}
static void clear_queue(void){read_index=write_index=0;memset(events,0,sizeof(events));}
static struct BSSupplicantEvent *frame(unsigned subtype){
    struct BSSupplicantEvent *event=&events[write_index++];
    event->kind=BS_SUPPLICANT_EVENT_SCAN_FRAME;event->frequency=5180;event->signalDbm=-48;
    event->length=41;event->data[0]=subtype;memcpy(event->data+16,"\2\3\4\5\6\7",6);
    event->data[32]=100;event->data[34]=0x11;event->data[36]=0;event->data[37]=3;
    memcpy(event->data+38,"AP1",3);return event;
}
static void done(unsigned drops){events[write_index].kind=BS_SUPPLICANT_EVENT_SCAN_DONE;events[write_index++].flags=drops;}
static void tx_done(uint64_t cookie,int ack){
    struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_AUTH_TX;
    event->length=sizeof(struct BSSupplicantTxResult);event->flags=ack;
    struct BSSupplicantTxResult result={cookie};memcpy(event->data,&result,sizeof(result));
}
static void auth_reply(unsigned algorithm,unsigned transaction,unsigned status){
    struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_AUTH_FRAME;
    event->length=36;event->frequency=5180;event->data[0]=0xb0;
    memcpy(event->data+4,"\2\3\4\5\6\7",6);memcpy(event->data+10,last_auth.bssid,6);memcpy(event->data+16,last_auth.bssid,6);
    WPA_PUT_LE16(event->data+24,algorithm);WPA_PUT_LE16(event->data+26,transaction);WPA_PUT_LE16(event->data+28,status);
    memcpy(event->data+30,"opaque",6);
}
static void assoc_reply(unsigned status){
    struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_ASSOC_FRAME;
    event->frequency=5180;event->length=34;event->data[0]=0x10;
    memcpy(event->data+4,"\2\3\4\5\6\7",6);memcpy(event->data+10,last_association.bssid,6);memcpy(event->data+16,last_association.bssid,6);
    WPA_PUT_LE16(event->data+24,0x431);WPA_PUT_LE16(event->data+26,status);WPA_PUT_LE16(event->data+28,0xc007);
    event->data[30]=1;event->data[31]=2;event->data[32]=0x8c;event->data[33]=0x98;
}
static void assoc_tx_done(uint64_t cookie,int ack){tx_done(cookie,ack);events[write_index-1].kind=BS_SUPPLICANT_EVENT_ASSOC_TX;}
static void eapol_tx_done(uint64_t cookie,int ack){tx_done(cookie,ack);events[write_index-1].kind=BS_SUPPLICANT_EVENT_EAPOL_TX;}
static void eapol_rx(int encrypted) {
    struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_EAPOL_RX;
    event->frequency=5180;event->length=16;event->flags=encrypted;memcpy(event->data,last_association.bssid,6);
    const u8 payload[]={2,3,0,4,0x11,0x22,0x33,0x44};memcpy(event->data+8,payload,sizeof(payload));
}
static void release_results(struct wpa_scan_results *results){for(size_t i=0;i<results->num;++i)free(results->res[i]);free(results->res);free(results);}
static void roaming(const struct wpa_driver_ops *ops) {
    /* The radio bridge cases leave the kernel fixture's status behind. */
    radio_reset();roam_mode=roam_capability=1;pmf_capability=0;clear_queue();
    instance=ops->init(NULL,"en7");check(instance!=NULL,"roaming backend opens");
    struct wpa_driver_capa capa;check(ops->get_capa(instance,&capa)==0 && (capa.key_mgmt&WPA_DRIVER_CAPA_KEY_MGMT_FT) &&
        (capa.key_mgmt&WPA_DRIVER_CAPA_KEY_MGMT_FT_PSK) && !(capa.key_mgmt&WPA_DRIVER_CAPA_KEY_MGMT_FT_SAE) &&
        (capa.rrm_flags&WPA_DRIVER_FLAGS_SUPPORT_RRM),"FT-PSK/FT-802.1X and RRM follow the kernel capabilities; FT-SAE needs PMF");
    check(capa.extended_capa_len>=3 && (capa.extended_capa[2]&capa.extended_capa_mask[2]&0x40),
          "hostap advertises station support for multiple BSSID profiles");
    static const u8 first[6]={2,0,0,0,0,1},second[6]={2,0,0,0,0,2},third[6]={2,0,0,0,0,3},own[6]={2,3,4,5,6,7},ssid[3]={'A','P','1'};
    struct wpa_driver_auth_params auth;memset(&auth,0,sizeof(auth));
    auth.bssid=first;auth.ssid=ssid;auth.ssid_len=3;auth.freq=5180;auth.auth_alg=WPA_AUTH_ALG_OPEN;
    struct wpa_driver_associate_params association;memset(&association,0,sizeof(association));
    association.bssid=first;association.ssid=ssid;association.ssid_len=3;association.freq.freq=5180;
    association.wpa_proto=WPA_PROTO_RSN;association.pairwise_suite=association.group_suite=WPA_CIPHER_CCMP;
    association.key_mgmt_suite=WPA_KEY_MGMT_PSK;association.wpa_ie=rsn;association.wpa_ie_len=sizeof(rsn);
    // The first BSS.
    check(ops->authenticate(instance,&auth)==0,"first BSS authenticates");clear_queue();auth_reply(0,2,0);deliver();
    check(ops->associate(instance,&association)==0,"first association queued");
    clear_queue();tx_done(last_auth.cookie,1);deliver();clear_queue();deliver();
    check(!last_association.flags && !memcmp(last_association.bssid,first,6),"first association is a plain Association Request");
    clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(last_association.cookie,1);deliver();
    check(roam_assoc==1 && !roam_reassoc && ops->set_supp_port(instance,1)==0,"first BSS associated and authorized");
    // wpa_clear_keys names the next BSS before authenticating with it.
    struct wpa_driver_set_key_params key;memset(&key,0,sizeof(key));
    key.ifname="en7";key.alg=WPA_ALG_NONE;key.addr=second;key.key_flag=KEY_FLAG_PAIRWISE;key.link_id=-1;
    const unsigned keys=key_calls;check(ops->set_key(instance,&key)==0 && key_calls==keys,"no key exists for a BSS without a station");
    // Roam: authentication with another BSS of the ESS while associated.
    const unsigned deauths=deauth_calls,auths=auth_sent;auth.bssid=second;
    refuse_roam=1;
    check(ops->authenticate(instance,&auth)<0 && deauth_calls==deauths && auth_sent==auths,
          "unavailable target preserves the current association and lease");
    refuse_roam=0;
    check(ops->authenticate(instance,&auth)==0,"authentication with another BSS while associated is a roam");
    check(deauth_calls==deauths+1 && last_deauth.flags==BS_SUPPLICANT_DEAUTH_ROAM && !memcmp(last_deauth.peer,first,6) &&
          last_deauth.reason==WLAN_REASON_UNSPECIFIED,"the old association ends as a roam teardown (no frame, link held)");
    check(auth_sent==auths+1 && !memcmp(last_auth.bssid,second,6) && last_auth.lease.generation==8,"new authentication on the next epoch");
    clear_queue();auth_reply(0,2,0);deliver();check(!roam_disconnects && roam_auth==2,"no disconnect reported upstream for the roam");
    association.bssid=second;association.prev_bssid=first;
    check(ops->associate(instance,&association)==0,"reassociation queued");
    clear_queue();tx_done(last_auth.cookie,1);deliver();clear_queue();deliver();
    check(last_association.flags==BS_SUPPLICANT_ASSOC_REASSOCIATE && !memcmp(last_association.bssid,second,6),
          "prev_bssid of the left BSS selects a Reassociation Request");
    clear_queue();assoc_reply(0);deliver();check(roam_assoc==1,"an Association Response does not answer a reassociation");
    clear_queue();assoc_reply(0);events[0].data[0]=0x30;deliver();
    check(roam_assoc==2 && roam_reassoc,"Reassociation Response reported as a reassociation");
    clear_queue();assoc_tx_done(last_association.cookie,1);deliver();check(ops->set_supp_port(instance,1)==0,"next BSS authorized");
    // 802.11v/k actions without PMF: plain TX and RX.
    static const u8 btm[]={10,8,1,0,0,2,0,0,0,0,3},publicAction[]={4,10},saQuery[]={8,0,1,2};
    check(ops->send_action(instance,5180,0,second,own,second,btm,sizeof(btm),0,-1)==0 && last_management.length==24+sizeof(btm) &&
          last_management.frame[0]==0xd0 && !memcmp(last_management.frame+24,btm,sizeof(btm)),"BTM response goes to the kernel");
    check(ops->send_action(instance,5180,0,second,own,second,publicAction,sizeof(publicAction),0,-1)<0,"public actions are not offered");
    check(ops->send_action(instance,5180,0,second,own,second,saQuery,sizeof(saQuery),0,-1)<0,"SA Query needs PMF");
    check(ops->send_action(instance,5180,0,first,own,first,btm,sizeof(btm),0,-1)<0,"actions go to the associated AP only");
    clear_queue();tx_done(last_management.cookie,1);events[0].kind=BS_SUPPLICANT_EVENT_MGMT_TX;deliver();
    check(roam_tx_status==1,"action TX completion reported");
    clear_queue();{
        struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_MGMT_RX;event->frequency=5180;event->length=31;
        event->data[0]=0xd0;memcpy(event->data+4,own,6);memcpy(event->data+10,second,6);memcpy(event->data+16,second,6);
        event->data[24]=10;event->data[25]=7;event->data[26]=1;
    }
    deliver();check(roam_rx_mgmt==1 && roam_rx_length==31,"plain BTM request reaches upstream");
    // 802.11r over the air: FT authentication, then the FT reassociation.
    static const u8 mde[]={54,3,0x12,0x34,1};
    static const u8 ftRsn[]={48,20,1,0,0,15,172,4,1,0,0,15,172,4,1,0,0,15,172,4,0,0,54,3,0x12,0x34,1};
    auth.bssid=third;auth.auth_alg=WPA_AUTH_ALG_FT;auth.ie=mde;auth.ie_len=sizeof(mde);
    check(ops->authenticate(instance,&auth)==0 && WPA_GET_LE16(last_auth.frame+24)==2 && WPA_GET_LE16(last_auth.frame+26)==1 &&
          last_auth.length==30+sizeof(mde) && !memcmp(last_auth.frame+30,mde,sizeof(mde)) && !memcmp(last_deauth.peer,second,6),
          "FT authentication (algorithm 2, transaction 1) with the FT elements after the roam teardown");
    clear_queue();auth_reply(2,2,0);deliver();check(roam_auth==3 && roam_auth_type==2,"FT authentication response reported");
    association.bssid=third;association.prev_bssid=second;association.wpa_ie=ftRsn;association.wpa_ie_len=sizeof(ftRsn);
    association.key_mgmt_suite=WPA_KEY_MGMT_FT_SAE;check(ops->associate(instance,&association)<0,"FT-SAE requires PMF");
    association.key_mgmt_suite=WPA_KEY_MGMT_FT_PSK;check(ops->associate(instance,&association)==0,"FT-PSK reassociation queued");
    clear_queue();tx_done(last_auth.cookie,1);deliver();clear_queue();deliver();
    check(last_association.flags==BS_SUPPLICANT_ASSOC_REASSOCIATE && last_association.security==BS_SUPPLICANT_SECURITY_RSN_CCMP &&
          last_association.ieLength==sizeof(ftRsn),"FT-PSK reassociation carries the FT elements");
    clear_queue();assoc_reply(0);events[0].data[0]=0x30;deliver();check(roam_assoc==3 && roam_reassoc,"FT reassociation completed");
    // CQM over the kernel's beacon average (mac80211 software CQM).
    link_value.version=BS_SUPPLICANT_ABI_VERSION;link_value.size=sizeof(link_value);link_value.generation=10;
    link_value.associated=1;link_value.frequency=5180;link_value.beacons=12;link_value.signalDbm=-60;memcpy(link_value.bssid,third,6);
    struct wpa_signal_info info;check(ops->signal_poll(instance,&info)==0 && info.data.signal==-60 && info.frequency==5180,"signal_poll reads the beacon average");
    memcpy(link_value.bssid,first,6);check(ops->signal_poll(instance,&info)<0,"an observation of another BSS is refused");memcpy(link_value.bssid,third,6);
    check(ops->signal_monitor(instance,5,1)<0,"positive threshold refused");
    check(ops->signal_monitor(instance,-70,4)==0 && timer!=NULL,"threshold arms the once-a-second check");
    deliver();check(roam_signal==1 && roam_signal_above==1 && roam_signal_value==-60,"first reading above the threshold");
    deliver();check(roam_signal==1,"steady signal reports nothing");
    link_value.signalDbm=-72;deliver();check(roam_signal==2 && !roam_signal_above && roam_signal_value==-72,"crossing below reported");
    link_value.signalDbm=-75;deliver();check(roam_signal==2,"within hysteresis below the last event");
    link_value.signalDbm=-80;deliver();check(roam_signal==3 && !roam_signal_above,"a further drop beyond the hysteresis reported again");
    link_value.signalDbm=0;deliver();check(roam_signal==3,"no average yet reports nothing");
    link_value.signalDbm=-60;deliver();check(roam_signal==4 && roam_signal_above,"recovery above the threshold reported");
    check(ops->signal_monitor(instance,0,0)==0 && timer==NULL,"threshold 0 stops the check");
    // SELECT_NETWORK deauthenticates the old profile before its first auth.
    auth.bssid=first;auth.ssid=(const u8 *)"AP2";auth.auth_alg=WPA_AUTH_ALG_OPEN;
    auth.ie=NULL;auth.ie_len=0;
    const uint64_t oldGeneration=last_auth.lease.generation;
    const unsigned leaves=deauth_calls;
    check(ops->authenticate(instance,&auth)<0 && deauth_calls==leaves,"unexpected cross-ESS replacement preserves old station");
    check(ops->deauthenticate(instance,third,WLAN_REASON_DEAUTH_LEAVING)==0 && !last_deauth.flags,
          "explicit profile switch leaves without holding carrier");
    const unsigned beforeCloses=closes;
    auth_send_result=kIOReturnNotFound;
    check(ops->authenticate(instance,&auth)<0 && closes==beforeCloses,"expired BSS refuses only the operation");
    auth_send_result=kIOReturnSuccess;
    check(ops->authenticate(instance,&auth)==0 && last_auth.lease.generation==oldGeneration+1 &&
          !memcmp(last_auth.ssid,"AP2",3) && !memcmp(last_auth.bssid,first,6),"new profile authenticates in the open lease");
    ops->deinit(instance);instance=NULL;roam_mode=roam_capability=0;memset(&link_value,0,sizeof(link_value));
}
#ifdef BIGSURF_ML_RSN_TEST
#include "MlRsnExchange.inc"
#endif
// Deliver the kernel's survey and directed-response events through the
// production eloop, including an unrelated BSS that shares the lab SSID.
static void mlDiscovery(const struct wpa_driver_ops *ops,int associate) {
    radio_reset();clear_queue();ml_capability=1;ml_association=associate;ml_probes=0;
    instance=ops->init(NULL,"en7");check(instance!=NULL,"discovery backend opens");
    struct wpa_driver_capa capa;
    check(!ops->get_capa(instance,&capa) && !!(capa.flags2&WPA_DRIVER_FLAGS2_MLO)==associate,
          "scan support leaves association single-link");
    struct wpa_driver_scan_params params={0};params.num_ssids=1;
    const unsigned before=completed;
    check(ops->scan2(instance,&params)==0,"active MLD survey starts");
    const u8 ml[]={255,16,107,0xb0,1,13,2,0,0,0,0,0x77,2,8,0x51,2,1,0};
    struct BSSupplicantEvent *reporter=frame(0x80);
    memcpy(reporter->data+reporter->length,ml,sizeof(ml));reporter->length+=sizeof(ml);
    reporter->flags=BS_SCAN_ML_REPORTER|(2U<<20)|(1U<<9);
    struct BSSupplicantEvent *other=frame(0x80);other->data[21]=0x44;
    done(0);deliver();
    const u8 preq[]={255,9,107,17,0,2,0,0,2,0x19,0};
    check(completed==before && ml_probes==1 && last_ml.scan.frequencyCount==1 && last_ml.scan.frequencies[0]==5180 &&
          last_ml.scan.ssids[0].length==3 && !memcmp(last_ml.scan.ssids[0].data,"AP1",3) &&
          !memcmp(last_ml.target.bssid,reporter->data+16,6) && last_ml.target.length==sizeof(preq) &&
          !memcmp(last_ml.target.ie,preq,sizeof(preq)),"missing sparse link triggers one correctly addressed ML probe");
    clear_queue();
    reporter=frame(0x50);memcpy(reporter->data+reporter->length,ml,sizeof(ml));reporter->length+=sizeof(ml);
    reporter->flags=BS_SCAN_ML_REPORTER|(2U<<20)|(1U<<9);
    struct BSSupplicantEvent *partner=frame(0x50);partner->frequency=2412;partner->data[21]=0x99;
    memcpy(partner->data+partner->length,ml,sizeof(ml));partner->data[partner->length+12]=9;
    partner->length+=sizeof(ml);partner->flags=BS_SCAN_ML_PROFILE|(2U<<20);
    done(0);deliver();
    struct wpa_scan_results *results=ops->get_scan_results2(instance);
    check(completed==before+1 && ml_probes==1 && results && results->num==3,
          "one logical scan retains all initial BSSes and the directed response");
    unsigned affiliates=0,ordinary=0;
    for(size_t i=0;i<results->num;++i) {
        const struct wpa_scan_res *r=results->res[i];
        struct BSMlScanInfo info;
        if(!BSMlBssInfo((const u8 *)(r+1),r->ie_len,&info)) {
            check(r->bssid[5]==0x44,"same-SSID neighbor stays outside MLD");++ordinary;continue;
        }
        check(!memcmp(info.address,ml+6,6) && info.eml==0x251 &&
              ((info.linkId==2 && r->freq==5180 && r->bssid[5]==7) ||
               (info.linkId==9 && r->freq==2412 && r->bssid[5]==0x99)),"backend returns affiliated link tuple");
        affiliates|=1U<<info.linkId;
    }
    check(affiliates==((1U<<2)|(1U<<9)) && ordinary==1,"sparse links grouped by MLD address");
    release_results(results);
    if(associate) {
        const u8 first[]={2,3,4,5,6,7},second[]={2,3,4,5,6,0x99},ssid[]={'A','P','1'};
        struct wpa_driver_auth_params auth={0};
        auth.bssid=first;auth.ssid=ssid;auth.ssid_len=3;auth.freq=5180;auth.auth_alg=WPA_AUTH_ALG_OPEN;
        auth.mld=true;auth.ap_mld_addr=ml+6;auth.mld_link_id=2;
#ifdef BIGSURF_ML_RSN_TEST
        mlAuthenticateSae(ops,&auth);
#else
        check(!ops->authenticate(instance,&auth) && last_auth.length==42 && last_auth.frame[32]==107 &&
              !memcmp(last_auth.frame+36,first,6),"ML authentication appends exactly one local Basic MLE");
        clear_queue();tx_done(last_auth.cookie,1);deliver();clear_queue();auth_reply(0,2,0);
        memcpy(events[0].data+30,last_auth.frame+30,12);memcpy(events[0].data+36,ml+6,6);events[0].length=42;deliver();
#endif
        struct wpa_driver_associate_params a={0};
        a.bssid=first;a.ssid=ssid;a.ssid_len=3;a.freq.freq=5180;
        a.wpa_proto=WPA_PROTO_RSN;a.pairwise_suite=a.group_suite=WPA_CIPHER_CCMP;
        a.key_mgmt_suite=WPA_KEY_MGMT_PSK;a.wpa_ie=rsn;a.wpa_ie_len=sizeof(rsn);
#ifdef BIGSURF_ML_RSN_TEST
        u8 stationIes[sizeof(mlRsn)+sizeof(mlRsnxe)];
        if(ml_keys) {
            memcpy(stationIes,mlRsn,sizeof(mlRsn));memcpy(stationIes+sizeof(mlRsn),mlRsnxe,sizeof(mlRsnxe));
            a.key_mgmt_suite=WPA_KEY_MGMT_SAE;a.mgmt_frame_protection=MGMT_FRAME_PROTECTION_REQUIRED;
            a.wpa_ie=stationIes;a.wpa_ie_len=sizeof(stationIes);
        }
#endif
        a.mld_params.mld_addr=ml+6;a.mld_params.valid_links=516;a.mld_params.assoc_link_id=2;
        a.mld_params.mld_links[2].bssid=first;a.mld_params.mld_links[2].freq=5180;
        a.mld_params.mld_links[9].bssid=second;a.mld_params.mld_links[9].freq=2412;
        check(!ops->associate(instance,&a) && submitted_ml.requested==516,"association submits both sparse links");
        clear_queue();deliver();clear_queue();assoc_reply(0);
        if(ml_keys)memcpy(events[0].data+4,ops->get_mac_addr(instance),6);
        memcpy(events[0].data+34,ml_resp_ie,sizeof(ml_resp_ie));events[0].length+=sizeof(ml_resp_ie);deliver();
        clear_queue();assoc_tx_done(last_association.cookie,1);deliver();
#ifdef BIGSURF_ML_RSN_TEST
        if(ml_keys) {
            mlTestRsn(ops);
            ops->deinit(instance);BSMlRsnFinish();instance=NULL;ml_association=ml_capability=0;return;
        }
#endif
        clear_queue();struct BSSupplicantEvent *m1=&events[write_index++];
        m1->kind=BS_SUPPLICANT_EVENT_EAPOL_RX;m1->frequency=5180;m1->length=107;
        memcpy(m1->data,first,6);
        u8 *key=m1->data+8;key[0]=2;key[1]=3;WPA_PUT_BE16(key+2,95);
        key[4]=2;WPA_PUT_BE16(key+5,0x008a);WPA_PUT_BE16(key+7,16);key[16]=1;
        memset(key+17,0x42,32);deliver();check(ml_m1==1,"M1 delivered for the accepted exchange");
        check(ml_callbacks==1 && ops->set_supp_port(instance,1)<0,"hostap receives the association with controlled port held closed");
        ops->deinit(instance);instance=NULL;ml_association=ml_capability=0;return;
    }
    clear_queue();params.num_ssids=0;check(!ops->scan2(instance,&params),"passive survey starts");
    reporter=frame(0x80);memcpy(reporter->data+reporter->length,ml,sizeof(ml));reporter->length+=sizeof(ml);
    reporter->flags=BS_SCAN_ML_REPORTER|(1U<<9);done(0);deliver();
    check(ml_probes==1 && completed==before+2,"passive survey reports the hint without transmitting");
    ops->deinit(instance);instance=NULL;ml_capability=0;
}
// Replay the run 11 BSS identities through scan2. The Basic MLEs are
// constructed from the reported fields; only the request IE was captured.
static void hiddenMlProbes(const struct wpa_driver_ops *ops) {
    const u8 bssids[2][6]={{0x92,0x88,0,0x52,0xc1,0x25},{0x92,0x88,0,0x5f,0x7b,0xbe}};
    const u8 addresses[2][6]={{0x80,0x88,0,0x53,0xc1,0x25},{0x80,0x88,0,0x60,0x7b,0xbd}};
    const u8 captured[]={0xff,9,0x6b,0x11,0,2,0,0,2,0x11,0};
    const u8 name[]={0,'m','l'};
    radio_reset();clear_queue();ml_capability=1;ml_probes=0;
    instance=ops->init(NULL,"en7");
    struct wpa_driver_scan_params params={0};params.num_ssids=1;
    for(unsigned survey=0;survey<4;++survey) {
        // An unbound named survey (1) can't assign its name to either AP.
        // A BSSID-bound one (2) can, and a named observation (3) stands alone.
        params.bssid=survey==2?bssids[0]:NULL;
        params.ssids[0].ssid=(survey==1 || survey==2)?name:NULL;
        params.ssids[0].ssid_len=params.ssids[0].ssid?sizeof(name):0;
        clear_queue();check(ops->scan2(instance,&params)==0,"run 11 survey starts");
        for(unsigned ap=0;ap<2;++ap) {
            struct BSSupplicantEvent *e=frame(0x80);
            memcpy(e->data+16,bssids[ap],6);e->frequency=ap?5240:2437;
            const unsigned len=(ap || survey==3)?sizeof(name):0;
            e->data[37]=len;memset(e->data+38,0,len);
            if(survey==3 && !ap)memcpy(e->data+38,name,len);
            e->length=38+len;
            u8 ml[]={255,16,107,0xb0,1,13,0,0,0,0,0,0,0,8,1,0x40,1,0};
            memcpy(ml+6,addresses[ap],6);ml[12]=ap;
            memcpy(e->data+e->length,ml,sizeof(ml));e->length+=sizeof(ml);
            e->flags=BS_SCAN_ML_REPORTER|(ap<<BS_SCAN_ML_REPORTING_SHIFT)|(1U<<(1-ap));
        }
        done(0);deliver();
        if(survey>=2) {
            check(ml_probes==survey-1 && last_ml.scan.frequencies[0]==2437 &&
                  last_ml.scan.ssids[0].length==sizeof(name) && !memcmp(last_ml.scan.ssids[0].data,name,sizeof(name)) &&
                  !memcmp(last_ml.target.bssid,bssids[0],6) && last_ml.target.length==sizeof(captured) &&
                  !memcmp(last_ml.target.ie,captured,sizeof(captured)),"named reporter requests the complete partner with captured run 11 bytes");
            clear_queue();done(0);deliver();
        } else check(!ml_probes,"hidden SSIDs of length zero or filled with zeroes do not trigger an automatic ML probe");
        struct wpa_scan_results *r=ops->get_scan_results2(instance);
        check(r && r->num==2,"both independent MLD reporters remain visible");
        for(unsigned ap=0;r && ap<r->num;++ap) {
            const struct wpa_scan_res *row=r->res[ap];
            struct BSMlScanInfo info;
            check(ap<2 && !memcmp(row->bssid,bssids[ap],6) && row->freq==(ap?5240:2437) &&
                  BSMlBssInfo((const u8 *)(row+1),row->ie_len,&info) && !memcmp(info.address,addresses[ap],6) &&
                  info.linkId==ap && info.eml==0x4001,"Basic common address distinguishes the two run 11 MLDs");
        }
        release_results(r);
    }
    ops->deinit(instance);instance=NULL;ml_capability=0;
}
int main(void){
    const struct wpa_driver_ops *ops=&wpa_driver_bigsurf_ops;
#ifdef BIGSURF_ML_RSN_TEST
    ml_keys=pmf_capability=1;
    ml_req_ie[11]=0x42;ml_req_ie[24]=0x42^2^9;
    ml_resp_ie[sizeof(ml_resp_ie)-2]=0; // Partner status SUCCESS in this radio's response.
    for(mlScenario=ML_REKEY;mlScenario<=ML_MISSING_GTK;++mlScenario)mlDiscovery(ops,1);
    printf("PASS MlRsnExchangeTests checks=%u\n",checks);
    return 0;
#endif
    check(!ops->init(NULL,"en8") && closes==1,"wrong physical interface rejected");
    instance=ops->init(NULL,"en7");check(instance!=NULL,"backend opens real transport interface");
    check(!strcmp(ops->get_ifname(instance),"en7") && ops->get_mac_addr(instance)[0]==2,"hardware identity published");
    u16 num_modes=99,hw_flags=99;u8 dfs=99;char alpha2[3]="XX";
    struct hostapd_hw_modes *modes=ops->get_hw_feature_data(instance,&num_modes,&hw_flags,&dfs,alpha2,sizeof(alpha2));
    check(modes && num_modes==2 && !hw_flags && !dfs && !alpha2[0],"kernel modes returned without invented country/DFS region");
    check(modes[0].mode==HOSTAPD_MODE_IEEE80211G && modes[0].num_channels==1 && modes[0].channels[0].freq==2412 &&
          modes[0].rates[0]==10 && modes[1].mode==HOSTAPD_MODE_IEEE80211A && modes[1].num_channels==3 && modes[1].rates[0]==60,
          "actual channel and legacy rate arrays split into 2.4/5 GHz modes");
    check(modes[1].channels[1].freq==5280 && modes[1].channels[1].flag==(HOSTAPD_CHAN_NO_IR|HOSTAPD_CHAN_RADAR) &&
          modes[1].channels[2].flag==HOSTAPD_CHAN_DISABLED,"kernel passive radar and disabled flags preserved independently");
    for(unsigned i=0;i<num_modes;++i){os_free(modes[i].channels);os_free(modes[i].rates);}os_free(modes);
    for(int failure=0;failure<5;++failure) {
        allocation_failure=failure;
        check(!ops->get_hw_feature_data(instance,&num_modes,&hw_flags,&dfs,alpha2,sizeof(alpha2)) && !num_modes,
              "mode allocation failure releases partial allocations and publishes no modes");
    }
    allocation_failure=-1;
    ++channel_sequence;
    for(unsigned i=0;i<50;++i)deliver();
    check(channel_notifications==1,"changed MCC map notifies upstream");
    // Disabled upstream ignores the notification (does not fetch modes).
    for(unsigned i=0;i<50;++i)deliver();
    check(channel_notifications==2,"ignored notification remains pending for interface re-enable");
    modes=ops->get_hw_feature_data(instance,&num_modes,&hw_flags,&dfs,alpha2,sizeof(alpha2));
    check(modes && num_modes==2,"re-enabled upstream re-fetches current map");
    for(unsigned i=0;i<num_modes;++i){os_free(modes[i].channels);os_free(modes[i].rates);}os_free(modes);
    for(unsigned i=0;i<50;++i)deliver();
    check(channel_notifications==2,"consumed current map stops repeated notifications");
    struct wpa_driver_capa capability;check(ops->get_capa(instance,&capability)==0 &&
        capability.key_mgmt==(WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK|WPA_DRIVER_CAPA_KEY_MGMT_WPA2) && capability.enc==WPA_DRIVER_CAPA_ENC_CCMP &&
        capability.auth==WPA_DRIVER_AUTH_OPEN && (capability.flags&WPA_DRIVER_FLAGS_SME),"only implemented WPA2 PSK/802.1X CCMP SME profile advertised");
    check((capability.flags&WPA_DRIVER_FLAGS_CONTROL_PORT) &&
          (capability.flags2&WPA_DRIVER_FLAGS2_CONTROL_PORT_RX) && (capability.flags2&WPA_DRIVER_FLAGS2_CONTROL_PORT_TX_STATUS),"implemented EAPOL transport capabilities advertised separately");
    u8 eapol_body[]={2,3,0,4,0x11,0x22,0x33,0x44};
    check(ops->set_supp_port(instance,0)==0 && !last_port.authorized,"close port before association");
    check(ops->set_supp_port(instance,1)<0,"backend cannot authorize unassociated port");
    check(ops->tx_control_port(instance,(u8 *)"\2\3\4\5\6\7",0x888e,eapol_body,8,1,-1)<0,"EAPOL requires association");
    struct wpa_driver_scan_params params;memset(&params,0,sizeof(params));
    check(capability.max_scan_ssids==BS_SUPPLICANT_MAX_SCAN_SSIDS,"typed scan capability publishes actual SSID limit");
    params.num_ssids=WPAS_MAX_SCAN_SSIDS+1;check(ops->scan2(instance,&params)<0,"oversized SSID array rejected");params.num_ssids=0;
    params.mac_addr_rand=1;check(ops->scan2(instance,&params)<0,"unsupported MAC randomization rejected");params.mac_addr_rand=0;
    params.num_ssids=3;params.ssids[0].ssid=(u8 *)"lab";params.ssids[0].ssid_len=3;
    params.ssids[1]=params.ssids[0];params.ssids[2].ssid_len=0;
    int directed_freqs[]={5180,5180,2412,0};params.freqs=directed_freqs;
    check(ops->scan2(instance,&params)==0 && last_scan.ssidCount==2 && last_scan.ssids[0].length==3 &&
          !memcmp(last_scan.ssids[0].data,"lab",3) && !last_scan.ssids[1].length &&
          last_scan.frequencyCount==2 && last_scan.frequencies[0]==5180 && last_scan.frequencies[1]==2412,
          "SSID/channel copies are bounded and deduplicated");
    done(0);deliver();completed=0;clear_queue();memset(&params,0,sizeof(params));
    // #673 5955 (6 GHz channel 1) is a scan frequency now; 5960 is no channel centre.
    int unsupported_freqs[]={5960,0};params.freqs=unsupported_freqs;
    const unsigned submitted_scans=scan_requests;check(ops->scan2(instance,&params)<0 && scan_requests==submitted_scans,"unsupported band rejected without submission");params.freqs=NULL;
    check(ops->scan2(instance,&params)==0,"scan accepted");check(ops->scan2(instance,&params)<0,"concurrent scan refused");
    frame(0x80);struct BSSupplicantEvent *probe=frame(0x50);probe->signalDbm=-40;
    frame(0x80);done(0);deliver();check(completed==1 && !aborted,"scan completion forwarded once");
    struct wpa_scan_results *results=ops->get_scan_results2(instance);
    check(results && results->num==1,"BSSID frequency deduplicated");
    struct wpa_scan_res *result=results->res[0];
    check(result->freq==5180 && result->level==-48 && result->beacon_int==100 && result->caps==0x11,"actual frame metadata preserved");
    check(result->ie_len==5 && result->beacon_ie_len==0 && !memcmp((u8 *)(result+1)+2,"AP1",3),"probe IEs preferred over subsequent beacon");
    release_results(results);clear_queue();check(ops->scan2(instance,&params)==0,"new scan clears prior cache");
    frame(0x80)->data[37]=200;done(0);deliver();results=ops->get_scan_results2(instance);
    check(results && results->num==0,"malformed IE ignored without overread");release_results(results);
    clear_queue();check(ops->scan2(instance,&params)==0,"third scan accepted");frame(0x80);done(1);deliver();
    check(aborted==1,"truncated firmware scan not reported complete");
    results=ops->get_scan_results2(instance);check(results && results->num==1 &&
        results->res[0]->ie_len==5 && results->res[0]->beacon_ie_len==0,
        "beacon-only scan exposes primary IEs for upstream network selection");release_results(results);
    clear_queue();check(ops->scan2(instance,&params)==0,"fourth scan accepted");
    reentrant_close=1;done(0);deliver();check(instance==NULL && timer==NULL,"callback may deinit without use-after-free or timer leak");
    check(closes==2,"owned connection closed once");
    reentrant_close=0;clear_queue();instance=ops->init((void *)1,"en7");
    check(instance && ops->scan2(instance,&params)==0,"new backend after prior close");
    unsigned visible_before=service_visible_messages;
    events[write_index++].kind=BS_SUPPLICANT_EVENT_ERROR;deliver();
#if !defined(BIGSURF_TEST_LEGACY_BACKEND) && !defined(BIGSURF_TEST_PRE_RADIO_BACKEND) && !defined(BIGSURF_TEST_PRE_TERMINAL_BACKEND)
    check(service_visible_messages==visible_before+1,"terminal fault callback survives production -q threshold");
#else
    (void)visible_before;
#endif
    check(aborted==2 && closes==3 && terminal_settled(),"transport fault aborts, disables upstream once and stops polling");
#if !defined(BIGSURF_TEST_LEGACY_BACKEND) && !defined(BIGSURF_TEST_PRE_RADIO_BACKEND) && !defined(BIGSURF_TEST_PRE_TERMINAL_BACKEND)
    check(strstr(last_log,"driver lease lost: cause=kernel error code=0")!=NULL,"terminal cause recorded in diagnostics");
#endif
    check(ops->scan2(instance,&params)<0,"failed backend cannot silently reuse transport");
    ops->deinit(instance);check(closes==3,"fault followed by deinit does not double-close");
#if !defined(BIGSURF_TEST_LEGACY_BACKEND) && !defined(BIGSURF_TEST_PRE_RADIO_BACKEND) && !defined(BIGSURF_TEST_PRE_TERMINAL_BACKEND)
    {
        /* Terminal lease loss is reported upstream, in order: the in-flight
         * completion first, then exactly one INTERFACE_DISABLED, then silence. */
        /* Later sections count from the state before this block. */
        const unsigned saved_sent=auth_sent,saved_timeouts=auth_timeouts,saved_aborted=aborted,saved_completed=completed;
        const u8 probe_peer[]={2,20,21,22,23,24},probe_ssid[]="AP1";
        struct wpa_driver_auth_params auth_probe;memset(&auth_probe,0,sizeof(auth_probe));
        auth_probe.freq=5180;auth_probe.bssid=probe_peer;auth_probe.ssid=probe_ssid;auth_probe.ssid_len=3;
        auth_probe.auth_alg=WPA_AUTH_ALG_OPEN;
        clear_queue();instance=ops->init(NULL,"en7");
        check(instance && ops->scan2(instance,&params)==0,"terminal-order scan accepted");
        const unsigned before_aborted=aborted,before_terminal=terminal_disabled,before_logs=logged_errors;
        events[write_index].kind=BS_SUPPLICANT_EVENT_ERROR;events[write_index++].flags=5;deliver();
        check(aborted==before_aborted+1 && terminal_disabled==before_terminal && timer,"aborted scan precedes the terminal notification");
        check(logged_errors==before_logs+1 && strstr(last_log,"cause=kernel error code=5"),"kernel error code retained as the cause");
        check(ops->scan2(instance,&params)<0,"no scan accepted between fault and disable");
        deliver();check(terminal_disabled==before_terminal+1 && !timer,"interface disabled once, polling stopped");
        check(ops->scan2(instance,&params)<0 && ops->radio_disable(instance,0)<0 && ops->authenticate(instance,&auth_probe)<0,
              "disabled backend refuses scan, radio and authentication: no silent retry loop");
        check(logged_errors==before_logs+1,"terminal cause logged once");
        ops->deinit(instance);instance=NULL;
        /* Idle fault: nothing in flight, so the disable is the only callback. */
        clear_queue();instance=ops->init(NULL,"en7");events[write_index++].kind=BS_SUPPLICANT_EVENT_STATE;deliver();
        check(aborted==before_aborted+1 && terminal_settled() && strstr(last_log,"cause=protocol code=0"),
              "unexpected idle event disables upstream with a protocol cause");
        ops->deinit(instance);instance=NULL;
        /* The in-flight completion callback may deinitialize: no disable follows. */
        clear_queue();instance=ops->init(NULL,"en7");check(ops->scan2(instance,&params)==0,"reentrant terminal scan");
        const unsigned settled=terminal_disabled;reentrant_close=1;events[write_index++].kind=BS_SUPPLICANT_EVENT_ERROR;deliver();
        check(!instance && !timer && terminal_disabled==settled,"deinit in the completion cancels the pending disable");
        /* The disable callback itself may deinitialize. */
        reentrant_close=0;clear_queue();instance=ops->init(NULL,"en7");events[write_index++].kind=BS_SUPPLICANT_EVENT_ERROR;
        deliver();check(timer!=NULL,"disable pending after idle fault");reentrant_close=1;deliver();
        check(!instance && !timer && terminal_disabled==settled+1,"disable callback can deinitialize safely");reentrant_close=0;
        /* A synchronous submission failure keeps its own cause over the
         * generic fault that later completes it. */
        clear_queue();instance=ops->init((void *)1,"en7");auth_send_result=kIOReturnNotPermitted;
        const unsigned before_submission_messages=service_visible_messages;
        check(ops->authenticate(instance,&auth_probe)<0,"terminal submission refused");auth_send_result=0;
        check(service_visible_messages==before_submission_messages+1,"original terminal submission caller survives production -q threshold");
        deliver();check(auth_timeouts && terminal_settled() && strstr(last_log,"cause=submission code=0"),
                        "submission cause retained through the deferred completion");
        check(service_visible_messages==before_submission_messages+2,"already-failed deferred fault emits exactly one visible terminal callback");
        ops->deinit(instance);instance=NULL;
        auth_sent=saved_sent;auth_timeouts=saved_timeouts;aborted=saved_aborted;completed=saved_completed;
    }
#endif
    clear_queue();instance=ops->init(NULL,"en7");
    const u8 peer[]={2,20,21,22,23,24},ssid[]="AP1";
    struct wpa_driver_auth_params auth;memset(&auth,0,sizeof(auth));
    auth.freq=5180;auth.bssid=peer;auth.ssid=ssid;auth.ssid_len=3;auth.auth_alg=WPA_AUTH_ALG_SHARED;
    check(ops->authenticate(instance,&auth)<0,"unsupported shared-key algorithm refused");
    auth.auth_alg=WPA_AUTH_ALG_OPEN;auth.ssid_len=33;
    check(ops->authenticate(instance,&auth)<0,"auth SSID length bounded");auth.ssid_len=3;
    check(ops->authenticate(instance,&auth)==0 && auth_sent==1,"Open System auth submitted through actual backend");
    check(last_auth.cookie==1 && last_auth.length==30 && WPA_GET_LE16(last_auth.frame+24)==0 &&
          WPA_GET_LE16(last_auth.frame+26)==1 && !memcmp(last_auth.frame+4,peer,6),"auth frame and first transaction encoded");
    check(ops->scan2(instance,&params)<0,"scan cannot race authentication");
    tx_done(1,0);deliver();check(tx_statuses==1 && last_ack==0,"no-ACK not fabricated as success");
    const unsigned refusalResets=deauth_calls;
    clear_queue();auth_reply(0,2,13);deliver();check(auth_received==1 && last_auth_status==13,"AP rejection status forwarded");
    check(deauth_calls==refusalResets+1,"refused Open System auth ends the exchange (mac80211 destroys its auth data)");
    const u8 commit[]={1,0,126,0,19,0,0x23,0x42},confirm[]={2,0,0,0,1,0,0xab,0xcd};
    auth.auth_alg=WPA_AUTH_ALG_SAE;auth.auth_data=commit;auth.auth_data_len=sizeof(commit);
    check(ops->authenticate(instance,&auth)==0 && auth_sent==2,"SAE commit submitted");
    check(last_auth.length==34 && WPA_GET_LE16(last_auth.frame+24)==3 && !memcmp(last_auth.frame+26,commit,sizeof(commit)),"H2E status and SAE payload preserved");
    auth.auth_data=confirm;
    check(ops->authenticate(instance,&auth)==0 && auth_sent==2,"confirm waits for earlier frame TX completion");
    check(ops->authenticate(instance,&auth)==0 && ops->authenticate(instance,&auth)==0,"bounded queue accepts remaining slots");
    check(ops->authenticate(instance,&auth)<0 && auth_sent==2,"full auth queue refuses overwrite");
    clear_queue();auth_reply(3,1,126);deliver();check(auth_received==2 && last_auth_type==3 && last_auth_status==126,"SAE response can arrive before TX completion");
    clear_queue();tx_done(1,1);deliver();check(last_ack==1,"firmware ACK forwarded");
    clear_queue();deliver();check(auth_sent==3 && last_auth.cookie==2 && !memcmp(last_auth.frame+26,confirm,sizeof(confirm)),"next queued frame sends only after predecessor completion");
    reentrant_close=1;clear_queue();tx_done(2,1);deliver();
    check(!instance && !timer,"TX callback may deinit with queued frames without UAF");
    reentrant_close=0;clear_queue();instance=ops->init(NULL,"en7");
    auth.auth_alg=WPA_AUTH_ALG_OPEN;auth.auth_data=NULL;auth.auth_data_len=0;
    check(ops->authenticate(instance,&auth)==0,"fresh auth after prior owner closes");
    tx_done(999,1);deliver();check(auth_timeouts==1 && terminal_settled(),"wrong completion cookie closes exchange and reports timeout");
    check(ops->authenticate(instance,&auth)<0,"failed auth transport cannot be reused");ops->deinit(instance);
    /* #509: after a refused SAE confirm the exchange ends, as in mac80211, so
     * scans and other peers are accepted again without a radio cycle. */
    clear_queue();instance=ops->init(NULL,"en7");
    {
        const u8 other[]={2,30,31,32,33,34};
        const unsigned resets=deauth_calls,deauths=deauth_events,received=auth_received,scans=scan_requests;
        auth.auth_alg=WPA_AUTH_ALG_SAE;auth.auth_data=commit;auth.auth_data_len=sizeof(commit);
        check(ops->authenticate(instance,&auth)==0,"SAE commit before the refusal");
        clear_queue();tx_done(last_auth.cookie,1);deliver();
        clear_queue();auth_reply(3,1,WLAN_STATUS_ANTI_CLOGGING_TOKEN_REQ);deliver();
        check(auth_received==received+1 && deauth_calls==resets && ops->scan2(instance,&params)<0,
              "SAE anti-clogging keeps the exchange for upstream's next commit");
        clear_queue();auth_reply(3,1,WLAN_STATUS_SAE_HASH_TO_ELEMENT);deliver();
        check(auth_received==received+2 && deauth_calls==resets,"H2E commit status keeps the exchange");
        clear_queue();auth_reply(3,2,WLAN_STATUS_UNSPECIFIED_FAILURE);deliver();
        check(auth_received==received+3 && last_auth_status==WLAN_STATUS_UNSPECIFIED_FAILURE && deauth_calls==resets+1,
              "refused SAE confirm reaches upstream and ends the exchange in the kernel");
        deliver();check(deauth_events==deauths,"the refusal produces no second (DEAUTH) event");
        check(ops->scan2(instance,&params)==0 && scan_requests==scans+1,"scan accepted after the refusal (#509: refused until radio off/on)");
        clear_queue();done(0);deliver();
        auth.bssid=other;auth.auth_alg=WPA_AUTH_ALG_OPEN;auth.auth_data=NULL;auth.auth_data_len=0;
        check(ops->authenticate(instance,&auth)==0 && !memcmp(last_auth.bssid,other,6),"another network authenticates after the refusal");
        auth.bssid=peer;ops->deinit(instance);instance=NULL;
    }
    clear_queue();instance=ops->init(NULL,"en7");
    auth_send_result=kIOReturnNotPermitted;const unsigned beforeFailureCloses=closes;
    check(ops->authenticate(instance,&auth)<0 && closes==beforeFailureCloses+1,"rejected generation submission closes owner without retry");
    const unsigned sentBeforeRetry=auth_sent;
    check(ops->authenticate(instance,&auth)<0 && auth_sent==sentBeforeRetry,"failed mutation is not replayed");
    ops->deinit(instance);check(closes==beforeFailureCloses+1,"submission failure followed by deinit closes once");
    auth_send_result=0;clear_queue();instance=ops->init(NULL,"en7");
    struct wpa_driver_associate_params association;memset(&association,0,sizeof(association));
    association.bssid=peer;association.ssid=ssid;association.ssid_len=3;association.freq.freq=5180;
    association.wpa_proto=WPA_PROTO_RSN;association.pairwise_suite=association.group_suite=WPA_CIPHER_CCMP;
    association.key_mgmt_suite=WPA_KEY_MGMT_PSK;association.wpa_ie=rsn;association.wpa_ie_len=sizeof(rsn);
    check(ops->associate(instance,&association)<0,"association requires completed authentication");
    check(ops->authenticate(instance,&auth)==0,"authenticate before association");auth_reply(0,2,0);deliver();
    association.mgmt_frame_protection=2;check(ops->associate(instance,&association)<0,"PMF not promised by incomplete profile");association.mgmt_frame_protection=0;
    association.wpa_ie_len=BS_SUPPLICANT_MAX_ASSOC_IES+1;check(ops->associate(instance,&association)<0,"association IE bound");association.wpa_ie_len=sizeof(rsn);
    association.mgmt_frame_protection=MGMT_FRAME_PROTECTION_OPTIONAL;
    check(ops->associate(instance,&association)==0 && assoc_sent==0,"association queues behind late auth TX completion");
    clear_queue();tx_done(1,1);deliver();clear_queue();deliver();
    check(assoc_sent==1 && last_association.cookie==2 && last_association.security==BS_SUPPLICANT_SECURITY_RSN_CCMP &&
          !memcmp(last_association.ies,rsn,sizeof(rsn)),"optional PMF without AP support stays unprotected, preserves RSN and advances management cookie");
    u8 observed[32];check(ops->get_bssid(instance,observed)<0,"submitted association not reported connected");
    clear_queue();assoc_reply(0);deliver();check(assoc_received==1,"response before association TX completion reported once");
    clear_queue();assoc_tx_done(2,1);deliver();check(assoc_received==1 && ops->get_bssid(instance,observed)==0,"late association ACK preserves state without duplicate event");
    struct wpa_driver_set_key_params key;memset(&key,0,sizeof(key));
    const u8 key_material[16]={42,2,3,4},rsc[6]={1,2,3,4,5,6};
    key.ifname="en7";key.alg=WPA_ALG_CCMP;key.addr=peer;key.set_tx=1;key.key=key_material;key.key_len=16;
    key.seq=rsc;key.seq_len=6;key.key_flag=KEY_FLAG_PAIRWISE_RX_TX;key.link_id=-1;
    check(ops->set_key(instance,&key)==0 && last_key.action==1 && !last_key.group && last_key.index==0 &&
          last_key.receivePn==0x060504030201ULL && !memcmp(last_key.material,key_material,16),"actual set_key serializes only traffic key and little-endian RSC");
    const unsigned keys_before_invalid=key_calls;key.alg=WPA_ALG_BIP_CMAC_256;
    check(ops->set_key(instance,&key)<0,"unimplemented PMF cipher refused");key.alg=WPA_ALG_CCMP;
    key.key_flag=KEY_FLAG_PAIRWISE_NEXT;check(ops->set_key(instance,&key)<0,"unsupported optional RX-only PTK does not claim success");key.key_flag=KEY_FLAG_PAIRWISE_RX_TX;
    key.seq_len=7;check(ops->set_key(instance,&key)<0,"RSC input length bounded");key.seq_len=6;
    key.key_idx=1;check(ops->set_key(instance,&key)<0,"extended pairwise key ID not advertised or installed");key.key_idx=0;
    key.link_id=0;check(ops->set_key(instance,&key)<0,"MLO key cannot alias single link");key.link_id=-1;
    check(key_calls==keys_before_invalid,"unsupported key requests never reach IPC");
    const u8 broadcast[6]={255,255,255,255,255,255};key.key_flag=KEY_FLAG_GROUP_RX;key.addr=broadcast;key.key_idx=1;
    check(ops->set_key(instance,&key)==0 && last_key.group && last_key.index==1,"GTK uses receive-only group request");
    check(ops->set_supp_port(instance,1)==0 && last_port.authorized==1,"explicit authorization submitted after key calls");
    key.alg=WPA_ALG_NONE;key.key_len=key.seq_len=0;key.key_flag=KEY_FLAG_GROUP;key.addr=NULL;
    check(ops->set_key(instance,&key)==0 && !last_key.action && !last_key.receivePn && !memcmp(last_key.material,(u8[16]){0},16),"delete request contains no prior key or RSC");
    key.key_idx=4;const unsigned beforeAbsentClear=key_calls;
    check(ops->set_key(instance,&key)==0 && key_calls==beforeAbsentClear,"upstream clearing never-supported IGTK is idempotent");
    check(ops->tx_control_port(instance,peer,0x800,eapol_body,8,1,-1)<0,"ordinary Ethernet cannot use control-port hook");
    check(ops->tx_control_port(instance,peer,0x888e,eapol_body,7,1,-1)<0,"EAPOL body length enforced");
    check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,1,0)<0,"unsupported explicit link refused");
    check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,1,-1)==0 && eapol_sent==1 &&
          last_eapol.cookie==1 && last_eapol.noEncrypt==1,"plaintext M2/M4 sent via production hook");
    eapol_body[4]=0xff;clear_queue();eapol_tx_done(1,0);deliver();eapol_body[4]=0x11;
    check(eapol_statuses==1 && !eapol_ack,"EAPOL no-ACK forwarded with immutable payload");
    clear_queue();eapol_rx(0);deliver();check(eapol_received==1 && last_encrypted==FRAME_NOT_ENCRYPTED,"plaintext RX forwarded before authorization");
    clear_queue();eapol_rx(1);deliver();check(eapol_received==2 && last_encrypted==FRAME_ENCRYPTED,"verified encrypted RX distinction retained");
    for(unsigned i=0;i<4;++i)check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,0,-1)==0,"encrypted rekey frame retained pending TX event");
    check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,0,-1)<0 && eapol_sent==5,"bounded EAPOL callback queue never overwrites");
    for(unsigned i=2;i<=5;++i){clear_queue();eapol_tx_done(i,1);deliver();}
    check(eapol_statuses==5 && eapol_ack,"ordered EAPOL cookie acknowledgements");
    clear_queue();events[write_index++].kind=BS_SUPPLICANT_EVENT_ERROR;deliver();
    check(disassociated==1 && ops->get_bssid(instance,observed)<0,"transport fault clears associated identity");ops->deinit(instance);
    clear_queue();instance=ops->init(NULL,"en7");check(ops->authenticate(instance,&auth)==0,"new exchange for AP rejection");
    auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();
    check(ops->associate(instance,&association)==0,"association after auth completion submits directly");
    clear_queue();assoc_tx_done(2,1);deliver();check(ops->get_bssid(instance,observed)<0 && assoc_received==1,"association ACK alone is not success");
    clear_queue();assoc_reply(17);deliver();check(assoc_rejected==1 && last_assoc_status==17,"AP association rejection status preserved");
    // Status 30 (temporarily rejected during the AP's SA Query): the SME retries on the same authentication.
    check(ops->associate(instance,&association)==0 && last_association.cookie==3,"a new association may follow an AP rejection");
    clear_queue();assoc_reply(30);deliver();check(assoc_rejected==2 && last_assoc_status==30,"temporary rejection reported");
    check(ops->associate(instance,&association)<0,"no new request while the rejected one awaits its TX completion");
    clear_queue();assoc_tx_done(3,1);deliver();
    check(ops->associate(instance,&association)==0 && last_association.cookie==4,"its completion releases the next attempt");
    clear_queue();events[write_index++].kind=BS_SUPPLICANT_EVENT_ERROR;deliver();check(assoc_rejected==3,"a fault during the retried attempt reports it once as timed out");ops->deinit(instance);
    clear_queue();instance=ops->init(NULL,"en7");check(ops->authenticate(instance,&auth)==0,"new exchange for callback teardown");
    auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"association before teardown callback");
    reentrant_close=1;clear_queue();assoc_reply(0);deliver();check(!instance && !timer,"association callback can deinitialize without lifetime violation");
    reentrant_close=0;
    for(unsigned scenario=0;scenario<7;++scenario) {
        clear_queue();instance=ops->init(NULL,"en7");check(ops->authenticate(instance,&auth)==0,"EAPOL failure scenario authenticates");
        auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"EAPOL scenario associates");
        clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
        if(scenario==0 || scenario==1) {
            check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,1,-1)==0,"EAPOL before callback or invalid cookie");
            clear_queue();eapol_tx_done(scenario?999:1,1);reentrant_close=scenario==0;deliver();
            if(!scenario)check(!instance && !timer,"EAPOL TX callback safely deinitializes");
            else {check(terminal_settled() && ops->get_bssid(instance,observed)<0,"unknown EAPOL cookie closes associated transport");ops->deinit(instance);}
        } else if(scenario==2) {
            reentrant_close=1;clear_queue();eapol_rx(0);deliver();check(!instance && !timer,"EAPOL RX callback safely deinitializes");
        } else if(scenario==3) {
            clear_queue();eapol_rx(0);events[0].data[11]=20;deliver();
            check(terminal_settled() && ops->get_bssid(instance,observed)<0,"malformed EAPOL event fails closed");ops->deinit(instance);
        } else if(scenario==4) {
            eapol_send_result=kIOReturnNotPermitted;
            const unsigned before=eapol_sent,disassocBefore=disassociated;
            check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,1,-1)<0,"EAPOL synchronous generation failure returned");
            check(ops->tx_control_port(instance,peer,0x888e,eapol_body,8,1,-1)<0 && eapol_sent==before+1,"failed EAPOL is never retried implicitly");
            deliver();check(disassociated==disassocBefore+1 && terminal_settled(),"TX failure emits deferred disassociation without reentrancy");ops->deinit(instance);
        } else {
            const unsigned before=disassociated;
            if(scenario==5) {
                key_result=kIOReturnIOError;key.alg=WPA_ALG_CCMP;key.addr=peer;key.key_idx=0;key.key_flag=KEY_FLAG_PAIRWISE_RX_TX;
                key.key_len=16;key.seq_len=6;
                check(ops->set_key(instance,&key)<0,"firmware key rejection propagated");
            } else {port_result=kIOReturnNotReady;check(ops->set_supp_port(instance,1)<0,"authorization failure propagated");}
            deliver();check(disassociated==before+1 && terminal_settled(),"key/port failure closes connection and reports disassociation");ops->deinit(instance);
        }
        reentrant_close=0;eapol_send_result=key_result=port_result=0;
    }
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
    for(unsigned scenario=0;scenario<5;++scenario) {
        clear_queue();remote_generation=0;instance=ops->init(NULL,"en7");
        check(ops->authenticate(instance,&auth)==0,"coupled MCC failure authenticates");auth_reply(0,2,0);deliver();
        clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"coupled MCC failure associates");
        clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
        key.alg=WPA_ALG_CCMP;key.addr=peer;key.key_idx=0;key.key_flag=KEY_FLAG_PAIRWISE_RX_TX;key.key_len=16;key.seq_len=6;
        const unsigned closed=closes,losses=peer_loss_events,disconnects=disassociated,submissions=key_calls,eapol_submissions=eapol_sent;
        /* 0/1/4: compatible CHUB around a key/EAPOL call; 2: refresh that
         * disables the associated channel; 3: invalid CHUB plus failed stop. */
        mcc_bridge_scenario=(int)scenario;
        const int submitted=scenario==4?ops->tx_control_port(instance,peer,0x888e,eapol_body,8,1,-1):ops->set_key(instance,&key);
        mcc_bridge_scenario=-1;
        check((submitted<0)==(scenario==3),"a valid CHUB never fails the key/EAPOL submission");
        check(scenario==4?eapol_sent==eapol_submissions+1:key_calls==submissions+1,"exactly one kernel submission");
        if(scenario==3) {
            check(closes==closed+1,"unconfirmed DMA stop remains a terminal fail-closed boundary");deliver();
            check(peer_loss_events==losses && disassociated==disconnects+1 && terminal_settled(),"failed stop cannot be adopted as regulatory recovery");
        } else if(scenario==2) {
            check(closes==closed && peer_loss_events==losses && timer,"successful key returns before the deferred regulatory epoch");
            expected_peer_loss=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;deliver();deliver();expected_peer_loss=-1;
            check(peer_loss_events==losses+1 && closes==closed && disassociated==disconnects,
                  "operating channel disabled by refresh is one genuine regulatory loss, not a terminal transport/AP failure");
            check(ops->authenticate(instance,&auth)==0 && last_auth.lease.generation==8 && last_auth.cookie==1,
                  "backend remains usable for fresh authentication only in acknowledged replacement epoch");
        } else {
            check(closes==closed && peer_loss_events==losses && !remote_generation,"compatible refresh publishes no epoch");
            deliver();
            check(peer_loss_events==losses && closes==closed && disassociated==disconnects && timer,
                  "poll after compatible refresh sees no loss, fault or disassociation");
            key_result=0;check(ops->set_key(instance,&key)==0 && last_key.lease.generation==7,"backend keeps using the unchanged epoch");
        }
        ops->deinit(instance);remote_generation=0;
    }
#endif
    clear_queue();instance=ops->init(NULL,"en7");check(ops->authenticate(instance,&auth)==0,"disconnect scenario authenticates");
    auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"disconnect scenario associates");
    clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
    check(ops->deauthenticate(instance,peer,3)==0 && ops->get_bssid(instance,observed)<0,"local disconnect synchronously clears identity");
    deliver();check(deauth_events==1,"local disconnect event delivered once");
    check(ops->authenticate(instance,&auth)==0 && last_auth.cookie==1 && last_auth.lease.generation==8,"same backend starts fresh generation and auth sequence");
    clear_queue();auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"same backend reconnects");
    clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
    check(ops->deauthenticate(instance,peer,3)==0 && ops->authenticate(instance,&auth)==0,"new authentication may follow synchronous disconnect immediately");
    clear_queue();tx_done(1,1);deliver();check(deauth_events==1,"deferred old disconnect cannot tear down new authentication");ops->deinit(instance);
    clear_queue();instance=ops->init(NULL,"en7");check(ops->scan2(instance,&params)==0,"scan before cancellation");
    check(ops->deauthenticate(instance,peer,3)==0 && ops->scan2(instance,&params)<0,"scan cancellation waits for old aborted event");
    const unsigned abortsBefore=aborted;deliver();check(aborted==abortsBefore+1,"cancelled scan reports abort");
    reentrant_close=1;deliver();check(!instance && !timer && deauth_events==2,"local disconnect callback may safely deinitialize");
    for(unsigned bit=2;bit<=BS_SUPPLICANT_CAP_DEAUTHENTICATE;bit<<=1) {
        missing_capability=bit;void *incomplete=ops->init(NULL,"en7");check(incomplete!=NULL,"scan-only initialization remains possible");
        check(ops->get_capa(incomplete,&capability)==0 && !capability.key_mgmt && !capability.enc &&
              !capability.auth && !(capability.flags&WPA_DRIVER_FLAGS_SME),"incomplete private capabilities cannot offer WPA2");
        ops->deinit(incomplete);
    }
    missing_capability=0;
    reentrant_close=0;
#if !defined(BIGSURF_TEST_LEGACY_BACKEND) && !defined(BIGSURF_TEST_PRE_RADIO_BACKEND) && !defined(BIGSURF_TEST_PRE_TERMINAL_BACKEND)
    /* Surface ee67ccc: a user scan while associated failed with ret=-1 and no
     * kernel request. Linux scans connected; the association stays intact and
     * a disconnect (local or remote) during the scan still completes it. */
    for(unsigned scenario=0;scenario<3;++scenario) {
        remote_generation=0;clear_queue();instance=ops->init(NULL,"en7");
        check(ops->authenticate(instance,&auth)==0,"connected scan: authenticate");auth_reply(0,2,0);deliver();
        clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"connected scan: associate");
        clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
        check(ops->set_supp_port(instance,1)==0,"connected scan: port authorized");
        const unsigned scans=scan_requests,keys=key_calls,ports=port_calls,auths=auth_sent,assocs=assoc_sent,deauths=deauth_calls;
        const unsigned done_before=completed,aborted_before=aborted;
        clear_queue();check(ops->scan2(instance,&params)==0 && scan_requests==scans+1 && last_scan.lease.generation==7,
                            "scan accepted while associated");
        check(ops->scan2(instance,&params)<0 && scan_requests==scans+1,"one connected scan at a time");
        check(key_calls==keys && port_calls==ports && auth_sent==auths && assoc_sent==assocs && deauth_calls==deauths &&
              ops->get_bssid(instance,observed)==0 && !memcmp(observed,peer,6),"connected scan touches no key, port or association state");
        if(scenario==0) {
            /* Group rekey during the scan, then the results incl. the current BSS. */
            eapol_rx(1);memcpy(frame(0x50)->data+16,peer,6);frame(0x80);done(0);
            const unsigned rx=eapol_received;deliver();check(eapol_received==rx+1,"EAPOL during a connected scan delivered");
            deliver();check(completed==done_before+1 && aborted==aborted_before,"connected scan completes normally");
            results=ops->get_scan_results2(instance);check(results && results->num==2,"connected scan results delivered");release_results(results);
            test_time.sec+=2;
            clear_queue();check(ops->scan2(instance,&params)==0,"second connected scan");frame(0x80);done(0);deliver();
            results=ops->get_scan_results2(instance);int oldPeer=0,freshAlternate=0;
            for(size_t i=0;results && i<results->num;++i) {
                const struct wpa_scan_res *r=results->res[i];
                if(!memcmp(r->bssid,peer,6))oldPeer=r->age>=2000;
                else freshAlternate=r->age==0;
            }
            check(results && results->num==2 && oldPeer && freshAlternate,
                  "upstream can exclude the silent AP by age while its associated entry is held");release_results(results);
            ++test_time.sec;
            clear_queue();check(ops->scan2(instance,&params)==0,"third connected scan");
            struct BSSupplicantEvent *hidden=frame(0x80);memcpy(hidden->data+16,peer,6);
            hidden->data[37]=0;hidden->length=38;hidden->signalDbm=-74;
            done(0);deliver();results=ops->get_scan_results2(instance);
            check(results && results->num==1 && !results->res[0]->age && results->res[0]->level==-74 &&
                  results->res[0]->ie_len==5 && !memcmp(results->res[0]+1,"\0\3AP1",5),
                  "a fresh beacon updates signal and age while the probe response supplies the SSID");release_results(results);
            clear_queue();check(ops->scan2(instance,&params)==0,"crowded background scan starts");
            for(unsigned i=0;i<BS_SUPPLICANT_MAX_SCAN_BSS;++i) {
                clear_queue();struct BSSupplicantEvent *other=frame(0x80);
                other->data[17]=0x55;other->data[21]=(u8)i;other->frequency=i%2?5180:5955;
                deliver();
            }
            clear_queue();done(0);deliver();
            results=ops->get_scan_results2(instance);
            check(results && results->num==BS_SUPPLICANT_MAX_SCAN_BSS && aborted==aborted_before &&
                  completed==done_before+4,"held AP and full mixed-band scan complete with usable alternatives");
            release_results(results);
            check(ops->set_supp_port(instance,1)==0 && ops->get_bssid(instance,observed)==0 && ops->tx_control_port(instance,peer,0x888e,eapol_body,8,0,-1)==0,
                  "association, port and EAPOL path usable after connected scans");
            clear_queue();eapol_tx_done(1,1);deliver();
        } else if(scenario==1) {
            check(ops->deauthenticate(instance,peer,3)==0 && deauth_calls==deauths+1 && ops->get_bssid(instance,observed)<0,
                  "local disconnect accepted during a connected scan");
            const unsigned local=deauth_events;
            deliver();check(aborted==aborted_before+1 && completed==done_before+1 && deauth_events==local,"connected scan reported aborted first");
            deliver();check(deauth_events==local+1,"then the local deauthentication");
            check(ops->scan2(instance,&params)==0 && last_scan.lease.generation==8,"fresh scan in the new epoch");done(0);deliver();
        } else {
            struct BSSupplicantEvent *event=&events[write_index++];
            event->kind=BS_SUPPLICANT_EVENT_DISCONNECTED;event->length=sizeof(struct BSSupplicantDisconnected);event->frequency=5180;
            struct BSSupplicantDisconnected loss={0};loss.previousGeneration=7;loss.reason=3;memcpy(loss.peer,peer,6);
            memcpy(event->data,&loss,sizeof(loss));remote_generation=8;const unsigned losses=peer_loss_events;
            deliver();check(peer_loss_events==losses && completed==done_before,"remote loss adopted during a connected scan");
            check(ops->scan2(instance,&params)<0,"no new scan before the loss and abort are delivered");
            expected_peer_loss=0;deliver();expected_peer_loss=-1;check(peer_loss_events==losses+1,"remote deauthentication delivered");
            deliver();check(completed==done_before+1 && aborted==aborted_before+1,"in-flight connected scan then reported aborted");
            check(ops->scan2(instance,&params)==0 && last_scan.lease.generation==8,"fresh scan after the loss");done(0);deliver();
        }
        ops->deinit(instance);instance=NULL;remote_generation=0;
    }
#endif
    for(unsigned scenario=0;scenario<20;++scenario) {
        remote_generation=0;clear_queue();instance=ops->init(NULL,"en7");
        check(ops->authenticate(instance,&auth)==0,"peer-loss scenario selects AP");
        clear_queue();struct BSSupplicantEvent *event=&events[write_index++];
        event->kind=BS_SUPPLICANT_EVENT_DISCONNECTED;event->length=sizeof(struct BSSupplicantDisconnected);event->frequency=5180;
        struct BSSupplicantDisconnected loss={0};loss.previousGeneration=7;loss.source=scenario<3?scenario:scenario==4?1:0;
        loss.reason=loss.source==2?4:3;memcpy(loss.peer,peer,6);remote_generation=8;
        if(scenario==5)loss.source=3;
        if(scenario==6)loss.previousGeneration=6;
        if(scenario==7)loss.reason=0;
        if(scenario==8)loss.peer[5]^=1;
        if(scenario==9)event->frequency=2412;
        if(scenario==10)--event->length;
        if(scenario==11)event->flags=1;
        if(scenario==12)loss.reserved[1]=1;
        if(scenario==13)event->kind=BS_SUPPLICANT_EVENT_STATE;
        if(scenario==14)remote_generation=9;
        if(scenario==15)remote_generation=7;
        if(scenario==16)event->link=1;
        if(scenario>=17) {
            event->kind=BS_SUPPLICANT_EVENT_REGULATORY_LOSS;
            loss.source=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;loss.reason=BS_SUPPLICANT_REGULATORY_REASON;
            if(scenario==18)loss.reason=4; // cannot masquerade as local beacon loss
            if(scenario==19)loss.source=0; // cannot masquerade as an AP event
        }
        memcpy(event->data,&loss,sizeof(loss));const unsigned losses=peer_loss_events,timeouts=auth_timeouts;
        if(scenario==3) {
            port_result=kIOReturnNotPermitted;
            check(ops->set_supp_port(instance,0)<0,"in-flight operation remains cancelled across peer loss");port_result=0;
        } else deliver();
        int valid_loss=scenario<5;
#ifndef BIGSURF_TEST_LEGACY_BACKEND
        valid_loss|=scenario==17;
#endif
        if(valid_loss) {
            check(peer_loss_events==losses && ops->authenticate(instance,&auth)<0,"new exchange waits for peer-loss callback");
            check(ops->deauthenticate(instance,peer,3)==0,"duplicate local cleanup does not overwrite peer loss");
            expected_peer_loss=loss.source;reentrant_close=scenario==4;deliver();expected_peer_loss=-1;
            check(peer_loss_events==losses+1,"peer loss delivered exactly once");
            if(scenario==4)check(!instance && !timer,"peer-loss callback may deinitialize backend");
            else {check(ops->authenticate(instance,&auth)==0 && last_auth.lease.generation==8 && last_auth.cookie==1,
                        "fresh auth uses only explicitly acknowledged replacement epoch");ops->deinit(instance);}
        } else {
            check(auth_timeouts==timeouts+1 && peer_loss_events==losses && terminal_settled(),
                  "malformed/unexpected epoch remains a transport fault");ops->deinit(instance);
        }
        reentrant_close=0;
    }
    remote_generation=0;
    for(unsigned scenario=0;scenario<4;++scenario) {
        clear_queue();instance=ops->init(NULL,"en7");
        if(scenario==1)check(ops->scan2(instance,&params)==0,"regulatory reset can interrupt discovery");
        struct BSSupplicantDisconnected loss={0};loss.previousGeneration=7;
        loss.source=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;loss.reason=BS_SUPPLICANT_REGULATORY_REASON;
        if(scenario==2)loss.peer[0]=2;
        events[0].kind=BS_SUPPLICANT_EVENT_REGULATORY_LOSS;events[0].length=sizeof(loss);
        events[0].frequency=scenario==3?5180:0;memcpy(events[0].data,&loss,sizeof(loss));write_index=1;
        remote_generation=8;
        const unsigned disabled=interface_disabled,enabled=interface_enabled,closed=closes,losses=peer_loss_events;
        deliver();
        int valid_reset=scenario<2;
#ifdef BIGSURF_TEST_LEGACY_BACKEND
        valid_reset=0;
#endif
        if(valid_reset) {
            check(interface_disabled==disabled && interface_enabled==enabled && closes==closed && timer,
                  "idle/discovery regulatory reset adopts quiesced epoch without transport fault");
            deliver();deliver();
            check(interface_disabled==disabled+1 && interface_enabled==enabled+1 && peer_loss_events==losses,
                  "regulatory reset cleans upstream interface without fabricated peer loss");
            check(ops->scan2(instance,&params)==0 && last_scan.lease.generation==8,
                  "regulatory reset permits only a fresh scan in acknowledged epoch");
        } else check(closes==closed+1 && terminal_settled() && interface_disabled==disabled,
                     "malformed/unsupported regulatory idle reset remains fail-closed");
        ops->deinit(instance);remote_generation=0;
    }
    pmf_capability=1;
    u8 pmf_rsn[sizeof(rsn)];memcpy(pmf_rsn,rsn,sizeof(rsn));pmf_rsn[20]=0xc0;
    association.wpa_ie=pmf_rsn;association.wpa_ie_len=sizeof(pmf_rsn);association.mgmt_frame_protection=MGMT_FRAME_PROTECTION_REQUIRED;
    for(unsigned scenario=0;scenario<8;++scenario) {
        clear_queue();reentrant_close=0;instance=ops->init(NULL,"en7");
        check(ops->get_capa(instance,&capability)==0 && (capability.enc&WPA_DRIVER_CAPA_ENC_BIP) &&
              capability.key_mgmt==(WPA_DRIVER_CAPA_KEY_MGMT_WPA2_PSK|WPA_DRIVER_CAPA_KEY_MGMT_WPA2|WPA_DRIVER_CAPA_KEY_MGMT_SAE|
                                   WPA_DRIVER_CAPA_KEY_MGMT_802_1X_SHA256) &&
              (capability.flags&WPA_DRIVER_FLAGS_SAE) && !(capability.flags2&WPA_DRIVER_FLAGS2_SAE_OFFLOAD_STA),
              "SAE uses userspace SME and requires complete PMF-capable transport");
        check(ops->authenticate(instance,&auth)==0,"PMF test authenticates");clear_queue();auth_reply(0,2,0);deliver();
        clear_queue();tx_done(1,1);deliver();
        association.key_mgmt_suite=WPA_KEY_MGMT_SAE;pmf_rsn[19]=8;association.mgmt_frame_protection=NO_MGMT_FRAME_PROTECTION;
        check(ops->associate(instance,&association)<0,"SAE association cannot silently omit PMF");
        association.mgmt_frame_protection=MGMT_FRAME_PROTECTION_OPTIONAL;
        check(ops->associate(instance,&association)<0,"SAE cannot use optional-but-unnegotiated PMF");
        association.mgmt_frame_protection=MGMT_FRAME_PROTECTION_REQUIRED;
        if(scenario<4){association.key_mgmt_suite=WPA_KEY_MGMT_PSK;pmf_rsn[19]=2;}
        check(ops->associate(instance,&association)==0 &&
              last_association.security==BS_SUPPLICANT_SECURITY_RSN_CCMP_PMF,"PMF profile reaches kernel");
        clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();clear_queue();
        struct wpa_driver_set_key_params igtk={0};u8 material[16]={1},ipn[6]={2};
        const u8 broadcast[]={255,255,255,255,255,255};
        igtk.alg=WPA_ALG_BIP_CMAC_128;igtk.addr=broadcast;igtk.key_idx=4;igtk.key=material;igtk.key_len=16;
        igtk.seq=ipn;igtk.seq_len=6;igtk.key_flag=KEY_FLAG_GROUP_RX;igtk.link_id=-1;
        check(ops->set_key(instance,&igtk)==0 && last_key.index==4 && last_key.group && last_key.receivePn==2,
              "actual upstream IGTK key parameters reach kernel");
        igtk.set_tx=1;check(ops->set_key(instance,&igtk)<0,"station IGTK cannot transmit");igtk.set_tx=0;
        igtk.alg=WPA_ALG_CCMP;check(ops->set_key(instance,&igtk)<0,"IGTK rejects data cipher");
        igtk.alg=WPA_ALG_NONE;igtk.key_len=igtk.seq_len=0;igtk.key_flag=KEY_FLAG_GROUP;
        const unsigned keys_before=key_calls;check(ops->set_key(instance,&igtk)==0 && key_calls==keys_before+1 && !last_key.action,
              "PMF IGTK deletion reaches kernel");
        const u8 action[]={8,0,0x12,0x34};
        check(ops->send_action(instance,2412,0,peer,ops->get_mac_addr(instance),peer,action,4,0,-1)<0,
              "off-channel management rejected");
        check(ops->send_action(instance,5180,0,peer,ops->get_mac_addr(instance),peer,action,3,0,-1)<0,
              "incomplete SA Query rejected");
        if(scenario==7)management_result=kIOReturnIOError;
        const unsigned before_mgmt=management_sent,before_fault=disassociated;
        const int sent=ops->send_action(instance,5180,0,peer,ops->get_mac_addr(instance),peer,action,4,0,-1);
        check(management_sent==before_mgmt+1 && (scenario==7?sent<0:sent==0),"SA Query submission/failure propagated");
        if(scenario==7){deliver();check(disassociated==before_fault+1,"management submission failure closes connection");}
        else {
            struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_MGMT_TX;
            event->length=sizeof(struct BSSupplicantTxResult);event->flags=1;
            struct BSSupplicantTxResult result={last_management.cookie+(scenario==6)};memcpy(event->data,&result,sizeof(result));
            const unsigned previous=management_statuses;reentrant_close=scenario==2;deliver();
            if(scenario==6)check(disassociated==before_fault+1,"wrong management completion cookie fails closed");
            else check(management_statuses==previous+1,"actual SA Query completion forwarded");
            if(scenario!=2 && scenario!=6) {
                clear_queue();event=&events[write_index++];event->frequency=5180;
                event->kind=scenario<2?BS_SUPPLICANT_EVENT_UNPROTECTED_MGMT:BS_SUPPLICANT_EVENT_MGMT_RX;
                event->flags=scenario<2?0:1;event->length=scenario<2?26:28;event->data[0]=scenario<2?(scenario?0xa0:0xc0):0xd0;
                memcpy(event->data+4,"\2\3\4\5\6\7",6);memcpy(event->data+10,peer,6);memcpy(event->data+16,peer,6);
                if(scenario<2)event->data[24]=6;else memcpy(event->data+24,action,4);
                if(scenario==4)event->flags=0;
                if(scenario==5)event->data[10]^=2;
                const unsigned unprotected_before=unprotected_received,received_before=management_received;
                reentrant_close=scenario==3;deliver();
                if(scenario<2)check(unprotected_received==unprotected_before+1 && disassociated==before_fault,"spoofed loss does not disconnect backend");
                else if(scenario==3)check(management_received==received_before+1 && !instance && !timer,"management RX may deinitialize callback safely");
                else check(disassociated==before_fault+1,"invalid protected-management metadata fails closed");
            }
        }
        if(instance)ops->deinit(instance);instance=NULL;management_result=0;
    }
    pmf_capability=0;recovery_capability=1;reentrant_close=0;
    for(unsigned scenario=0;scenario<17;++scenario) {
        clear_queue();remote_generation=0;recovery_capability=scenario!=6;
        instance=ops->init(NULL,"en7");check(instance!=NULL,"recovery scenario opens backend");
        if(scenario==1)check(ops->scan2(instance,&params)==0,"reset may interrupt discovery");
        else if(scenario!=2)check(ops->authenticate(instance,&auth)==0,"reset may interrupt authentication");
        clear_queue();struct BSSupplicantEvent *event=&events[write_index++];
        event->kind=BS_SUPPLICANT_EVENT_RECOVERY;event->length=sizeof(struct BSSupplicantRecovery);
        struct BSSupplicantRecovery recovery={7,scenario==1?BS_SUPPLICANT_RECOVERY_TIMEOUT:BS_SUPPLICANT_RECOVERY_FIRMWARE,1};
        remote_generation=8;
        if(scenario==7)recovery.reason=4;
        if(scenario==8)recovery.previousGeneration=6;
        if(scenario==9)recovery.attempt=4;
        if(scenario==10)recovery.attempt=0;
        if(scenario==11)event->frequency=5180;
        if(scenario==12)event->link=1;
        if(scenario==13)event->flags=1;
        if(scenario==14)--event->length;
        if(scenario==15)remote_generation=7;
        if(scenario==16)remote_generation=9;
        memcpy(event->data,&recovery,sizeof(recovery));
        const unsigned disabled=interface_disabled,enabled=interface_enabled,closed=closes,cleanups=deauth_calls;
        if(scenario==3){port_result=kIOReturnNotPermitted;check(ops->set_supp_port(instance,0)<0,"in-flight old operation cancelled by reset");port_result=0;}
        else deliver();
        if(scenario<6) {
            check(closes==closed && ops->authenticate(instance,&auth)<0,"valid recovery retains transport but blocks requests during cycle");
            check(ops->deauthenticate(instance,peer,3)==0 && deauth_calls==cleanups,"reset cleanup cannot create another epoch");
            reentrant_close=scenario==4;deliver();
            check(interface_disabled==disabled+1,"upstream observes interface reset once");
            if(scenario==4)check(!instance && !timer,"disable callback can deinitialize safely");
            else {
                check(ops->scan2(instance,&params)<0,"new scan waits for enable notification");
                reentrant_close=scenario==5;deliver();
                check(interface_enabled==enabled+1,"upstream receives replacement interface availability");
                if(scenario==5)check(!instance && !timer,"enable callback can deinitialize safely");
                else {check(ops->authenticate(instance,&auth)==0 && last_auth.lease.generation==8 && last_auth.cookie==1,"fresh authentication uses reset generation only");ops->deinit(instance);instance=NULL;}
            }
        } else {
            check(closes==closed+1 && interface_disabled==disabled && interface_enabled==enabled && terminal_settled(),"malformed/unqualified reset stays fatal");
            ops->deinit(instance);instance=NULL;
        }
        reentrant_close=0;
    }
    for(unsigned scenario=0;scenario<5;++scenario) {
        clear_queue();remote_generation=0;recovery_capability=1;thermal_capability=scenario!=1;
        test_time=(struct os_reltime){100,0};clock_failure=0;
        instance=ops->init(NULL,"en7");check(instance!=NULL,"thermal scenario opens backend");
        struct BSSupplicantRecovery recovery={7,BS_SUPPLICANT_RECOVERY_THERMAL,1};
        struct BSSupplicantEvent *event=&events[write_index++];event->kind=BS_SUPPLICANT_EVENT_RECOVERY;
        event->length=sizeof(recovery);memcpy(event->data,&recovery,sizeof(recovery));remote_generation=8;
        const unsigned disabled=interface_disabled,enabled=interface_enabled,closed=closes;
        clock_failure=scenario==2;deliver();
        if(scenario==1 || scenario==2) {
            check(closes==closed+1 && terminal_settled(),"missing thermal capability or clock failure is terminal");
        } else {
            deliver();check(interface_disabled==disabled+1,"thermal reset disables upstream immediately");
            test_time.sec=104;test_time.usec=999999;deliver();
            check(interface_enabled==enabled && ops->scan2(instance,&params)<0,"thermal delay blocks early scans and enable");
            test_time.sec=scenario==3?99:105;test_time.usec=1;clock_failure=scenario==4;deliver();
            if(scenario>=3)check(closes==closed+1 && terminal_settled() && interface_enabled==enabled,"backwards or failed clock cannot release thermal holdoff");
            else check(interface_enabled==enabled+1 && ops->authenticate(instance,&auth)==0,"thermal expiry allows fresh epoch authentication");
        }
        ops->deinit(instance);instance=NULL;
    }
    clock_failure=0;test_time=(struct os_reltime){100,0};
    directed_capability=0;remote_generation=0;clear_queue();
    instance=ops->init(NULL,"en7");check(instance!=NULL,"legacy scan capability remains usable");
    check(ops->get_capa(instance,&capability)==0 && capability.max_scan_ssids==1,"legacy scan limit preserved");
    memset(&params,0,sizeof(params));params.num_ssids=1;
    params.ssids[0].ssid=(u8 *)"lab";params.ssids[0].ssid_len=3;
    check(ops->scan2(instance,&params)<0,"legacy transport rejects directed scan");
    params.ssids[0].ssid_len=0;params.freqs=directed_freqs;
    check(ops->scan2(instance,&params)<0,"legacy transport rejects frequency subset");
    params.freqs=NULL;
    const unsigned typed_before=scan_requests;
    check(ops->scan2(instance,&params)==0 && scan_requests==typed_before,"legacy wildcard uses original passive selector");
    done(0);deliver();ops->deinit(instance);instance=NULL;

    /* Radio power. A backend predating it (BIGSURF_TEST_PRE_RADIO_BACKEND, e.g.
     * unchanged HEAD 9add074, or the pre-regulatory BIGSURF_TEST_LEGACY_BACKEND)
     * has no radio_disable and must fail closed against new kernel behaviour. */
    radio_reset();radio_capability=1;directed_capability=1;remote_generation=0;reentrant_close=0;
    memset(&params,0,sizeof(params));
    association.wpa_ie=rsn;association.wpa_ie_len=sizeof(rsn);association.key_mgmt_suite=WPA_KEY_MGMT_PSK;
    association.mgmt_frame_protection=NO_MGMT_FRAME_PROTECTION;
    {
        clear_queue();instance=ops->init(NULL,"en7");check(instance!=NULL,"radio-capable kernel accepted at init");
#if defined(BIGSURF_TEST_LEGACY_BACKEND) || defined(BIGSURF_TEST_PRE_RADIO_BACKEND)
        check(!ops->radio_disable,"legacy backend offers no radio control; upstream reports SET radio_disabled failure");
#else
        check(ops->radio_disable!=NULL && radio_status_calls==1,"current backend reads radio state while binding");
#endif
        /* Persisted owner OFF: kernel refuses firmware start without a new epoch. */
        const unsigned closed=closes;
        check(ops->scan2(instance,&params)==0,"scan path available while ON");done(0);deliver();clear_queue();
        /* Unsolicited RADIO_OFF epoch (never requested by this backend) is fatal. */
        struct BSSupplicantDisconnected loss=radio_loss;loss.previousGeneration=7;
        events[0].kind=BS_SUPPLICANT_EVENT_RADIO_OFF;events[0].length=sizeof(loss);memcpy(events[0].data,&loss,sizeof(loss));
        write_index=1;remote_generation=8;
        const unsigned disabled=interface_disabled,losses=peer_loss_events,disconnects=disassociated;
        deliver();
        check(closes==closed+1 && terminal_settled() && interface_disabled==disabled && peer_loss_events==losses && disassociated==disconnects,
              "unrequested radio-off epoch fails closed, never reported as AP loss or interface reset");
        ops->deinit(instance);instance=NULL;remote_generation=0;
    }
#if !defined(BIGSURF_TEST_LEGACY_BACKEND) && !defined(BIGSURF_TEST_PRE_RADIO_BACKEND)
    {
        /* Missing capability: OFF cannot be honoured; ON is the only state. */
        radio_capability=0;clear_queue();instance=ops->init(NULL,"en7");const unsigned calls=radio_calls;
        check(ops->radio_disable(instance,1)<0 && ops->radio_disable(instance,0)==0 && radio_calls==calls,
              "old kernel: OFF refused, ON no-op, no radio IPC");
        ops->deinit(instance);radio_capability=1;
    }
    for(unsigned scenario=0;scenario<4;++scenario) {
        /* Binding observation must be a stopped ON or stopped OFF. */
        radio_reset();clear_queue();const unsigned closed=closes;
        if(scenario==0){radio_status_value.intent=0;radio_status_value.state=BS_SUPPLICANT_RADIO_STATE_ON;}
        if(scenario==1)radio_status_value.state=BS_SUPPLICANT_RADIO_STATE_FAILED;
        if(scenario==2)radio_status_value.firmwareRunning=1;
        if(scenario==3)radio_status_result=kIOReturnBadMessageID;
        check(ops->init(NULL,"en7")==NULL && closes==closed+1,"inconsistent radio observation fails initialization closed");
    }
    {
        /* Restart with retained OFF intent: upstream starts disabled; no scan. */
        radio_reset();radio_status_value.intent=BS_SUPPLICANT_RADIO_INTENT_OFF;radio_status_value.state=BS_SUPPLICANT_RADIO_STATE_OFF;
        clear_queue();instance=ops->init(NULL,"en7");const unsigned disabled=interface_disabled,calls=radio_calls,scans=scan_requests;
        check(instance && ops->scan2(instance,&params)<0 && scan_requests==scans,"retained OFF refuses scans before upstream disable");
        deliver();check(interface_disabled==disabled+1,"retained OFF disables upstream interface after restart");
        check(ops->radio_disable(instance,1)==0 && radio_calls==calls,"OFF on an OFF radio needs no epoch");
        {const unsigned sent=auth_sent;check(ops->authenticate(instance,&auth)<0 && auth_sent==sent,"authentication refused while OFF");}
        check(ops->radio_disable(instance,0)==0 && radio_calls==calls+1 && last_radio.intent==BS_SUPPLICANT_RADIO_INTENT_ON &&
              last_radio.lease.generation==7,"explicit ON uses current lease");
        const unsigned enabled=interface_enabled;check(ops->scan2(instance,&params)<0,"scan waits for upstream enable");
        deliver();check(interface_enabled==enabled+1 && ops->scan2(instance,&params)==0 && last_scan.lease.generation==7,
              "ON re-enables upstream; scan in the same (stopped-then-started) epoch");
        done(0);deliver();ops->deinit(instance);instance=NULL;
    }
    for(unsigned scenario=0;scenario<6;++scenario) {
        /* 0 idle, 1 scanning, 2 authenticating, 3 associated, 4 mid key install,
         * 5 repeated OFF/ON cycles. */
        radio_reset();clear_queue();instance=ops->init(NULL,"en7");check(instance!=NULL,"radio scenario opens backend");
        int selected=0;
        if(scenario==1)check(ops->scan2(instance,&params)==0,"scan before OFF");
        if(scenario>=2 && scenario<=4) {
            selected=1;check(ops->authenticate(instance,&auth)==0,"select AP before OFF");
            if(scenario>=3) {
                auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();check(ops->associate(instance,&association)==0,"associate before OFF");
                clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
            }
            if(scenario==4) {
                key.alg=WPA_ALG_CCMP;key.addr=peer;key.key_idx=0;key.key_flag=KEY_FLAG_PAIRWISE_RX_TX;key.key_len=16;key.seq_len=6;
                key.key=key_material;key.seq=rsc;check(ops->set_key(instance,&key)==0,"PTK installed before OFF");
            }
        }
        const unsigned cycles=scenario==5?3:1;
        for(unsigned cycle=0;cycle<cycles;++cycle) {
            const uint64_t before=7+cycle;
            radio_epoch=1;radio_loss=(struct BSSupplicantDisconnected){0};radio_loss.source=BS_SUPPLICANT_LOSS_LOCAL_RADIO_OFF;
            radio_loss.reason=BS_SUPPLICANT_RADIO_OFF_REASON;radio_frequency=0;
            if(selected){memcpy(radio_loss.peer,peer,6);radio_frequency=5180;}
            const unsigned disabled=interface_disabled,enabled=interface_enabled,closed=closes,losses=peer_loss_events;
            const unsigned disconnects=disassociated,deauths=deauth_events,scans=completed,keys=key_calls,ports=port_calls,deauthCalls=deauth_calls;
            check(ops->radio_disable(instance,1)==0 && last_radio.intent==BS_SUPPLICANT_RADIO_INTENT_OFF && last_radio.lease.generation==before,
                  "OFF adopts the typed stopped epoch");
            u8 observed[6];check(ops->get_bssid(instance,observed)<0,"OFF clears association identity synchronously");
            check(ops->scan2(instance,&params)<0 && ops->authenticate(instance,&auth)<0,"no scan/auth before upstream disable");
            key.alg=WPA_ALG_NONE;key.key_len=key.seq_len=0;key.key=NULL;key.seq=NULL;key.key_flag=KEY_FLAG_PAIRWISE;key.addr=peer;key.key_idx=0;
            check(ops->set_key(instance,&key)==0 && ops->set_supp_port(instance,0)==0 && ops->deauthenticate(instance,peer,3)==0 &&
                  key_calls==keys && port_calls==ports && deauth_calls==deauthCalls,"upstream cleanup is local: stop already erased keys and closed port");
            {const unsigned offCalls=radio_calls;check(ops->radio_disable(instance,1)==0 && radio_calls==offCalls,"repeated OFF before upstream disable is idempotent");}
            deliver();
            check(interface_disabled==disabled+1 && closes==closed && peer_loss_events==losses && disassociated==disconnects &&
                  deauth_events==deauths && completed==scans,"upstream sees interface disable only: no AP loss, fault or scan result");
            for(unsigned i=0;i<3;++i)deliver();
            check(interface_enabled==enabled && interface_disabled==disabled+1 && ops->scan2(instance,&params)<0,"OFF never restarts by itself");
            radio_epoch=0;const unsigned calls=radio_calls;
            check(ops->radio_disable(instance,0)==0 && radio_calls==calls+1 && last_radio.intent==BS_SUPPLICANT_RADIO_INTENT_ON &&
                  last_radio.lease.generation==before+1,"ON uses the stopped epoch lease");
            check(ops->radio_disable(instance,0)==0 && radio_calls==calls+1,"repeated ON (e.g. upstream FLUSH) is idempotent");
            check(ops->scan2(instance,&params)<0,"scan waits for upstream enable after ON");
            deliver();check(interface_enabled==enabled+1,"ON re-enables upstream once");
            if(scenario==5) {
                check(ops->scan2(instance,&params)==0 && last_scan.lease.generation==before+1,"fresh scan in the new epoch");
                done(0);deliver();clear_queue();
            } else check(ops->authenticate(instance,&auth)==0 && last_auth.lease.generation==before+1 && last_auth.cookie==1,
                         "fresh authentication only in the new epoch, cookies restarted");
        }
        ops->deinit(instance);instance=NULL;
    }
    for(unsigned scenario=0;scenario<11;++scenario) {
        /* Malformed or unexpected OFF epochs and failed stops are fatal. */
        radio_reset();clear_queue();instance=ops->init(NULL,"en7");
        const int selected=scenario>=8;
        if(selected)check(ops->authenticate(instance,&auth)==0,"malformed OFF scenario selects AP");
        radio_epoch=1;
        if(selected){memcpy(radio_loss.peer,peer,6);radio_frequency=5180;}
        if(scenario==0)radio_loss.source=BS_SUPPLICANT_LOSS_LOCAL_REGULATORY;
        if(scenario==1)radio_loss.reason=BS_SUPPLICANT_REGULATORY_REASON;
        if(scenario==2)radio_loss.peer[0]=2;          /* idle OFF cannot invent a peer */
        if(scenario==3)radio_frequency=5180;           /* or a frequency */
        if(scenario==4)radio_generation_step=2;        /* skipped epoch */
        if(scenario==5)radio_event_flags=1;
        if(scenario==6)radio_epoch=2;                  /* failed hardware stop: ERROR */
        if(scenario==7){radio_epoch=2;radio_result=kIOReturnIOError;}
        if(scenario==8)radio_loss.peer[5]^=1;          /* wrong AP */
        if(scenario==9)radio_frequency=2412;
        if(scenario==10)radio_loss.reserved[1]=1;
        const unsigned closed=closes,disabled=interface_disabled,losses=peer_loss_events;
        check(ops->radio_disable(instance,1)<0 && closes==closed+1,"invalid OFF transition closes the transport");
        deliver();
        check(terminal_settled() && interface_disabled==disabled && peer_loss_events==losses &&
              ops->scan2(instance,&params)<0,"unconfirmed OFF never reported as OFF, AP loss or reusable transport");
        ops->deinit(instance);instance=NULL;
    }
    for(unsigned scenario=0;scenario<6;++scenario) {
        /* ON outcomes: 0 refused (no epoch), 1 refused but re-confirmed OFF,
         * 2 fatal, 3 accepted with typed regulatory reset, 4 lost ownership,
         * 5 ON requested before upstream observed the OFF. */
        radio_reset();clear_queue();instance=ops->init(NULL,"en7");radio_epoch=1;
        check(ops->radio_disable(instance,1)==0,"ON scenario starts OFF");
        if(scenario!=5)deliver();
        radio_epoch=0;const unsigned closed=closes,disabled=interface_disabled,enabled=interface_enabled;
        if(scenario==0)radio_result=kIOReturnBusy;
        if(scenario==1){radio_result=kIOReturnIOError;radio_epoch=1;}
        if(scenario==2){radio_result=kIOReturnIOError;radio_epoch=2;}
        if(scenario==3)radio_epoch=3;
        if(scenario==4)radio_result=kIOReturnNotPermitted;
        const int result=ops->radio_disable(instance,0);
        if(scenario==0 || scenario==1) {
            check(result<0 && closes==closed,"refused ON leaves the backend usable and the radio OFF");
            if(scenario==1){deliver();check(interface_disabled==disabled+1,"re-confirmed OFF re-disables upstream");}
            deliver();check(interface_enabled==enabled && ops->scan2(instance,&params)<0,"refused ON does not enable");
            radio_result=0;radio_epoch=0;
            check(ops->radio_disable(instance,0)==0,"later ON succeeds");deliver();check(interface_enabled==enabled+1,"later ON enables");
        } else if(scenario==2 || scenario==4) {
            check(result<0 && closes==closed+1,"fatal ON or lost ownership closes the transport");deliver();
            check(terminal_settled() && interface_enabled==enabled && ops->scan2(instance,&params)<0,"failed ON never enables upstream");
        } else if(scenario==3) {
            check(result==0 && closes==closed,"ON accepted across a typed regulatory reset");
            deliver();deliver();check(interface_disabled==disabled+1 && interface_enabled==enabled+1,"regulatory reset cycles upstream once");
            check(ops->scan2(instance,&params)==0 && last_scan.lease.generation==9,"scan only in the regulatory replacement epoch");done(0);deliver();
        } else {
            check(result==0,"ON accepted before upstream disable delivered");
            deliver();check(interface_disabled==disabled+1 && interface_enabled==enabled,"upstream first observes disable");
            check(ops->scan2(instance,&params)<0,"no scan between delayed disable and enable");
            deliver();check(interface_enabled==enabled+1 && ops->scan2(instance,&params)==0,"then enable; fresh scan");done(0);deliver();
        }
        ops->deinit(instance);instance=NULL;
    }
    {
        /* Refused OFF without an epoch change keeps the radio ON and usable. */
        radio_reset();clear_queue();instance=ops->init(NULL,"en7");radio_result=kIOReturnBusy;const unsigned closed=closes;
        check(ops->radio_disable(instance,1)<0 && closes==closed && ops->scan2(instance,&params)==0,"refused OFF keeps radio ON");
        done(0);deliver();radio_result=kIOReturnNotPermitted;
        check(ops->radio_disable(instance,1)<0 && closes==closed+1,"OFF with lost ownership closes");ops->deinit(instance);instance=NULL;
    }
    {
        /* OFF during a thermal/firmware recovery cycle supersedes the restart. */
        radio_reset();recovery_capability=1;thermal_capability=1;clear_queue();instance=ops->init(NULL,"en7");
        struct BSSupplicantRecovery recovery={7,BS_SUPPLICANT_RECOVERY_THERMAL,1};
        events[0].kind=BS_SUPPLICANT_EVENT_RECOVERY;events[0].length=sizeof(recovery);memcpy(events[0].data,&recovery,sizeof(recovery));
        write_index=1;remote_generation=8;deliver();remote_generation=0;deliver();
        const unsigned enabled=interface_enabled,disabled=interface_disabled;radio_epoch=1;
        check(ops->radio_disable(instance,1)==0 && last_radio.lease.generation==8,"OFF accepted during recovery holdoff");
        test_time.sec+=10;for(unsigned i=0;i<3;++i)deliver();
        check(interface_disabled==disabled+1 && interface_enabled==enabled && ops->scan2(instance,&params)<0,
              "recovery's pending enable is cancelled; radio stays OFF");
        test_time=(struct os_reltime){100,0};ops->deinit(instance);instance=NULL;
    }
#ifdef BIGSURF_MCC_KERNEL_BRIDGE
    for(unsigned scenario=0;scenario<3;++scenario) {
        /* Exact production kernel radio code behind the substituted IPC:
         * 0 associated OFF/ON, 1 failed DMA stop, 2 idle OFF/ON twice. */
        radio_reset();clear_queue();remote_generation=0;BSRadioKernelReset();
        radio_bridge=scenario==1?1:0;radio_bridge_peer=scenario==2?NULL:peer;
        instance=ops->init(NULL,"en7");
        if(scenario!=2) {
            check(ops->authenticate(instance,&auth)==0,"bridge selects AP");auth_reply(0,2,0);deliver();clear_queue();tx_done(1,1);deliver();
            check(ops->associate(instance,&association)==0,"bridge associates");clear_queue();assoc_reply(0);deliver();clear_queue();assoc_tx_done(2,1);deliver();
        }
        const unsigned closed=closes,disabled=interface_disabled,enabled=interface_enabled,losses=peer_loss_events,disconnects=disassociated;
        if(scenario==1) {
            check(ops->radio_disable(instance,1)<0 && closes==closed+1,"production failed stop is fatal for the backend");
            check(radio_status_value.state==BS_SUPPLICANT_RADIO_STATE_FAILED && radio_status_value.intent==BS_SUPPLICANT_RADIO_INTENT_OFF,
                  "production kernel reports FAILED, never OFF");
            deliver();check(terminal_settled() && interface_disabled==disabled && peer_loss_events==losses,"failed stop is not adopted");
        } else for(unsigned cycle=0;cycle<(scenario==2?2U:1U);++cycle) {
            radio_bridge=0;
            check(ops->radio_disable(instance,1)==0 && closes==closed,"production OFF epoch adopted by production backend");
            check(radio_status_value.state==BS_SUPPLICANT_RADIO_STATE_OFF && !radio_status_value.firmwareRunning,"kernel observes confirmed OFF");
            deliver();check(interface_disabled==disabled+cycle+1 && peer_loss_events==losses && disassociated==disconnects,"upstream interface disable only");
            check(ops->radio_disable(instance,0)==0 && radio_status_value.state==BS_SUPPLICANT_RADIO_STATE_ON &&
                  radio_status_value.firmwareRunning,"production ON restarts runtime configuration");
            deliver();check(interface_enabled==enabled+cycle+1,"upstream enabled after production ON");
            check(ops->authenticate(instance,&auth)==0 && last_auth.lease.generation==8+2*cycle && last_auth.cookie==1,"fresh auth in kernel OFF epoch");
            check(ops->deauthenticate(instance,peer,3)==0,"reset before next cycle");deliver();clear_queue();
            BSRadioKernelReset();radio_bridge_peer=NULL; /* next cycle: idle kernel fixture at the new generation */
        }
        radio_bridge=-1;BSRadioKernelReset();ops->deinit(instance);instance=NULL;
    }
#endif
#endif
    roaming(ops);
    mlDiscovery(ops,0);mlDiscovery(ops,1);hiddenMlProbes(ops);
    printf("PASS BackendTests checks=%u\n",checks);
}
